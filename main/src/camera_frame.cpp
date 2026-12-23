#include "printsphere/camera_frame.hpp"

#include <climits>
#include <new>
#include <string_view>

#include "esp_jpeg_dec.h"
#include "esp_jpeg_version.h"
#include "esp_log.h"

// esp_new_jpeg 1.0.2 tries internal RAM first for its aligned scratch buffers.
// The S3 scaler's 16-row strip exceeds the usual contiguous internal heap.
// Both allocation paths use jpeg_free_align and retry on the other heap.
static_assert(std::string_view(ESP_JPEG_VERION) == "1.0.2",
              "Review the JPEG allocator ABI and scale buffer before upgrading");
extern "C" void* __real_jpeg_calloc_align_inner(size_t bytes, int alignment);
extern "C" void* __wrap_jpeg_calloc_align_inner(size_t bytes, int alignment) {
  constexpr size_t strip_bytes = printsphere::CameraFrame::kWidth * 16U * 3U * sizeof(uint16_t);
  if (bytes == strip_bytes && alignment == alignof(printsphere::CameraFrame)) {
    return jpeg_calloc_align(bytes, alignment);
  }
  return __real_jpeg_calloc_align_inner(bytes, alignment);
}

namespace printsphere {

CameraFramePtr decode_camera_frame(uint8_t* jpeg, size_t length) {
  constexpr char kTag[] = "printsphere.camera";
  if (!jpeg || !length || length > INT_MAX) return {};

  jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
  config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
  config.scale.width = CameraFrame::kWidth;
  config.scale.height = CameraFrame::kHeight;

  jpeg_dec_handle_t handle = nullptr;
  if (jpeg_dec_open(&config, &handle) != JPEG_ERR_OK || !handle) {
    ESP_LOGW(kTag, "JPEG decoder open failed");
    return {};
  }
  std::unique_ptr<void, decltype(&jpeg_dec_close)> decoder(handle, jpeg_dec_close);
  jpeg_dec_io_t io{};
  io.inbuf = jpeg;
  io.inbuf_len = static_cast<int>(length);
  jpeg_dec_header_info_t header{};
  if (jpeg_dec_parse_header(handle, &io, &header) != JPEG_ERR_OK) {
    ESP_LOGW(kTag, "JPEG header parse failed");
    return {};
  }
  int bytes = 0;
  if (jpeg_dec_get_outbuf_len(handle, &bytes) != JPEG_ERR_OK ||
      bytes != static_cast<int>(CameraFrame::kBytes)) {
    ESP_LOGW(kTag, "Unexpected JPEG output size: %d", bytes);
    return {};
  }
  void* storage = jpeg_calloc_align(sizeof(CameraFrame), alignof(CameraFrame));
  if (!storage) {
    ESP_LOGW(kTag, "JPEG aligned buffer allocation failed");
    return {};
  }
  // Start the object's lifetime in the codec buffer. Published frames stay
  // immutable until the last snapshot or LVGL descriptor releases them.
  std::shared_ptr<CameraFrame> frame(new (storage) CameraFrame, jpeg_free_align);
  io.outbuf = frame->pixels;
  if (jpeg_dec_process(handle, &io) != JPEG_ERR_OK) {
    ESP_LOGW(kTag, "JPEG decode failed");
    return {};
  }
  return frame;
}

}  // namespace printsphere
