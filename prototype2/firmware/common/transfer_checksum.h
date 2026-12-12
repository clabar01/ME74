#pragma once

#include <stddef.h>
#include <stdint.h>

namespace p2transfer {
// Reflected IEEE CRC-32, matching ZIP and the dashboard's transfer verifier.
// Begin with 0xffffffff, update each exact file byte, then finish with XOR.
inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return crc;
}
inline uint32_t crc32Finish(uint32_t crc) { return crc ^ 0xffffffffu; }
}  // namespace p2transfer
