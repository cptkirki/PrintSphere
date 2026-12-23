#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace printsphere::improv {

inline constexpr char kHeader[] = "IMPROV";
inline constexpr size_t kVersionOffset = sizeof(kHeader) - 1;
inline constexpr size_t kTypeOffset = kVersionOffset + 1;
inline constexpr size_t kLengthOffset = kTypeOffset + 1;
inline constexpr size_t kPayloadOffset = kLengthOffset + 1;
inline constexpr uint8_t kVersion = 1;
inline constexpr uint8_t kRpc = 3;
inline constexpr size_t kMaxFrame = kPayloadOffset + 255 + 1;

inline uint8_t checksum(const uint8_t* bytes, size_t count) {
  uint8_t sum = 0;
  for (size_t i = 0; i < count; ++i) sum += bytes[i];
  return sum;
}

// The checksum covers the header, version, type, length and payload.
inline size_t encode(uint8_t* out, uint8_t type, const uint8_t* data, size_t length) {
  if (length > 255) return 0;
  std::memcpy(out, kHeader, kVersionOffset);
  out[kVersionOffset] = kVersion;
  out[kTypeOffset] = type;
  out[kLengthOffset] = static_cast<uint8_t>(length);
  if (length) std::memcpy(out + kPayloadOffset, data, length);
  const size_t end = kPayloadOffset + length;
  out[end] = checksum(out, end);
  return end + 1;
}

class Parser {
 public:
  enum class Result { kWaiting, kRpcReady, kInvalidChecksum };

  Result push(uint8_t byte) {
    if ((used_ < kVersionOffset && byte != static_cast<uint8_t>(kHeader[used_])) ||
        (used_ == kVersionOffset && byte != kVersion)) {
      used_ = 0;
      if (byte == kHeader[0]) bytes_[used_++] = byte;
      return Result::kWaiting;
    }
    bytes_[used_++] = byte;
    if (used_ < kPayloadOffset || used_ != kPayloadOffset + size() + 1) return Result::kWaiting;
    used_ = 0;
    if (bytes_[kTypeOffset] != kRpc) return Result::kWaiting;
    return checksum(bytes_.data(), kPayloadOffset + size()) == byte
        ? Result::kRpcReady : Result::kInvalidChecksum;
  }

  const uint8_t* payload() const { return bytes_.data() + kPayloadOffset; }
  size_t size() const { return bytes_[kLengthOffset]; }

 private:
  std::array<uint8_t, kMaxFrame> bytes_{};
  size_t used_ = 0;
};

}  // namespace printsphere::improv
