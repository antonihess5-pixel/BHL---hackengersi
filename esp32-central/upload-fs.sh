#!/usr/bin/env bash
# Build a LittleFS image from data/ (operator panel) and flash it to the central ESP32.
# Usage: ./upload-fs.sh [port]   (default /dev/ttyUSB0)
# WARNING: this overwrites the whole filesystem, including /log.txt with all stored reports.
# Uses mklittlefs and esptool shipped with the esp32 Arduino core.
# Close the Serial Monitor first, it blocks the port.
set -euo pipefail

PORT="${1:-/dev/ttyUSB0}"
DIR="$(cd "$(dirname "$0")" && pwd)"

PKG="${ARDUINO_PACKAGES:-$HOME/.arduino15/packages}/esp32"

MKLFS="$(find "$PKG/tools" -type f -name mklittlefs 2>/dev/null | sort | tail -1)"
ESPTOOL="$(find "$PKG/tools" -type f \( -name esptool -o -name esptool.py \) 2>/dev/null | sort | tail -1)"
PARTS="$(find "$PKG/hardware/esp32" -path '*tools/partitions/default.csv' 2>/dev/null | sort | tail -1)"

[ -n "$MKLFS" ] || { echo "mklittlefs not found (install esp32 core)"; exit 1; }
[ -n "$ESPTOOL" ] || { echo "esptool not found (install esp32 core)"; exit 1; }
[ -n "$PARTS" ] || { echo "default.csv not found (install esp32 core)"; exit 1; }

# Data partition (named spiffs in the default table, LittleFS uses it too).
LINE="$(grep -E '^\s*spiffs\s*,' "$PARTS")"
OFFSET="$(echo "$LINE" | cut -d, -f4 | tr -d ' ')"
SIZE="$(echo "$LINE" | cut -d, -f5 | tr -d ' ')"

IMG="$(mktemp --suffix=.bin)"
trap 'rm -f "$IMG"' EXIT

echo "data/ -> LittleFS image, offset $OFFSET, size $SIZE"
"$MKLFS" -c "$DIR/data" -b 4096 -p 256 -s "$((SIZE))" "$IMG"

case "$ESPTOOL" in
  *.py) RUN=(python3 "$ESPTOOL") ;;
  *)    RUN=("$ESPTOOL") ;;
esac
"${RUN[@]}" --chip esp32 --port "$PORT" --baud 921600 write_flash "$OFFSET" "$IMG"
echo "Done. Reset the board."
