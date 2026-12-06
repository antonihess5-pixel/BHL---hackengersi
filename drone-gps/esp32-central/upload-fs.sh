#!/usr/bin/env bash
# Build a LittleFS image from data/ (operator panel) and flash it to the central ESP32.
# Usage: ./upload-fs.sh [port] [--wipe]   (default /dev/ttyUSB0)
# Stored reports (/log.txt), the radio log (/radio.txt, /radio.old) and the centre position (/home.txt) are read from the board first
# and written back with the new panel files. --wipe starts with an empty filesystem instead.
# Slow or flaky USB cable: BAUD=230400 ./upload-fs.sh ...
# Uses mklittlefs and esptool shipped with the esp32 Arduino core.
# Close the Serial Monitor first, it blocks the port.
set -euo pipefail

PORT=/dev/ttyUSB0
WIPE=0
for a in "$@"; do
  case "$a" in
    --wipe) WIPE=1 ;;
    *) PORT="$a" ;;
  esac
done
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

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
IMG="$TMP/fs.bin"

case "$ESPTOOL" in
  *.py) RUN=(python3 "$ESPTOOL") ;;
  *)    RUN=("$ESPTOOL") ;;
esac

cp -r "$DIR/data" "$TMP/img"
if [ "$WIPE" = 0 ]; then
  echo "Reading stored reports and radio log from the board..."
  "${RUN[@]}" --chip esp32 --port "$PORT" --baud "${BAUD:-921600}" read_flash "$OFFSET" "$SIZE" "$TMP/old.bin" >/dev/null
  mkdir "$TMP/old"
  if "$MKLFS" -u "$TMP/old" -b 4096 -p 256 -s "$((SIZE))" "$TMP/old.bin" >/dev/null 2>&1; then
    for f in log.txt radio.txt radio.old home.txt; do
      [ -f "$TMP/old/$f" ] && cp "$TMP/old/$f" "$TMP/img/$f" && echo "  kept /$f ($(wc -c < "$TMP/old/$f") bytes)"
    done
  else
    echo "  no readable filesystem on the board, starting empty"
  fi
fi

echo "data/ -> LittleFS image, offset $OFFSET, size $SIZE"
"$MKLFS" -c "$TMP/img" -b 4096 -p 256 -s "$((SIZE))" "$IMG"
"${RUN[@]}" --chip esp32 --port "$PORT" --baud "${BAUD:-921600}" write_flash "$OFFSET" "$IMG"
echo "Done. Reset the board."
