#!/bin/bash
# Usage: tools/upload.sh <E1|E2|G1|G2|MAC> <sketch> [extra arduino-cli args...]
# Compiles and uploads <sketch> to the named board, found by its MAC, so the
# wrong board can't be flashed when several are plugged in.
set -e
cd "$(dirname "$0")/.."
source tools/boards.sh
board="$1"; sketch="$2"; shift 2 || { echo "usage: $0 <board> <sketch> [args]"; exit 1; }
port=$(board_port "$board")
echo "Uploading $sketch to $board on $port"
arduino-cli compile --fqbn esp32:esp32:esp32c6:CDCOnBoot=cdc --libraries libraries \
  --warnings all "$@" --upload -p "$port" "$sketch"
