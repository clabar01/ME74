#pragma once

#include <stddef.h>
#include <stdint.h>

namespace p2storage {
// A failed mount is safe to initialize only when EVERY byte of the dedicated
// partition is erased (0xff). Unknown/read-error/corrupt storage is preserved.
template <class Read> bool allErased(size_t size, Read read) {
  if (!size) return false;
  uint8_t block[512];
  for (size_t offset = 0; offset < size;) {
    const size_t count = size - offset < sizeof(block) ? size - offset : sizeof(block);
    if (!read(offset, block, count)) return false;
    for (size_t i = 0; i < count; ++i) if (block[i] != 0xff) return false;
    offset += count;
  }
  return true;
}
}  // namespace p2storage
