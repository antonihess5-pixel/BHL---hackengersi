// Drone ESP32-S3 (the one that drives the beacon release): reads the drone's GPS and sends the
// position to the beacon over ESP-NOW. See drone_link.h for the wiring and the packet format.
//
// Board: ESP32S3 Dev Module (esp32:esp32:esp32s3). Needs lora_key.h, the same file as the beacon
// and the centre (copy it here; it is not in git).
//
// Serial monitor 115200, commands for testing on the bench:
//   r  -> beacon released (the beacon stores its drop position)
//   a  -> beacon attached again
// The release code of the team calls droneLinkSetReleased(true) at the moment it opens the hook;
// copy drone_link.h next to that sketch and add the three calls shown in drone_link.h.
#include "drone_link.h"

void setup() {
  Serial.begin(115200);
  droneLinkBegin();
  Serial.println("Drone GPS link up: GPS on GPIO " + String(GPS_RX_PIN) + ", ESP-NOW channel " + String(BEACON_WIFI_CHANNEL));
}

void loop() {
  droneLinkLoop();

  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'r') { droneLinkSetReleased(true); Serial.println("released"); }
    if (c == 'a') { droneLinkSetReleased(false); Serial.println("attached"); }
  }

  static uint32_t printAt = 0;
  if (millis() - printAt > 2000) {
    printAt = millis();
    const DroneFix &f = droneLinkFix();
    if (!droneLinkGpsAlive()) Serial.printf("GPS: no data (trying %lu baud)\n", (unsigned long)droneLinkBaud());
    else Serial.printf("GPS %lu baud: fix %u, %u sats, %.7f %.7f, %.1f m MSL, +-%.1f m%s\n",
                       (unsigned long)droneLinkBaud(), f.valid ? f.fix : 0, f.sats, f.lat, f.lon, f.altMsl, f.hAcc,
                       f.valid ? "" : " (no fix yet)");
  }
}
