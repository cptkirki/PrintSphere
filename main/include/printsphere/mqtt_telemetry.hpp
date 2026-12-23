#pragma once

#include <atomic>
#include <cstdint>

namespace printsphere {

// Lightweight reconnect-storm telemetry exported by the MQTT clients
// (PrinterClient / BambuCloudClient) for the setup-portal status page.
// Populated from the MQTT event handler and read from arbitrary tasks; all
// fields are snapshots of `std::atomic<>` counters so values may be slightly
// inconsistent with each other but never torn.
struct MqttTelemetry {
  uint32_t consecutive_failures = 0;  // resets on every MQTT_EVENT_CONNECTED
  uint32_t total_failures = 0;        // since boot
  uint32_t total_successes = 0;       // since boot
  uint64_t last_attempt_ms = 0;       // BEFORE_CONNECT seen
  uint64_t last_success_ms = 0;       // CONNECTED fired
  uint64_t last_failure_ms = 0;       // ERROR / DISCONNECTED fired
  uint32_t current_backoff_ms = 0;    // 0 when no rebuild is pending
  uint32_t connect_attempts = 0;
  uint32_t last_connect_ms = 0;
  uint32_t retry_in_ms = 0;
  uint32_t connect_internal_free_bytes = 0;
  uint32_t connect_internal_largest_bytes = 0;
  bool connected = false;             // current MQTT_CONNECTED state
};

class MqttAttempt {
 public:
  void begin(uint64_t now, uint32_t free_bytes, uint32_t largest) {
    started_ = now;
    ++attempts_;
    free_ = free_bytes;
    largest_ = largest;
    connecting_ = true;
  }
  uint64_t started_ms() const { return started_.load(); }
  void finish(uint64_t now) {
    if (connecting_.exchange(false)) elapsed_ = static_cast<uint32_t>(now - started_.load());
  }
  void report(MqttTelemetry& t, uint64_t now, uint64_t deadline) const {
    t.connect_attempts = attempts_.load();
    t.last_attempt_ms = started_.load();
    t.last_connect_ms = elapsed_.load();
    t.connect_internal_free_bytes = free_.load();
    t.connect_internal_largest_bytes = largest_.load();
    t.retry_in_ms = deadline > now ? static_cast<uint32_t>(deadline - now) : 0;
  }

 private:
  std::atomic<uint64_t> started_{0};
  std::atomic<uint32_t> attempts_{0}, elapsed_{0}, free_{0}, largest_{0};
  std::atomic<bool> connecting_{false};
};

}  // namespace printsphere
