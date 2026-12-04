// RobotProtocol: everything RobotMain (car) and HandheldGamepad (G1) must agree on.
// Change it here only; both sketches include this file. Build with
// `--libraries libraries` (the VSCodium tasks already do).
#pragma once

#include <stdint.h>

// ESP-NOW and the car's Wi-Fi network share this channel.
constexpr uint8_t RADIO_CHANNEL = 6;

// The gamepads: base/station MACs. The car only accepts packets from these.
// G1 is in charge at the start; G2 (same HandheldGamepad firmware) takes over
// when G1's packets stop arriving and keeps control until G2 itself is lost.
constexpr uint8_t GAMEPAD_COUNT = 2;
constexpr uint8_t GAMEPAD_MACS[GAMEPAD_COUNT][6] = {
    {0x20, 0x6e, 0xf1, 0x09, 0xb1, 0xb4},  // G1, main
    {0x20, 0x6e, 0xf1, 0x08, 0x66, 0xb4},  // G2, backup
};

// The car has two controllers running the same RobotMain firmware.
// E1 = primary: drives by default, hosts the web page (Wi-Fi soft AP).
// E2 = standby: takes over through the driver-select relay when E1 fails.
// A board is E1 if its base MAC is PRIMARY_BASE_MAC; any other board is E2.
constexpr uint8_t PRIMARY_BASE_MAC[6] = {0x20, 0x6e, 0xf1, 0x0a, 0x73, 0x9c};

// Radio addresses the gamepad sends to (each controller acknowledges its copy).
// E1 receives on its soft-AP MAC (base MAC + 1), E2 on its station MAC (= base
// MAC). Both are printed by RobotMain at boot.
constexpr uint8_t PRIMARY_RADIO_MAC[6] = {0x20, 0x6e, 0xf1, 0x0a, 0x73, 0x9d};
// All zeros = not configured; the gamepad then only sends to E1.
constexpr uint8_t STANDBY_RADIO_MAC[6] = {0x20, 0x6e, 0xf1, 0x09, 0x69, 0x3c};

// Stick range: -100..100 for throttle (+ = forward) and steering (+ = right).
constexpr int8_t DRIVE_MAX = 100;

constexpr uint8_t PACKET_MAGIC = 0xA5;
// Increase when ControlPacket changes, so an old gamepad and a new car (or the
// other way round) ignore each other instead of misreading the packet.
constexpr uint8_t PACKET_VERSION = 3;

// Sent by the gamepad every 30 ms. The car mixes throttle and steering into
// the two wheel speeds, so the stick controls speed and can turn while driving.
struct ControlPacket {
  uint8_t magic;           // PACKET_MAGIC
  uint8_t version;         // PACKET_VERSION
  int8_t throttle;         // -DRIVE_MAX..DRIVE_MAX, + = forward, 0 = stick centered
  int8_t steering;         // -DRIVE_MAX..DRIVE_MAX, + = right
  uint32_t senderSession;  // Random, new at every gamepad boot
};
static_assert(sizeof(ControlPacket) == 8, "ControlPacket layout changed: update PACKET_VERSION");

inline bool isValidPacket(const ControlPacket &packet) {
  return packet.magic == PACKET_MAGIC && packet.version == PACKET_VERSION &&
         packet.throttle >= -DRIVE_MAX && packet.throttle <= DRIVE_MAX &&
         packet.steering >= -DRIVE_MAX && packet.steering <= DRIVE_MAX;
}
