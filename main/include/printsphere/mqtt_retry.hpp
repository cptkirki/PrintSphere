#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace printsphere {

// Discovery can confirm the requested printer after MQTT has already started.
// Only a different target requires tearing down that session.
inline bool cloud_mqtt_needs_rebind(bool active, std::string_view bound,
                                    std::string_view target) {
  return active && !target.empty() && target != bound;
}

// The LAN worker alone controls this deadline. Destroying a failed client
// must not discard the spacing between successive TLS attempts.
struct LocalRetry {
  uint64_t deadline_ms = 0;
  uint32_t failures = 0;

  uint32_t fail(uint64_t now) {
    ++failures;
    const uint32_t delay = failures == 1 ? 2000U : failures == 2 ? 4000U :
                           failures <= 4 ? 8000U : failures <= 6 ? 15000U :
                           failures <= 8 ? 30000U : failures <= 10 ? 60000U :
                           failures <= 12 ? 120000U : 300000U;
    deadline_ms = now + delay;
    return delay;
  }
  uint32_t remaining(uint64_t now) const {
    return deadline_ms > now ? static_cast<uint32_t>(deadline_ms - now) : 0;
  }
};

// One S3, two MQTT workers. Reserve only the expensive connection phase,
// never a connected session. A failed handshake keeps the slot until the
// worker has freed the client's TLS allocations. No blocking in callbacks.
class MqttHandshake {
 public:
  bool acquire() {
    MqttHandshake* vacant = nullptr;
    return owner_.compare_exchange_strong(vacant, this);
  }
  bool active() const { return owner_.load() == this; }
  void release() {
    MqttHandshake* mine = this;
    owner_.compare_exchange_strong(mine, nullptr);
  }

 private:
  inline static std::atomic<MqttHandshake*> owner_{nullptr};
};

}  // namespace printsphere
