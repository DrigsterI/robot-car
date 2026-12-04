#!/bin/bash
# Usage: tools/monitor.sh <E1|E2|G1|G2|MAC> [seconds]
# Prints a board's serial output. Keeps reading across board resets (the
# port disappears for a moment when the board restarts). Default: until Ctrl+C.
cd "$(dirname "$0")/.."
source tools/boards.sh
board="$1"; seconds="${2:-0}"
end=$((SECONDS + seconds))
while [ "$seconds" -eq 0 ] || [ $SECONDS -lt $end ]; do
  if port=$(board_port "$board" 2>/dev/null); then
    stty -F "$port" 115200 raw -echo -hupcl 2>/dev/null
    if [ "$seconds" -eq 0 ]; then cat "$port" 2>/dev/null
    else timeout $((end - SECONDS)) cat "$port" 2>/dev/null; fi
  fi
  sleep 0.1
done
