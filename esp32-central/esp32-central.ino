// MOST central unit: ESP32 + SX1278 LoRa in the crisis centre.
//
// Receives every report from the SOS nodes, acknowledges it at once over LoRa and shows it to the
// operator on a web panel. The operator connects a laptop to the Wi-Fi "SIEĆ AWARYJNA - CENTRALA" (WPA2) and
// opens http://192.168.5.1/ . From the panel they change report status and reply; replies go back
// over LoRa to the node and the phone that sent the report. A reply is resent, without giving up,
// until the node confirms it (delivered); the node later reports when the phone has shown it (seen).
// The operator can send several replies in a row; each one is resent on its own until delivered.
//
// Reports survive a restart: every event is appended to /log.txt on LittleFS and replayed at boot.
// Every packet sent or received is written with date and time to /radio.txt (radio log, the panel
// shows it at /api/radiolog) and printed on the serial port (115200).
//
// Beacons out of reach of the centre send through another beacon (relay); the centre unwraps their
// packets and sends everything for them back the same way.
//
// A drone carries a beacon out in flight mode (a heartbeat every 10 s). When its link gets as weak
// as DEPLOY_RSSI, the panel tells the operator to put the beacon down ("Rozstaw wezel").
//
// History reset (clean slate before a presentation): a hidden control in the panel calls /api/reset,
// see apiReset().
//
// Wire format and API: see ../esp32-portal/PROTOCOL.md. Libraries: LoRa (Sandeep Mistry),
// ArduinoJson 7. Board: "ESP32 Dev Module", default partition scheme. Same LoRa wiring as the node.
//
// Sections, in order:
//   configuration, state       limits, timings, radio settings, tables of reports, beacons, replies
//   helpers                    slots of reports and replies, the beacon table
//   log (persistence)          /log.txt, replayed at boot
//   radio log                  /radio.txt and the STATUS line
//   beacons behind relays      routing of packets to beacons, the send queue
//   packet handling            what each packet from a beacon does, the deploy alert
//   radio                      HMAC tag, sending (duty cycle), receiving
//   web API                    operator panel (http://192.168.5.1/)
//   DNS, setup, loop

#include <WiFi.h>
#include <WebServer.h>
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
#include <sys/time.h>
#include <algorithm>

// ---------------- configuration ----------------
const char *AP_SSID = "SIEĆ AWARYJNA - CENTRALA";   // 25 bytes in UTF-8, SSID limit is 32
const char *AP_PASS = "dobra123";              // operator Wi-Fi password, min. 8 characters
const IPAddress AP_IP(192, 168, 5, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

const int LORA_SS = 5, LORA_RST = 14, LORA_DIO0 = 26;
const long LORA_FREQ = 434.5E6;      // away from the crowded 433.0-433.2 MHz defaults, inside 433.05-434.79
const int LORA_SF = 10;
const long LORA_BW = 125E3;
const int LORA_CR = 5;
const int LORA_SYNC = 0xB5;          // private sync word: first filter, the HMAC tag below is the real one
// 20 dBm (100 mW, the SX1278 maximum) is used under an amateur radio licence (70 cm band) held by
// the team's operator. Without a licence the 433.05-434.79 MHz ISM band allows only 10 mW e.r.p.
// (ERC Rec 70-03): set 10 here. The 10% duty cycle is kept either way.
const int LORA_TX_DBM = 20;
const int DUTY_CYCLE_PCT = 10;

const int MAX_REPORTS = 60;
const int MAX_NODES = 16;
// Gaps between reply retries: 6 s, 15 s, 30 s, then every 60 s, plus up to 3 s of jitter. Never given up.
const uint32_t REPLY_RETRY_MS[] = {6000, 15000, 30000, 60000};
const size_t LOG_COMPACT_BYTES = 150 * 1024;
const size_t RADIO_LOG_BYTES = 200 * 1024;     // /radio.txt rotates to /radio.old at this size

// Deploy alert ("Rozstaw wezel"), for a beacon in flight mode. The link is measured in the air; once
// the beacon lies on the ground it loses about 20-30 dB more. -90 dBm in the air leaves it above the
// SF10 limit (about -123 dBm with the -108 dBm noise measured in the city). The worse direction counts
// (centre hears beacon, beacon hears centre), median of the last DEPLOY_SAMPLES heartbeats against
// fading. The alert ends when the link is back above DEPLOY_CLEAR_RSSI (drone came back) or flight
// mode ends (beacon put down).
const int DEPLOY_RSSI = -90;           // dBm
const int DEPLOY_CLEAR_RSSI = -86;     // dBm
const int DEPLOY_SAMPLES = 3;

const int LIM_LOC = 120, LIM_NAME = 30, LIM_TEXT = 160, LIM_REPLY = 160, LIM_FOLLOW = 160;
const int MAX_FOLLOWUPS = 120;
const int MAX_REPLIES = 100;      // statically allocated: more does not fit in DRAM

// ---------------- state ----------------
// RP_FAILED is kept only so old log lines still parse; it is treated as sending.
enum ReplyStatus : uint8_t { RP_NONE, RP_SENDING, RP_DELIVERED, RP_FAILED, RP_SEEN };
const char *REPLY_NAME[] = {"none", "sending", "delivered", "sending", "seen"};
const char *STATE_NAME[] = {"new", "accepted", "progress", "closed"};

struct Report {
  bool used;
  char key[20];              // node:from:id
  char node[6], from[5], code[5];
  uint16_t id;
  uint8_t people, injured;
  bool hasGps;               // false: no position, loc is an address typed by the user
  double lat, lon;
  uint16_t acc;
  char loc[LIM_LOC + 1], name[LIM_NAME + 1], text[LIM_TEXT + 1];
  int16_t rssi;
  float snr;
  uint32_t at;               // epoch seconds, 0 if the clock was not set yet
  uint32_t ms;               // millis() at first reception (this boot)
  uint16_t dupes;
  uint8_t state;
  uint16_t replyN;           // number of the last reply to this report (1, 2, ...), carried in R/K/V/W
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
  uint32_t flightLeft;       // seconds of flight mode left on the node (H field 8), 0 = normal
  int32_t flightWant;        // flight mode the operator asked for (seconds, 0 = off), -1 = nothing to send
  int16_t linkHist[DEPLOY_SAMPLES];   // in flight: worse-direction RSSI of the last heartbeats, newest last
  uint8_t linkHistN;
  int16_t linkRssi;          // median of linkHist (valid when linkHistN >= 2)
  bool deploy;               // deploy alert on: put this beacon down now
  bool hasDown;              // the node reported how well it hears the centre (H fields 6-7)
  int16_t downRssi;
  float downSnr;
  uint32_t seq;
  char via[6];               // relay beacon this one sends through ("" = heard straight), from its heartbeat
  uint8_t hops;              // relays on the way (0 = straight)
  int8_t routeBars;          // the beacon's own end-to-end bars, -1 unknown
};

Report reports[MAX_REPORTS];
Node nodes[MAX_NODES];

// Follow-up messages from the person who sent a report (F packets), numbered per report by the phone.
struct Followup {
  bool used;
  char key[20];
  uint8_t n;
  char text[LIM_FOLLOW + 1];
  uint32_t at;               // epoch seconds, 0 if the clock was not set yet
  uint32_t ms;               // millis() at reception (this boot), 0 after a restart
  uint32_t seq;
};
Followup followups[MAX_FOLLOWUPS];

// Replies from the operator, numbered per report. Each is resent on its own until the node answers K.
struct Reply {
  bool used;
  char key[20];
  uint16_t n;
  char text[LIM_REPLY + 1];
  ReplyStatus status;
  uint16_t tries;
  uint32_t nextAt;
  uint32_t at;               // epoch seconds, 0 if the clock was not set yet
  uint32_t ms;               // millis() when queued (this boot), 0 after a restart
};
Reply replies[MAX_REPLIES];
uint32_t seqCounter = 1;
uint32_t resetGen = 0;            // number of the last history reset (/gen.txt), 0 = never; see apiReset()
bool loraOk = false;
bool replaying = false;
uint32_t txAllowedAt = 0;

struct TxItem { String pkt; uint32_t notBefore; };
const int TXQ_LEN = 8;                    // one-shot packets, see queuePacket()
TxItem txQueue[TXQ_LEN];
int txqCount = 0;

WebServer server(80);
AsyncUDP dnsUdp;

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

Reply *findReply(const char *key, uint16_t n) {
  for (auto &x : replies) if (x.used && x.n == n && strcmp(x.key, key) == 0) return &x;
  return NULL;
}

// Free slot, else the oldest delivered reply of a report that is gone or closed, else any delivered one.
// Replies still on their way are never dropped: NULL then.
Reply *allocReply() {
  for (auto &x : replies) if (!x.used) return &x;
  Reply *best = NULL;
  int bestRank = 9;
  for (auto &x : replies) {
    if (x.status == RP_SENDING) continue;
    Report *r = findReport(x.key);
    int rank = !r ? 0 : r->state == 3 ? 1 : 2;
    if (rank < bestRank) { best = &x; bestRank = rank; }
  }
  return best;
}

// Summary for the list: "sending" while any reply is on its way, else the state of the last one.
ReplyStatus replySummary(const Report &r) {
  ReplyStatus last = RP_NONE;
  uint16_t lastN = 0;
  for (auto &x : replies) {
    if (!x.used || strcmp(x.key, r.key) != 0) continue;
    if (x.status == RP_SENDING || x.status == RP_FAILED) return RP_SENDING;
    if (x.n >= lastN) { lastN = x.n; last = x.status; }
  }
  return last;
}

String replyLogLine(const Reply &x) {
  return String("R|") + x.key + "|" + (int)x.status + "|" + x.n + "|" + x.at + "|" + x.text;
}

// Set while handling the inner packet of a Y (relayed): rxRelay = the relay heard, rxSender = the
// beacon below it that handed the packet over.
bool rxVia = false;
const char *rxRelay = "", *rxSender = "";

Node *touchNode(const char *id, int rssi, float snr) {
  Node *slot = NULL, *oldest = NULL;
  for (auto &n : nodes) {
    if (n.used && strcmp(n.id, id) == 0) { slot = &n; break; }
    if (!n.used && !slot) slot = &n;
    if (n.used && (!oldest || n.lastMs < oldest->lastMs)) oldest = &n;
  }
  if (!slot) slot = oldest;
  if (!slot->used || strcmp(slot->id, id) != 0) {
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    copyField(slot->id, id, 5);
    slot->flightWant = -1;
    slot->routeBars = -1;
  }
  slot->lastMs = millis();
  if (rxVia) {
    // Until its heartbeat says otherwise: through the beacon that handed the packet to the relay.
    if (!slot->via[0]) { copyField(slot->via, strcmp(rxSender, id) == 0 ? rxRelay : rxSender, 5); slot->hops = 1; }
    slot->seq = seqCounter++;
    return slot;
  }
  slot->via[0] = 0;          // heard straight: no relay (a heartbeat's route field may set it again)
  slot->hops = 0;
  slot->rssi = rssi;
  slot->snr = snr;
  slot->seq = seqCounter++;
  return slot;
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
      char pos[40] = "||";
      if (r.hasGps) snprintf(pos, sizeof(pos), "%.5f|%.5f|%u", r.lat, r.lon, r.acc);
      snprintf(buf, sizeof(buf), "M|%lu|%d|%.1f|M|%s|%s|%u|%s|%u|%u|%s|%s|%s|%s",
               (unsigned long)r.at, r.rssi, r.snr, r.node, r.from, r.id, r.code, r.people, r.injured,
               pos, r.loc, r.name, r.text);
      o.println(buf);
      o.printf("S|%s|%u\n", r.key, r.state);
    }
    for (auto &x : replies)
      if (x.used && findReport(x.key)) o.println(replyLogLine(x));
    for (auto &f : followups)
      if (f.used && findReport(f.key)) o.printf("F|%s|%u|%lu|%s\n", f.key, f.n, (unsigned long)f.at, f.text);
    o.close();
    LittleFS.remove("/log.txt");
    LittleFS.rename("/log.tmp", "/log.txt");
  }
}

// ---------------- radio log and field statistics ----------------
// One line per event, also printed on the serial port: "2026-12-05 19:45:51 RX -56 dBm SNR 13.8 K|51376|7B41|1|1".
// Before the panel set the clock the time is the uptime: "+00:05:12". Besides every RX/TX line,
// /radio.txt gets the start (reset reason, settings), foreign packets and a STATUS line every minute
// (memory, queue, radio use, noise floor, every beacon's link), so a test can be read back from the
// panel ("Log radiowy", GET /api/radiolog).
void radioLog(const char *dir, const String &pkt, int rssi = 0, float snr = 0) {
  char when[24];
  time_t t = time(NULL);
  if (epochNow()) {
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&t));
  } else {
    uint32_t sec = millis() / 1000;
    snprintf(when, sizeof(when), "+%02lu:%02lu:%02lu", (unsigned long)(sec / 3600), (unsigned long)(sec / 60 % 60),
             (unsigned long)(sec % 60));
  }
  char head[40] = "";
  if (strcmp(dir, "RX") == 0) snprintf(head, sizeof(head), " %d dBm SNR %.1f", rssi, snr);
  Serial.printf("%s %s%s %s\n", when, dir, head, pkt.c_str());
  File f = LittleFS.open("/radio.txt", "a");
  if (!f) return;
  f.printf("%s %s%s %s\n", when, dir, head, pkt.c_str());
  size_t size = f.size();
  f.close();
  if (size > RADIO_LOG_BYTES) {
    LittleFS.remove("/radio.old");
    LittleFS.rename("/radio.txt", "/radio.old");
  }
}

// Counters for the STATUS line, reset after each one.
struct LogStats {
  uint32_t since, tx, txAirMs, rx, foreign, queueFull;
  int16_t noiseMin, noiseMax;
  int32_t noiseSum;
  uint32_t noiseN;
} stats = {};
uint32_t noiseSampleAt = 0;

void noteNoise(int dbm) {
  if (!stats.noiseN || dbm < stats.noiseMin) stats.noiseMin = dbm;
  if (!stats.noiseN || dbm > stats.noiseMax) stats.noiseMax = dbm;
  stats.noiseSum += dbm;
  stats.noiseN++;
}

const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "wlaczenie zasilania";
    case ESP_RST_EXT:       return "pin EN / przycisk";
    case ESP_RST_SW:        return "programowy";
    case ESP_RST_PANIC:     return "BLAD PROGRAMU (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "WATCHDOG (zawieszenie)";
    case ESP_RST_BROWNOUT:  return "SPADEK NAPIECIA (brownout) - zasilanie za slabe";
    case ESP_RST_DEEPSLEEP: return "wybudzenie";
    default:                return "inny";
  }
}

// ---------------- beacons behind relays ----------------
// A beacon out of the centre's reach sends through another beacon (see ../esp32-portal/PROTOCOL.md):
// its packets arrive as Y|relay|sender|packet, and everything for it goes back wrapped in
// Q|relay|... . The route comes from the beacon's heartbeat (Node.via, Node.hops).
Node *findNodeById(const char *id) {
  for (auto &n : nodes) if (n.used && !strcmp(n.id, id)) return &n;
  return NULL;
}

// A packet for a beacon behind relays is wrapped once per relay, Q|relay|..., the outermost for the
// relay the centre reaches straight. Depth is capped, so a stale loop cannot grow the packet.
String routed(const String &p) {
  int a = p.indexOf('|'), b = a >= 0 ? p.indexOf('|', a + 1) : -1;
  if (a < 0 || b < 0) return p;
  String id = p.substring(a + 1, b), out = p;
  for (int depth = 0; depth < 4; depth++) {
    Node *n = findNodeById(id.c_str());
    if (!n || !n->via[0]) break;
    out = String("Q|") + n->via + "|" + out;
    id = n->via;
  }
  return out;
}

// One-shot packets (ACK, confirmations, P, T) go through a short queue, each not before its time.
// queueDirect(): sent as it is. queuePacket(): to the beacon named in field 1, through its relays.
void queueDirect(const String &p, uint32_t delayMs) {
  if (txqCount < TXQ_LEN) txQueue[txqCount++] = {p, millis() + delayMs};
  else { stats.queueFull++; radioLog("TX-KOLEJKA-PELNA", p); }
}

void queuePacket(const String &p, uint32_t delayMs) { queueDirect(routed(p), delayMs); }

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
  r->hasGps = strlen(f[7]) > 0 && strlen(f[8]) > 0;   // empty lat/lon: address typed by the user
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

Followup *findFollowup(const char *key, uint8_t n) {
  for (auto &f : followups) if (f.used && f.n == n && strcmp(f.key, key) == 0) return &f;
  return NULL;
}

// Store follow-up n of report key; false if it was already stored.
bool storeFollowup(const char *key, uint8_t n, const char *text, uint32_t at) {
  if (findFollowup(key, n)) return false;
  Followup *slot = NULL;
  for (auto &f : followups) if (!f.used) { slot = &f; break; }
  if (!slot) for (auto &f : followups) if (!slot || f.seq < slot->seq) slot = &f;   // full: drop the oldest
  memset(slot, 0, sizeof(*slot));
  slot->used = true;
  copyField(slot->key, key, sizeof(slot->key) - 1);
  slot->n = n;
  copyField(slot->text, text, LIM_FOLLOW);
  slot->at = at;
  slot->ms = replaying ? 0 : millis();
  slot->seq = seqCounter++;
  return true;
}

// Deploy alert, after each heartbeat. Link of a beacon heard straight: the worse of how the centre
// hears it (rssi of this packet) and how it hears the centre. Behind a relay the centre does not hear
// it itself: how it hears its relay.
void updateDeploy(Node *node, int rssi) {
  if (!node->flightLeft) {
    if (node->deploy) radioLog("ROZSTAW", String("beacon ") + node->id + ": tryb lotu wylaczony, alarm zakonczony");
    node->linkHistN = 0;
    node->deploy = false;
    return;
  }
  int link;
  if (rxVia || node->via[0]) {
    if (!node->hasDown) return;
    link = node->downRssi;
  } else link = node->hasDown ? min(rssi, (int)node->downRssi) : rssi;
  if (node->linkHistN == DEPLOY_SAMPLES) {
    memmove(node->linkHist, node->linkHist + 1, (DEPLOY_SAMPLES - 1) * sizeof(node->linkHist[0]));
    node->linkHistN--;
  }
  node->linkHist[node->linkHistN++] = link;
  if (node->linkHistN < 2) return;
  int16_t sorted[DEPLOY_SAMPLES];
  memcpy(sorted, node->linkHist, node->linkHistN * sizeof(sorted[0]));
  std::sort(sorted, sorted + node->linkHistN);
  node->linkRssi = sorted[node->linkHistN / 2];   // with 2 samples the stronger one: both must be weak
  bool was = node->deploy;
  if (!was && node->linkRssi <= DEPLOY_RSSI) node->deploy = true;
  else if (was && node->linkRssi >= DEPLOY_CLEAR_RSSI) node->deploy = false;
  if (node->deploy != was)
    radioLog("ROZSTAW", String("beacon ") + node->id + (node->deploy ? ": ROZSTAW WEZEL, sygnal " : ": sygnal wrocil, ") +
             node->linkRssi + " dBm (prog " + DEPLOY_RSSI + " dBm)");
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
  } else if (strcmp(f[0], "F") == 0 && n >= 6) {          // F|node|from|ref|n|text : follow-up from the phone
    char key[20];
    snprintf(key, sizeof(key), "%s:%s:%s", f[1], f[2], f[3]);
    Report *r = findReport(key);
    int num = atoi(f[4]);
    if (r && num > 0 && num < 256) {           // unknown report: no G, the node retries later
      uint32_t at = epochNow();
      if (storeFollowup(key, num, f[5], at)) {
        r->seq = seqCounter++;
        appendLog(String("F|") + key + "|" + num + "|" + at + "|" + f[5]);
      }
      queuePacket(String("G|") + f[1] + "|" + f[2] + "|" + f[3] + "|" + f[4], 150);   // confirm every copy
    }
  } else if (strcmp(f[0], "H") == 0 && n >= 5) {
    // H|node|phones|uptimeMin|pending|downRssi|downSnr|flightLeft|resetGen|route
    // downRssi/downSnr are empty when the node has not heard the centre lately. The answer
    // P|node|rssi|snr|epoch tells the node how well it is heard (link quality both ways) and the time.
    node->clients = atoi(f[2]);
    node->uptimeMin = atoi(f[3]);
    node->pending = atoi(f[4]);
    node->hasDown = n >= 7 && strlen(f[5]) && strlen(f[6]);
    if (node->hasDown) { node->downRssi = atoi(f[5]); node->downSnr = atof(f[6]); }
    node->flightLeft = n >= 8 ? strtoul(f[7], NULL, 10) : 0;
    // The beacon missed a history reset (off or out of reach at the time): send it again.
    if (n >= 10 && resetGen && strtoul(f[8], NULL, 10) < resetGen)
      queuePacket(String("X|") + f[1] + "|" + resetGen, 300);
    // Route: "0//bars" straight, "hops/parent/bars" through beacon parent.
    if (n >= 10 && f[9][0] >= '0' && f[9][0] <= '9') {
      node->hops = atoi(f[9]);
      char *a = strchr(f[9], '/'), *b = a ? strchr(a + 1, '/') : NULL;
      node->via[0] = 0;
      if (node->hops && a) { if (b) *b = 0; copyField(node->via, a + 1, 5); }
      node->routeBars = b ? atoi(b + 1) : -1;
    } else if (!rxVia) { node->via[0] = 0; node->hops = 0; }
    updateDeploy(node, rssi);
    char pong[48];
    snprintf(pong, sizeof(pong), "P|%s|%d|%.1f", f[1], rssi, snr);
    if (epochNow()) snprintf(pong + strlen(pong), sizeof(pong) - strlen(pong), "|%lu", (unsigned long)epochNow());
    // The pong is only link information: skip it when the queue is busy, so ACKs and replies go first.
    // Heard straight (also a relayed beacon trying the direct link): answer straight. Relayed: the
    // relay answers.
    if (!rxVia && txqCount < TXQ_LEN / 2) queueDirect(pong, 150);
    // Flight mode change asked in the panel: sent after each heartbeat until the node reports it.
    if (node->flightWant >= 0) {
      if ((node->flightWant > 0) == (node->flightLeft > 0)) node->flightWant = -1;
      else queuePacket(String("T|") + f[1] + "|flight|" + node->flightWant, 300);
    }
  } else if ((strcmp(f[0], "K") == 0 || strcmp(f[0], "V") == 0) && n >= 5) {
    // K|node|from|ref|n : node stored reply n.   V|node|from|ref|n : the phone showed reply n.
    bool seen = f[0][0] == 'V';
    char key[20];
    snprintf(key, sizeof(key), "%s:%s:%s", f[1], f[2], f[3]);
    Report *r = findReport(key);
    uint16_t num = atoi(f[4]);
    if (seen) queuePacket(String("W|") + f[1] + "|" + f[2] + "|" + f[3] + "|" + f[4], 150);   // confirm every copy
    // K confirms reply n. V n: the phone shows replies in order, so 1..n were all seen.
    for (auto &x : replies) {
      if (!x.used || strcmp(x.key, key) != 0) continue;
      if (seen ? x.n > num : x.n != num) continue;
      ReplyStatus next = seen ? RP_SEEN : RP_DELIVERED;
      if (x.status == RP_SEEN || x.status == next) continue;
      x.status = next;
      if (r) r->seq = seqCounter++;
      appendLog(replyLogLine(x));
    }
  }
}

// ---------------- radio: packet authentication ----------------
// Every packet ends with a 4-byte tag: HMAC-SHA256(LORA_KEY, text), truncated. Packets from other
// LoRa devices (other networks, other teams) and forged packets fail the check and are dropped.
const int TAG_LEN = 4;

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
  if (n <= TAG_LEN || n - TAG_LEN >= bufSize) return false;
  uint8_t tag[TAG_LEN], diff = 0;
  packetTag(raw, n - TAG_LEN, tag);
  for (int i = 0; i < TAG_LEN; i++) diff |= tag[i] ^ raw[n - TAG_LEN + i];   // constant time
  if (diff) return false;
  memcpy(buf, raw, n - TAG_LEN);
  buf[n - TAG_LEN] = 0;
  return true;
}

// ---------------- radio: sending and receiving ----------------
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
    stats.tx++;
    stats.txAirMs += airtime;
    radioLog("TX", String(airtime) + "ms " + txText);
    return false;
  }
  if (millis() - txStartMs > TX_TIMEOUT_MS) {
    radioLog("TX-BLAD", String("brak konca nadawania, restart LoRa: ") + txText);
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

// Called from loop(): receive, then send one packet: queued one-shot packets first, then replies due.
void serviceRadio() {
  if (!loraOk || radioBusy()) return;

  int size = LoRa.parsePacket();
  if (!size && millis() - noiseSampleAt >= 500) {   // noise floor while nothing is received
    noiseSampleAt = millis();
    noteNoise(LoRa.rssi());
  }
  if (size) {
    char buf[256];
    if (!readAuthenticPacket(buf, sizeof(buf))) {   // other network or forged: ignore
      stats.foreign++;
      radioLog("RX-OBCY", String(size) + " B, " + LoRa.packetRssi() + " dBm SNR " + String(LoRa.packetSnr(), 1));
      return;
    }
    stats.rx++;
    if (strchr("UZQ", buf[0]) && buf[1] == '|') {   // between beacons: not for the centre
      radioLog("RX", buf, LoRa.packetRssi(), LoRa.packetSnr());
      return;
    }
    int rssi = LoRa.packetRssi();
    float snr = LoRa.packetSnr();
    radioLog("RX", buf, rssi, snr);
    // Y|relay|sender|inner : beacon relay passes on a packet from the beacons behind it.
    char *relay = buf + 2, *s1 = buf[0] == 'Y' && buf[1] == '|' ? strchr(relay, '|') : NULL;
    char *s2 = s1 ? strchr(s1 + 1, '|') : NULL;
    if (s1 && s2) {
      *s1 = 0;
      *s2 = 0;
      touchNode(relay, rssi, snr);          // the relay itself, heard straight
      rxVia = true;
      rxRelay = relay;
      rxSender = s1 + 1;
      handlePacket(s2 + 1, rssi, snr);
      rxVia = false;
    } else if (buf[0] != 'Y') handlePacket(buf, rssi, snr);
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

  for (auto &x : replies) {
    if (!x.used || (x.status != RP_SENDING && x.status != RP_FAILED)) continue;
    if ((int32_t)(millis() - x.nextAt) < 0) continue;
    Report *r = findReport(x.key);
    if (!r) { x.status = RP_DELIVERED; continue; }   // report gone (slot reused): stop resending
    String pkt = routed(String("R|") + r->node + "|" + r->from + "|" + r->id + "|" + x.n + "|" + x.text);
    if (radioSend(pkt)) {
      const int steps = sizeof(REPLY_RETRY_MS) / sizeof(REPLY_RETRY_MS[0]);
      x.nextAt = millis() + REPLY_RETRY_MS[x.tries < steps ? x.tries : steps - 1] + random(0, 3000);
      x.tries++;
      r->seq = seqCounter++;                 // panel shows the progress
    }
    return;
  }
}

// ---------------- replay at boot ----------------
// Rebuilds reports, states, follow-ups and replies from /log.txt. Returns the number of reports.
int replayLog() {
  File f = LittleFS.open("/log.txt", "r");
  if (!f) return 0;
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
    } else if (buf[0] == 'F') {              // F|key|n|epoch|text
      char *h[5];
      if (splitFields(buf, h, 5) < 5 || !findReport(h[1])) continue;
      storeFollowup(h[1], atoi(h[2]), h[4], strtoul(h[3], NULL, 10));
    } else if (buf[0] == 'R') {
      // R|key|status|n|epoch|text; older logs: R|key|status|n|text and R|key|status|text.
      // Reply text never contains '|' (copyField), so the field count tells the formats apart.
      char *h[6];
      int hn = splitFields(buf, h, 6);
      if (hn < 4) continue;
      Report *r = findReport(h[1]);
      if (!r) continue;
      uint16_t num = hn >= 5 ? atoi(h[3]) : 1;
      Reply *x = findReply(h[1], num);
      if (!x && !(x = allocReply())) continue;
      if (!x->used || x->n != num || strcmp(x->key, h[1]) != 0) {
        memset(x, 0, sizeof(*x));
        x->used = true;
        copyField(x->key, h[1], sizeof(x->key) - 1);
        x->n = num;
      }
      copyField(x->text, hn == 6 ? h[5] : hn == 5 ? h[4] : h[3], LIM_REPLY);
      if (hn == 6) x->at = strtoul(h[4], NULL, 10);
      int st = atoi(h[2]);
      // Unfinished (or old "failed") sends resume after the restart.
      x->status = (st == RP_SENDING || st == RP_FAILED) ? RP_SENDING : (ReplyStatus)st;
      x->tries = 0;
      x->nextAt = millis() + 5000;
      if (num > r->replyN) r->replyN = num;
    }
  }
  f.close();
  replaying = false;
  for (auto &r : reports) if (r.used) r.ms = 0;    // times from before the restart come from r.at only
  return count;
}

// ---------------- web API ----------------
void sendJson(int code, const String &body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

// GET /api/state?since=seq: everything the panel shows; with since, only what changed after seq.
void apiState() {
  uint32_t since = server.hasArg("since") ? strtoul(server.arg("since").c_str(), NULL, 10) : 0;
  JsonDocument doc;
  doc["seq"] = seqCounter;
  doc["nowMs"] = millis();
  doc["epoch"] = epochNow();
  doc["lora"] = loraOk;
  doc["sf"] = LORA_SF;
  doc["txDbm"] = LORA_TX_DBM;
  doc["deployRssi"] = DEPLOY_RSSI;
  doc["gen"] = resetGen;                     // the panel reloads when it changes
  JsonArray reps = doc["reports"].to<JsonArray>();
  for (auto &r : reports) {
    if (!r.used || r.seq < since) continue;
    JsonObject o = reps.add<JsonObject>();
    o["key"] = r.key; o["node"] = r.node; o["from"] = r.from; o["id"] = r.id;
    o["code"] = r.code; o["people"] = r.people; o["injured"] = r.injured;
    if (r.hasGps) { o["lat"] = serialized(String(r.lat, 5)); o["lon"] = serialized(String(r.lon, 5)); }
    else { o["lat"] = nullptr; o["lon"] = nullptr; }
    o["acc"] = r.acc;
    o["loc"] = r.loc; o["name"] = r.name; o["text"] = r.text;
    o["rssi"] = r.rssi; o["snr"] = r.snr;
    o["at"] = r.at; o["ms"] = r.ms; o["dupes"] = r.dupes;
    o["state"] = STATE_NAME[r.state];
    o["replyStatus"] = REPLY_NAME[replySummary(r)];
    o["replyN"] = r.replyN;
    JsonArray rp = o["replies"].to<JsonArray>();
    for (auto &x : replies) {
      if (!x.used || strcmp(x.key, r.key) != 0) continue;
      JsonObject y = rp.add<JsonObject>();
      y["n"] = x.n; y["text"] = x.text; y["status"] = REPLY_NAME[x.status];
      y["tries"] = x.tries; y["at"] = x.at; y["ms"] = x.ms;
    }
    JsonArray fu = o["followups"].to<JsonArray>();
    for (auto &f : followups) {
      if (!f.used || strcmp(f.key, r.key) != 0) continue;
      JsonObject x = fu.add<JsonObject>();
      x["n"] = f.n; x["text"] = f.text; x["at"] = f.at; x["ms"] = f.ms;
    }
  }
  JsonArray nd = doc["nodes"].to<JsonArray>();
  for (auto &n : nodes) {
    if (!n.used) continue;
    JsonObject o = nd.add<JsonObject>();
    o["id"] = n.id; o["lastMs"] = n.lastMs; o["rssi"] = n.rssi; o["snr"] = n.snr;
    o["clients"] = n.clients; o["uptimeMin"] = n.uptimeMin; o["pending"] = n.pending;
    o["flightLeft"] = n.flightLeft; o["flightPending"] = n.flightWant >= 0;
    if (n.flightLeft && n.linkHistN >= 2) o["linkRssi"] = n.linkRssi; else o["linkRssi"] = nullptr;
    o["deploy"] = n.deploy;
    if (n.hasDown) { o["downRssi"] = n.downRssi; o["downSnr"] = n.downSnr; }
    else { o["downRssi"] = nullptr; o["downSnr"] = nullptr; }
    if (n.via[0]) { o["via"] = n.via; o["hops"] = n.hops; } else { o["via"] = nullptr; o["hops"] = 0; }
    o["routeBars"] = n.routeBars;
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

// POST /api/reply {key, text}: the operator's reply, numbered per report and resent until delivered.
void apiReply() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  Report *r = findReport(doc["key"] | "");
  const char *text = doc["text"] | "";
  if (!r || !strlen(text)) { sendJson(400, "{\"ok\":false,\"error\":\"unknown report or empty text\"}"); return; }
  Reply *x = allocReply();
  if (!x) { sendJson(503, "{\"ok\":false,\"error\":\"too many replies on their way\"}"); return; }
  memset(x, 0, sizeof(*x));
  x->used = true;
  copyField(x->key, r->key, sizeof(x->key) - 1);
  x->n = ++r->replyN;
  copyField(x->text, text, LIM_REPLY);
  x->status = RP_SENDING;
  x->nextAt = millis();
  x->at = epochNow();
  x->ms = millis();
  if (r->state == 0) {                       // answering accepts the report
    r->state = 1;
    appendLog(String("S|") + r->key + "|1");
  }
  r->seq = seqCounter++;
  appendLog(replyLogLine(*x));
  sendJson(200, String("{\"ok\":true,\"n\":") + x->n + "}");
}

// POST /api/reset {"confirm":"RESET"}: clean slate before a presentation. Clears every report, reply
// and follow-up, the report log and the radio log; the beacon list stays. The reset number goes up
// (/gen.txt) and every beacon gets X|node|number: it clears its reports and replies, and its phones
// clear their history when /api/status shows the new number. A beacon that was off or out of reach
// gets X after its next heartbeat (the heartbeat carries its number).
void loadResetGen() {
  File f = LittleFS.open("/gen.txt", "r");
  if (!f) return;
  resetGen = strtoul(f.readString().c_str(), NULL, 10);
  f.close();
}

void apiReset() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  if (strcmp(doc["confirm"] | "", "RESET") != 0) { sendJson(400, "{\"ok\":false,\"error\":\"confirm\"}"); return; }
  memset(reports, 0, sizeof(reports));
  memset(replies, 0, sizeof(replies));
  memset(followups, 0, sizeof(followups));
  for (const char *path : {"/log.txt", "/log.tmp", "/radio.txt", "/radio.old"}) LittleFS.remove(path);
  resetGen = max<uint32_t>(resetGen + 1, epochNow());
  File f = LittleFS.open("/gen.txt", "w");
  if (f) { f.print(resetGen); f.close(); }
  seqCounter++;
  radioLog("RESET", String("historia wyczyszczona, numer resetu ") + resetGen);
  for (auto &n : nodes)                      // the rest get it after their next heartbeat
    if (n.used && txqCount < TXQ_LEN / 2) queuePacket(String("X|") + n.id + "|" + resetGen, 300);
  sendJson(200, String("{\"ok\":true,\"gen\":") + resetGen + "}");
}

// POST /api/flight {node, minutes}: flight mode on the node for that long (0 = end it now). The
// node gets it with the answer to its next heartbeat.
void apiFlight() {
  JsonDocument doc;
  if (!parseBody(doc)) return;
  int minutes = doc["minutes"] | -1;
  Node *nd = findNodeById(doc["node"] | "");
  if (!nd || minutes < 0 || minutes > 120) { sendJson(400, "{\"ok\":false,\"error\":\"unknown node or minutes\"}"); return; }
  nd->flightWant = minutes * 60;
  nd->seq = seqCounter++;
  sendJson(200, "{\"ok\":true}");
}

// POST /api/status {key, state}: new, accepted, progress or closed.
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

// POST /api/time {ms}: the ESP32 has no clock; the operator's browser sets it, so reports get real
// timestamps (and the beacons get the time in P).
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
    for (auto &x : replies)
      if (x.used && !x.at && x.ms) {
        x.at = now - (millis() - x.ms) / 1000;
        Report *r = findReport(x.key);
        if (r) r->seq = seqCounter++;
      }
    for (auto &f : followups)
      if (f.used && !f.at && f.ms) {
        f.at = now - (millis() - f.ms) / 1000;
        Report *r = findReport(f.key);
        if (r) r->seq = seqCounter++;
      }
  }
  sendJson(200, "{\"ok\":true}");
}

// GET /api/radiolog: the radio log as plain text, older part first.
void apiRadioLog() {
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain; charset=utf-8", "");
  char buf[1024];
  for (const char *path : {"/radio.old", "/radio.txt"}) {
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    size_t n;
    while ((n = f.read((uint8_t *)buf, sizeof(buf))) > 0) server.sendContent(buf, n);
    f.close();
  }
  server.sendContent("");
}

// ---------------- DNS + captive portal ----------------
// Every name resolves to the central unit, so a laptop or phone joining the centre's Wi-Fi gets the
// operator panel in its "sign in to network" window, and any address typed in a browser lands there.
// The central unit has no HTTPS server, so stray TLS connections are refused at once and cost nothing.
void dnsAnswer(AsyncUDPPacket &pkt) {
  const uint8_t *q = pkt.data();
  size_t len = pkt.length();
  if (len < 17 || len > 400 || (q[2] & 0x80) || q[4] != 0 || q[5] != 1) return;
  size_t i = 12;
  while (i < len && q[i]) { i += q[i] + 1; }
  if (i + 5 > len) return;
  i++;
  uint16_t qtype = (q[i] << 8) | q[i + 1];
  size_t qend = i + 4;
  uint8_t out[420];
  memcpy(out, q, qend);
  out[2] = 0x84 | (q[2] & 0x01);
  out[3] = 0x80;
  out[6] = out[7] = out[8] = out[9] = out[10] = out[11] = 0;
  size_t o = qend;
  if (qtype == 1) {
    out[7] = 1;
    const uint8_t rr[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, AP_IP[0], AP_IP[1], AP_IP[2], AP_IP[3]};
    memcpy(out + o, rr, sizeof(rr));
    o += sizeof(rr);
  }
  pkt.write(out, o);
}

void notFound() {
  String host = server.hostHeader();
  if (host != AP_IP.toString()) {           // OS connectivity check or a typed address: open the panel
    server.sendHeader("Location", String("http://") + AP_IP.toString() + "/", true);
    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.send(302, "text/plain", "");
    return;
  }
  server.send(404, "text/plain", "not found");
}

// ---------------- setup ----------------
void startLora() {
  if (!macKey && !initPacketAuth()) { radioLog("BLAD", "podpis pakietow nie dziala, radio wylaczone"); return; }
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) { radioLog("BLAD", "LoRa nie odpowiada - sprawdz polaczenia"); return; }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setCodingRate4(LORA_CR);
  LoRa.setSyncWord(LORA_SYNC);
  LoRa.setTxPower(LORA_TX_DBM);
  LoRa.enableCrc();
  loraOk = true;
}

void setup() {
  Serial.begin(115200);
  randomSeed(esp_random());
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);   // Polish time in the radio log
  tzset();
  if (!LittleFS.begin(true)) Serial.println("BLAD: pamiec plikow (LittleFS) nie dziala");
  int restored = replayLog();
  loadResetGen();

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASS, 1, false, 4);   // channel 1, up to 4 operator laptops

  server.on("/api/state", HTTP_GET, apiState);
  server.on("/api/reply", HTTP_POST, apiReply);
  server.on("/api/status", HTTP_POST, apiSetState);
  server.on("/api/time", HTTP_POST, apiTime);
  server.on("/api/flight", HTTP_POST, apiFlight);
  server.on("/api/reset", HTTP_POST, apiReset);
  server.on("/api/radiolog", HTTP_GET, apiRadioLog);
  // "/" explicitly: serveStatic in this core looks for index.htm, not index.html.
  server.on("/", HTTP_GET, []() {
    File f = LittleFS.open("/index.html", "r");
    if (!f) { server.send(500, "text/plain", "index.html missing - run upload-fs.sh"); return; }
    server.sendHeader("Cache-Control", "no-cache");
    server.streamFile(f, "text/html; charset=utf-8");
    f.close();
  });
  server.serveStatic("/", LittleFS, "/", "no-cache");
  server.onNotFound(notFound);
  server.begin();
  if (dnsUdp.listen(53)) dnsUdp.onPacket(dnsAnswer);

  startLora();
  radioLog("START", String("centrala uruchomiona, radio ") + (loraOk ? "OK" : "NIE DZIALA") + ", program z " + __DATE__ +
           " " + __TIME__ + ", powod restartu: " + resetReasonName(esp_reset_reason()));
  char cfg[160];
  snprintf(cfg, sizeof(cfg), "LoRa %.1f MHz SF%d BW %ld kHz CR 4/%d %d dBm, pamiec %u B, log %u/%u kB, zgloszen z logu %d, "
           "panel http://%s/", LORA_FREQ / 1e6, LORA_SF, LORA_BW / 1000, LORA_CR, LORA_TX_DBM,
           (unsigned)esp_get_free_heap_size(), (unsigned)(LittleFS.usedBytes() / 1024),
           (unsigned)(LittleFS.totalBytes() / 1024), restored, AP_IP.toString().c_str());
  radioLog("USTAWIENIA", cfg);
  stats.since = millis();
}

// STATUS lines in /radio.txt: memory, operators, open reports, queue, radio use, noise, every beacon.
void logStatus() {
  int open = 0, sending = 0;
  for (auto &r : reports) if (r.used && r.state != 3) open++;
  for (auto &x : replies) if (x.used && (x.status == RP_SENDING || x.status == RP_FAILED)) sending++;
  uint32_t window = max<uint32_t>(1, millis() - stats.since);
  char noise[48] = "brak", line[240];
  if (stats.noiseN) snprintf(noise, sizeof(noise), "min %d sr %ld max %d dBm", stats.noiseMin,
                             (long)(stats.noiseSum / (int32_t)stats.noiseN), stats.noiseMax);
  snprintf(line, sizeof(line), "pamiec %u (min %u) B, operatorzy Wi-Fi %d, zgloszenia otwarte %d, odpowiedzi w drodze %d, "
           "kolejka %d (pelna %lux), tx %lu (%.1f%% czasu), rx %lu, obce %lu, szum %s",
           (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(), WiFi.softAPgetStationNum(),
           open, sending, txqCount, (unsigned long)stats.queueFull, (unsigned long)stats.tx,
           stats.txAirMs * 100.0 / window, (unsigned long)stats.rx, (unsigned long)stats.foreign, noise);
  radioLog("STATUS", line);
  for (auto &n : nodes) {
    if (!n.used) continue;
    snprintf(line, sizeof(line), "beacon %s: ostatnio %lus temu, %s, beacon slyszy %s, "
             "telefony %d, czeka %d, lot %lus", n.id, (unsigned long)((millis() - n.lastMs) / 1000),
             n.via[0] ? (String("przez beacon ") + n.via + " (" + n.hops + " przeskok.)").c_str()
                      : (String("centrala slyszy ") + n.rssi + " dBm/" + String(n.snr, 1) + " dB").c_str(),
             n.hasDown ? (String(n.downRssi) + " dBm/" + String(n.downSnr, 1) + " dB").c_str() : "brak danych",
             n.clients, n.pending, (unsigned long)n.flightLeft);
    radioLog("STATUS", line);
  }
  stats = {};
  stats.since = millis();
}

// ---------------- loop ----------------
void loop() {
  server.handleClient();
  serviceRadio();
  static uint32_t statusAt = 0;
  if (millis() - statusAt >= 60000) {       // every minute
    statusAt = millis();
    logStatus();
  }
  delay(2);
}
