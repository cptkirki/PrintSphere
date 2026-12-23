#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace printsphere {

// LVGL owns the displacement while the finger is down. Only estimate velocity
// here, without filtering or delaying the actual touch coordinates.
class PagerMotion {
 public:
  void press(int x, uint32_t now) {
    start_x_ = last_x_ = x;
    last_ms_ = now;
    speed_ = 0;
  }

  void move(int x, uint32_t now) {
    const uint32_t elapsed = now - last_ms_;
    if (!elapsed || x == last_x_) return;
    const int speed = (x - last_x_) * 1000 / static_cast<int>(std::min<uint32_t>(elapsed, 1000));
    // Reject stale momentum after a hold or direction change. Two samples
    // suffice to damp the variation between alternating short/long frames.
    if (elapsed > kHoldMs || (speed > 0) != (speed_ > 0) || !speed_) speed_ = speed;
    else speed_ = (speed_ + 2 * speed) / 3;
    last_ms_ = now;
    last_x_ = x;
  }

  // The return value is relative to the nearest page at finger-down.
  int direction(int x, int origin_x, int width, uint32_t now) const {
    const int drag = x - start_x_;
    const int delta = x - origin_x;
    const int v = speed_at(now);
    if (std::abs(v) >= width * 3 / 2 && std::abs(drag) >= width / 20) {
      // A quick reversal cancels an advance, even beyond the midpoint.
      if (!delta || (v > 0) != (delta > 0)) return 0;
      return v > 0 ? 1 : -1;
    }
    if (std::abs(delta) < width / 5) return 0;
    return delta > 0 ? 1 : -1;
  }

  struct Snap {
    int duration_ms;
    int initial_control_y;
    int elapsed_ms;
  };

  Snap snap(int distance, int width, uint32_t now) const {
    const int pixels = std::abs(distance);
    const int v = speed_at(now) * (distance > 0 ? 1 : -1);
    // A short remaining distance should take only a few frames. A fast
    // release shortens a longer trip. Never extrapolate past the target.
    int duration = std::clamp(85 + pixels * 170 / width, 85, 255);
    if (v > 0) duration = std::clamp(2000 * pixels / v, 80, duration);
    // A cubic with equally spaced X control points has initial slope 3*y1.
    // The final control point and destination share Y, giving zero end speed.
    const int y1 = v > 0 ? static_cast<int>(std::min<int64_t>(
        1024, int64_t{341} * v * duration / (1000 * std::max(pixels, 1)))) : 0;
    // The release sample has no coordinates. Advance the curve by at most
    // one display period since the last movement, including its first draw.
    const int lead = v > 0 ? static_cast<int>(std::min<uint32_t>(now - last_ms_, 16)) : 0;
    return {duration, y1, lead};
  }

 private:
  static constexpr uint32_t kHoldMs = 100;
  int speed_at(uint32_t now) const {
    const uint32_t age = now - last_ms_;
    if (age >= kHoldMs) return 0;
    if (age <= 50) return speed_;
    return speed_ * static_cast<int>(kHoldMs - age) / 50;
  }
  int start_x_ = 0, last_x_ = 0, speed_ = 0;
  uint32_t last_ms_ = 0;
};

}  // namespace printsphere
