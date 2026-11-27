// RobotProtocol: everything RobotMain (car) and HandheldGamepad (G1) must agree on.
// Change it here only; both sketches include this file. Build with
// `--libraries libraries` (the VSCodium tasks already do).
#pragma once

#include <stdint.h>

// ESP-NOW and the car's Wi-Fi network share this channel.
constexpr uint8_t RADIO_CHANNEL = 6;

// The gamepad (G1): its base/station MAC. The car only accepts packets from it.
constexpr uint8_t GAMEPAD_MAC[6] = {0x20, 0x6e, 0xf1, 0x09, 0xb1, 0xb4};

// The car (E1): its soft-AP MAC (base MAC + 1), printed by the car at boot.
// The gamepad sends directly to it, so the car's radio acknowledges each packet.
constexpr uint8_t CAR_MAC[6] = {0x20, 0x6e, 0xf1, 0x08, 0xa2, 0xa9};

// Drive commands, as sent in ControlPacket::command.
enum Command : uint8_t {
  CMD_STOP = 0,
  CMD_FORWARD = 1,
  CMD_BACKWARD = 2,
  CMD_LEFT = 3,
  CMD_RIGHT = 4,
  CMD_COUNT  // Number of commands; not a command itself.
};

inline const char *commandName(uint8_t command) {
  switch (command) {
    case CMD_FORWARD: return "forward";
    case CMD_BACKWARD: return "backward";
    case CMD_LEFT: return "left";
    case CMD_RIGHT: return "right";
    default: return "stop";
  }
}

constexpr uint8_t PACKET_MAGIC = 0xA5;
// Increase when ControlPacket changes, so an old gamepad and a new car (or the
// other way round) ignore each other instead of misreading the packet.
constexpr uint8_t PACKET_VERSION = 2;

// Sent by the gamepad every 30 ms.
struct ControlPacket {
  uint8_t magic;            // PACKET_MAGIC
  uint8_t version;          // PACKET_VERSION
  uint8_t command;          // Command
  uint8_t relayPressCount;  // Button presses so far (wraps at 255)
  uint32_t senderSession;   // Random, new at every gamepad boot
};
static_assert(sizeof(ControlPacket) == 8, "ControlPacket layout changed: update PACKET_VERSION");

inline bool isValidPacket(const ControlPacket &packet) {
  return packet.magic == PACKET_MAGIC && packet.version == PACKET_VERSION &&
         packet.command < CMD_COUNT;
}
