#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "esp_err.h"
#include "printsphere/web_escape.hpp"

namespace printsphere::portal {

// Keep markup out of a growing heap string. Each send consumes the chunk
// synchronously. An interrupted page must not be reported as a complete one.
template<class Send>
class ChunkedPage {
 public:
  ChunkedPage(Send send, char* buffer, size_t capacity)
      : send_(send), buffer_(buffer), capacity_(capacity) {}

  void operator+=(std::string_view text) { append(text.data(), text.size()); }

  void append(const char* data, size_t size) {
    while (size && status_ == ESP_OK) {
      const auto count = std::min(capacity_ - used_, size);
      std::memcpy(buffer_ + used_, data, count);
      used_ += count;
      data += count;
      size -= count;
      if (used_ == capacity_) flush();
    }
  }

  esp_err_t finish() {
    if (used_ && status_ == ESP_OK) flush();
    return status_ == ESP_OK ? send_(nullptr, 0) : status_;
  }

 private:
  void flush() {
    status_ = send_(buffer_, used_);
    used_ = 0;
  }
  Send send_;
  char* buffer_;
  size_t capacity_;
  size_t used_ = 0;
  esp_err_t status_ = ESP_OK;
};

enum class OtaUrlState { kIdle, kDownloading, kDone, kRestartRequired, kFailed };

inline const char* ota_state_name(OtaUrlState state) {
  switch (state) {
    case OtaUrlState::kIdle: return "idle";
    case OtaUrlState::kDownloading: return "downloading";
    case OtaUrlState::kDone: return "done";
    case OtaUrlState::kRestartRequired: return "restart_required";
    case OtaUrlState::kFailed: return "failed";
  }
  return "failed";
}

inline std::string ota_status_json(OtaUrlState state, int progress, const std::string& error) {
  return std::string("{\"state\":\"") + ota_state_name(state) +
         "\",\"progress\":" + std::to_string(progress) + ",\"error\":\"" + json_escape(error) + "\"}";
}

inline constexpr char kSessionCookieName[] = "printsphere_portal_session";
inline std::string session_cookie_header(const std::string& token, uint32_t max_age_s) {
  return std::string(kSessionCookieName) + "=" + token + "; Max-Age=" +
         std::to_string(max_age_s) + "; HttpOnly; SameSite=Strict; Path=/";
}

// The HTTP server borrows the header value until send() returns.
template<class SetCookie, class Send>
esp_err_t send_session_extension(const std::string& token, uint32_t remaining_s,
                                 SetCookie set_cookie, Send send) {
  std::string cookie;
  if (!token.empty()) {
    cookie = session_cookie_header(token, remaining_s);
    const auto err = set_cookie(cookie.c_str());
    if (err != ESP_OK) return err;
  }
  return send("{\"status\":\"ok\",\"remaining_s\":" + std::to_string(remaining_s) + "}");
}

}  // namespace printsphere::portal
