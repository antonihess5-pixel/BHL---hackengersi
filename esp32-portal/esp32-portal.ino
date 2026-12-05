// SOS node: ESP32 + SX1278 LoRa, battery powered.
//
// Phones join the open Wi-Fi "SIEĆ AWARYJNA - <beacon>". The OS captive-portal popup shows portal.html (plain HTTP),
// which sends the user to https://<host>/ . HTTPS is required: browsers only give GPS
// (navigator.geolocation) to secure pages. The form there posts to /api/send, the node sends the
// report over LoRa to the central unit and retries until the centre acknowledges it.
// Replies from the centre are stored and shown to the phone through /api/status.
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
#include <esp_http_server.h>
#include <esp_https_server.h>
#include <lwip/sockets.h>
#include <esp_mac.h>

// ---------------- configuration ----------------
const char *AP_SSID_PREFIX = "SIEĆ AWARYJNA - ";   // + beacon number, e.g. "SIEĆ AWARYJNA - 12313"
const int AP_CHANNEL = 6;
const int AP_MAX_CLIENTS = 8;          // ESP32 softAP max is 10
const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

// LoRa wiring (VSPI) and radio settings. Must match the central unit.
const int LORA_SS = 5, LORA_RST = 14, LORA_DIO0 = 26;
const long LORA_FREQ = 433E6;
const int LORA_SF = 9;
const long LORA_BW = 125E3;
const int LORA_CR = 5;                 // 4/5
const int LORA_SYNC = 0x42;
// EU 433.05-434.79 MHz (ERC Rec 70-03): max 10 mW e.r.p. and 10% duty cycle.
// 10 dBm conducted ~= 10 mW with a simple ~2 dBi antenna. Do not raise.
const int LORA_TX_DBM = 10;
const int DUTY_CYCLE_PCT = 10;

const int MAX_REPORTS = 24;
const int MAX_TRIES = 4;                               // first send + 3 retries
const uint32_t RETRY_MS[MAX_TRIES] = {6000, 15000, 40000, 40000};
const uint32_t HEARTBEAT_MS = 60000;

// Field limits in bytes (UTF-8). The whole M packet stays under 255 bytes.
const int LIM_LOC = 60, LIM_NAME = 30, LIM_TEXT = 100, LIM_REPLY = 160;

// ---------------- state ----------------
enum Status : uint8_t { ST_QUEUED, ST_SENT, ST_ACK, ST_FAILED };
const char *STATUS_NAME[] = {"queued", "sent", "ack", "failed"};

struct Report {
  bool used;
  char from[5];
  uint16_t id;
  char code[5];
  uint8_t people, injured;
  double lat, lon;
  uint16_t acc;
  char loc[LIM_LOC + 1];
  char name[LIM_NAME + 1];
  char text[LIM_TEXT + 1];
  Status status;
  uint8_t tries;
  uint32_t nextTxAt;
  uint32_t createdAt;
  bool hasReply;
  uint16_t replySeq;
  char reply[LIM_REPLY + 1];
};

Report reports[MAX_REPORTS];
SemaphoreHandle_t lock;       // guards reports[] between the HTTPS task and loop()

char nodeId[6];               // beacon number, 5 digits, e.g. 12313. Also the node id in LoRa packets.
String apSsid;
bool loraOk = false;
uint32_t txAllowedAt = 0;     // duty-cycle gate
uint32_t nextHeartbeatAt = 0;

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

Report *allocReport() {
  for (auto &r : reports) if (!r.used) return &r;
  // Full: drop the oldest finished report, else the oldest one.
  Report *oldest = NULL;
  for (auto &r : reports)
    if ((r.status == ST_ACK || r.status == ST_FAILED) && (!oldest || r.createdAt < oldest->createdAt)) oldest = &r;
  if (!oldest) for (auto &r : reports) if (!oldest || r.createdAt < oldest->createdAt) oldest = &r;
  return oldest;
}

void queuePacket(const String &p) {
  if (txqCount < TXQ_LEN) txQueue[txqCount++] = p;
}

String buildReportPacket(const Report &r) {
  char buf[256];
  snprintf(buf, sizeof(buf), "M|%s|%s|%u|%s|%u|%u|%.5f|%.5f|%u|%s|%s|%s",
           nodeId, r.from, r.id, r.code, r.people, r.injured, r.lat, r.lon, r.acc, r.loc, r.name, r.text);
  return String(buf);
}

// ---------------- LoRa ----------------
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
  int n = splitFields(pkt, f, 5);         // last field (reply text) may contain anything
  if (n < 4 || strcmp(f[1], nodeId) != 0) return;   // not for this node
  uint16_t id = atoi(f[3]);

  if (strcmp(f[0], "A") == 0) {            // A|node|from|id : centre got the report
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r) r->status = ST_ACK;
    xSemaphoreGive(lock);
  } else if (strcmp(f[0], "R") == 0 && n == 5) {   // R|node|from|ref|text : reply
    xSemaphoreTake(lock, portMAX_DELAY);
    Report *r = findReport(f[2], id);
    if (r) {
      if (strcmp(r->reply, f[4]) != 0 || !r->hasReply) {
        copyField(r->reply, f[4], LIM_REPLY);
        r->hasReply = true;
        r->replySeq++;
      }
      r->status = ST_ACK;                  // a reply implies the report arrived
    }
    xSemaphoreGive(lock);
    queuePacket(String("K|") + nodeId + "|" + f[2] + "|" + f[3]);   // always confirm, ACK may have been lost
  }
}

void pollRadio() {
  int size = LoRa.parsePacket();
  if (!size) return;
  char buf[256];
  int n = 0;
  while (LoRa.available() && n < 255) buf[n++] = (char)LoRa.read();
  buf[n] = 0;
  Serial.printf("RX rssi=%d snr=%.1f %s\n", LoRa.packetRssi(), LoRa.packetSnr(), buf);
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
    if (!r.used || r.status == ST_ACK || r.status == ST_FAILED) continue;
    if ((int32_t)(millis() - r.nextTxAt) < 0) continue;
    if (r.tries >= MAX_TRIES) { r.status = ST_FAILED; continue; }
    pkt = buildReportPacket(r);
    r.nextTxAt = millis() + RETRY_MS[r.tries] + random(0, 3000);   // jitter: nodes do not collide forever
    r.tries++;
    r.status = ST_SENT;
    break;
  }
  xSemaphoreGive(lock);
  if (pkt.length()) { radioSend(pkt); return; }

  if ((int32_t)(millis() - nextHeartbeatAt) >= 0) {
    nextHeartbeatAt = millis() + HEARTBEAT_MS + random(0, 10000);
    int pending = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (auto &r : reports) if (r.used && (r.status == ST_QUEUED || r.status == ST_SENT)) pending++;
    xSemaphoreGive(lock);
    char hb[64];
    snprintf(hb, sizeof(hb), "H|%s|%d|%lu|%d", nodeId, WiFi.softAPgetStationNum(), millis() / 60000, pending);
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
  if (path == "/portal.html") return sendFile(req, path);
  if (isProbe(path)) {
    if (isReleased(ip)) return probeSuccess(req, path);
    // Apple: a plain 200 page that is not "Success" opens the login sheet. Others: redirect.
    if (path == "/hotspot-detect.html" || path == "/library/test/success.html") return sendFile(req, "/portal.html");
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
  if (strlen(from) != 4 || !doc["id"].is<int>() || !doc["lat"].is<double>() || !doc["lon"].is<double>())
    return sendJson(req, "{\"ok\":false,\"error\":\"missing fields or GPS\"}", "400 Bad Request");
  double lat = doc["lat"], lon = doc["lon"];
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180)
    return sendJson(req, "{\"ok\":false,\"error\":\"bad GPS\"}", "400 Bad Request");

  uint16_t id = doc["id"];
  xSemaphoreTake(lock, portMAX_DELAY);
  Report *r = findReport(from, id);
  if (!r) {                                     // a retry from the phone keeps the existing report
    r = allocReport();
    memset(r, 0, sizeof(*r));
    r->used = true;
    copyField(r->from, from, 4);
    r->id = id;
    copyField(r->code, code, 4);
    r->people = constrain((int)(doc["people"] | 1), 1, 99);
    r->injured = constrain((int)(doc["injured"] | 0), 0, 99);
    r->lat = lat;
    r->lon = lon;
    r->acc = constrain((int)(doc["acc"] | 0), 0, 9999);
    copyField(r->loc, doc["loc"] | "", LIM_LOC);
    copyField(r->name, doc["name"] | "", LIM_NAME);
    copyField(r->text, doc["text"] | "", LIM_TEXT);
    r->createdAt = millis();
    r->nextTxAt = millis();
    r->status = ST_QUEUED;
  } else if (r->status == ST_FAILED) {          // manual retry from the phone
    r->status = ST_QUEUED;
    r->tries = 0;
    r->nextTxAt = millis();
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
  JsonArray msgs = doc["messages"].to<JsonArray>();
  JsonArray reps = doc["replies"].to<JsonArray>();
  xSemaphoreTake(lock, portMAX_DELAY);
  for (auto &r : reports) {
    if (!r.used || strcmp(r.from, from) != 0) continue;
    JsonObject m = msgs.add<JsonObject>();
    m["id"] = r.id;
    m["status"] = STATUS_NAME[r.status];
    if (r.hasReply) {
      JsonObject p = reps.add<JsonObject>();
      p["ref"] = r.id;
      p["seq"] = r.replySeq;
      p["text"] = r.reply;
    }
  }
  xSemaphoreGive(lock);
  String out;
  serializeJson(doc, out);
  return sendJson(req, out);
}

// ---------------- DNS ----------------
// Every name resolves to this node (that is what makes the captive portal work), with two exceptions:
//  - iCloud Private Relay names get NXDOMAIN. Apple documents this as the way for a network to tell
//    iPhones not to use the relay; otherwise they keep trying to tunnel through the node over TLS.
//  - AAAA queries get an empty answer: the node has no IPv6, a fake answer only delays the phone.
const char *DNS_NXDOMAIN[] = {"mask.icloud.com", "mask-h2.icloud.com", "mask-api.icloud.com"};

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

  bool blocked = false;
  for (const char *b : DNS_NXDOMAIN) {
    size_t bl = strlen(b);
    if (strcmp(name, b) == 0 || (n > bl && name[n - bl - 1] == '.' && strcmp(name + n - bl, b) == 0)) blocked = true;
  }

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
  if (host.length()) formUrl = "https://" + host + "/";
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
  httpd_uri_t any = {.uri = "/*", .method = HTTP_GET, .handler = httpsGet, .user_ctx = NULL};
  httpd_register_uri_handler(httpsServer, &send);
  httpd_register_uri_handler(httpsServer, &status);
  httpd_register_uri_handler(httpsServer, &any);
}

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

  Serial.printf("MAC %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  Serial.printf("Node %s, AP \"%s\", form at %s\n", nodeId, apSsid.c_str(), formUrl.c_str());
}

void loop() {
  serviceRadio();
  static uint32_t aliveAt = 0;
  if (millis() - aliveAt > 30000) {         // proves loop() is running
    aliveAt = millis();
    Serial.printf("alive lora=%d heap=%u clients=%d\n", loraOk, (unsigned)esp_get_free_heap_size(), WiFi.softAPgetStationNum());
  }
  delay(2);
}
