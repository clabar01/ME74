#pragma once

#include <stdint.h>

namespace p2recording {

// GPIO0/BOOT is active low on XIAO ESP32-S3. Call update with pressed=true
// while low. A complete debounced press/release produces exactly one event.
// After reset (startup or blocking IO), a stable release is required first:
// a held button or a gesture spanning that operation cannot start a new log.
class Button {
 public:
  static constexpr uint32_t DEBOUNCE_MS = 40;

  void reset(bool pressed, uint32_t now) {
    candidate_ = stablePressed_ = pressed;
    changedAt_ = now;
    armed_ = false;
    initialized_ = true;
  }

  bool update(bool pressed, uint32_t now) {
    if (!initialized_) { reset(pressed, now); return false; }
    if (pressed != candidate_) { candidate_ = pressed; changedAt_ = now; }
    if (uint32_t(now - changedAt_) < DEBOUNCE_MS) return false;
    if (!armed_) {
      if (!candidate_) { armed_ = true; stablePressed_ = false; }
      return false;
    }
    if (candidate_ == stablePressed_) return false;
    stablePressed_ = candidate_;
    return !stablePressed_;
  }

 private:
  uint32_t changedAt_ = 0;
  bool candidate_ = false, stablePressed_ = false;
  bool armed_ = false, initialized_ = false;
};

}  // namespace p2recording
