#!/bin/bash
# Shared helpers: find a board's serial port by name, without resetting it.
# The ESP32-C6's USB serial number is its base MAC address.

declare -A BOARD_MAC=(
  [E1]="20:6E:F1:0A:73:9C"  # car, primary
  [E2]="20:6E:F1:09:69:3C"  # car, standby
  [G1]="20:6E:F1:09:B1:B4"  # gamepad, main
  [G2]="20:6E:F1:08:66:B4"  # gamepad, backup
)

# Prints the port of board $1 (E1, E2, G1, G2 or a MAC), or fails.
board_port() {
  local mac="${BOARD_MAC[$1]:-$1}"
  if [ -z "$mac" ]; then
    echo "MAC of $1 unknown: set it in tools/boards.sh" >&2
    return 1
  fi
  local port
  for port in /dev/ttyACM*; do
    [ -e "$port" ] || continue
    if udevadm info -q property -n "$port" | grep -qi "ID_SERIAL_SHORT=$mac"; then
      echo "$port"
      return 0
    fi
  done
  echo "$1 ($mac) is not connected" >&2
  return 1
}
