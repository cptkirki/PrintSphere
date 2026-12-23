#pragma once

#include "printsphere/printer_state.hpp"

namespace printsphere {

enum class CloudSetupStage : uint8_t {
  kIdle,
  kLoggingIn,
  kEmailCodeRequired,
  kTfaRequired,
  kCodeSubmitted,
  kBindingPrinter,
  kConnectingMqtt,
  kConnected,
  kFailed,
};

const char* to_string(CloudSetupStage stage);

struct BambuCloudSnapshot {
  bool command_pending = false;
  std::string command_detail;
  int http_status = 0;
  std::string http_failure;
  uint32_t operation_id = 0;
  bool configured = false;
  bool connected = false;
  bool session_connected = false;
  bool printer_online = false;
  uint64_t last_update_ms = 0;
  PrinterModel model = PrinterModel::kUnknown;
  SourceCapabilities capabilities{};
  CloudSetupStage setup_stage = CloudSetupStage::kIdle;
  std::string detail = "Cloud login not configured";
  bool has_preview_url = false;
  std::shared_ptr<std::vector<uint8_t>> preview_blob;
  std::string preview_title;
  std::string resolved_serial;
  std::string job_id;
  std::string job_name;
  MetricTimestamps metric_times{};
  std::string raw_status;
  std::string raw_stage;
  std::string stage;
  float progress_percent = 0.0f;
  bool progress_is_download_related = false;
  float nozzle_temp_c = 0.0f;
  uint64_t nozzle_temp_last_update_ms = 0;
  float bed_temp_c = 0.0f;
  uint64_t bed_temp_last_update_ms = 0;
  float chamber_temp_c = 0.0f;
  uint64_t chamber_temp_last_update_ms = 0;
  float secondary_nozzle_temp_c = 0.0f;
  uint64_t secondary_nozzle_temp_last_update_ms = 0;
  int active_nozzle_index = -1;  // -1 = single nozzle, 0 = right, 1 = left (H2D)
  bool chamber_light_supported = false;
  bool chamber_light_state_known = false;
  bool chamber_light_on = false;
  bool non_error_stop = false;
  uint32_t remaining_seconds = 0;
  uint16_t current_layer = 0;
  uint16_t total_layers = 0;
  // Slicer estimates from the most recent task descriptor; 0 when unknown.
  float estimated_filament_weight_g = 0.0f;
  float estimated_filament_length_mm = 0.0f;
  int print_error_code = 0;
  int hw_switch_state = -1;
  int tray_now = -1;
  int tray_tar = -1;
  int ams_status_main = -1;
  std::shared_ptr<const AmsSnapshot> ams;
  std::vector<uint64_t> hms_codes;
  uint16_t hms_alert_count = 0;
  uint64_t live_data_last_update_ms = 0;
  PrintLifecycleState lifecycle = PrintLifecycleState::kUnknown;
  bool has_error = false;
  bool verification_required = false;
  bool tfa_required = false;
};

}  // namespace printsphere
