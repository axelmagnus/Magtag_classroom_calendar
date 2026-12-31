#!/usr/bin/env zsh
set -e
set -o pipefail

FQBN="esp32:esp32:adafruit_magtag29_esp32s2"
SKETCH_DIR="${0:A:h}/Magtag_classroom_calendar" # Next to this script

zmodload zsh/datetime
START=$EPOCHSECONDS

# Prints a line with the time in front
say() { print -r -- "$(strftime '%H:%M:%S' $EPOCHSECONDS)  $1"; }

# Runs a command with the time in front of every line, and returns its exit code
stamped() {
  "$@" 2>&1 | while IFS= read -r line || [ -n "$line" ]; do say "$line"; done
  return ${pipestatus[1]}
}

say "=== 1. Releasing serial monitor if running ==="
pkill -f "arduino-cli monitor" || true
sleep 0.5

say "=== 2. Detecting connected board & port ==="
BOARD_LINE=$(arduino-cli board list | awk '/\/dev\/cu\.usbmodem/ && !n++')
if [ -n "$BOARD_LINE" ]; then
  PORT=$(echo "$BOARD_LINE" | awk '{print $1}')
  DETECTED_FQBN=$(echo "$BOARD_LINE" | awk '{for(i=1;i<=NF;i++) if($i ~ /:.*:/) {print $i; exit}}')
  if [ -n "$DETECTED_FQBN" ]; then
    FQBN="$DETECTED_FQBN"
  fi
fi

if [ -z "$PORT" ]; then
  PORT=$(ls /dev/cu.usbmodem* 2>/dev/null | head -n 1 || true)
fi
if [ -z "$PORT" ]; then
  say "ERROR: No /dev/cu.usbmodem* device found!"
  exit 1
fi
say "Using board: $FQBN"
say "Using port:  $PORT"

say "=== 3. Compiling ==="
STEP=$EPOCHSECONDS
stamped arduino-cli compile --fqbn "$FQBN" "$SKETCH_DIR"
say "Compiled in $((EPOCHSECONDS - STEP)) s"

say "=== 4. Uploading ==="
STEP=$EPOCHSECONDS
LOG=$(mktemp)
trap 'rm -f "$LOG"' EXIT
if ! stamped arduino-cli upload -p "$PORT" --fqbn "$FQBN" "$SKETCH_DIR" | tee "$LOG"; then
  # The USB port disappears when the MagTag restarts, which esptool reports as an error.
  # The upload is still fine if every file was verified and only the restart was left.
  WRITTEN=$(grep -c "Writing '" "$LOG" || true)
  VERIFIED=$(grep -c "verified\.$" "$LOG" || true)
  if grep -q "Hard resetting" "$LOG" && [ "$WRITTEN" -gt 0 ] && [ "$WRITTEN" -eq "$VERIFIED" ]; then
    say "Upload OK: all $WRITTEN files verified. The error above is only the USB port closing at restart."
  else
    say "ERROR: Upload failed ($VERIFIED of $WRITTEN files verified)"
    exit 1
  fi
fi
rm -f "$LOG"
say "Uploaded in $((EPOCHSECONDS - STEP)) s, $((EPOCHSECONDS - START)) s in total"

say "=== 5. Reconnecting Serial Monitor (Ctrl+C to exit) ==="
# Wait for the port to come back after the restart (its name can change)
sleep 1
PORT=""
for i in {1..30}; do
  PORT=$(ls /dev/cu.usbmodem*(N) /dev/null | grep usbmodem | head -n 1 || true)
  [ -n "$PORT" ] && break
  sleep 0.5
done
if [ -z "$PORT" ]; then
  say "Uploaded, but no serial port came back. Press RESET on the MagTag if the screen doesn't update."
  exit 0
fi
exec arduino-cli monitor -p "$PORT" -c baudrate=115200 --timestamp
