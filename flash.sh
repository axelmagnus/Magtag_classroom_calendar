#!/usr/bin/env zsh
set -e

FQBN="esp32:esp32:adafruit_magtag29_esp32s2"
SKETCH_DIR="/Users/axelmansson/Documents/GitHub/Magtag  classroom calendar/Magtag_classroom_calendar"

echo "=== 1. Releasing serial monitor if running ==="
pkill -f "arduino-cli monitor" || true
sleep 0.5

echo "=== 2. Detecting connected board & port ==="
BOARD_LINE=$(arduino-cli board list | awk '/\/dev\/cu\.usbmodem/ {print; exit}')
if [ -n "$BOARD_LINE" ]; then
  PORT=$(echo "$BOARD_LINE" | awk '{print $1}')
  DETECTED_FQBN=$(echo "$BOARD_LINE" | awk '{for(i=1;i<=NF;i++) if($i ~ /:.*:/) {print $i; exit}}')
  if [ -n "$DETECTED_FQBN" ]; then
    FQBN="$DETECTED_FQBN"
  fi
fi

if [ -z "$PORT" ]; then
  PORT=$(ls /dev/cu.usbmodem* 2>/dev/null | head -n 1)
fi
if [ -z "$PORT" ]; then
  echo "ERROR: No /dev/cu.usbmodem* device found!"
  exit 1
fi
echo "Using board: $FQBN"
echo "Using port:  $PORT"

echo "=== 3. Compiling ==="
arduino-cli compile --fqbn "$FQBN" "$SKETCH_DIR"

echo "=== 4. Uploading ==="
arduino-cli upload -p "$PORT" --fqbn "$FQBN" "$SKETCH_DIR"

echo "=== 5. Reconnecting Serial Monitor (Ctrl+C to exit) ==="
sleep 1
exec arduino-cli monitor -p "$PORT" -c baudrate=115200
