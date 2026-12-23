#pragma once

#include <cstdint>
#include <mutex>

#include "esp_err.h"

namespace printsphere {

struct PowerSnapshot {
  bool available = false;
  bool battery_present = false;
  uint8_t battery_percent = 0;
  bool battery_percent_known = false;
  void set_percent(int value) {
    battery_percent_known = value >= 0 && value <= 100;
    battery_percent = battery_percent_known ? static_cast<uint8_t>(value) : 0;
  }
  bool charging = false;
  bool usb_present = false;
  float temperature_c = 0.0f;
};

class PmuManager {
 public:
  esp_err_t initialize();
  // The application owns the sensor and its debounce history.
  PowerSnapshot sample() {
    const auto value = read_hardware();
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_ = value;
  }
  PowerSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_;
  }
  bool is_ready() const { return initialized_; }

 private:
  PowerSnapshot read_hardware() const;
  mutable std::mutex mutex_;
  PowerSnapshot latest_{};
  bool initialized_ = false;
};

}  // namespace printsphere
