// Central unit: ESP32 + SX1278 LoRa in the crisis centre.
//
// Receives every report from the SOS nodes, acknowledges it at once over LoRa and shows it to the
// operator on a web panel. The operator connects a laptop to the Wi-Fi "BHL-Centrum" (WPA2) and
// opens http://192.168.5.1/ . From the panel they change report status and reply; replies go back
// over LoRa to the node and the phone that sent the report, with retries until the node confirms.
//
// Reports survive a restart: every event is appended to /log.txt on LittleFS and replayed at boot.
// Every packet is also printed on the serial port (115200) as a backup log.
//
// Wire format: see ../esp32-portal/PROTOCOL.md. Libraries: LoRa (Sandeep Mistry), ArduinoJson 7.
// Board: "ESP32 Dev Module", default partition scheme. Same LoRa wiring as the node.

#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <SPI.h>
#include <LoRa.h>
#include <ArduinoJson.h>
#include <sys/time.h>

// ---------------- configuration ----------------
const char *AP_SSID = "BHL-Centrum";
const char *AP_PASS = "zmien-to-haslo";        // CHANGE before deployment, min. 8 characters
const IPAddress AP_IP(192, 168, 5, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

const int LORA_SS = 5, LORA_RST = 14, LORA_DIO0 = 26;
const long LORA_FREQ = 433E6;
const int LORA_SF = 9;
const long LORA_BW = 125E3;
const int LORA_CR = 5;
const int LORA_SYNC = 0x42;
// EU 433.05-434.79 MHz (ERC Rec 70-03): max 10 mW e.r.p. and 10% duty cycle. Do not raise.
const int LORA_TX_DBM = 10;
const int DUTY_CYCLE_PCT = 10;

const int MAX_REPORTS = 60;
const int MAX_NODES = 16;
const int REPLY_TRIES = 4;
const uint32_t REPLY_RETRY_MS[REPLY_TRIES] = {6000, 15000, 40000, 40000};
const size_t LOG_COMPACT_BYTES = 150 * 1024;

const int LIM_LOC = 60, LIM_NAME = 30, LIM_TEXT = 100, LIM_REPLY = 160;

// ---------------- state ----------------
enum ReplyStatus : uint8_t { RP_NONE, RP_SENDING, RP_DELIVERED, RP_FAILED };
const char *REPLY_NAME[] = {"none", "sending", "delivered", "failed"};
const char *STATE_NAME[] = {"new", "accepted", "progress", "closed"};

struct Report {
  bool used;
  char key[20];              // node:from:id
  char node[6], from[5], code[5];
  uint16_t id;
  uint8_t people, injured;
  double lat, lon;
  uint16_t acc;
  char loc[LIM_LOC + 1], name[LIM_NAME + 1], text[LIM_TEXT + 1];
  int16_t rssi;
  float snr;
  uint32_t at;               // epoch seconds, 0 if the clock was not set yet
  uint32_t ms;               // millis() at first reception (this boot)
  uint16_t dupes;
  uint8_t state;
  char reply[LIM_REPLY + 1];
  ReplyStatus replyStatus;
  uint8_t replyTries;
  uint32_t replyNextAt;
  uint32_t seq;
};

struct Node {
  bool used;
  char id[6];
  uint32_t lastMs;
  int16_t rssi;
  float snr;
  uint8_t clients, pending;
  uint32_t uptimeMin;
  uint32_t seq;
};

Report reports[MAX_REPORTS];
Node nodes[MAX_NODES];
uint32_t seqCounter = 1;
bool loraOk = false;
bool replaying = false;
uint32_t txAllowedAt = 0;

struct TxItem { String pkt; uint32_t notBefore; };
const int TXQ_LEN = 8;
TxItem txQueue[TXQ_LEN];
int txqCount = 0;

WebServer server(80);

// ---------------- helpers ----------------
uint32_t epochNow() {
  time_t t = time(NULL);
  return t > 1600000000 ? (uint32_t)t : 0;
}

void copyField(char *dst, const char *src, int maxBytes) {
  int n = 0;
  for (const char *p = src; *p && n < maxBytes; ) {
    int len = 1;
    unsigned char c = *p;
    if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
    if (n + len > maxBytes) break;
    for (int i = 0; i < len && p[i]; i++) {
      char ch = p[i];
      if (ch == '|' || ch == '\n' || ch == '\r') ch = ' ';
      dst[n++] = ch;
    }
    p += len;
  }
  dst[n] = 0;
}

int splitFields(char *s, char **parts, int maxParts) {
  int n = 0;
  parts[n++] = s;
  for (char *p = s; *p && n < maxParts; p++)
    if (*p == '|') { *p = 0; parts[n++] = p + 1; }
  return n;
}

Report *findReport(const char *key) {
  for (auto &r : reports) if (r.used && strcmp(r.key, key) == 0) return &r;
  return NULL;
}

Report *allocReport() {
  for (auto &r : reports) if (!r.used) return &r;
  // Full: reuse the oldest closed report, else the oldest one.
  Report *oldest = NULL;
  for (auto &r : reports) if (r.state == 3 && (!oldest || r.seq < oldest->seq)) oldest = &r;
  if (!oldest) for (auto &r : reports) if (!oldest || r.seq < oldest->seq) oldest = &r;
  return oldest;
}

Node *touchNode(const char *id, int rssi, float snr) {
  Node *slot = NULL, *oldest = NULL;
  for (auto &n : nodes) {
    if (n.used && strcmp(n.id, id) == 0) { slot = &n; break; }
    if (!n.used && !slot) slot = &n;
    if (n.used && (!oldest || n.lastMs < oldest->lastMs)) oldest = &n;
  }
  if (!slot) slot = oldest;
  if (!slot->used || strcmp(slot->id, id) != 0) { memset(slot, 0, sizeof(*slot)); slot->used = true; copyField(slot->id, id, 5); }
  slot->lastMs = millis();
  slot->rssi = rssi;
  slot->snr = snr;
  slot->seq = seqCounter++;
  return slot;
}

void queuePacket(const String &p, uint32_t delayMs) {
  if (txqCount < TXQ_LEN) txQueue[txqCount++] = {p, millis() + delayMs};
}

// ---------------- log (persistence) ----------------
void appendLog(const String &line) {
  if (replaying) return;
  File f = LittleFS.open("/log.txt", "a");
  if (!f) return;
  f.println(line);
  size_t size = f.size();
  f.close();
  if (size > LOG_COMPACT_BYTES) {
    // Rewrite the log with only the reports still in memory.
    File o = LittleFS.open("/log.tmp", "w");
    for (auto &r : reports) {
      if (!r.used) continue;
      char buf[400];
      snprintf(buf, sizeof(buf), "M|%lu|%d|%.1f|M|%s|%s|%u|%s|%u|%u|%.5f|%.5f|%u|%s|%s|%s",
               (unsigned long)r.at, r.rssi, r.snr, r.node, r.from, r.id, r.code, r.people, r.injured,
               r.lat, r.lon, r.acc, r.loc, r.name, r.text);
      o.println(buf);
      o.printf("S|%s|%u\n", r.key, r.state);
      if (r.replyStatus != RP_NONE) o.printf("R|%s|%u|%s\n", r.key, (unsigned)r.replyStatus, r.reply);
    }
    o.close();
    LittleFS.remove("/log.txt");
    LittleFS.rename("/log.tmp", "/log.txt");
  }
}

// ---------------- packet handling ----------------
// M|node|from|id|code|people|injured|lat|lon|acc|loc|name|text
void onReport(char **f, int n, int rssi, float snr, uint32_t at) {
  if (n != 13) return;
  char key[20];
  snprintf(key, sizeof(key), "%s:%s:%s", f[1], f[2], f[3]);

  if (!replaying) queuePacket(String("A|") + f[1] + "|" + f[2] + "|" + f[3], 150);   // ACK every copy

  Report *r = findReport(key);
  if (r) {                                   // retransmission: node did not get our ACK
    r->dupes++;
    r->rssi = rssi;
    r->snr = snr;
    r->seq = seqCounter++;
    return;
  }
  r = allocReport();
  memset(r, 0, sizeof(*r));
  r->used = true;
  copyField(r->key, key, sizeof(r->key) - 1);
  copyField(r->node, f[1], 5);
  copyField(r->from, f[2], 4);
  r->id = atoi(f[3]);
  copyField(r->code, f[4], 4);
  r->people = atoi(f[5]);
  r->injured = atoi(f[6]);
  r->lat = atof(f[7]);
  r->lon = atof(f[8]);
  r->acc = atoi(f[9]);
  copyField(r->loc, f[10], LIM_LOC);
  copyField(r->name, f[11], LIM_NAME);
  copyField(r->text, f[12], LIM_TEXT);
  r->rssi = rssi;
  r->snr = snr;
  r->at = at;
  r->ms = millis();
  r->seq = seqCounter++;
}

void handlePacket(const char *raw, int rssi, float snr) {
  char buf[256];
  strncpy(buf, raw, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  char *f[13];
  int n = splitFields(buf, f, 13);
  if (n < 2 || strlen(f[1]) == 0) return;

  Node *node = touchNode(f[1], rssi, snr);

  if (strcmp(f[0], "M") == 0) {
    uint32_t at = epochNow();
    char line[300];
    snprintf(line, sizeof(line), "M|%lu|%d|%.1f|%s", (unsigned long)at, rssi, snr, raw);
    bool isNew = n == 13;
    if (isNew) {
      char key[20];
      snprintf(key, sizeof(key), "%s:%s:%s", f[1], f[2], f[3]);
      isNew = findReport(key) == NULL;
    }
    onReport(f, n, rssi, snr, at);
    if (isNew) appendLog(line);
  } else if (strcmp(f[0], "H") == 0 && n >= 5) {          // H|node|clients|uptimeMin|pending
    node->clients = atoi(f[2]);
    node->uptimeMin = atoi(f[3]);
    node->pending = atoi(f[4]);
  } else if (strcmp(f[0], "K") == 0 && n >= 4) {          // K|node|from|ref : reply delivered
    char key[20];
    snprintf(key, sizeof(key), "%s:%s:%s", f[1], f[2], f[3]);
    Report *r = findReport(key);
    if (r && r->replyStatus != RP_DELIVERED) {
      r->replyStatus = RP_DELIVERED;
      r->seq = seqCounter++;
      appendLog(String("R|") + key + "|" + (int)RP_DELIVERED + "|" + r->reply);
    }
  }
}

// ---------------- radio ----------------
// Transmission is asynchronous: a radio that never reports "TX done" (bad wiring, supply dip)
// must not freeze loop(). After TX_TIMEOUT_MS the module is restarted.
const uint32_t TX_TIMEOUT_MS = 3000;
bool txBusy = false;
uint32_t txStartMs = 0;
String txText;

void startLora();

// True while a transmission is still in progress.
bool radioBusy() {
  if (!txBusy) return false;
  if (LoRa.beginPacket()) {                 // returns 1 only when the radio is no longer transmitting
    uint32_t airtime = millis() - txStartMs;
    txBusy = false;
    txAllowedAt = millis() + airtime * (100 - DUTY_CYCLE_PCT) / DUTY_CYCLE_PCT;
    Serial.printf("TX %ums %s\n", airtime, txText.c_str());
    return false;
  }
  if (millis() - txStartMs > TX_TIMEOUT_MS) {
    Serial.printf("TX timeout, restarting LoRa: %s\n", txText.c_str());
    txBusy = false;
    LoRa.end();
    loraOk = false;
    startLora();
    txAllowedAt = millis() + 1000;
    return false;
  }
  return true;
}

bool radioSend(const String &p) {
  if (!loraOk || txBusy || millis() < txAllowedAt) return false;
  if (!LoRa.beginPacket()) return false;
  LoRa.print(p);
  LoRa.endPacket(true);                     // async: completion is checked in radioBusy()
  txBusy = true;
  txStartMs = millis();
  txText = p;
  return true;
}

void serviceRadio() {
  if (!loraOk || radioBusy()) return;

  int size = LoRa.parsePacket();
  if (size) {
    char buf[256];
    int n = 0;
    while (LoRa.available() && n < 255) buf[n++] = (char)LoRa.read();
    buf[n] = 0;
    int rssi = LoRa.packetRssi();
    float snr = LoRa.packetSnr();
    Serial.printf("RX rssi=%d snr=%.1f %s\n", rssi, snr, buf);
    handlePacket(buf, rssi, snr);
  }

  if (millis() < txAllowedAt) return;

  for (int i = 0; i < txqCount; i++) {
    if ((int32_t)(millis() - txQueue[i].notBefore) < 0) continue;
    if (radioSend(txQueue[i].pkt)) {
      for (int j = i + 1; j < txqCount; j++) txQueue[j - 1] = txQueue[j];
      txqCount--;
    }
    return;
  }

  for (auto &r : reports) {
    if (!r.used || r.replyStatus != RP_SENDING) continue;
    if ((int32_t)(millis() - r.replyNextAt) < 0) continue;
    if (r.replyTries >= REPLY_TRIES) {
      r.replyStatus = RP_FAILED;
      r.seq = seqCounter++;
      appendLog(String("R|") + r.key + "|" + (int)RP_FAILED + "|" + r.reply);
      continue;
    }
    String pkt = String("R|") + r.node + "|" + r.from + "|" + r.id + "|" + r.reply;
    if (radioSend(pkt)) {
      r.replyNextAt = millis() + REPLY_RETRY_MS[r.replyTries] + random(0, 3000);
      r.replyTries++;
    }
    return;
  }
}

// ---------------- replay at boot ----------------
void replayLog() {
  File f = LittleFS.open("/log.txt", "r");
  if (!f) return;
  replaying = true;
  int count = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() < 3) continue;
    char buf[400];
    strncpy(buf, line.c_str(), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    if (buf[0] == 'M') {                     // M|epoch|rssi|snr|<packet>
      char *h[5];
      if (splitFields(buf, h, 5) < 5) continue;
      char *f2[13];
      int n = splitFields(h[4], f2, 13);
      if (n == 13 && strcmp(f2[0], "M") == 0) {
        onReport(f2, n, atoi(h[2]), atof(h[3]), strtoul(h[1], NULL, 10));
        count++;
      }
    } else if (buf[0] == 'S') {              // S|key|state
      char *h[3];
      if (splitFields(buf, h, 3) < 3) continue;
      Report *r = findReport(h[1]);
      if (r) r->state = atoi(h[2]);
    } else if (buf[0] == 'R') {              // R|key|status|text
      char *h[4];
      if (splitFields(buf, h, 4) < 4) continue;
      Report *r = findReport(h[1]);
      if (r) {
        copyField(r->reply, h[3], LIM_REPLY);
        int st = atoi(h[2]);
        r->replyStatus = st == RP_SENDING ? RP_FAILED : (ReplyStatus)st;   // unfinished sends count as failed
      }
    }
  }
  f.close();
  replaying = false;
  for (auto &r : reports) if (r.used) r.ms = 0;    // times from before the restart come from r.at only
  Serial.printf("Replayed %d reports from log\n", count);
}

// ---------------- web API ----------------
void sendJson(int code, const String &body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

void apiState() {
  uint32_t since = server.hasArg("since") ? strtoul(server.arg("since").c_str(), NULL, 10) : 0;
  JsonDocument doc;
  doc["seq"] = seqCounter;
  doc["nowMs"] = millis();
  doc["epoch"] = epochNow();
  doc["lora"] = loraOk;
  JsonArray reps = doc["reports"].to<JsonArray>();
  for (auto &r : reports) {
    if (!r.used || r.seq < since) continue;
    JsonObject o = reps.add<JsonObject>();
    o["key"] = r.key; o["node"] = r.node; o["from"] = r.from; o["id"] = r.id;
    o["code"] = r.code; o["people"] = r.people; o["injured"] = r.injured;
    o["lat"] = serialized(String(r.lat, 5)); o["lon"] = serialized(String(r.lon, 5)); o["acc"] = r.acc;
    o["loc"] = r.loc; o["name"] = r.name; o["text"] = r.text;
    o["rssi"] = r.rssi; o["snr"] = r.snr;
    o["at"] = r.at; o["ms"] = r.ms; o["dupes"] = r.dupes;
    o["state"] = STATE_NAME[r.state];
    o["reply"] = r.reply; o["replyStatus"] = REPLY_NAME[r.replyStatus];
  }
  JsonArray nd = doc["nodes"].to<JsonArray>();
  for (auto &n : nodes) {
    if (!n.used) continue;
    JsonObject o = nd.add<JsonObject>();
    o["id"] = n.id; o["lastMs"] = n.lastMs; o["rssi"] = n.rssi; o["snr"] = n.snr;
    o["clients"] = n.clients; o["uptimeMin"] = n.uptimeMin; o["pending"] = n.pending;
  }
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

bool parseBody(JsonDocument &doc) {
  if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain"))) {
    sendJson(400, "{\"ok\":false,\"error\":\"bad json\"}");
    return false;
  }
  return true;
}

void apiReply() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  Report *r = findReport(doc["key"] | "");
  const char *text = doc["text"] | "";
  if (!r || !strlen(text)) { sendJson(400, "{\"ok\":false,\"error\":\"unknown report or empty text\"}"); return; }
  copyField(r->reply, text, LIM_REPLY);
  r->replyStatus = RP_SENDING;
  r->replyTries = 0;
  r->replyNextAt = millis();
  if (r->state == 0) {                       // answering accepts the report
    r->state = 1;
    appendLog(String("S|") + r->key + "|1");
  }
  r->seq = seqCounter++;
  appendLog(String("R|") + r->key + "|" + (int)RP_SENDING + "|" + r->reply);
  sendJson(200, "{\"ok\":true}");
}

void apiSetState() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  Report *r = findReport(doc["key"] | "");
  const char *st = doc["state"] | "";
  int idx = -1;
  for (int i = 0; i < 4; i++) if (strcmp(st, STATE_NAME[i]) == 0) idx = i;
  if (!r || idx < 0) { sendJson(400, "{\"ok\":false,\"error\":\"unknown report or state\"}"); return; }
  r->state = idx;
  r->seq = seqCounter++;
  appendLog(String("S|") + r->key + "|" + idx);
  sendJson(200, "{\"ok\":true}");
}

// The ESP32 has no clock: the operator's browser sets it, so reports get real timestamps.
void apiTime() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  double ms = doc["ms"] | 0.0;
  if (ms > 1.6e12 && !epochNow()) {
    struct timeval tv = {(time_t)(ms / 1000), 0};
    settimeofday(&tv, NULL);
    uint32_t now = epochNow();
    for (auto &r : reports)
      if (r.used && !r.at && r.ms) { r.at = now - (millis() - r.ms) / 1000; r.seq = seqCounter++; }
  }
  sendJson(200, "{\"ok\":true}");
}

// ---------------- setup ----------------
void startLora() {
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) { Serial.println("LoRa init FAILED - check wiring"); return; }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setCodingRate4(LORA_CR);
  LoRa.setSyncWord(LORA_SYNC);
  LoRa.setTxPower(LORA_TX_DBM);
  LoRa.enableCrc();
  loraOk = true;
  Serial.printf("LoRa OK %.1f MHz SF%d %d dBm\n", LORA_FREQ / 1e6, LORA_SF, LORA_TX_DBM);
}

void setup() {
  Serial.begin(115200);
  randomSeed(esp_random());
  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed");
  replayLog();

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASS, 1, false, 4);

  server.on("/api/state", HTTP_GET, apiState);
  server.on("/api/reply", HTTP_POST, apiReply);
  server.on("/api/status", HTTP_POST, apiSetState);
  server.on("/api/time", HTTP_POST, apiTime);
  server.serveStatic("/", LittleFS, "/", "no-cache");
  server.onNotFound([]() { server.send(404, "text/plain", "not found"); });
  server.begin();

  startLora();
  Serial.printf("Central up: Wi-Fi \"%s\", panel at http://%s/\n", AP_SSID, AP_IP.toString().c_str());
}

void loop() {
  server.handleClient();
  serviceRadio();
  static uint32_t aliveAt = 0;
  if (millis() - aliveAt > 30000) {         // proves loop() is running
    aliveAt = millis();
    Serial.printf("alive lora=%d heap=%u clients=%d\n", loraOk, (unsigned)esp_get_free_heap_size(), WiFi.softAPgetStationNum());
  }
  delay(2);
}
