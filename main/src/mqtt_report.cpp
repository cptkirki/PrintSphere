#include "printsphere/mqtt_report.hpp"

#include <charconv>
#include <cmath>

#include "cJSON.h"
#include "printsphere/ams_report.hpp"
#include "printsphere/sensor_report.hpp"

namespace printsphere {
namespace {

uint32_t command_sequence(const cJSON* item) {
  if (cJSON_IsNumber(item)) {
    const double n = item->valuedouble;
    return n > 0 && n <= UINT32_MAX && std::floor(n) == n ? static_cast<uint32_t>(n) : 0;
  }
  if (!cJSON_IsString(item) || !item->valuestring) return 0;
  const std::string_view text(item->valuestring);
  uint32_t seq = 0;
  auto end = text.data() + text.size();
  auto result = std::from_chars(text.data(), end, seq);
  return result.ec == std::errc{} && result.ptr == end ? seq : 0;
}

}  // namespace

const cJSON* print_object(const cJSON* root) {
  auto* item = cJSON_GetObjectItemCaseSensitive(root, "print");
  if (cJSON_IsObject(item)) return item;
  auto* wrapper = cJSON_GetObjectItemCaseSensitive(root, "pushall");
  item = cJSON_GetObjectItemCaseSensitive(wrapper, "print");
  return cJSON_IsObject(item) ? item : nullptr;
}

PrinterReport apply_mqtt_report(const cJSON* root, const cJSON* print, ReportState& state,
                                uint64_t now_ms, CommandTracker& commands) {
  const auto* result = cJSON_GetObjectItemCaseSensitive(print, "result");
  if (cJSON_IsString(result) && result->valuestring && *result->valuestring) {
    const auto sequence = command_sequence(cJSON_GetObjectItemCaseSensitive(print, "sequence_id"));
    const std::string_view code(result->valuestring);
    commands.result(sequence, code == "success" || code == "ok");
  }

  auto report = parse_printer_report(print);
  if (report.has_core_status()) state.core_status_updated_ms = now_ms;
  apply_sensor_report(print, now_ms, {
      {state.nozzle_temp_c, state.nozzle_temp_updated_ms},
      {state.secondary_nozzle_temp_c, state.secondary_nozzle_temp_updated_ms},
      {state.bed_temp_c, state.bed_temp_updated_ms},
      {state.chamber_temp_c, state.chamber_temp_updated_ms},
      state.active_nozzle_index, state.chamber_light_supported,
      state.chamber_light_state_known, state.chamber_light_on});
  apply_ams_report(root, print, state.active_nozzle_index, state, state.ams);
  apply_printer_report(state, report, now_ms);
  return report;
}

}  // namespace printsphere
