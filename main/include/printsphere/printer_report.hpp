#pragma once

#include <optional>
#include "printsphere/printer_state.hpp"

struct cJSON;

namespace printsphere {

struct HmsReport {
  uint16_t count = 0;
  std::vector<uint64_t> codes;
};

// Both MQTT transports deliver sparse reports. Only validated, present fields
// may replace prior measurements or refresh a source's last core report time.
struct PrinterReport {
  std::string status;
  std::string stage;
  std::string job_id;
  std::string job_name;
  int stage_id = -1;
  std::optional<float> progress;
  std::optional<float> download;
  std::optional<uint16_t> current_layer;
  std::optional<uint16_t> total_layers;
  std::optional<uint32_t> remaining;
  std::optional<int> ams_status_main;
  std::optional<int> print_error;
  std::optional<HmsReport> hms;

  bool has_status() const { return !status.empty() || !stage.empty(); }
  bool has_core_status() const {
    return has_status() || progress || download || current_layer || total_layers || remaining;
  }
};

// Common base for local and Cloud live state. Each transport retains just
// one copy of the active job and its measurements.
struct ReportState {
  int active_nozzle_index = -1;
  std::shared_ptr<AmsSnapshot> ams;
  float nozzle_temp_c = 0.0f;
  uint64_t nozzle_temp_updated_ms = 0;
  uint64_t bed_temp_updated_ms = 0;
  uint64_t chamber_temp_updated_ms = 0;
  uint64_t secondary_nozzle_temp_updated_ms = 0;
  uint64_t core_status_updated_ms = 0;
  float bed_temp_c = 0.0f;
  float chamber_temp_c = 0.0f;
  float secondary_nozzle_temp_c = 0.0f;
  bool chamber_light_supported = false;
  bool chamber_light_state_known = false;
  bool chamber_light_on = false;
  PrintLifecycleState lifecycle = PrintLifecycleState::kUnknown;
  std::array<char, 16> raw_status{};
  std::array<char, 32> raw_stage{};
  std::array<char, 32> stage{};
  std::array<char, 96> job_name{};
  std::string job_id;
  MetricTimestamps metric_times{};
  float progress_percent = 0;
  bool progress_is_download_related = false;
  uint32_t remaining_seconds = 0;
  uint16_t current_layer = 0;
  uint16_t total_layers = 0;
  int print_error_code = 0;
  std::vector<uint64_t> hms_codes;
  uint16_t hms_alert_count = 0;
  bool has_error = false;
  bool non_error_stop = false;
  int hw_switch_state = -1;
  int tray_now = -1;
  int tray_tar = -1;
  int ams_status_main = -1;
};

// REST history can rank preview candidates, never overwrite live telemetry.
struct PreviewCandidate {
  PrintLifecycleState lifecycle;
  bool has_metrics;
};

PreviewCandidate parse_preview_candidate(const cJSON* task);
PrinterReport parse_printer_report(const cJSON* print);
void apply_printer_report(ReportState& state, const PrinterReport& report, uint64_t now_ms);
std::string report_detail(const ReportState& state, PrinterModel model);

}  // namespace printsphere
