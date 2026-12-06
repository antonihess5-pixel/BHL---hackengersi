// Drone -> beacon link: reads the drone's GPS by listening on the GPS module's TX line and sends the
// position to the beacon riding on the drone over ESP-NOW (Wi-Fi frames, no network to join).
//
// Include in the release firmware:
//   #include "drone_link.h"
//   setup(): droneLinkBegin();
//   loop():  droneLinkLoop();
//   when the beacon is dropped: droneLinkSetReleased(true);
//
// Wiring: GPS module TX (the wire into the flight controller's GPS RX pad) -> GPS_RX_PIN, plus a
// common ground. Listen only: the flight controller keeps working as before.
//
// GPS: u-blox UBX (NAV-PVT, or NAV-POSLLH + NAV-SOL) and NMEA (GGA). The flight controller sets the
// baud rate, so it is detected: the rates below are tried in turn until valid data arrives.
//
// Packet, text like the LoRa ones, broadcast once a second (five times quickly after a release):
//   D|seq|fix|sats|lat|lon|altMsl|hAcc|released   + 4-byte tag HMAC-SHA256(LORA_KEY), truncated
//   fix: 0 none, 2 = 2D, 3 = 3D. lat/lon in degrees (7 decimals), altMsl in metres, hAcc in metres.
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <psa/crypto.h>
#include "lora_key.h"          // the same network key as the beacons and the centre, not in git

#ifndef GPS_RX_PIN
#define GPS_RX_PIN 5           // GPIO 4 drives the release servo
#endif
#ifndef BEACON_WIFI_CHANNEL
#define BEACON_WIFI_CHANNEL 6  // AP_CHANNEL of the beacon firmware
#endif

struct DroneFix {
  bool valid;                  // at least a 2D fix
  uint8_t fix, sats;
  double lat, lon;
  float altMsl, hAcc;
  uint32_t at;                 // millis() of the last update
};

namespace droneLink {

HardwareSerial gps(1);
const uint32_t BAUDS[] = {230400, 115200, 57600, 38400, 9600, 460800};
int baudIdx = 0;
uint32_t baudSince = 0, lastValidAt = 0, lastSendAt = 0, seq = 0;
int burst = 0;
bool released = false;
DroneFix fix = {};
psa_key_id_t key = 0;
const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ---------- UBX ----------
uint8_t ubx[128];
int ubxLen = 0, ubxNeed = 0;
uint8_t ubxSolFix = 0, ubxSolSats = 0;

int32_t i4(const uint8_t *p) { return (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24); }
uint32_t u4(const uint8_t *p) { return (uint32_t)i4(p); }

void ubxMessage(uint8_t cls, uint8_t id, const uint8_t *p, int len) {
  if (cls != 0x01) return;
  if (id == 0x07 && len >= 92) {                  // NAV-PVT
    fix.fix = p[20];
    fix.sats = p[23];
    bool ok = (p[21] & 0x01) && (fix.fix == 2 || fix.fix == 3);
    fix.lon = i4(p + 24) * 1e-7;
    fix.lat = i4(p + 28) * 1e-7;
    fix.altMsl = i4(p + 36) / 1000.0f;
    fix.hAcc = u4(p + 40) / 1000.0f;
    fix.valid = ok;
    fix.at = millis();
    lastValidAt = millis();
  } else if (id == 0x06 && len >= 52) {           // NAV-SOL: fix type and satellites
    ubxSolFix = (p[11] & 0x01) ? p[10] : 0;
    ubxSolSats = p[47];
    lastValidAt = millis();
  } else if (id == 0x02 && len >= 28) {           // NAV-POSLLH
    fix.lon = i4(p + 4) * 1e-7;
    fix.lat = i4(p + 8) * 1e-7;
    fix.altMsl = i4(p + 16) / 1000.0f;
    fix.hAcc = u4(p + 20) / 1000.0f;
    fix.fix = ubxSolFix;
    fix.sats = ubxSolSats;
    fix.valid = ubxSolFix == 2 || ubxSolFix == 3;
    fix.at = millis();
    lastValidAt = millis();
  }
}

// Returns true while the byte belongs to a UBX frame.
bool ubxByte(uint8_t c) {
  if (ubxLen == 0) { if (c == 0xB5) ubx[ubxLen++] = c; return ubxLen > 0; }
  if (ubxLen == 1) { if (c == 0x62) ubx[ubxLen++] = c; else ubxLen = 0; return ubxLen > 0; }
  ubx[ubxLen++] = c;
  if (ubxLen == 6) {
    ubxNeed = ubx[4] | ubx[5] << 8;
    if (ubxNeed > (int)sizeof(ubx) - 8) { ubxLen = 0; return false; }
  }
  if (ubxLen >= 6 && ubxLen == ubxNeed + 8) {
    uint8_t a = 0, b = 0;
    for (int i = 2; i < ubxLen - 2; i++) { a += ubx[i]; b += a; }
    if (a == ubx[ubxLen - 2] && b == ubx[ubxLen - 1]) ubxMessage(ubx[2], ubx[3], ubx + 6, ubxNeed);
    ubxLen = 0;
  }
  return true;
}

// ---------- NMEA (GGA) ----------
char nmea[100];
int nmeaLen = 0;

double nmeaCoord(const char *v, const char *hemi) {
  if (!*v) return 0;
  double raw = atof(v);
  int deg = (int)(raw / 100);
  double d = deg + (raw - deg * 100) / 60.0;
  return (*hemi == 'S' || *hemi == 'W') ? -d : d;
}

void nmeaLine() {
  // Checksum: XOR of everything between '$' and '*'.
  char *star = strchr(nmea, '*');
  if (nmea[0] != '$' || !star) return;
  uint8_t x = 0;
  for (char *p = nmea + 1; p < star; p++) x ^= *p;
  if (strtoul(star + 1, NULL, 16) != x) return;
  lastValidAt = millis();
  if (strncmp(nmea + 3, "GGA", 3) != 0) return;
  *star = 0;
  char *f[16];
  int n = 0;
  f[n++] = nmea;
  for (char *p = nmea; *p && n < 16; p++) if (*p == ',') { *p = 0; f[n++] = p + 1; }
  if (n < 10) return;
  int q = atoi(f[6]);
  fix.lat = nmeaCoord(f[2], f[3]);
  fix.lon = nmeaCoord(f[4], f[5]);
  fix.sats = atoi(f[7]);
  fix.hAcc = atof(f[8]) * 2.5f;                   // HDOP to metres, rough
  fix.altMsl = atof(f[9]);
  fix.fix = q ? 3 : 0;
  fix.valid = q > 0;
  fix.at = millis();
}

void nmeaByte(uint8_t c) {
  if (c == '$') nmeaLen = 0;
  if (c == '\r' || c == '\n') { if (nmeaLen) { nmea[nmeaLen] = 0; nmeaLine(); nmeaLen = 0; } return; }
  if (nmeaLen < (int)sizeof(nmea) - 1) nmea[nmeaLen++] = c;
  else nmeaLen = 0;
}

// ---------- ESP-NOW ----------
void send() {
  char text[120];
  int n = snprintf(text, sizeof(text), "D|%lu|%u|%u|%.7f|%.7f|%.1f|%.1f|%d", (unsigned long)++seq,
                   fix.valid ? fix.fix : 0, fix.sats, fix.valid ? fix.lat : 0.0, fix.valid ? fix.lon : 0.0,
                   fix.altMsl, fix.hAcc, released ? 1 : 0);
  uint8_t pkt[128], full[32];
  memcpy(pkt, text, n);
  size_t outLen = 0;
  psa_mac_compute(key, PSA_ALG_HMAC(PSA_ALG_SHA_256), pkt, n, full, sizeof(full), &outLen);
  memcpy(pkt + n, full, 4);
  esp_now_send(BROADCAST, pkt, n + 4);
}

}  // namespace droneLink

inline void droneLinkBegin() {
  using namespace droneLink;
  psa_crypto_init();
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
  psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
  psa_import_key(&attr, LORA_KEY, sizeof(LORA_KEY), &key);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(BEACON_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_now_init();
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BROADCAST, 6);
  peer.channel = BEACON_WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  esp_now_add_peer(&peer);

  gps.setRxBufferSize(1024);
  gps.begin(BAUDS[0], SERIAL_8N1, GPS_RX_PIN, -1);
  baudSince = millis();
}

inline void droneLinkLoop() {
  using namespace droneLink;
  while (gps.available()) {
    uint8_t c = gps.read();
    if (!ubxByte(c)) nmeaByte(c);
  }
  // No valid frame for 2.5 s: try the next baud rate.
  if (millis() - lastValidAt > 2500 && millis() - baudSince > 2500) {
    baudIdx = (baudIdx + 1) % (int)(sizeof(BAUDS) / sizeof(BAUDS[0]));
    gps.updateBaudRate(BAUDS[baudIdx]);
    baudSince = millis();
    ubxLen = nmeaLen = 0;
  }
  if (fix.valid && millis() - fix.at > 3000) fix.valid = false;   // GPS went quiet
  uint32_t gap = burst > 0 ? 200 : 1000;
  if (millis() - lastSendAt >= gap) {
    lastSendAt = millis();
    if (burst > 0) burst--;
    send();
  }
}

// Call when the release mechanism lets go of the beacon (and with false when it is attached again).
inline void droneLinkSetReleased(bool r) {
  if (r && !droneLink::released) droneLink::burst = 5;    // make sure the beacon hears it
  droneLink::released = r;
}

inline const DroneFix &droneLinkFix() { return droneLink::fix; }
inline uint32_t droneLinkBaud() { return droneLink::BAUDS[droneLink::baudIdx]; }
inline bool droneLinkGpsAlive() { return millis() - droneLink::lastValidAt < 2500; }
