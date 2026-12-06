#!/usr/bin/env python3
"""Download the beacon's field log over USB.

Usage: ./get-log.py [port]   (default /dev/ttyUSB0; close the Serial Monitor first)

Sends the serial command "log" and saves everything between "=== LOG BEGIN ===" and
"=== LOG END ===" to logs/beacon-<date>-<time>.txt next to this script. The board is not reset.
Other serial commands: "logclear" deletes the log, "status" writes a STATUS line now.
Needs pyserial (python3 -m pip install pyserial).
"""
import os
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyUSB0"
# Default DTR/RTS (both on): the board's auto-reset circuit keeps EN high when both lines are on, so
# opening and closing the port does not reset the ESP32. Switching them off one after the other would.
s = serial.Serial(port, 115200, timeout=0.5)
time.sleep(0.3)
s.reset_input_buffer()
s.write(b"log\n")

lines, started, idle_since = [], False, time.time()
while time.time() - idle_since < 15:
    raw = s.readline()
    if not raw:
        continue
    idle_since = time.time()
    line = raw.decode("utf-8", "replace").rstrip("\r\n")
    if line == "=== LOG BEGIN ===":
        started = True
        continue
    if line == "=== LOG END ===":
        break
    if started:
        lines.append(line)
s.close()

if not started:
    sys.exit("No answer from the beacon: wrong port, or the firmware has no field log.")
out_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "logs")
os.makedirs(out_dir, exist_ok=True)
path = os.path.join(out_dir, time.strftime("beacon-%Y%m%d-%H%M%S.txt"))
with open(path, "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")
print(f"{len(lines)} lines -> {path}")
