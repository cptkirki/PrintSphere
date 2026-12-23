#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace printsphere {

// RGB565 little-endian. The decoder writes directly into the storage LVGL reads.
struct alignas(16) CameraFrame {
  static constexpr uint16_t kWidth = 400;
  static constexpr uint16_t kHeight = 224;
  static constexpr size_t kBytes = kWidth * kHeight * sizeof(uint16_t);
  uint8_t pixels[kBytes];
};
static_assert(sizeof(CameraFrame) == CameraFrame::kBytes);

using CameraFramePtr = std::shared_ptr<const CameraFrame>;
CameraFramePtr decode_camera_frame(uint8_t* jpeg, size_t length);

}  // namespace printsphere
