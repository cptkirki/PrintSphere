#pragma once

#include <cstdint>

struct cJSON;

namespace printsphere {

// LAN and Cloud retain their own last samples. Bind each value to its timestamp
// so a sparse report can only refresh the measurements it actually supplies.
struct TemperatureField {
  float& celsius;
  uint64_t& updated_ms;
};

struct SensorFields {
  TemperatureField nozzle;
  TemperatureField secondary_nozzle;
  TemperatureField bed;
  TemperatureField chamber;
  int& active_nozzle_index;
  bool& chamber_light_supported;
  bool& chamber_light_state_known;
  bool& chamber_light_on;
};

// Returns true when the report confirms a chamber light state.
bool apply_sensor_report(const cJSON* print, uint64_t sample_ms, SensorFields fields);

}  // namespace printsphere
