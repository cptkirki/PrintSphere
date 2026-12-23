#include "printsphere/memory.hpp"

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

namespace printsphere::memory {
namespace {

constexpr char kTag[] = "printsphere.memory";
constexpr uint32_t kInternal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

// A single report can contain hundreds of nodes smaller than the normal
// malloc threshold. Keep those nodes and their keys on the same heap.
void* allocate_json(size_t bytes) {
  return heap_caps_malloc_prefer(bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                MALLOC_CAP_DEFAULT);
}

// ESP-IDF disables compiler hardware atomics with PSRAM. Use a single
// nonblocking attempt from either a task or ISR, and drop contended samples.
struct Failure {
  size_t bytes;
  uint32_t caps;
};
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
Failure pending{};

void IRAM_ATTR capture_failure(size_t bytes, uint32_t caps, const char*) {
  if (portTRY_ENTER_CRITICAL_SAFE(&mux, portMUX_TRY_LOCK) != pdPASS) return;
  if (!pending.bytes) pending = {bytes, caps};
  portEXIT_CRITICAL_SAFE(&mux);
}

}  // namespace

void initialize() {
  cJSON_Hooks hooks{allocate_json, heap_caps_free};
  cJSON_InitHooks(&hooks);
  ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback(capture_failure));
}

void log_heap(const char* tag, const char* phase) {
  ESP_LOGI(tag,
           "[RAM] %s heap: internal_free=%u internal_largest=%u internal_min=%u "
           "dma_free=%u dma_largest=%u psram_free=%u psram_largest=%u",
           phase, unsigned(heap_caps_get_free_size(kInternal)),
           unsigned(heap_caps_get_largest_free_block(kInternal)),
           unsigned(heap_caps_get_minimum_free_size(kInternal)),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_DMA)),
           unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
           unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
}

void report_allocation_failure(uint64_t now_ms) {
  // Only the application task consumes samples. Discard repeats during cooldown.
  static uint64_t next_log_ms = 0;
  if (portTRY_ENTER_CRITICAL_SAFE(&mux, portMUX_TRY_LOCK) != pdPASS) return;
  const Failure sample = pending;
  pending = {};
  portEXIT_CRITICAL_SAFE(&mux);
  if (!sample.bytes || now_ms < next_log_ms) return;
  next_log_ms = now_ms + 5000;
  ESP_LOGW(kTag, "Allocation failed: bytes=%u caps=0x%x", unsigned(sample.bytes),
           unsigned(sample.caps));
  log_heap(kTag, "After failed allocation");
}

}  // namespace printsphere::memory
