#pragma once

#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>

namespace printsphere {

class MqttFragments {
 public:
  // The consumer runs synchronously outside the lock. The data is borrowed
  // from ESP-MQTT or owned by this call, and need not be NUL-terminated.
  template <typename Event, typename Handler>
  bool receive(const Event& event, std::string_view expected, Handler consume) {
    const int total = event.total_data_len;
    const int offset = event.current_data_offset;
    const int length = event.data_len;
    const char* data = event.data;
    std::unique_ptr<char[]> complete;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (offset == 0) pending_ = {};
      // ESP-MQTT may omit the topic on all but the first fragment.
      const bool topic_ok = (offset != 0 && event.topic_len == 0) ||
                            (event.topic && event.topic_len > 0 &&
                             static_cast<size_t>(event.topic_len) == expected.size() &&
                             std::string_view(event.topic, expected.size()) == expected);
      if (!topic_ok || !data || total <= 0 || total > kMaxPayloadBytes ||
          offset < 0 || offset >= total || length <= 0 || length > total - offset ||
          (offset != 0 && (pending_.received != offset || pending_.total != total ||
                           pending_.id != event.msg_id || pending_.topic != expected))) {
        pending_ = {};
        return false;
      }

      if (length != total) {
        if (offset == 0) {
          // One allocation for a fragmented report and its original topic.
          pending_.bytes.reset(new (std::nothrow) char[total + expected.size()]);
          if (!pending_.bytes) return false;
          char* topic = pending_.bytes.get() + total;
          std::memcpy(topic, expected.data(), expected.size());
          pending_.topic = std::string_view(topic, expected.size());
          pending_.total = total;
          pending_.id = event.msg_id;
        }
        std::memcpy(pending_.bytes.get() + offset, data, length);
        pending_.received += length;
        if (pending_.received < total) return true;
        complete.swap(pending_.bytes);
        pending_ = {};
        data = complete.get();
      }
    }
    consume(data, static_cast<size_t>(total));
    return true;
  }

  void reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = {};
  }

 private:
  static constexpr int kMaxPayloadBytes = 64 * 1024;
  struct Partial {
    std::unique_ptr<char[]> bytes;
    std::string_view topic;
    int total = 0;
    int received = 0;
    int id = 0;
  };
  std::mutex mutex_;
  Partial pending_;
};

}  // namespace printsphere
