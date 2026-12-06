// SOS node: ESP32 + SX1278 LoRa, battery powered.
//
// Phones join the open Wi-Fi "SIEĆ AWARYJNA - <beacon>". The OS captive-portal popup shows portal.html (plain HTTP),
// which sends the user to https://<host>/ . HTTPS is required: browsers only give GPS
// (navigator.geolocation) to secure pages. The form there posts to /api/send, the node sends the
// report over LoRa to the central unit and retries, without giving up, until the centre acknowledges it.
// A phone may send several reports; each is retried on its own. Replies from the centre are numbered, stored and
// shown to the phone through /api/status; when the phone has shown one, the node tells the centre (V).
//
// Files on LittleFS (flash with ./upload-fs.sh):
//   /index.html /style.css /app.js  -> HTTPS form
//   /portal.html                    -> HTTP captive-portal landing page
//   /tls/cert.pem /tls/key.pem      -> TLS certificate (never served)
//   /tls/host.txt                   -> name in the certificate, e.g. bhl-sos.duckdns.org (get-cert.sh).
//                                      Missing: 192.168.4.1 with a self-signed certificate (gen-cert.sh).
//
// Wire format: see PROTOCOL.md. Libraries: LoRa (Sandeep Mistry), ArduinoJson 7.
// Board: "ESP32 Dev Module", default partition scheme.

#include <WiFi.h>
#include <AsyncUDP.h>
#include <LittleFS.h>
#include <SPI.h>
#include <LoRa.h>
#include <ArduinoJson.h>
#include <psa/crypto.h>
#if __has_include("lora_key.h")
#include "lora_key.h"          // shared network key, not in git: run ../gen-lora-key.sh
#else
#error "Missing lora_key.h: run ./gen-lora-key.sh in the repository root and share the file with the team"
#endif
#include <esp_http_server.h>
#include <esp_https_server.h>
#include <lwip/sockets.h>
#include <esp_mac.h>
#include <esp_now.h>

// ---------------- configuration ----------------
const char *AP_SSID_PREFIX = "SIEĆ AWARYJNA - ";   // + beacon number, e.g. "SIEĆ AWARYJNA - 12313"
const int AP_CHANNEL = 6;
const int AP_MAX_CLIENTS = 8;          // ESP32 softAP max is 10
const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

// LoRa wiring (VSPI) and radio settings. Must match the central unit.
const int LORA_SS = 5, LORA_RST = 14, LORA_DIO0 = 26;
const long LORA_FREQ = 434.5E6;      // away from the crowded 433.0-433.2 MHz defaults, inside 433.05-434.79
const int LORA_SF = 10;
const uint32_t CPU_MHZ = 80;                         // 240 = default, faster but ~25 mA more
const wifi_power_t WIFI_TX_POWER = WIFI_POWER_19_5dBm; // full power: phones must reach the node from far; 8.5 dBm saves ~10 mA
const long LORA_BW = 125E3;
const int LORA_CR = 5;                 // 4/5
const int LORA_SYNC = 0xB5;          // private sync word: first filter, the HMAC tag below is the real one
// 20 dBm (100 mW, the SX1278 maximum) is used under an amateur radio licence (70 cm band) held by
// the team's operator. Without a licence the 433.05-434.79 MHz ISM band allows only 10 mW e.r.p.
// (ERC Rec 70-03): set 10 here. The 10% duty cycle is kept either way.
const int LORA_TX_DBM = 20;
const int DUTY_CYCLE_PCT = 10;

const int MAX_REPORTS = 24;
// Delivery is never given up: a report (and a "seen" receipt) is resent until the centre confirms it.
// Gaps after each try: 6 s, 15 s, 30 s, then every 60 s, plus up to 3 s of jitter.
const uint32_t RETRY_MS[] = {6000, 15000, 30000, 60000};
const uint32_t HEARTBEAT_MS = 60000;
// Flight mode: while a drone carries the node, the centre needs a link measurement every few
// seconds to tell the operator where to put it down. The node starts in flight mode (it is switched
// on before take-off); the panel can extend or end it with a T packet.
const uint32_t FLIGHT_HEARTBEAT_MS = 10000;
const uint32_t FLIGHT_AFTER_BOOT_MS = 20UL * 60 * 1000;

// Field limits in bytes (UTF-8). loc + name + text share LIM_TOTAL, so the whole M packet with its
// signature stays under 255 bytes (the fixed fields take at most 58).
const int LIM_LOC = 120, LIM_NAME = 30, LIM_TEXT = 160, LIM_TOTAL = 190, LIM_REPLY = 160, LIM_FOLLOW = 160;
const int MAX_FOLLOWUPS = 16;
const int MAX_REPLIES = 48;

// ---------------- state ----------------
enum Status : uint8_t { ST_QUEUED, ST_SENT, ST_ACK };
const char *STATUS_NAME[] = {"queued", "sent", "ack"};

struct Report {
  bool used;
  char from[5];
  uint16_t id;
  char code[5];
  uint8_t people, injured;
  bool hasGps;                  // false: the phone had no position, loc holds the address typed by the user
  double lat, lon;
  uint16_t acc;
  char loc[LIM_LOC + 1];
  char name[LIM_NAME + 1];
  char text[LIM_TEXT + 1];
  Status status;
  uint16_t tries;               // radio transmissions of M so far
  uint32_t nextTxAt;
  uint32_t createdAt;
  bool hasReply;
  uint16_t replyN;              // highest reply number from the centre (1, 2, ...), R/K/V/W carry it
  uint16_t seenN;               // the phone has shown replies 1..seenN to the user
  bool seenAcked;               // centre confirmed the "seen" receipt (W)
  uint16_t seenTries;
  uint32_t seenNextAt;
};

Report reports[MAX_REPORTS];

// Follow-up messages from the phone to the centre about a sent report (F packets). The phone numbers
// them per report (n = 1, 2, ...); the node retries each until the centre answers G.
struct Followup {
  bool used;
  char from[5];
  uint16_t id;
  uint8_t n;
  char text[LIM_FOLLOW + 1];
  bool acked;
  uint16_t tries;
  uint32_t nextTxAt;
  uint32_t createdAt;
};
Followup followups[MAX_FOLLOWUPS];

// Replies from the centre. The centre may send several in a row, so every one is kept until the
// phone has shown it; the phone gets them all from /api/status.
struct Reply {
  bool used;
  char from[5];
  uint16_t id;
  uint16_t n;
  char text[LIM_REPLY + 1];
  uint32_t storedAt;
};
Reply replies[MAX_REPLIES];
SemaphoreHandle_t lock;       // guards reports[] between the HTTPS task and loop()

char nodeId[6];               // beacon number, 5 digits, e.g. 12313. Also the node id in LoRa packets.
String apSsid;
bool loraOk = false;
uint32_t txAllowedAt = 0;     // duty-cycle gate
uint32_t nextHeartbeatAt = 0;
uint32_t flightUntil = 0;                 // millis() when flight mode ends; 0 = off

// Link quality to the centre, both directions. "down": how well this node hears the centre (any
// packet from it). "up": how well the centre hears this node, from the P answer to each heartbeat.
// LoRa can be lopsided (noise at one end), so the phone shows the worse of the two.
struct LinkSide { bool has; int16_t rssi; float snr; uint32_t at; };
LinkSide linkDown = {}, linkUp = {};
const uint32_t LINK_FRESH_MS = 150000;    // about two heartbeats missed: no link
const float SNR_FLOOR = -15.0;            // lowest SNR SF10 can still decode (SF9: -12.5)

bool linkFresh(const LinkSide &l) { return l.has && millis() - l.at < LINK_FRESH_MS; }

// 0 = no link, 1..4 bars from the SNR margin above the decoding floor of the worse direction,
// -1 = not known yet (just started, no heartbeat answered).
int linkBars() {
  bool d = linkFresh(linkDown), u = linkFresh(linkUp);
  if (!d && !u) return millis() < LINK_FRESH_MS ? -1 : 0;
  float snr = d && u ? min(linkDown.snr, linkUp.snr) : d ? linkDown.snr : linkUp.snr;
  float margin = snr - SNR_FLOOR;
  return margin >= 17 ? 4 : margin >= 11 ? 3 : margin >= 5 ? 2 : 1;
}

bool inFlight() { return flightUntil && (int32_t)(millis() - flightUntil) < 0; }
void positionField(char *out, size_t size);   // drone GPS section below

// One-shot packets (ACKs to the centre, heartbeats).
const int TXQ_LEN = 6;
String txQueue[TXQ_LEN];
int txqCount = 0;

AsyncUDP dnsUdp;
httpd_handle_t httpServer = NULL, httpsServer = NULL;
String tlsCert, tlsKey;
String formUrl = "https://192.168.4.1/";   // replaced by https://<host.txt>/ at boot

// Captive portal: clients that already saw the landing page get "success" on OS probes.
struct Released { uint32_t ip; uint32_t until; };
Released released[16];

// ---------------- helpers ----------------
// Copy at most maxBytes of UTF-8 without cutting a character; replace separators.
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

Report *findReport(const char *from, uint16_t id) {
  for (auto &r : reports)
    if (r.used && r.id == id && strcmp(r.from, from) == 0) return &r;
  return NULL;
}

// Free slot, else the oldest delivered report. NULL when every slot holds an undelivered report:
// those are never dropped.
Report *allocReport() {
  for (auto &r : reports) if (!r.used) return &r;
  Report *oldest = NULL;
  for (auto &r : reports)
    if (r.status == ST_ACK && (!oldest || r.createdAt < oldest->createdAt)) oldest = &r;
  return oldest;
}

uint32_t retryDelay(uint16_t tries) {
  const int n = sizeof(RETRY_MS) / sizeof(RETRY_MS[0]);
  return RETRY_MS[tries < n ? tries : n - 1] + random(0, 3000);   // jitter: nodes do not collide forever
}

void queuePacket(const String &p) {
  if (txqCount < TXQ_LEN) txQueue[txqCount++] = p;
}

// Without GPS the lat, lon and acc fields are empty: M|node|from|id|code|people|injured||||loc|name|text
String buildReportPacket(const Report &r) {
  char buf[256], pos[40] = "||";
  if (r.hasGps) snprintf(pos, sizeof(pos), "%.5f|%.5f|%u", r.lat, r.lon, r.acc);
  snprintf(buf, sizeof(buf), "M|%s|%s|%u|%s|%u|%u|%s|%s|%s|%s",
           nodeId, r.from, r.id, r.code, r.people, r.injured, pos, r.loc, r.name, r.text);
  return String(buf);
}

Reply *findReply(const char *from, uint16_t id, uint16_t n) {
  for (auto &x : replies) if (x.used && x.id == id && x.n == n && strcmp(x.from, from) == 0) return &x;
  return NULL;
}

// Free slot, else the oldest reply the phone has already shown (or whose report is gone).
// NULL when every stored reply is still unread: the centre then keeps resending until there is room.
Reply *allocReply() {
  for (auto &x : replies) if (!x.used) return &x;
  Reply *best = NULL;
  for (auto &x : replies) {
    Report *r = findReport(x.from, x.id);
    if (r && x.n > r->seenN) continue;
    if (!best || x.storedAt < best->storedAt) best = &x;
  }
  return best;
}

Followup *findFollowup(const char *from, uint16_t id, uint8_t n) {
  for (auto &f : followups)
    if (f.used && f.id == id && f.n == n && strcmp(f.from, from) == 0) return &f;
  return NULL;
}

// Free slot, else the oldest delivered one. NULL when all are undelivered.
Followup *allocFollowup() {
  for (auto &f : followups) if (!f.used) return &f;
  Followup *oldest = NULL;
  for (auto &f : followups)
    if (f.acked && (!oldest || f.createdAt < oldest->createdAt)) oldest = &f;
  return oldest;
}

// ---------------- LoRa ----------------
// ---------------- packet authentication ----------------
// Every packet ends with a 4-byte tag: HMAC-SHA256(LORA_KEY, text), truncated. Packets from other
// LoRa devices (other networks, other teams) and forged packets fail the check and are dropped.
const int TAG_LEN = 4;
uint32_t foreignDropped = 0;

psa_key_id_t macKey = 0;

bool initPacketAuth() {
  if (psa_crypto_init() != PSA_SUCCESS) return false;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
  psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
  return psa_import_key(&attr, LORA_KEY, sizeof(LORA_KEY), &macKey) == PSA_SUCCESS;
}

void packetTag(const uint8_t *msg, size_t len, uint8_t *tag) {
  uint8_t full[32] = {0};
  size_t outLen = 0;
  psa_mac_compute(macKey, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg, len, full, sizeof(full), &outLen);
  memcpy(tag, full, TAG_LEN);
}

// Read the received packet into buf (text, NUL-terminated). False if it is not from our network.
bool readAuthenticPacket(char *buf, int bufSize) {
  uint8_t raw[256];
  int n = 0;
  while (LoRa.available() && n < (int)sizeof(raw)) raw[n++] = LoRa.read();
  if (n <= TAG_LEN || n - TAG_LEN >= bufSize) { foreignDropped++; return false; }
  uint8_t tag[TAG_LEN], diff = 0;
  packetTag(raw, n - TAG_LEN, tag);
  for (int i = 0; i < TAG_LEN; i++) diff |= tag[i] ^ raw[n - TAG_LEN + i];   // constant time
  if (diff) { foreignDropped++; return false; }
  memcpy(buf, raw, n - TAG_LEN);
  buf[n - TAG_LEN] = 0;
  return true;
}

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
  if (p.length() > 255 - TAG_LEN) return false;   // never send a packet the radio would cut
  uint8_t tag[TAG_LEN];
  packetTag((const uint8_t *)p.c_str(), p.length(), tag);
  LoRa.print(p);
  LoRa.write(tag, TAG_LEN);
  LoRa.endPacket(true);                     // async: completion is checked in radioBusy()
  txBusy = true;
  txStartMs = millis();
  txText = p;
  return true;
}

// Split "a|b|c" into at most maxParts fields (in place).
int splitFields(char *s, char **parts, int maxParts) {
  int n = 0;
  parts[n++] = s;
  for (char *p = s; *p && n < maxParts; p++)
    if (*p == '|') { *p = 0; parts[n++] = p + 1; }
  return n;
}

void handlePacket(char *pkt) {
  char *f[6];
  int n = splitFields(pkt, f, 6);         // last field (reply text) may contain anything
  if (n < 4 || strcmp(f[1], nodeId) != 0) return;   // not for this node
  uint16_t id = atoi(f[3]);

  if (strcmp(f[0], "A") == 0) {            // A|node|from|id : centre got the report
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r) r->status = ST_ACK;
    xSemaphoreGive(lock);
  } else if (strcmp(f[0], "R") == 0 && n == 6) {   // R|node|from|ref|n|text : reply number n
    uint16_t num = atoi(f[4]);
    if (!num) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (!r && (r = allocReport())) {       // node restarted since the report: keep the reply anyway
      memset(r, 0, sizeof(*r));
      r->used = true;
      copyField(r->from, f[2], 4);
      r->id = id;
      strcpy(r->code, "OTH");
      r->createdAt = millis();
    }
    bool stored = false;
    if (r) {
      Reply *x = findReply(r->from, id, num);
      if (!x && (x = allocReply())) {
        memset(x, 0, sizeof(*x));
        x->used = true;
        copyField(x->from, r->from, 4);
        x->id = id;
        x->n = num;
        copyField(x->text, f[5], LIM_REPLY);
        x->storedAt = millis();
      }
      if (x) {
        stored = true;
        r->hasReply = true;
        if (num > r->replyN) r->replyN = num;
      }
      r->status = ST_ACK;                  // a reply implies the report arrived
    }
    xSemaphoreGive(lock);
    // Confirm only what was stored; without a free slot the centre keeps retrying.
    if (stored) queuePacket(String("K|") + nodeId + "|" + f[2] + "|" + f[3] + "|" + f[4]);
  } else if (strcmp(f[0], "G") == 0 && n >= 5) {  // G|node|from|ref|n : centre got follow-up n
    xSemaphoreTake(lock, portMAX_DELAY);
    Followup *fu = findFollowup(f[2], id, atoi(f[4]));
    if (fu) fu->acked = true;
    xSemaphoreGive(lock);
  } else if (strcmp(f[0], "T") == 0 && n >= 4) {  // T|node|flight|seconds : flight mode on (0 = off)
    uint32_t sec = strtoul(f[3], NULL, 10);
    flightUntil = sec ? millis() + min<uint32_t>(sec, 7200) * 1000 : 0;
    nextHeartbeatAt = millis() + 1000;     // answer soon, so the panel sees the change
  } else if (strcmp(f[0], "P") == 0 && n >= 4) {  // P|node|rssi|snr : how well the centre hears us
    linkUp = {true, (int16_t)atoi(f[2]), (float)atof(f[3]), millis()};
  } else if (strcmp(f[0], "W") == 0 && n >= 5) {  // W|node|from|ref|n : centre got "seen"
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r && r->seenN == atoi(f[4])) r->seenAcked = true;
    xSemaphoreGive(lock);
  }
}

void pollRadio() {
  int size = LoRa.parsePacket();
  if (!size) return;
  char buf[256];
  if (!readAuthenticPacket(buf, sizeof(buf))) return;   // other network or forged: ignore
  Serial.printf("RX rssi=%d snr=%.1f %s\n", LoRa.packetRssi(), LoRa.packetSnr(), buf);
  // Every packet for this node comes from the centre: it measures the centre -> node direction.
  if (strchr("ARGWPT", buf[0]) && buf[1] == '|' && strncmp(buf + 2, nodeId, strlen(nodeId)) == 0)
    linkDown = {true, (int16_t)LoRa.packetRssi(), LoRa.packetSnr(), millis()};
  handlePacket(buf);
}

void serviceRadio() {
  if (!loraOk || radioBusy()) return;
  pollRadio();
  if (millis() < txAllowedAt) return;

  if (txqCount > 0) {
    if (radioSend(txQueue[0])) {
      for (int i = 1; i < txqCount; i++) txQueue[i - 1] = txQueue[i];
      txqCount--;
    }
    return;
  }

  // Reports due for (re)transmission.
  String pkt;
  xSemaphoreTake(lock, portMAX_DELAY);
  for (auto &r : reports) {
    if (!r.used) continue;
    if (r.status != ST_ACK && (int32_t)(millis() - r.nextTxAt) >= 0) {
      pkt = buildReportPacket(r);
      r.nextTxAt = millis() + retryDelay(r.tries);
      r.tries++;
      r.status = ST_SENT;
      break;
    }
    // V|node|from|ref|n : the phone showed reply n to the user. Resent until the centre answers W.
    if (r.seenN && !r.seenAcked && (int32_t)(millis() - r.seenNextAt) >= 0) {
      pkt = String("V|") + nodeId + "|" + r.from + "|" + r.id + "|" + r.seenN;
      r.seenNextAt = millis() + retryDelay(r.seenTries);
      r.seenTries++;
      break;
    }
  }
  // F|node|from|ref|n|text : follow-up from the phone, only once the centre has the report.
  if (!pkt.length()) {
    for (auto &f : followups) {
      if (!f.used || f.acked || (int32_t)(millis() - f.nextTxAt) < 0) continue;
      Report *r = findReport(f.from, f.id);
      if (r && r->status != ST_ACK) continue;
      pkt = String("F|") + nodeId + "|" + f.from + "|" + f.id + "|" + f.n + "|" + f.text;
      f.nextTxAt = millis() + retryDelay(f.tries);
      f.tries++;
      break;
    }
  }
  xSemaphoreGive(lock);
  if (pkt.length()) { radioSend(pkt); return; }

  if ((int32_t)(millis() - nextHeartbeatAt) >= 0) {
    bool flight = inFlight();
    nextHeartbeatAt = millis() + (flight ? FLIGHT_HEARTBEAT_MS + random(0, 1500) : HEARTBEAT_MS + random(0, 10000));
    int pending = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (auto &r : reports) if (r.used && r.status != ST_ACK) pending++;
    for (auto &f : followups) if (f.used && !f.acked) pending++;
    xSemaphoreGive(lock);
    char hb[140], down[24] = "|", pos[64];
    positionField(pos, sizeof(pos));
    if (linkFresh(linkDown)) snprintf(down, sizeof(down), "%d|%.1f", linkDown.rssi, linkDown.snr);
    // Last field: seconds of flight mode left (0 = normal mode, one heartbeat a minute).
    // Then the position: lat|lon|height above take-off|F (on the drone, from its GPS) or D (dropped
    // here), or |||  when unknown.
    snprintf(hb, sizeof(hb), "H|%s|%d|%lu|%d|%s|%lu|%s", nodeId, WiFi.softAPgetStationNum(), millis() / 60000, pending, down,
             flight ? (unsigned long)((flightUntil - millis()) / 1000) : 0UL, pos);
    radioSend(hb);
  }
}

// ---------------- HTTP helpers ----------------
uint32_t clientIp(httpd_req_t *req) {
  int fd = httpd_req_to_sockfd(req);
  struct sockaddr_storage addr;
  socklen_t len = sizeof(addr);
  if (getpeername(fd, (struct sockaddr *)&addr, &len) != 0) return 0;
  if (addr.ss_family == AF_INET) return ((struct sockaddr_in *)&addr)->sin_addr.s_addr;
  if (addr.ss_family == AF_INET6) return ((struct sockaddr_in6 *)&addr)->sin6_addr.un.u32_addr[3];  // IPv4-mapped
  return 0;
}

const char *contentType(const String &path) {
  if (path.endsWith(".html")) return "text/html; charset=utf-8";
  if (path.endsWith(".css"))  return "text/css";
  if (path.endsWith(".js"))   return "application/javascript";
  if (path.endsWith(".json")) return "application/json";
  if (path.endsWith(".png"))  return "image/png";
  if (path.endsWith(".svg"))  return "image/svg+xml";
  if (path.endsWith(".ico"))  return "image/x-icon";
  return "text/plain";
}

esp_err_t sendFile(httpd_req_t *req, String path) {
  if (path.startsWith("/tls")) return httpd_resp_send_404(req);    // never serve the TLS key
  if (path.endsWith("/")) path += "index.html";
  if (!LittleFS.exists(path)) return ESP_ERR_NOT_FOUND;
  File f = LittleFS.open(path, "r");
  httpd_resp_set_type(req, contentType(path));
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  char buf[1024];
  size_t n;
  while ((n = f.read((uint8_t *)buf, sizeof(buf))) > 0) {
    if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { f.close(); return ESP_FAIL; }
  }
  f.close();
  return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t redirect(httpd_req_t *req, const char *url) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", url);
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
  return httpd_resp_send(req, NULL, 0);
}

esp_err_t sendJson(httpd_req_t *req, const String &body, const char *status = "200 OK") {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body.c_str(), body.length());
}

String uriPath(httpd_req_t *req) {
  String uri = req->uri;
  int q = uri.indexOf('?');
  return q >= 0 ? uri.substring(0, q) : uri;
}

// ---------------- HTTP :80 (captive portal) ----------------
String formHost = "192.168.4.1";   // set from host.txt; resolves to the node too
String readFile(const char *path);

// portal.html with %HOST% replaced by the form's address (e.g. siec-awaryjna.duckdns.org), which the
// page tells the user to type in a browser if the form does not open by itself.
esp_err_t sendPortal(httpd_req_t *req) {
  String html = readFile("/portal.html");
  if (!html.length()) return httpd_resp_send_404(req);
  html.replace("%HOST%", formHost);
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  return httpd_resp_send(req, html.c_str(), html.length());
}

bool isReleased(uint32_t ip) {
  for (auto &r : released) if (r.ip == ip && (int32_t)(r.until - millis()) > 0) return true;
  return false;
}
// A phone (re)joined and got an IP from DHCP: show it the portal popup again.
void forget(uint32_t ip) {
  for (auto &r : released) if (r.ip == ip) r.ip = 0;
}

void release(uint32_t ip) {
  Released *slot = &released[0];
  for (auto &r : released) {
    if (r.ip == ip) { slot = &r; break; }
    if ((int32_t)(r.until - millis()) <= 0) slot = &r;
  }
  slot->ip = ip;
  slot->until = millis() + 3UL * 60 * 60 * 1000;   // cleared earlier when the phone disconnects
}

esp_err_t probeSuccess(httpd_req_t *req, const String &path) {
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
  if (path == "/generate_204" || path == "/gen_204") {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
  }
  httpd_resp_set_type(req, "text/html");
  if (path == "/connecttest.txt") return httpd_resp_sendstr(req, "Microsoft Connect Test");
  if (path == "/ncsi.txt")        return httpd_resp_sendstr(req, "Microsoft NCSI");
  if (path == "/success.txt")     return httpd_resp_sendstr(req, "success\n");
  return httpd_resp_sendstr(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
}

bool isProbe(const String &path) {
  return path == "/generate_204" || path == "/gen_204" || path == "/hotspot-detect.html" ||
         path == "/library/test/success.html" || path == "/connecttest.txt" || path == "/ncsi.txt" ||
         path == "/success.txt" || path == "/canonical.html" || path == "/redirect";
}

esp_err_t httpGet(httpd_req_t *req) {
  String path = uriPath(req);
  uint32_t ip = clientIp(req);
  char host[64] = "", ua[48] = "";
  httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
  httpd_req_get_hdr_value_str(req, "User-Agent", ua, sizeof(ua));
  Serial.printf("HTTP %s %s%s ua=\"%s\" %s heap=%u\n", IPAddress(ip).toString().c_str(), host, path.c_str(), ua,
                isReleased(ip) ? "released" : "new", (unsigned)esp_get_free_heap_size());

  if (path == "/go") {                 // user tapped "open the form": stop showing the popup
    release(ip);
    return redirect(req, formUrl.c_str());
  }
  if (path == "/portal.html") return sendPortal(req);
  if (isProbe(path)) {
    if (isReleased(ip)) return probeSuccess(req, path);
    // Apple: a plain 200 page that is not "Success" opens the login sheet. Others: redirect.
    if (path == "/hotspot-detect.html" || path == "/library/test/success.html") return sendPortal(req);
    return redirect(req, "http://192.168.4.1/portal.html");
  }
  // Anything else typed in a browser: go to the secure form.
  return redirect(req, formUrl.c_str());
}

// ---------------- HTTPS :443 (form + API) ----------------
esp_err_t httpsGet(httpd_req_t *req) {
  String path = uriPath(req);
  Serial.printf("HTTPS %s %s heap=%u\n", IPAddress(clientIp(req)).toString().c_str(), path.c_str(),
                (unsigned)esp_get_free_heap_size());
  esp_err_t err = sendFile(req, path);
  if (err == ESP_ERR_NOT_FOUND) return redirect(req, "/");
  return err;
}

esp_err_t apiSend(httpd_req_t *req) {
  if (req->content_len == 0 || req->content_len > 1024)
    return sendJson(req, "{\"ok\":false,\"error\":\"bad length\"}", "400 Bad Request");
  char body[1025];
  int got = 0;
  while (got < (int)req->content_len) {
    int n = httpd_req_recv(req, body + got, req->content_len - got);
    if (n <= 0) { if (n == HTTPD_SOCK_ERR_TIMEOUT) continue; return ESP_FAIL; }
    got += n;
  }
  body[got] = 0;

  JsonDocument doc;
  if (deserializeJson(doc, body)) return sendJson(req, "{\"ok\":false,\"error\":\"bad json\"}", "400 Bad Request");

  const char *from = doc["from"] | "";
  const char *code = doc["code"] | "OTH";
  const char *locIn = doc["loc"] | "";
  // A position is required: GPS, or else an address typed by the user (loc).
  bool hasGps = doc["lat"].is<double>() && doc["lon"].is<double>();
  if (strlen(from) != 4 || !doc["id"].is<int>() || (!hasGps && !strlen(locIn)))
    return sendJson(req, "{\"ok\":false,\"error\":\"missing fields or position\"}", "400 Bad Request");
  double lat = hasGps ? (double)doc["lat"] : 0, lon = hasGps ? (double)doc["lon"] : 0;
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180)
    return sendJson(req, "{\"ok\":false,\"error\":\"bad GPS\"}", "400 Bad Request");

  uint16_t id = doc["id"];
  xSemaphoreTake(lock, portMAX_DELAY);
  Report *r = findReport(from, id);
  if (!r) {                                     // a retry from the phone keeps the existing report
    r = allocReport();
    if (!r) {
      xSemaphoreGive(lock);
      return sendJson(req, "{\"ok\":false,\"error\":\"node full\"}", "503 Service Unavailable");
    }
    memset(r, 0, sizeof(*r));
    r->used = true;
    copyField(r->from, from, 4);
    r->id = id;
    copyField(r->code, code, 4);
    r->people = constrain((int)(doc["people"] | 1), 1, 99);
    r->injured = constrain((int)(doc["injured"] | 0), 0, 99);
    r->hasGps = hasGps;
    r->lat = lat;
    r->lon = lon;
    r->acc = hasGps ? constrain((int)(doc["acc"] | 0), 0, 9999) : 0;
    copyField(r->loc, locIn, LIM_LOC);
    copyField(r->name, doc["name"] | "", LIM_NAME);
    // The message gets what is left of the shared budget (the phone already keeps to it).
    copyField(r->text, doc["text"] | "", min(LIM_TEXT, LIM_TOTAL - (int)strlen(r->loc) - (int)strlen(r->name)));
    r->createdAt = millis();
    r->nextTxAt = millis();
    r->status = ST_QUEUED;
  }
  String out = String("{\"ok\":true,\"status\":\"") + STATUS_NAME[r->status] + "\"}";
  xSemaphoreGive(lock);
  return sendJson(req, out);
}

esp_err_t apiStatus(httpd_req_t *req) {
  char query[64] = "", from[8] = "";
  httpd_req_get_url_query_str(req, query, sizeof(query));
  httpd_query_key_value(query, "from", from, sizeof(from));

  JsonDocument doc;
  doc["node"]["id"] = nodeId;
  doc["node"]["lora"] = loraOk;
  doc["node"]["clients"] = WiFi.softAPgetStationNum();
  doc["node"]["bars"] = linkBars();
  JsonArray msgs = doc["messages"].to<JsonArray>();
  JsonArray reps = doc["replies"].to<JsonArray>();
  xSemaphoreTake(lock, portMAX_DELAY);
  for (auto &r : reports) {
    if (!r.used || strcmp(r.from, from) != 0) continue;
    JsonObject m = msgs.add<JsonObject>();
    m["id"] = r.id;
    m["status"] = STATUS_NAME[r.status];
    m["tries"] = r.tries;
  }
  for (auto &x : replies) {
    if (!x.used || strcmp(x.from, from) != 0) continue;
    Report *r = findReport(x.from, x.id);
    JsonObject p = reps.add<JsonObject>();
    p["ref"] = x.id;
    p["seq"] = x.n;
    p["text"] = x.text;
    p["seen"] = r && x.n <= r->seenN;
  }
  JsonArray fol = doc["followups"].to<JsonArray>();
  for (auto &f : followups) {
    if (!f.used || strcmp(f.from, from) != 0) continue;
    JsonObject o = fol.add<JsonObject>();
    o["ref"] = f.id;
    o["n"] = f.n;
    o["status"] = f.acked ? "ack" : f.tries ? "sent" : "queued";
  }
  xSemaphoreGive(lock);
  String out;
  serializeJson(doc, out);
  return sendJson(req, out);
}

// POST /api/seen {from, id, n}: the phone displayed reply n. The node tells the centre (V).
esp_err_t apiSeen(httpd_req_t *req) {
  char body[129];
  int len = req->content_len;
  if (len <= 0 || len > 128) return sendJson(req, "{\"ok\":false}", "400 Bad Request");
  int got = 0;
  while (got < len) {
    int n = httpd_req_recv(req, body + got, len - got);
    if (n <= 0) { if (n == HTTPD_SOCK_ERR_TIMEOUT) continue; return ESP_FAIL; }
    got += n;
  }
  body[got] = 0;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return sendJson(req, "{\"ok\":false}", "400 Bad Request");
  uint16_t id = doc["id"] | 0, num = doc["n"] | 0;
  xSemaphoreTake(lock, portMAX_DELAY);
  Report *r = findReport(doc["from"] | "", id);
  // The phone shows replies in order, so seeing n means 1..n were seen.
  bool ok = r && findReply(r->from, id, num);
  if (ok && num > r->seenN) {
    r->seenN = num;
    r->seenAcked = false;
    r->seenTries = 0;
    r->seenNextAt = millis();
  }
  xSemaphoreGive(lock);
  return sendJson(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

// POST /api/followup {from, id, n, text}: a message to the centre about report id (numbered by the
// phone, so a repeated request is not stored twice). 404 when the node does not know the report:
// the phone then sends the report again first.
esp_err_t apiFollowup(httpd_req_t *req) {
  char body[512];
  int len = req->content_len;
  if (len <= 0 || len >= (int)sizeof(body)) return sendJson(req, "{\"ok\":false}", "400 Bad Request");
  int got = 0;
  while (got < len) {
    int n = httpd_req_recv(req, body + got, len - got);
    if (n <= 0) { if (n == HTTPD_SOCK_ERR_TIMEOUT) continue; return ESP_FAIL; }
    got += n;
  }
  body[got] = 0;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return sendJson(req, "{\"ok\":false}", "400 Bad Request");
  const char *from = doc["from"] | "";
  const char *text = doc["text"] | "";
  uint16_t id = doc["id"] | 0;
  int num = doc["n"] | 0;
  if (strlen(from) != 4 || !strlen(text) || num < 1 || num > 255)
    return sendJson(req, "{\"ok\":false,\"error\":\"bad fields\"}", "400 Bad Request");
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!findReport(from, id)) {
    xSemaphoreGive(lock);
    return sendJson(req, "{\"ok\":false,\"error\":\"unknown report\"}", "404 Not Found");
  }
  Followup *f = findFollowup(from, id, num);
  if (!f) {
    f = allocFollowup();
    if (!f) {
      xSemaphoreGive(lock);
      return sendJson(req, "{\"ok\":false,\"error\":\"node full\"}", "503 Service Unavailable");
    }
    memset(f, 0, sizeof(*f));
    f->used = true;
    copyField(f->from, from, 4);
    f->id = id;
    f->n = num;
    copyField(f->text, text, LIM_FOLLOW);
    f->createdAt = millis();
    f->nextTxAt = millis();
  }
  xSemaphoreGive(lock);
  return sendJson(req, "{\"ok\":true}");
}

// ---------------- DNS ----------------
// Only names the portal needs resolve to this node: the form's own domain and the hosts phones and
// laptops use to detect a captive portal. Everything else gets NXDOMAIN at once. Resolving every name
// to the node made phone apps open dozens of TLS connections to it (push, iCloud, updates); each
// failed handshake costs ~40 KB of RAM and a socket, and the form then took a minute to load.
// iCloud Private Relay names are not listed, so iPhones skip the relay (Apple's documented signal).
// AAAA queries get an empty answer: the node has no IPv6.
const char *DNS_PORTAL_HOSTS[] = {
  // Apple
  "captive.apple.com", "www.apple.com", "www.appleiphonecell.com", "www.itools.info", "www.ibook.info",
  "www.airport.us", "www.thinkdifferent.us",
  // Android, Chrome, Samsung, Xiaomi, Huawei
  "connectivitycheck.gstatic.com", "connectivitycheck.android.com", "clients1.google.com", "clients3.google.com",
  "www.google.com", "play.googleapis.com", "www.gstatic.com", "connect.rom.miui.com",
  "connectivitycheck.platform.hicloud.com",
  // Windows, Firefox, Linux
  "www.msftconnecttest.com", "msftconnecttest.com", "www.msftncsi.com", "detectportal.firefox.com",
  "nmcheck.gnome.org", "connectivity-check.ubuntu.com", "network-test.debian.org",
};
void dnsAnswer(AsyncUDPPacket &pkt) {
  const uint8_t *q = pkt.data();
  size_t len = pkt.length();
  if (len < 17 || len > 400 || (q[2] & 0x80) || q[4] != 0 || q[5] != 1) return;   // one question only

  char name[128];
  size_t i = 12, n = 0;
  while (i < len && q[i]) {
    uint8_t l = q[i++];
    if (l > 63 || i + l > len) return;
    if (n && n < sizeof(name) - 1) name[n++] = '.';
    for (uint8_t k = 0; k < l; k++, i++) if (n < sizeof(name) - 1) name[n++] = tolower(q[i]);
  }
  name[n] = 0;
  if (i + 5 > len) return;
  i++;                                             // end of name
  uint16_t qtype = (q[i] << 8) | q[i + 1];
  size_t qend = i + 4;                             // after QTYPE and QCLASS

  bool blocked = strcasecmp(name, formHost.c_str()) != 0;
  for (const char *h : DNS_PORTAL_HOSTS) if (strcmp(name, h) == 0) blocked = false;

  uint8_t out[420];
  memcpy(out, q, qend);
  out[2] = 0x84 | (q[2] & 0x01);                   // response, authoritative, keep RD
  out[3] = 0x80 | (blocked ? 3 : 0);               // RA, NXDOMAIN or NOERROR
  out[6] = out[7] = out[8] = out[9] = out[10] = out[11] = 0;
  size_t o = qend;
  if (!blocked && qtype == 1) {                    // A record -> 192.168.4.1, TTL 60 s
    out[7] = 1;
    const uint8_t rr[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, AP_IP[0], AP_IP[1], AP_IP[2], AP_IP[3]};
    memcpy(out + o, rr, sizeof(rr));
    o += sizeof(rr);
  }
  pkt.write(out, o);
}

// ---------------- setup ----------------
String readFile(const char *path) {
  File f = LittleFS.open(path, "r");
  if (!f) return String();
  String s = f.readString();
  f.close();
  return s;
}

void startHttp() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.uri_match_fn = httpd_uri_match_wildcard;
  cfg.max_open_sockets = 3;
  cfg.lru_purge_enable = true;
  cfg.stack_size = 6144;
  if (httpd_start(&httpServer, &cfg) != ESP_OK) { Serial.println("HTTP start failed"); return; }
  httpd_uri_t any = {.uri = "/*", .method = HTTP_GET, .handler = httpGet, .user_ctx = NULL};
  httpd_register_uri_handler(httpServer, &any);
}

void startHttps() {
  tlsCert = readFile("/tls/cert.pem");
  tlsKey = readFile("/tls/key.pem");
  String host = readFile("/tls/host.txt");
  host.trim();
  if (host.length()) { formUrl = "https://" + host + "/"; formHost = host; }
  if (!tlsCert.length() || !tlsKey.length()) {
    Serial.println("HTTPS disabled: /tls/cert.pem or /tls/key.pem missing (run upload-fs.sh)");
    return;
  }
  httpd_ssl_config_t cfg = HTTPD_SSL_CONFIG_DEFAULT();
  cfg.servercert = (const uint8_t *)tlsCert.c_str();
  cfg.servercert_len = tlsCert.length() + 1;
  cfg.prvtkey_pem = (const uint8_t *)tlsKey.c_str();
  cfg.prvtkey_len = tlsKey.length() + 1;
  cfg.httpd.uri_match_fn = httpd_uri_match_wildcard;
  cfg.httpd.max_open_sockets = 3;            // each TLS session costs ~40 KB of RAM
  cfg.httpd.lru_purge_enable = true;
  if (httpd_ssl_start(&httpsServer, &cfg) != ESP_OK) { Serial.println("HTTPS start failed"); return; }

  httpd_uri_t send = {.uri = "/api/send", .method = HTTP_POST, .handler = apiSend, .user_ctx = NULL};
  httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = apiStatus, .user_ctx = NULL};
  httpd_uri_t seen = {.uri = "/api/seen", .method = HTTP_POST, .handler = apiSeen, .user_ctx = NULL};
  httpd_uri_t follow = {.uri = "/api/followup", .method = HTTP_POST, .handler = apiFollowup, .user_ctx = NULL};
  httpd_uri_t any = {.uri = "/*", .method = HTTP_GET, .handler = httpsGet, .user_ctx = NULL};
  httpd_register_uri_handler(httpsServer, &send);
  httpd_register_uri_handler(httpsServer, &status);
  httpd_register_uri_handler(httpsServer, &seen);
  httpd_register_uri_handler(httpsServer, &follow);
  httpd_register_uri_handler(httpsServer, &any);
}

void startLora() {
  if (!macKey && !initPacketAuth()) { Serial.println("Packet auth init FAILED - radio disabled"); return; }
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
  // Battery life: 80 MHz is plenty for the web pages, the TLS handshake (ECDSA key) and LoRa, and
  // draws about 20-30 mA less than the default 240 MHz.
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  lock = xSemaphoreCreateMutex();

  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);           // factory MAC, valid before Wi-Fi starts
  // Beacon number: derived from the factory MAC, so every board picks its own and keeps it
  // across restarts and reflashing. 24-bit MAC suffix -> 10000..99999. A rare clash between two
  // boards can be fixed by writing another number into /beacon.txt on LittleFS (data/beacon.txt).
  uint32_t suffix = ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
  snprintf(nodeId, sizeof(nodeId), "%05lu", (unsigned long)(10000 + suffix % 90000));
  randomSeed(esp_random());

  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed");
  String forced = readFile("/beacon.txt");
  forced.trim();
  if (forced.length() == 5 && forced.toInt() >= 10000) forced.toCharArray(nodeId, sizeof(nodeId));
  apSsid = String(AP_SSID_PREFIX) + nodeId;   // 22 bytes in UTF-8, SSID limit is 32

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  WiFi.softAP(apSsid.c_str(), NULL, AP_CHANNEL, false, AP_MAX_CLIENTS);   // open network
  WiFi.setSleep(false);
  // Wi-Fi power for the phones (WIFI_TX_POWER): full by default, because people must reach the node
  // from as far as possible. Lower it only to save battery.
  WiFi.setTxPower(WIFI_TX_POWER);
  droneLinkBegin();
  // The portal stays "released" only while the phone is connected: after it leaves (or gets a new
  // DHCP lease) the next connection shows the popup again, even if the user did not forget the network.
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    const uint8_t *m = info.wifi_ap_staconnected.mac;
    Serial.printf("Phone joined %02X:%02X:%02X:%02X:%02X:%02X\n", m[0], m[1], m[2], m[3], m[4], m[5]);
  }, ARDUINO_EVENT_WIFI_AP_STACONNECTED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    forget(info.wifi_ap_staipassigned.ip.addr);
    Serial.printf("DHCP gave %s\n", IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
  }, ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    esp_netif_pair_mac_ip_t pair = {};
    memcpy(pair.mac, info.wifi_ap_stadisconnected.mac, 6);
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap && esp_netif_dhcps_get_clients_by_mac(ap, 1, &pair) == ESP_OK && pair.ip.addr) forget(pair.ip.addr);
    Serial.printf("Phone left, IP %s\n", IPAddress(pair.ip.addr).toString().c_str());
  }, ARDUINO_EVENT_WIFI_AP_STADISCONNECTED);

  if (dnsUdp.listen(53)) dnsUdp.onPacket(dnsAnswer);              // every domain -> this node

  startHttp();
  startHttps();
  startLora();
  nextHeartbeatAt = millis() + 5000;
  flightUntil = millis() + FLIGHT_AFTER_BOOT_MS;

  Serial.printf("MAC %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  Serial.printf("Node %s, AP \"%s\", form at %s\n", nodeId, apSsid.c_str(), formUrl.c_str());
}

// ---------------- drone GPS (ESP-NOW) ----------------
// The ESP32 on the drone (esp32-drone-gps) listens to the drone's GPS and broadcasts the position
// over ESP-NOW on this AP's channel: D|seq|fix|sats|lat|lon|altMsl|hAcc|released + 4-byte tag.
// While the beacon rides on the drone, its heartbeat carries that position (F), so the panel knows
// the distance to the centre and the height.
//
// The drone lands at the chosen spot, a servo lets the beacon go and the drone flies back. The
// beacon notices that by itself: on the drone the two ESP32s are centimetres apart and the ESP-NOW
// signal is very strong; once the drone leaves, it gets weak and then stops. The beacon then takes
// the last landed position (height near the take-off height, after a flight) as its place (D),
// keeps it in /drop.txt and stops following the drone. A "released" flag from the drone does the
// same at once. A strong packet again means it is back on a drone: a new flight.
const int ATTACHED_RSSI = -55;            // dBm: stronger = the drone's ESP32 is next to us
const uint32_t LEFT_AFTER_MS = 20000;     // no strong packet this long after a landing = left behind
struct DronePos { bool has; uint8_t fix; double lat, lon; float altMsl; uint32_t at; };
DronePos dronePos = {}, landPos = {};
bool groundSet = false, flown = false;
float groundAltMsl = 0;                   // GPS altitude at the first fix: the take-off site
bool dropped = false;
double dropLat = 0, dropLon = 0;
uint32_t droneSeq = 0, attachedAt = 0;

portMUX_TYPE nowMux = portMUX_INITIALIZER_UNLOCKED;
uint8_t nowBuf[160];
volatile int nowLen = 0;
volatile int nowRssi = 0;

void onDronePacket(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len < 8 || len > (int)sizeof(nowBuf) || data[0] != 'D' || data[1] != '|') return;
  portENTER_CRITICAL(&nowMux);
  memcpy(nowBuf, data, len);
  nowLen = len;
  nowRssi = info && info->rx_ctrl ? info->rx_ctrl->rssi : -100;
  portEXIT_CRITICAL(&nowMux);
}

void droneLinkBegin() {
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); return; }
  esp_now_register_recv_cb(onDronePacket);
  String saved = readFile("/drop.txt");   // lat|lon
  int bar = saved.indexOf('|');
  if (bar > 0) {
    dropLat = saved.substring(0, bar).toDouble();
    dropLon = saved.substring(bar + 1).toDouble();
    dropped = dropLat != 0 || dropLon != 0;
  }
  if (dropped) Serial.printf("Placed at %.6f %.6f\n", dropLat, dropLon);
}

void placeHere(double lat, double lon, const char *why) {
  dropLat = lat;
  dropLon = lon;
  dropped = true;
  File fl = LittleFS.open("/drop.txt", "w");
  if (fl) { fl.printf("%.7f|%.7f", lat, lon); fl.close(); }
  Serial.printf("Placed at %.6f %.6f (%s)\n", lat, lon, why);
  nextHeartbeatAt = millis() + 500;       // tell the centre right away
}

void serviceDroneLink() {
  // Left behind: the drone landed with us, then no strong packet for a while.
  if (!dropped && flown && landPos.has && attachedAt && millis() - attachedAt > LEFT_AFTER_MS)
    placeHere(landPos.lat, landPos.lon, "drone gone");
  if (!nowLen) return;
  uint8_t buf[161];
  int len, rssi;
  portENTER_CRITICAL(&nowMux);
  len = nowLen;
  rssi = nowRssi;
  memcpy(buf, nowBuf, len);
  nowLen = 0;
  portEXIT_CRITICAL(&nowMux);
  uint8_t tag[TAG_LEN];
  packetTag(buf, len - TAG_LEN, tag);
  if (memcmp(tag, buf + len - TAG_LEN, TAG_LEN) != 0) return;   // not our drone
  buf[len - TAG_LEN] = 0;
  char *f[9];
  if (splitFields((char *)buf, f, 9) < 9) return;
  uint32_t seq = strtoul(f[1], NULL, 10);
  if (seq <= droneSeq && droneSeq - seq < 10) return;           // old or repeated (a restart starts at 1)
  droneSeq = seq;
  uint8_t fix = atoi(f[2]);
  bool released = atoi(f[8]) == 1;
  bool attached = rssi >= ATTACHED_RSSI && !released;
  double lat = atof(f[4]), lon = atof(f[5]);
  float alt = atof(f[6]);

  if (attached) {
    if (dropped) {                          // on a drone again: a new flight
      dropped = false;
      flown = false;
      landPos.has = false;
      LittleFS.remove("/drop.txt");
      Serial.println("On a drone again");
    }
    attachedAt = millis();
    if (fix >= 2) {
      if (!groundSet) { groundSet = true; groundAltMsl = alt; }
      dronePos = {true, fix, lat, lon, alt, millis()};
      float agl = alt - groundAltMsl;
      if (agl > 8) flown = true;
      if (flown && fabsf(agl) < 3) landPos = dronePos;   // standing on the ground after a flight
    }
  } else if (!dropped) {
    if (released) {
      // The release code says so: here, or where the drone stood just before.
      if (fix >= 2 && rssi >= ATTACHED_RSSI) placeHere(lat, lon, "released");
      else if (landPos.has) placeHere(landPos.lat, landPos.lon, "released");
      else if (dronePos.has) placeHere(dronePos.lat, dronePos.lon, "released");
    } else if (flown && landPos.has) {
      placeHere(landPos.lat, landPos.lon, "drone flying away");
    }
  }
}

void positionField(char *out, size_t size) {
  if (dropped) snprintf(out, size, "%.6f|%.6f|0|D", dropLat, dropLon);
  else if (dronePos.has && millis() - dronePos.at < 5000)
    snprintf(out, size, "%.6f|%.6f|%d|F", dronePos.lat, dronePos.lon, (int)lroundf(dronePos.altMsl - groundAltMsl));
  else snprintf(out, size, "|||");
}

void loop() {
  serviceDroneLink();
  serviceRadio();
  static uint32_t aliveAt = 0;
  if (millis() - aliveAt > 30000) {         // proves loop() is running
    aliveAt = millis();
    Serial.printf("alive lora=%d heap=%u clients=%d foreign_dropped=%lu\n", loraOk, (unsigned)esp_get_free_heap_size(),
                  WiFi.softAPgetStationNum(), (unsigned long)foreignDropped);
  }
  delay(2);
}
