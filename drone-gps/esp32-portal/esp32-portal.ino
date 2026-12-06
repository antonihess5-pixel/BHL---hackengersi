// MOST beacon (SOS node): ESP32 + SX1278 LoRa, battery powered. Version with the drone's GPS.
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
// Wire format: see PROTOCOL.md and ../README.md. Libraries: LoRa (Sandeep Mistry), ArduinoJson 7.
// Board: "ESP32 Dev Module", default partition scheme.
//
// Sections, in order:
//   configuration, state       limits, timings, radio settings, the tables of reports/replies/messages
//   relay between beacons      route choice when the centre is out of reach
//   field log                  /log.txt for field tests
//   helpers                    report, reply and follow-up slots; route helpers
//   LoRa                       HMAC tag, sending (duty cycle), receiving, packet handling, heartbeat
//   HTTP :80                   captive portal (OS popup) and /log
//   HTTPS :443                 form and API for the phone
//   DNS                        answers only the names the portal needs
//   setup, drone GPS, loop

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
const int AP_MAX_CLIENTS = 10;         // ESP32 softAP max is 10
const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);
// Lowered for the field test (less battery, less noise next to the LoRa module): phones must stay within
// ~20-30 m. Maximum: WIFI_POWER_19_5dBm.
const wifi_power_t WIFI_TX_POWER = WIFI_POWER_8_5dBm;
// Battery life: 80 MHz is enough for the web pages, the TLS handshake and LoRa, and draws about
// 20-30 mA less than the default 240 MHz.
const uint32_t CPU_MHZ = 80;

// LoRa wiring (VSPI) and radio settings. Must match the central unit.
const int LORA_SS = 5, LORA_RST = 14, LORA_DIO0 = 26;
const long LORA_FREQ = 434.5E6;      // away from the crowded 433.0-433.2 MHz defaults, inside 433.05-434.79
const int LORA_SF = 10;
const long LORA_BW = 125E3;
const int LORA_CR = 5;                 // 4/5
const int LORA_SYNC = 0xB5;          // private sync word: first filter, the HMAC tag below is the real one
// 20 dBm (100 mW, the SX1278 maximum) is used under an amateur radio licence (70 cm band) held by
// the team's operator. Without a licence the 433.05-434.79 MHz ISM band allows only 10 mW e.r.p.
// (ERC Rec 70-03): set 10 here. The 10% duty cycle is kept either way.
const int LORA_TX_DBM = 20;
const int DUTY_CYCLE_PCT = 10;

const int MAX_REPORTS = 24;
const int MAX_OPEN_PER_PHONE = 3;      // unconfirmed reports one phone (IP) may hold, so one phone cannot fill the node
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
// signature stays under 255 bytes even with the 16-byte relay wrapper (U|parent|sender|ttl|): the
// fixed fields take at most 60.
const int LIM_LOC = 120, LIM_NAME = 30, LIM_TEXT = 160, LIM_TOTAL = 170, LIM_REPLY = 160, LIM_FOLLOW = 160;
const int MAX_FOLLOWUPS = 16;
const int MAX_REPLIES = 48;

// ---------------- state ----------------
// Report delivery: waiting for the radio, sent at least once, confirmed by the centre (A).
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
  uint32_t ip;                  // phone that sent it, for MAX_OPEN_PER_PHONE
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

// ---------------- relay between beacons ----------------
// A beacon that the centre does not answer sends through a neighbour beacon that has a route (up to
// MAX_HOPS relays). Every beacon stays a full node: its own Wi-Fi, form and reports.
//   U|parent|sender|ttl|inner : to the parent beacon: "pass this towards the centre"
//   Y|relay|sender|inner      : relay -> centre; sender = the beacon below that gave it to the relay
//   Q|beacon|inner            : centre or relay -> beacon: "send inner one hop further down"
//   Z|relay|inner             : relay -> the beacons below; inner is for one of them (or another Q)
// The heartbeat's last field is the route: "0//bars" = straight to the centre, "hops/parent/bars"
// through that beacon (bars = end-to-end link). Beacons hear each other's heartbeats and choose: the
// centre while it answers our heartbeats (P), else the neighbour heard best with the fewest hops.
// Through a relay, every DIRECT_PROBE_EVERY-th heartbeat goes straight to the centre; when the centre
// answers well, the beacon moves back. The relay answers each heartbeat of a beacon below it with P
// (hop link and its own bars), so the phone's bars show the worst link on the way.
const int MAX_HOPS = 3;
const int MAX_NEIGHBOURS = 8;
const int DIRECT_PROBE_EVERY = 5;
const float ROUTE_MIN_MARGIN = 3.0;       // dB above the decoding floor for a usable link
const float ROUTE_GOOD_MARGIN = 8.0;      // direct link this good: move back to the centre
struct Neighbour { bool used; char id[6]; int16_t rssi; float snr; uint32_t at; uint8_t hops; char parent[6]; int8_t bars; };
Neighbour neighbours[MAX_NEIGHBOURS];
char parentId[6] = "";                    // "" = straight to the centre
uint8_t routeHops = 0;
uint32_t routeSince = 0;
LinkSide directUp = {};                   // P straight from the centre: it hears our own heartbeats
int parentBars = -1;                      // the parent's own bars, from its P
uint32_t parentBarsAt = 0;
uint32_t hbCount = 0;
// Bench test of the relay (every beacon hears the centre on a table): serial command "trasa <beacon>"
// fixes the route through that beacon, "trasa centrala" straight, "trasa auto" back to automatic.
// Until restart only.
bool routeForced = false;
char forcedParent[6] = "";

bool linkFresh(const LinkSide &l) { return l.has && millis() - l.at < LINK_FRESH_MS; }

// 0 = no link, 1..4 bars from the SNR margin above the decoding floor of the worse direction,
// -1 = not known yet (just started, no heartbeat answered).
int linkBars() {
  bool d = linkFresh(linkDown), u = linkFresh(linkUp);
  if (!d && !u) return millis() < LINK_FRESH_MS ? -1 : 0;
  float snr = d && u ? min(linkDown.snr, linkUp.snr) : d ? linkDown.snr : linkUp.snr;
  float margin = snr - SNR_FLOOR;
  int bars = margin >= 17 ? 4 : margin >= 11 ? 3 : margin >= 5 ? 2 : 1;
  // Through a relay: no better than the relay's own link.
  if (parentId[0] && parentBars >= 0 && millis() - parentBarsAt < LINK_FRESH_MS) bars = min(bars, parentBars);
  return bars;
}

bool inFlight() { return flightUntil && (int32_t)(millis() - flightUntil) < 0; }
void positionField(char *out, size_t size);   // drone GPS section below

// One-shot packets (ACKs to the centre, heartbeats).
const int TXQ_LEN = 12;                   // also holds packets relayed for other beacons
String txQueue[TXQ_LEN];
int txqCount = 0;

// ---------------- field log ----------------
// Everything that matters in a field test goes to /log.txt on LittleFS (and to Serial), so the test can
// be read back afterwards: over USB with ./get-log.py (serial command "log"), or on a phone at
// http://192.168.4.1/log while connected to the beacon (?all = whole log). No report text, names or
// places: only codes, ids and radio figures. Lines are buffered and written every LOG_FLUSH_MS, so a
// crash loses at most that; the next boot logs the reset reason. /log.txt moves to /log.old at
// LOG_MAX_BYTES. Time: "+h:mm:ss" since boot, plus the real time once the centre's P packet carries it.
const size_t LOG_MAX_BYTES = 192 * 1024;
const uint32_t LOG_FLUSH_MS = 5000;
const uint32_t STATUS_EVERY_MS = 60000, STATUS_EVERY_FLIGHT_MS = 30000;
SemaphoreHandle_t logLock = NULL;
String logBuf;
bool clockSet = false;
// Counters for the periodic STATUS line, reset after each one.
struct LogStats {
  uint32_t since, tx, txAirMs, rx, foreign, probes, https, polls, sendNew, sendAgain, send429, send503;
  uint32_t relayUp, relayDown;              // packets passed on for beacons below
  int16_t noiseMin, noiseMax;
  int32_t noiseSum;
  uint32_t noiseN;
} stats = {};
uint32_t noiseSampleAt = 0;
void logLine(const char *fmt, ...);
String pktSummary(const char *p);
void droneStatus(char *out, size_t size);   // drone GPS section below

void logStamp(char *out, size_t size) {
  uint32_t s = millis() / 1000;
  int n = snprintf(out, size, "+%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60),
                   (unsigned long)(s % 60));
  if (clockSet && n > 0 && n < (int)size) {
    time_t t = time(NULL);
    strftime(out + n, size - n, " %Y-%m-%d %H:%M:%S", localtime(&t));
  }
}

void logAppend(const char *stamp, const char *msg, TickType_t wait) {
  if (!logLock || xSemaphoreTake(logLock, wait) != pdTRUE) return;
  if (logBuf.length() < 8192) { logBuf += stamp; logBuf += ' '; logBuf += msg; logBuf += '\n'; }
  xSemaphoreGive(logLock);
}

void logLine(const char *fmt, ...) {
  char msg[256], stamp[40];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  logStamp(stamp, sizeof(stamp));
  Serial.printf("%s %s\n", stamp, msg);
  logAppend(stamp, msg, pdMS_TO_TICKS(50));
}

// ESP-IDF errors (for example "mbedtls_ssl_setup returned -0x008D": TLS out of memory) go to the log
// too. Called from any task: never waits for the lock, and at most 20 lines a minute.
vprintf_like_t idfVprintf = NULL;
int idfLogHook(const char *fmt, va_list ap) {
  const char *f = fmt;
  if (f[0] == '\033') { const char *m = strchr(f, 'm'); if (m) f = m + 1; }
  bool error = f[0] == 'E' && f[1] == ' ' && f[2] == '(';
  if (error) {
    static uint32_t minute = 0, count = 0;
    if (millis() - minute > 60000) { minute = millis(); count = 0; }
    if (++count <= 20) {
      char msg[200], stamp[40];
      va_list copy;
      va_copy(copy, ap);
      vsnprintf(msg, sizeof(msg), fmt, copy);
      va_end(copy);
      char *start = msg[0] == '\033' && strchr(msg, 'm') ? strchr(msg, 'm') + 1 : msg;
      for (char *p = start; *p; p++) if (*p == '\n' || *p == '\033') { *p = 0; break; }
      logStamp(stamp, sizeof(stamp));
      char line[220];
      snprintf(line, sizeof(line), "BLAD-IDF %s", start);
      logAppend(stamp, line, 0);
    }
  }
  return idfVprintf ? idfVprintf(fmt, ap) : vprintf(fmt, ap);
}

// Writes the buffered lines (loop() task only).
void flushLog(bool force) {
  static uint32_t lastFlush = 0;
  if (!logLock || (!force && millis() - lastFlush < LOG_FLUSH_MS && logBuf.length() < 2048)) return;
  lastFlush = millis();
  xSemaphoreTake(logLock, portMAX_DELAY);
  String chunk(std::move(logBuf));
  logBuf = String();
  xSemaphoreGive(logLock);
  if (!chunk.length()) return;
  File f = LittleFS.open("/log.txt", "a");
  if (!f) return;
  f.print(chunk);
  size_t size = f.size();
  f.close();
  if (size > LOG_MAX_BYTES) {
    LittleFS.remove("/log.old");
    LittleFS.rename("/log.txt", "/log.old");
  }
}

// Report, message and reply packets carry what people wrote and where they are: the log keeps only
// the header (M: up to the number of injured; F and R: up to the message number) and the length.
String pktSummary(const char *p) {
  int keep = p[0] == 'M' ? 7 : (p[0] == 'F' || p[0] == 'R') ? 5 : 0;
  if (!keep || p[1] != '|') return String(p);
  int bars = 0;
  const char *q = p;
  for (; *q; q++) if (*q == '|' && ++bars == keep) break;
  return String(p).substring(0, q - p) + " [" + strlen(p) + " B]";
}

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

void setClock(uint32_t epoch) {
  if (epoch < 1600000000) return;
  struct timeval tv = {(time_t)epoch, 0};
  settimeofday(&tv, NULL);
  if (!clockSet) { clockSet = true; logLine("ZEGAR ustawiony z centrali"); }
}

// One line with everything worth trending: memory, phones, queues, radio use, noise, link both ways.
void logStatus() {
  int open = 0, acked = 0, fopen = 0, reps = 0;
  xSemaphoreTake(lock, portMAX_DELAY);
  for (auto &r : reports) if (r.used) { if (r.status == ST_ACK) acked++; else open++; }
  for (auto &f : followups) if (f.used && !f.acked) fopen++;
  for (auto &x : replies) if (x.used) reps++;
  xSemaphoreGive(lock);
  char down[40] = "brak", up[40] = "brak", noise[40] = "brak", drone[120];
  if (linkDown.has) snprintf(down, sizeof(down), "%d dBm/%.1f dB %lus temu", linkDown.rssi, linkDown.snr,
                             (unsigned long)((millis() - linkDown.at) / 1000));
  if (linkUp.has) snprintf(up, sizeof(up), "%d dBm/%.1f dB %lus temu", linkUp.rssi, linkUp.snr,
                           (unsigned long)((millis() - linkUp.at) / 1000));
  if (stats.noiseN) snprintf(noise, sizeof(noise), "min %d sr %ld max %d dBm", stats.noiseMin,
                             (long)(stats.noiseSum / (int32_t)stats.noiseN), stats.noiseMax);
  uint32_t window = max<uint32_t>(1, millis() - stats.since);
  logLine("STATUS pamiec %u (min %u) B, telefony %d, zgloszenia otwarte %d potwierdzone %d, wiad. otwarte %d, "
          "odpowiedzi %d, kolejka %d, lot %lus", (unsigned)esp_get_free_heap_size(),
          (unsigned)esp_get_minimum_free_heap_size(), WiFi.softAPgetStationNum(), open, acked, fopen, reps, txqCount,
          inFlight() ? (unsigned long)((flightUntil - millis()) / 1000) : 0UL);
  logLine("STATUS radio: tx %lu (%.1f%% czasu), rx %lu, obce %lu, szum %s; centrala->beacon %s; beacon->centrala %s; "
          "kreski %d", (unsigned long)stats.tx, stats.txAirMs * 100.0 / window, (unsigned long)stats.rx,
          (unsigned long)stats.foreign, noise, down, up, linkBars());
  logLine("STATUS www: sondy portalu %lu, https %lu, odpytania %lu, nowe zgl. %lu, ponowienia %lu, 429 %lu, 503 %lu",
          (unsigned long)stats.probes, (unsigned long)stats.https, (unsigned long)stats.polls,
          (unsigned long)stats.sendNew, (unsigned long)stats.sendAgain, (unsigned long)stats.send429,
          (unsigned long)stats.send503);
  droneStatus(drone, sizeof(drone));
  logLine("STATUS %s", drone);
  String nb;
  for (auto &n : neighbours) {
    if (!n.used) continue;
    char one[80];
    snprintf(one, sizeof(one), " %s %d dBm/%.1f dB %lus temu trasa %s%s%s kreski %d;", n.id, n.rssi, n.snr,
             (unsigned long)((millis() - n.at) / 1000), n.hops == 255 ? "?" : String(n.hops).c_str(),
             n.parent[0] ? " przez " : "", n.parent, n.bars);
    nb += one;
  }
  logLine("STATUS trasa: %s%s, przekazane w gore %lu, w dol %lu, sasiedzi:%s",
          parentId[0] ? "przez beacon " : "bezposrednio", parentId, (unsigned long)stats.relayUp,
          (unsigned long)stats.relayDown, nb.length() ? nb.c_str() : " brak");
  stats = {};
  stats.since = millis();
}

void dumpLog() {
  flushLog(true);
  Serial.println("=== LOG BEGIN ===");
  const char *files[] = {"/log.old", "/log.txt"};
  uint8_t buf[512];
  for (const char *name : files) {
    File f = LittleFS.open(name, "r");
    if (!f) continue;
    int n;
    while ((n = f.read(buf, sizeof(buf))) > 0) Serial.write(buf, n);
    f.close();
  }
  Serial.println("=== LOG END ===");
}

// Called from loop(): link and flight-mode changes, the STATUS line, writing, serial commands
// ("log" prints the whole log, "logclear" deletes it, "status" writes a STATUS line now,
// "trasa <beacon>|centrala|auto" fixes the route for a bench test).
void serviceLog() {
  static int lastBars = -1;
  static bool lastFlight = false;
  static uint32_t statusAt = 0;
  static char cmd[16];
  static int cmdLen = 0;
  int bars = linkBars();
  if (bars != lastBars) {
    logLine("KRESKI %d -> %d (centrala->beacon %d dBm/%.1f dB, beacon->centrala %d dBm/%.1f dB)", lastBars, bars,
            linkDown.rssi, linkDown.snr, linkUp.rssi, linkUp.snr);
    lastBars = bars;
  }
  if (inFlight() != lastFlight) {
    lastFlight = inFlight();
    logLine("TRYB LOTU %s", lastFlight ? "wlaczony (sygnal zycia co 10 s)" : "wylaczony (sygnal zycia co 60 s)");
  }
  if (millis() - statusAt >= (inFlight() ? STATUS_EVERY_FLIGHT_MS : STATUS_EVERY_MS)) {
    statusAt = millis();
    logStatus();
  }
  if (esp_get_free_heap_size() < 15000) {
    static uint32_t warnAt = 0;
    if (!warnAt || millis() - warnAt > 60000) {
      warnAt = millis();
      logLine("PAMIEC NISKA: %u B wolne", (unsigned)esp_get_free_heap_size());
    }
  }
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      cmd[cmdLen] = 0;
      if (!strcmp(cmd, "log")) dumpLog();
      else if (!strcmp(cmd, "logclear")) {
        flushLog(true);
        LittleFS.remove("/log.old");
        LittleFS.remove("/log.txt");
        logLine("LOG wyczyszczony");
      } else if (!strcmp(cmd, "status")) logStatus();
      else if (!strcmp(cmd, "trasa auto")) {
        routeForced = false;
        logLine("TRASA: znowu automatyczna");
      } else if (!strcmp(cmd, "trasa centrala")) {
        routeForced = true;
        forcedParent[0] = 0;
      } else if (!strncmp(cmd, "trasa ", 6) && strlen(cmd + 6) == 5 && strcmp(cmd + 6, nodeId)) {
        routeForced = true;
        copyField(forcedParent, cmd + 6, 5);
      }
      cmdLen = 0;
    } else if (cmdLen < (int)sizeof(cmd) - 1) cmd[cmdLen++] = c;
  }
  flushLog(false);
}

AsyncUDP dnsUdp;
httpd_handle_t httpServer = NULL, httpsServer = NULL;
String tlsCert, tlsKey;
String formUrl = "https://192.168.4.1/";   // replaced by https://<host.txt>/ at boot
String formHost = "192.168.4.1";           // the same host alone (portal page, DNS)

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

// Own packets towards the centre: straight, or wrapped for the parent beacon.
String upstream(const String &p) {
  if (!parentId[0]) return p;
  return String("U|") + parentId + "|" + nodeId + "|" + MAX_HOPS + "|" + p;
}

// "hops/parent/bars" -> fields. Empty or missing: route unknown (hops 255).
void parseRoute(const char *r, uint8_t &hops, char *parent, int8_t &bars) {
  hops = 255;
  parent[0] = 0;
  bars = -1;
  if (!r || !*r || *r < '0' || *r > '9') return;
  hops = atoi(r);
  const char *a = strchr(r, '/');
  if (!a) return;
  const char *b = strchr(a + 1, '/');
  int len = b ? b - a - 1 : strlen(a + 1);
  if (len > 5) len = 5;
  memcpy(parent, a + 1, len);
  parent[len] = 0;
  if (b) bars = atoi(b + 1);
}

void routeField(char *out, size_t size) {
  if (parentId[0]) snprintf(out, size, "%u/%s/%d", routeHops, parentId, linkBars());
  else snprintf(out, size, "0//%d", linkBars());
}

Neighbour *findNeighbour(const char *id) {
  for (auto &n : neighbours) if (n.used && !strcmp(n.id, id)) return &n;
  return NULL;
}

// A packet sent by beacon id was heard; route = its heartbeat's route field, NULL if not known.
void heardNeighbour(const char *id, int rssi, float snr, const char *route) {
  if (strlen(id) != 5 || !strcmp(id, nodeId)) return;
  Neighbour *n = findNeighbour(id);
  bool fresh = !n;
  if (!n) {
    for (auto &x : neighbours) if (!x.used) { n = &x; break; }
    if (!n) for (auto &x : neighbours) if (!n || x.at < n->at) n = &x;
    memset(n, 0, sizeof(*n));
    n->used = true;
    copyField(n->id, id, 5);
    n->hops = 255;
    n->bars = -1;
  }
  n->rssi = rssi;
  n->snr = snr;
  n->at = millis();
  if (route) parseRoute(route, n->hops, n->parent, n->bars);
  if (fresh) logLine("SASIAD beacon %s slychac %d dBm/%.1f dB", id, rssi, snr);
}

// Best neighbour to send through: heard lately well enough, has a route, does not go through us.
Neighbour *bestNeighbour() {
  Neighbour *best = NULL;
  float bestScore = -1e9;
  for (auto &n : neighbours) {
    if (!n.used || millis() - n.at > LINK_FRESH_MS || n.hops >= MAX_HOPS || n.bars == 0) continue;
    if (!strcmp(n.parent, nodeId)) continue;
    float margin = n.snr - SNR_FLOOR;
    if (margin < ROUTE_MIN_MARGIN) continue;
    float score = margin - 6.0f * n.hops + 3.0f * max<int>(n.bars, 0);
    if (score > bestScore) { bestScore = score; best = &n; }
  }
  return best;
}

void setRoute(const char *parent, uint8_t hops, const char *why) {
  if (!strcmp(parent, parentId) && hops == routeHops) return;
  bool newParent = strcmp(parent, parentId) != 0;
  copyField(parentId, parent, 5);
  routeHops = hops;
  if (newParent) {
    routeSince = millis();
    linkDown = {};                          // measured on the old route
    linkUp = {};
    parentBars = -1;
  }
  nextHeartbeatAt = millis() + 1500;        // announce the route (and let the relay answer) soon
  if (parentId[0]) logLine("TRASA: przez beacon %s (%u przeskok.), %s", parentId, routeHops, why);
  else logLine("TRASA: bezposrednio do centrali, %s", why);
}

// Every 2 s: keep the route or pick a better one.
void updateRoute() {
  static uint32_t at = 0;
  if (millis() - at < 2000) return;
  at = millis();
  if (routeForced) {
    Neighbour *p = forcedParent[0] ? findNeighbour(forcedParent) : NULL;
    setRoute(forcedParent, !forcedParent[0] ? 0 : p && p->hops < MAX_HOPS ? p->hops + 1 : 1, "ustawiona recznie");
    return;
  }
  bool directOk = linkFresh(directUp) && directUp.snr - SNR_FLOOR >= ROUTE_MIN_MARGIN;
  Neighbour *best = bestNeighbour();
  if (!parentId[0]) {
    // Straight to the centre. A relay only after the centre stayed silent for LINK_FRESH_MS.
    if (directOk || millis() - routeSince < LINK_FRESH_MS) return;
    if (best) setRoute(best->id, best->hops + 1, "centrala nie odpowiada");
    return;
  }
  if (linkFresh(directUp) && directUp.snr - SNR_FLOOR >= ROUTE_GOOD_MARGIN) {
    setRoute("", 0, "centrala znowu odpowiada dobrze");
    return;
  }
  Neighbour *cur = findNeighbour(parentId);
  bool curOk = cur && millis() - cur->at < LINK_FRESH_MS && cur->hops < MAX_HOPS && cur->bars != 0 &&
               strcmp(cur->parent, nodeId) != 0;
  if (curOk) {
    if (cur->hops + 1 != routeHops) setRoute(cur->id, cur->hops + 1, "zmiana trasy posrednika");
    return;
  }
  if (best && best != cur) setRoute(best->id, best->hops + 1, "poprzedni posrednik bez trasy");
  else if (!best) setRoute("", 0, "brak posrednika");
}

// Heartbeats carry the route as the 13th field (12 separators); older beacons send 12 fields.
const char *routeOfHeartbeat(const char *h) {
  int bars = 0;
  for (const char *p = h; *p; p++) if (*p == '|') bars++;
  return bars >= 12 ? strrchr(h, '|') + 1 : NULL;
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

// ---------------- LoRa: packet authentication ----------------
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

// ---------------- LoRa: sending and receiving ----------------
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
    logLine("TX %ums %s", airtime, pktSummary(txText.c_str()).c_str());
    return false;
  }
  if (millis() - txStartMs > TX_TIMEOUT_MS) {
    logLine("BLAD TX: brak konca nadawania, restart LoRa (%s)", pktSummary(txText.c_str()).c_str());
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

// pkt is for this beacon. from: the relay that handed it down, NULL when it came straight from the centre.
void handlePacket(char *pkt, const char *from) {
  char *f[6];
  int n = splitFields(pkt, f, 6);         // last field (reply text) may contain anything
  if (n < 4 || strcmp(f[1], nodeId) != 0) return;   // not for this node
  uint16_t id = atoi(f[3]);

  if (strcmp(f[0], "A") == 0) {            // A|node|from|id : centre got the report
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r && r->status != ST_ACK)
      logLine("POTWIERDZENIE zgloszenia %s#%u po %.1f s, nadan %u", r->from, r->id, (millis() - r->createdAt) / 1000.0,
              r->tries);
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
    bool stored = false, fresh = false;
    if (r) {
      Reply *x = findReply(r->from, id, num);
      if (!x && (x = allocReply())) {
        fresh = true;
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
    logLine("ODPOWIEDZ centrali do %s#%u nr %u: %s", f[2], id, num,
            !stored ? "BRAK MIEJSCA, centrala ponowi" : fresh ? "zapisana" : "powtorka (juz byla)");
    // Confirm only what was stored; without a free slot the centre keeps retrying.
    if (stored) queuePacket(upstream(String("K|") + nodeId + "|" + f[2] + "|" + f[3] + "|" + f[4]));
  } else if (strcmp(f[0], "G") == 0 && n >= 5) {  // G|node|from|ref|n : centre got follow-up n
    xSemaphoreTake(lock, portMAX_DELAY);
    Followup *fu = findFollowup(f[2], id, atoi(f[4]));
    if (fu && !fu->acked) logLine("POTWIERDZENIE wiadomosci %s#%u nr %s po %.1f s", f[2], id, f[4],
                                  (millis() - fu->createdAt) / 1000.0);
    if (fu) fu->acked = true;
    xSemaphoreGive(lock);
  } else if (strcmp(f[0], "T") == 0 && n >= 4) {  // T|node|flight|seconds : flight mode on (0 = off)
    uint32_t sec = strtoul(f[3], NULL, 10);
    flightUntil = sec ? millis() + min<uint32_t>(sec, 7200) * 1000 : 0;
    logLine("TRYB LOTU z panelu: %lu s", (unsigned long)sec);
    nextHeartbeatAt = millis() + 1000;     // answer soon, so the panel sees the change
  } else if (strcmp(f[0], "P") == 0 && n >= 4) {  // P|node|rssi|snr[|epoch[|bars]] : how well we are heard
    LinkSide side = {true, (int16_t)atoi(f[2]), (float)atof(f[3]), millis()};
    if (!from) {                           // the centre itself heard our heartbeat
      directUp = side;
      if (!parentId[0]) linkUp = side;
    } else if (!strcmp(from, parentId)) {  // our relay heard it; bars = the relay's own link
      linkUp = side;
      if (n >= 6 && strlen(f[5])) { parentBars = atoi(f[5]); parentBarsAt = millis(); }
    }
    if (n >= 5) setClock(strtoul(f[4], NULL, 10));   // real time from the centre, for the log
  } else if (strcmp(f[0], "W") == 0 && n >= 5) {  // W|node|from|ref|n : centre got "seen"
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r && r->seenN == atoi(f[4]) && !r->seenAcked) logLine("CENTRALA wie o odczycie %s#%u do nr %s", f[2], id, f[4]);
    if (r && r->seenN == atoi(f[4])) r->seenAcked = true;
    xSemaphoreGive(lock);
  }
}

// Every authentic packet heard. from: the relay that handed it down (inside Z), NULL when heard straight.
void dispatchPacket(char *buf, int rssi, float snr, const char *from) {
  if (!buf[0] || buf[1] != '|') return;
  char type = buf[0];
  const char *rest = buf + 2, *bar = strchr(rest, '|');
  int len = bar ? bar - rest : strlen(rest);
  if (len < 1 || len > 5) return;
  char id[6];
  memcpy(id, rest, len);
  id[len] = 0;
  const char *after = bar ? bar + 1 : "";
  bool forMe = !strcmp(id, nodeId);

  if (type == 'Z') {                       // Z|relay|inner : handed down by beacon id
    if (from) return;
    heardNeighbour(id, rssi, snr, NULL);
    char inner[256];
    strlcpy(inner, after, sizeof(inner));
    dispatchPacket(inner, rssi, snr, id);
    return;
  }
  if (type == 'Q') {                       // Q|beacon|inner : send inner one hop further down
    if (forMe) {
      queuePacket(String("Z|") + nodeId + "|" + after);
      stats.relayDown++;
    }
    return;
  }
  if (type == 'U') {                       // U|parent|sender|ttl|inner : from a beacon below
    if (from) return;
    const char *s1 = strchr(after, '|');
    if (!s1 || s1 - after != 5) return;
    char sender[6];
    memcpy(sender, after, 5);
    sender[5] = 0;
    const char *s2 = strchr(s1 + 1, '|');
    if (!s2) return;
    int ttl = atoi(s1 + 1);
    const char *inner = s2 + 1;
    bool ownHeartbeat = inner[0] == 'H' && inner[1] == '|' && !strncmp(inner + 2, sender, 5) && inner[7] == '|';
    heardNeighbour(sender, rssi, snr, ownHeartbeat ? routeOfHeartbeat(inner) : NULL);
    if (!forMe) return;
    stats.relayUp++;
    if (ownHeartbeat) {                    // answer like the centre would: how well we hear it
      char pong[64];
      snprintf(pong, sizeof(pong), "Z|%s|P|%s|%d|%.1f|", nodeId, sender, rssi, snr);
      if (clockSet) snprintf(pong + strlen(pong), sizeof(pong) - strlen(pong), "%lu", (unsigned long)time(NULL));
      snprintf(pong + strlen(pong), sizeof(pong) - strlen(pong), "|%d", linkBars());
      queuePacket(pong);
    }
    if (!parentId[0]) queuePacket(String("Y|") + nodeId + "|" + sender + "|" + inner);
    else if (ttl > 1) queuePacket(String("U|") + parentId + "|" + nodeId + "|" + (ttl - 1) + "|" + inner);
    else logLine("PRZEKAZ porzucony: za duzo przeskokow (od %s)", sender);
    return;
  }
  if (type == 'Y') {                       // a relay talking to the centre: it has a direct route
    if (!from) heardNeighbour(id, rssi, snr, NULL);
    return;
  }
  if (type == 'H') {                       // another beacon's heartbeat
    if (!from && !forMe) heardNeighbour(id, rssi, snr, routeOfHeartbeat(buf));
    return;
  }
  // From the centre (straight, or handed down by a relay): A R W G T P.
  if (!forMe) return;
  // Link quality of the route in use: straight packets when direct, the relay's when relayed.
  if (strchr("ARGWPT", type) && (from ? !strcmp(from, parentId) : !parentId[0]))
    linkDown = {true, (int16_t)rssi, snr, millis()};
  handlePacket(buf, from);
}

void pollRadio() {
  int size = LoRa.parsePacket();
  if (!size) {
    // Noise floor: the channel RSSI while nothing is received, sampled twice a second.
    if (millis() - noiseSampleAt >= 500) { noiseSampleAt = millis(); noteNoise(LoRa.rssi()); }
    return;
  }
  char buf[256];
  if (!readAuthenticPacket(buf, sizeof(buf))) {   // other network or forged: ignore
    stats.foreign++;
    logLine("RX obcy pakiet %d dBm SNR %.1f, %d B", LoRa.packetRssi(), LoRa.packetSnr(), size);
    return;
  }
  stats.rx++;
  logLine("RX %d dBm SNR %.1f %s", LoRa.packetRssi(), LoRa.packetSnr(), pktSummary(buf).c_str());
  dispatchPacket(buf, LoRa.packetRssi(), LoRa.packetSnr(), NULL);
}

void serviceRadio() {
  if (!loraOk || radioBusy()) return;
  pollRadio();
  updateRoute();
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
  if (pkt.length()) { radioSend(upstream(pkt)); return; }

  if ((int32_t)(millis() - nextHeartbeatAt) >= 0) {
    bool flight = inFlight();
    nextHeartbeatAt = millis() + (flight ? FLIGHT_HEARTBEAT_MS + random(0, 1500) : HEARTBEAT_MS + random(0, 10000));
    int pending = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (auto &r : reports) if (r.used && r.status != ST_ACK) pending++;
    for (auto &f : followups) if (f.used && !f.acked) pending++;
    xSemaphoreGive(lock);
    char hb[160], down[24] = "|", pos[64], route[24];
    positionField(pos, sizeof(pos));
    routeField(route, sizeof(route));
    if (linkFresh(linkDown)) snprintf(down, sizeof(down), "%d|%.1f", linkDown.rssi, linkDown.snr);
    // H|node|phones|uptime min|undelivered|centre rssi|centre snr|flight s left|lat|lon|height|F/D|route
    //   centre rssi/snr: how well we hear the centre (empty when not lately)
    //   flight s left:   0 = normal mode, one heartbeat a minute
    //   lat|lon|height|F: on the drone (its GPS, height above take-off); lat|lon|0|D: dropped here;
    //   |||: position unknown.  route: see the relay section.
    snprintf(hb, sizeof(hb), "H|%s|%d|%lu|%d|%s|%lu|%s|%s", nodeId, WiFi.softAPgetStationNum(), millis() / 60000, pending,
             down, flight ? (unsigned long)((flightUntil - millis()) / 1000) : 0UL, pos, route);
    // Through a relay, every DIRECT_PROBE_EVERY-th heartbeat goes straight: if the centre answers, we
    // can move back to it.
    hbCount++;
    radioSend(parentId[0] && hbCount % DIRECT_PROBE_EVERY == 0 ? String(hb) : upstream(hb));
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

// GET /log (plain HTTP, only on the beacon's Wi-Fi): the end of the field log, /log?all = all of it.
esp_err_t sendLog(httpd_req_t *req) {
  char query[16] = "";
  httpd_req_get_url_query_str(req, query, sizeof(query));
  bool all = strstr(query, "all") != NULL;
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const char *files[] = {"/log.old", "/log.txt"};
  char buf[1024];
  for (int i = all ? 0 : 1; i < 2; i++) {
    File f = LittleFS.open(files[i], "r");
    if (!f) continue;
    if (!all && f.size() > 16384) f.seek(f.size() - 16384);
    int n;
    while ((n = f.read((uint8_t *)buf, sizeof(buf))) > 0)
      if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { f.close(); return ESP_FAIL; }
    f.close();
  }
  String pending;                          // lines not written to flash yet
  if (logLock && xSemaphoreTake(logLock, pdMS_TO_TICKS(200)) == pdTRUE) { pending = logBuf; xSemaphoreGive(logLock); }
  if (pending.length()) httpd_resp_send_chunk(req, pending.c_str(), pending.length());
  return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t httpGet(httpd_req_t *req) {
  String path = uriPath(req);
  uint32_t ip = clientIp(req);

  if (path == "/log") return sendLog(req);
  if (path == "/go") {                 // user tapped "open the form": stop showing the popup
    logLine("PORTAL %s: przejscie do formularza", IPAddress(ip).toString().c_str());
    release(ip);
    return redirect(req, formUrl.c_str());
  }
  if (path == "/portal.html") return sendPortal(req);
  if (isProbe(path)) {
    stats.probes++;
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
  stats.https++;
  if (path == "/" || path == "/index.html")
    logLine("FORMULARZ otwarty przez %s, pamiec %u B", IPAddress(clientIp(req)).toString().c_str(),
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
  bool isNew = false;
  xSemaphoreTake(lock, portMAX_DELAY);
  Report *r = findReport(from, id);
  if (!r) {                                     // a retry from the phone keeps the existing report
    uint32_t ip = clientIp(req);
    int open = 0;
    for (auto &o : reports) if (o.used && o.status != ST_ACK && o.ip == ip) open++;
    if (open >= MAX_OPEN_PER_PHONE) {
      xSemaphoreGive(lock);
      stats.send429++;
      logLine("WYSLIJ %s#%u odrzucone: telefon ma juz %d niepotwierdzone (429)", from, id, open);
      return sendJson(req, "{\"ok\":false,\"error\":\"too many open reports\"}", "429 Too Many Requests");
    }
    r = allocReport();
    if (!r) {
      xSemaphoreGive(lock);
      stats.send503++;
      logLine("WYSLIJ %s#%u odrzucone: wezel pelny (503)", from, id);
      return sendJson(req, "{\"ok\":false,\"error\":\"node full\"}", "503 Service Unavailable");
    }
    isNew = true;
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
    r->ip = ip;
    r->nextTxAt = millis();
    r->status = ST_QUEUED;
  }
  String out = String("{\"ok\":true,\"status\":\"") + STATUS_NAME[r->status] + "\"}";
  xSemaphoreGive(lock);
  if (isNew) {
    stats.sendNew++;
    logLine("WYSLIJ nowe zgloszenie %s#%u %s, osoby %d, ranni %d, %s", from, id, code, (int)(doc["people"] | 1),
            (int)(doc["injured"] | 0), hasGps ? "z GPS" : "bez GPS (adres)");
  } else stats.sendAgain++;
  return sendJson(req, out);
}

esp_err_t apiStatus(httpd_req_t *req) {
  stats.polls++;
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
    logLine("ODCZYT na telefonie %s#%u: odpowiedzi do nr %u", r->from, id, num);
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
    logLine("WIADOMOSC od telefonu %s#%u nr %d (%u B)", from, id, num, (unsigned)strlen(text));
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
  if (httpd_start(&httpServer, &cfg) != ESP_OK) { logLine("BLAD: serwer HTTP nie wystartowal"); return; }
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
    logLine("BLAD: brak /tls/cert.pem lub /tls/key.pem, formularz HTTPS wylaczony (uruchom upload-fs.sh)");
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
  if (httpd_ssl_start(&httpsServer, &cfg) != ESP_OK) { logLine("BLAD: serwer HTTPS nie wystartowal"); return; }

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
  if (!macKey && !initPacketAuth()) { logLine("BLAD: podpis pakietow nie dziala, radio wylaczone"); return; }
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) { logLine("BLAD: LoRa nie odpowiada - sprawdz polaczenia"); return; }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setCodingRate4(LORA_CR);
  LoRa.setSyncWord(LORA_SYNC);
  LoRa.setTxPower(LORA_TX_DBM);
  LoRa.enableCrc();
  loraOk = true;
  logLine("LoRa OK %.1f MHz SF%d BW %ld kHz CR 4/%d %d dBm", LORA_FREQ / 1e6, LORA_SF, LORA_BW / 1000, LORA_CR,
          LORA_TX_DBM);
}

void setup() {
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  lock = xSemaphoreCreateMutex();
  logLock = xSemaphoreCreateMutex();
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);   // Polish time in the log, like the centre
  tzset();

  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);           // factory MAC, valid before Wi-Fi starts
  // Beacon number: derived from the factory MAC, so every board picks its own and keeps it
  // across restarts and reflashing. 24-bit MAC suffix -> 10000..99999. A rare clash between two
  // boards can be fixed by writing another number into /beacon.txt on LittleFS (data/beacon.txt).
  uint32_t suffix = ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
  snprintf(nodeId, sizeof(nodeId), "%05lu", (unsigned long)(10000 + suffix % 90000));
  randomSeed(esp_random());

  if (!LittleFS.begin(true)) logLine("BLAD: pamiec plikow (LittleFS) nie dziala");
  String forced = readFile("/beacon.txt");
  forced.trim();
  if (forced.length() == 5 && forced.toInt() >= 10000) forced.toCharArray(nodeId, sizeof(nodeId));
  apSsid = String(AP_SSID_PREFIX) + nodeId;   // 22 bytes in UTF-8, SSID limit is 32
  idfVprintf = esp_log_set_vprintf(idfLogHook);
  logLine("==== START beacon %s, program z %s %s, powod restartu: %s", nodeId, __DATE__, __TIME__,
          resetReasonName(esp_reset_reason()));
  logLine("USTAWIENIA Wi-Fi %.1f dBm kanal %d (max %d telefonow), CPU %lu MHz, pamiec %u B, flash na log %u/%u kB zajete",
          WIFI_TX_POWER / 4.0, AP_CHANNEL, AP_MAX_CLIENTS, (unsigned long)CPU_MHZ, (unsigned)esp_get_free_heap_size(),
          (unsigned)(LittleFS.usedBytes() / 1024), (unsigned)(LittleFS.totalBytes() / 1024));
  stats.since = millis();

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  WiFi.softAP(apSsid.c_str(), NULL, AP_CHANNEL, false, AP_MAX_CLIENTS);   // open network
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_TX_POWER);
  droneLinkBegin();
  // The portal stays "released" only while the phone is connected: after it leaves (or gets a new
  // DHCP lease) the next connection shows the popup again, even if the user did not forget the network.
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    const uint8_t *m = info.wifi_ap_staconnected.mac;
    logLine("TELEFON dolaczyl ..:%02X:%02X:%02X, telefonow %d", m[3], m[4], m[5], WiFi.softAPgetStationNum());
  }, ARDUINO_EVENT_WIFI_AP_STACONNECTED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    forget(info.wifi_ap_staipassigned.ip.addr);
    logLine("DHCP %s", IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
  }, ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    esp_netif_pair_mac_ip_t pair = {};
    memcpy(pair.mac, info.wifi_ap_stadisconnected.mac, 6);
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap && esp_netif_dhcps_get_clients_by_mac(ap, 1, &pair) == ESP_OK && pair.ip.addr) forget(pair.ip.addr);
    logLine("TELEFON odlaczyl %s, telefonow %d", IPAddress(pair.ip.addr).toString().c_str(), WiFi.softAPgetStationNum());
  }, ARDUINO_EVENT_WIFI_AP_STADISCONNECTED);

  if (dnsUdp.listen(53)) dnsUdp.onPacket(dnsAnswer);   // form and captive-portal names -> this node

  startHttp();
  startHttps();
  startLora();
  nextHeartbeatAt = millis() + 5000;
  flightUntil = millis() + FLIGHT_AFTER_BOOT_MS;   // switched on just before take-off
  logLine("Wi-Fi \"%s\", formularz %s, MAC %02X:%02X:%02X:%02X:%02X:%02X", apSsid.c_str(), formUrl.c_str(), mac[0],
          mac[1], mac[2], mac[3], mac[4], mac[5]);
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
// Last ESP-NOW packet, for the log.
struct DroneSeen { bool any; uint32_t at, badTag; int rssi; uint8_t fix, sats; float agl; bool attached, landed; } dseen = {};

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
  if (esp_now_init() != ESP_OK) { logLine("BLAD: ESP-NOW nie wystartowal"); return; }
  esp_now_register_recv_cb(onDronePacket);
  String saved = readFile("/drop.txt");   // lat|lon
  int bar = saved.indexOf('|');
  if (bar > 0) {
    dropLat = saved.substring(0, bar).toDouble();
    dropLon = saved.substring(bar + 1).toDouble();
    dropped = dropLat != 0 || dropLon != 0;
  }
  if (dropped) logLine("DRON: beacon rozstawiony wczesniej w %.6f %.6f (z /drop.txt)", dropLat, dropLon);
}

void placeHere(double lat, double lon, const char *why) {
  dropLat = lat;
  dropLon = lon;
  dropped = true;
  File fl = LittleFS.open("/drop.txt", "w");
  if (fl) { fl.printf("%.7f|%.7f", lat, lon); fl.close(); }
  logLine("DRON: beacon zostawiony w %.6f %.6f (%s)", lat, lon, why);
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
  if (memcmp(tag, buf + len - TAG_LEN, TAG_LEN) != 0) { dseen.badTag++; return; }   // not our drone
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
  if (!dseen.any) logLine("DRON: pierwszy pakiet ESP-NOW, %d dBm, fix %u, satelity %s", rssi, fix, f[3]);
  if (dseen.any && attached != dseen.attached)
    logLine("DRON: %s (%d dBm)", attached ? "beacon znowu przy dronie" : "sygnal drona slaby - beacon nie jest na dronie",
            rssi);
  dseen.any = true;
  dseen.at = millis();
  dseen.rssi = rssi;
  dseen.fix = fix;
  dseen.sats = atoi(f[3]);
  dseen.attached = attached;
  if (groundSet && fix >= 2) dseen.agl = alt - groundAltMsl;
  if (released) logLine("DRON: flaga zwolnienia od drona");

  if (attached) {
    if (dropped) {                          // on a drone again: a new flight
      dropped = false;
      flown = false;
      landPos.has = false;
      LittleFS.remove("/drop.txt");
      logLine("DRON: beacon znowu na dronie - nowy lot, miejsce skasowane");
    }
    attachedAt = millis();
    if (fix >= 2) {
      if (!groundSet) {
        groundSet = true;
        groundAltMsl = alt;
        logLine("DRON: wysokosc startu %.1f m n.p.m. (%.6f %.6f)", alt, lat, lon);
      }
      dronePos = {true, fix, lat, lon, alt, millis()};
      float agl = alt - groundAltMsl;
      if (agl > 8 && !flown) logLine("DRON: w locie (%.1f m nad startem)", agl);
      if (agl > 8) flown = true;
      bool landed = flown && fabsf(agl) < 3;
      if (landed != dseen.landed) {
        dseen.landed = landed;
        if (landed) logLine("DRON: stoi na ziemi po locie, %.6f %.6f, %.1f m nad startem", lat, lon, agl);
        else if (flown) logLine("DRON: znowu w powietrzu (%.1f m)", agl);
      }
      if (landed) landPos = dronePos;   // standing on the ground after a flight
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

void droneStatus(char *out, size_t size) {
  if (!dseen.any) { snprintf(out, size, "dron: brak pakietow ESP-NOW%s", dropped ? ", beacon rozstawiony" : ""); return; }
  snprintf(out, size, "dron: ostatni pakiet %lus temu, %d dBm, fix %u, satelity %u, %.1f m nad startem, %s%s, obce %lu",
           (unsigned long)((millis() - dseen.at) / 1000), dseen.rssi, dseen.fix, dseen.sats, dseen.agl,
           dropped ? "beacon rozstawiony" : dseen.attached ? "beacon na dronie" : "beacon nie na dronie",
           flown ? ", po locie" : "", (unsigned long)dseen.badTag);
}

void positionField(char *out, size_t size) {
  if (dropped) snprintf(out, size, "%.6f|%.6f|0|D", dropLat, dropLon);
  else if (dronePos.has && millis() - dronePos.at < 5000)
    snprintf(out, size, "%.6f|%.6f|%d|F", dronePos.lat, dronePos.lon, (int)lroundf(dronePos.altMsl - groundAltMsl));
  else snprintf(out, size, "|||");
}

// ---------------- loop ----------------
// Everything time-critical runs here; the web servers run in their own tasks (reports[] etc. under lock).
void loop() {
  serviceDroneLink();
  serviceRadio();
  serviceLog();
  delay(2);
}
