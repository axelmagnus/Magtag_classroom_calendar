#!/usr/bin/env zsh
set -e

FQBN="esp32:esp32:adafruit_magtag29_esp32s2"
SKETCH_DIR="/Users/axelmansson/Documents/GitHub/Magtag  classroom calendar/Magtag_classroom_calendar"

echo "=== 1. Releasing serial monitor if running ==="
pkill -f "arduino-cli monitor" || true
sleep 0.5

PORT=$(ls /dev/cu.usbmodem* 2>/dev/null | head -n 1)
if [ -z "$PORT" ]; then
  echo "ERROR: No /dev/cu.usbmodem* device found!"
  exit 1
fi
echo "Using port: $PORT"

echo "=== 2. Compiling ==="
arduino-cli compile --fqbn "$FQBN" "$SKETCH_DIR"

echo "=== 3. Uploading ==="
arduino-cli upload -p "$PORT" --fqbn "$FQBN" "$SKETCH_DIR"

echo "=== 4. Reconnecting Serial Monitor (Ctrl+C to exit) ==="
sleep 1
exec arduino-cli monitor -p "$PORT" -c baudrate=115200
