#include "printsphere/sensor_report.hpp"

#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <string_view>

#include "cJSON.h"
#include "printsphere/bambu_protocol.hpp"

namespace printsphere {
namespace {

const cJSON* field(const cJSON* object, const char* key) {
  return cJSON_GetObjectItemCaseSensitive(object, key);
}

std::optional<double> number(const cJSON* item) {
  double value;
  if (cJSON_IsNumber(item)) {
    value = item->valuedouble;
  } else if (cJSON_IsString(item) && item->valuestring) {
    char* end = nullptr;
    value = std::strtod(item->valuestring, &end);
    if (end == item->valuestring || *end != '\0') return {};
  } else {
    return {};
  }
  if (!std::isfinite(value) || value > UINT32_MAX) return {};
  return value;
}

using Sample = std::optional<float>;

Sample temperature(const cJSON* source, std::initializer_list<const char*> names) {
  if (!source) return {};
  for (const char* key : names) {
    const auto value = number(field(source, key));
    if (!value || *value <= -999) continue;
    if (*value <= UINT16_MAX) return static_cast<float>(*value);
    // V2 packs target and current temperature into one unsigned word.
    if (std::trunc(*value) == *value) return static_cast<uint32_t>(*value) & UINT16_MAX;
  }
  return {};
}

Sample device_temperature(const cJSON* device, const char* name) {
  const auto sample = temperature(field(field(device, name), "info"), {"temp"});
  return sample && *sample >= 0 ? sample : Sample{};
}

void update_nozzle_index(const cJSON* extruder, SensorFields fields) {
  const auto state = number(field(extruder, "state"));
  if (!state || *state < 0 || std::trunc(*state) != *state) return;
  const uint32_t bits = static_cast<uint32_t>(*state);
  const int count = bits & 0xF;
  const int index = (bits >> 4) & 0xF;  // H2D right = 0, left = 1.
  if (count < 2 || index >= count || index == fields.active_nozzle_index) return;
  if (fields.active_nozzle_index >= 0) {
    fields.nozzle.updated_ms = 0;
    fields.secondary_nozzle.updated_ms = 0;
  }
  fields.active_nozzle_index = index;
}

bool apply_lights(const cJSON* print, SensorFields fields) {
  const auto* lights = field(print, "lights_report");
  if (!cJSON_IsArray(lights)) return false;
  bool seen = false;
  bool any_on = false;
  const cJSON* item = nullptr;
  cJSON_ArrayForEach(item, lights) {
    const char* node = cJSON_GetStringValue(field(item, "node"));
    const char* mode = cJSON_GetStringValue(field(item, "mode"));
    if (!node || !mode) continue;
    const std::string_view name(node);
    const std::string_view status(mode);
    if (name != "chamber_light" && name != "chamber_light2") continue;
    if (status != "on" && status != "off") continue;
    seen = true;
    any_on |= status == "on";
  }
  if (seen) {
    fields.chamber_light_supported = true;
    fields.chamber_light_state_known = true;
    fields.chamber_light_on = any_on;
  }
  return seen;
}

void store(TemperatureField field, Sample value, uint64_t sample_ms) {
  if (!value) return;
  field.celsius = *value;
  field.updated_ms = sample_ms;
}

}  // namespace

bool apply_sensor_report(const cJSON* print, uint64_t sample_ms, SensorFields fields) {
  const auto* nested = field(print, "print");
  const auto* device = field(print, "device");
  const auto* nested_device = field(nested, "device");
  // Resolve the tool before assigning a sparse temperature delta or reading
  // the AMS slot. Reports without a tool change keep the previous index.
  update_nozzle_index(field(device, "extruder"), fields);
  update_nozzle_index(field(nested_device, "extruder"), fields);

  Sample bed, chamber;
  bool active = false;
  bool secondary = false;
  for (const auto* source : {print, nested}) {
    if (!source) continue;
    const auto* dev = field(source, "device");
    if (auto direct = temperature(source, {"nozzle_temper", "nozzle_temp"})) {
      fields.nozzle.celsius = *direct;
      active = true;
    }
    // Prefer indexed V2 readings to the legacy active-nozzle field.
    for (const char* group : {"nozzle", "extruder"}) {
      const auto* array = field(field(dev, group), "info");
      if (cJSON_IsArray(array)) {
        merge_nozzle_temperature_patch(array, fields.active_nozzle_index,
            &fields.nozzle.celsius, &active, &fields.secondary_nozzle.celsius, &secondary);
      }
    }
    if (!bed) bed = device_temperature(dev, "bed");
    if (!bed) bed = temperature(dev, {"bed_temp"});
    if (!bed) bed = temperature(source, {"bed_temper", "bed_temp"});
    if (!chamber) chamber = device_temperature(dev, "ctc");
    if (!chamber) chamber = device_temperature(dev, "chamber");
    if (!chamber) chamber = temperature(source, {"chamber_temper", "chamber_temp"});
  }
  if (active) {
    fields.nozzle.updated_ms = sample_ms;
  } else {
    store(fields.nozzle, temperature(print, {"nozzle_temperature", "nozzleTemperature",
        "hotend_temp", "hotend_temperature", "hotendTemperature"}), sample_ms);
  }
  if (secondary) {
    fields.secondary_nozzle.updated_ms = sample_ms;
  } else {
    store(fields.secondary_nozzle, temperature(print, {
        "secondary_nozzle_temper", "secondary_nozzle_temp", "secondary_nozzle_temperature",
        "secondaryNozzleTemperature", "right_nozzle_temper", "right_nozzle_temp",
        "right_nozzle_temperature", "rightNozzleTemperature", "second_nozzle_temper",
        "second_nozzle_temp", "tool1_nozzle_temper", "tool1_nozzle_temp"}), sample_ms);
  }
  if (!bed) bed = temperature(device, {"bed_temper", "bed_temperature", "hotbed_temper",
      "hotbed_temp", "hotbed_temperature", "hotbedTemperature"});
  if (!chamber) chamber = temperature(device, {"chamber_temper", "chamber_temp",
      "chamber_temperature", "chamberTemperature", "ctc_temperature", "ctcTemperature"});
  store(fields.bed, bed, sample_ms);
  store(fields.chamber, chamber, sample_ms);
  return apply_lights(print, fields);
}

}  // namespace printsphere
