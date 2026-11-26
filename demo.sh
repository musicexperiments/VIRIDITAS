#!/bin/zsh
# Triangle demo launcher.
#
#   ./demo.sh                    start the full-screen circles (Processing) on the extended
#                                display (laptop screen if none). Esc quits. DEMO_DISPLAY=1 ./demo.sh
#                                picks a display by number (1 = first).
#   ./demo.sh terminal           numbers view in the terminal instead (distances, filter, BPM)
#   ./demo.sh flash speaker      flash a board over USB: speaker, left or right
#   ./demo.sh flash left /dev/cu.usbserial-XXXX    ...on a given port
#   ./demo.sh ports              list the USB serial ports
#
# Setup: Left and Right powered (USB charger is fine), the Speaker board plugged
# into this laptop by USB. Volume in the sketch: up/down arrows (or + / -).
# Only one program can use the Speaker's USB port, so this closes any other
# copy of the demo first.

set -e
cd "${0:A:h}"
PROCESSING=/Applications/Processing.app/Contents/MacOS/Processing
SKETCH="$PWD/processing/triangle_demo"

# The demo boards show up as usbserial (their USB-serial chip); other USB devices are ignored.
ports() { ls /dev/cu.usbserial-* 2>/dev/null || true; }

# Close any running copy and wait until it has really exited: a second sketch can't
# start while the first still holds the USB port (or Processing's debug port).
close_others() {
  pkill -f "sketch-path=.*triangle_demo" 2>/dev/null || true
  pkill -f "triangle_demo.py --here" 2>/dev/null || true
  for _ in {1..20}; do
    pgrep -f "sketch-path=.*triangle_demo|triangle_demo.py --here" >/dev/null || return 0
    sleep 0.5
  done
  pkill -9 -f "sketch-path=.*triangle_demo|triangle_demo.py --here" 2>/dev/null || true
  sleep 1
}

need_speaker() {
  if [[ -z "$(ports)" ]]; then
    echo "No board found on USB. Plug the Speaker board into this laptop and try again."
    exit 1
  fi
}

case "${1:-run}" in
  run)
    [[ -x "$PROCESSING" ]] || { echo "Processing not found at /Applications/Processing.app"; exit 1; }
    need_speaker
    close_others
    echo "Starting the triangle demo full screen (Esc quits)…"
    "$PROCESSING" cli --sketch="$SKETCH" --run 2>&1 | grep -v "sun.awt.X11" || true
    ;;

  terminal)
    need_speaker
    close_others
    python3 triangle_demo.py --here
    ;;

  flash)
    role="$2"
    [[ "$role" == (speaker|left|right) ]] || { echo "Usage: ./demo.sh flash speaker|left|right [PORT]"; exit 1; }
    port="$3"
    if [[ -z "$port" ]]; then
      found=("${(@f)$(ports)}")
      if [[ ${#found} -ne 1 || -z "${found[1]}" ]]; then
        echo "Plug in only the board to flash (found: ${found[*]:-none}), or give its port:"
        echo "  ./demo.sh flash $role /dev/cu.usbserial-XXXX"
        exit 1
      fi
      port="${found[1]}"
    fi
    [[ -f firmware/secrets.h ]] || { echo "firmware/secrets.h missing: copy firmware/secrets.example.h and fill in the Wi-Fi."; exit 1; }
    close_others
    echo "Flashing $role on $port…"
    arduino-cli compile --upload -p "$port" --fqbn esp32:esp32:esp32 --libraries third_party \
      --output-dir "build/demo_$role" "firmware/demo_$role"
    ;;

  ports)
    ports
    ;;

  *)
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
    ;;
esac
