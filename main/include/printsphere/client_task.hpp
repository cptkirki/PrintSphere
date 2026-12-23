#pragma once

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

namespace printsphere {

// These workers live until reboot. The cloud worker writes NVS, so its
// stack must remain accessible during flash operations. On this S3 build
// PSRAM XIP keeps the cache enabled. The TCB stays in internal memory.
inline esp_err_t start_client_task(TaskFunction_t entry, const char* name, unsigned stack_bytes,
                                   void* context, UBaseType_t priority, TaskHandle_t& handle) {
  if (handle) return ESP_OK;

  constexpr auto internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  constexpr auto external = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  constexpr unsigned attempts = 3;
  for (unsigned attempt = 1; attempt <= attempts; ++attempt) {
    ESP_LOGI("printsphere.app",
             "Starting %s: stack=%u internal_free=%u internal_largest=%u psram_largest=%u",
             name, stack_bytes, static_cast<unsigned>(heap_caps_get_free_size(internal)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(internal)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(external)));
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && \
    CONFIG_SPIRAM_XIP_FROM_PSRAM && CONFIG_SPIRAM_FETCH_INSTRUCTIONS && CONFIG_SPIRAM_RODATA
    if (xTaskCreateWithCaps(entry, name, stack_bytes, context, priority, &handle, external) == pdPASS) {
      ESP_LOGI("printsphere.app", "%s started with PSRAM stack", name);
      return ESP_OK;
    }
    ESP_LOGW("printsphere.app", "%s PSRAM stack unavailable, trying internal RAM", name);
#endif
    if (xTaskCreate(entry, name, stack_bytes, context, priority, &handle) == pdPASS) {
      ESP_LOGI("printsphere.app", "%s started with internal stack", name);
      return ESP_OK;
    }
    // Let temporary Wi-Fi/bootstrap allocations drain, without accepting
    // a pending OTA image if a required worker still cannot be created.
    ESP_LOGE("printsphere.app", "%s task allocation failed (%u/%u)", name, attempt, attempts);
    if (attempt < attempts) vTaskDelay(pdMS_TO_TICKS(250));
  }
  return ESP_ERR_NO_MEM;
}

}  // namespace printsphere
