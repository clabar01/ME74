#pragma once

#include <stddef.h>
#include <stdint.h>

// RadioHead headers carry the sender address. B = fixed anchor, P = moving peer.
// Both beacons have exactly five bytes: kind, then a big-endian uint32 sequence.
// Sequence numbers restart on reboot; they are for loss analysis, not clock sync.
namespace p2radio {

constexpr size_t BEACON_SIZE = 5;
constexpr uint32_t FRESH_MS = 2000;

inline bool isAnchor(uint8_t address) { return address >= 1 && address <= 4; }
inline bool isDrone(uint8_t address) { return address == 101 || address == 102; }

inline void encodeBeacon(uint8_t *packet, char kind, uint32_t sequence) {
  packet[0] = static_cast<uint8_t>(kind);
  packet[1] = static_cast<uint8_t>(sequence >> 24);
  packet[2] = static_cast<uint8_t>(sequence >> 16);
  packet[3] = static_cast<uint8_t>(sequence >> 8);
  packet[4] = static_cast<uint8_t>(sequence);
}

inline bool decodeBeacon(const uint8_t *packet, size_t length, uint8_t sender,
                         uint32_t &sequence) {
  if (!packet || length != BEACON_SIZE) return false;
  if (!((packet[0] == 'B' && isAnchor(sender)) ||
        (packet[0] == 'P' && isDrone(sender)))) return false;
  sequence = (uint32_t(packet[1]) << 24) | (uint32_t(packet[2]) << 16) |
             (uint32_t(packet[3]) << 8) | uint32_t(packet[4]);
  return true;
}

inline bool fresh(bool seen, uint32_t now, uint32_t receivedAt) {
  return seen && uint32_t(now - receivedAt) < FRESH_MS;
}

inline bool due(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(now - deadline) >= 0;
}

}  // namespace p2radio
