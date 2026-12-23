#include "printsphere/application.hpp"

#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef PRINTSPHERE_DEBUG_BUILD
#include "printsphere/debug_log_buffer.hpp"
#endif

namespace {

constexpr uint32_t kApplicationTaskStackBytes = 12288;
constexpr UBaseType_t kApplicationTaskPriority = 5;
#if defined(PRINTSPHERE_AMOLED_SPI_CORE)
// The application task sends display brightness and rotation commands.
constexpr BaseType_t kApplicationTaskCore = PRINTSPHERE_AMOLED_SPI_CORE;
#else
constexpr BaseType_t kApplicationTaskCore = tskNO_AFFINITY;
#endif

void application_task(void*) {
  static printsphere::Application app;
  app.run();
  vTaskDelete(nullptr);
}

}  // namespace

extern "C" void app_main(void) {
#ifdef PRINTSPHERE_DEBUG_BUILD
  printsphere::debug_log_init();
#endif
  const BaseType_t created =
      xTaskCreatePinnedToCore(application_task, "printsphere_app",
                             kApplicationTaskStackBytes, nullptr,
                             kApplicationTaskPriority, nullptr, kApplicationTaskCore);
  ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
