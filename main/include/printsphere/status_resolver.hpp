#pragma once

#include <string>

#include "printsphere/cloud_snapshot.hpp"
#include "printsphere/config_store.hpp"
#include "printsphere/printer_state.hpp"

namespace printsphere {

// Shared stage classification helpers.  Accept any case (lowercased internally).
bool is_download_stage(const std::string& stage, const std::string& status);
bool is_filament_stage(const std::string& stage);
bool is_post_download_handoff_stage(const std::string& stage, const std::string& status);

void resolve_ui_state(PrinterSnapshot& snapshot);

bool local_status_fresh(const PrinterSnapshot& snapshot, uint64_t now_ms);
bool local_can_supply_status(const PrinterSnapshot& snapshot, uint64_t now_ms);

// Owned by Application. Never retain camera, thumbnail or AMS buffers here.
struct StatusHistory {
  std::string serial;
  std::string job_id;
  std::string job_name;
  MetricTimestamps times{};
  float progress = 0;
  uint32_t remaining = 0;
  uint16_t current_layer = 0;
  uint16_t total_layers = 0;
};

// Own the two snapshots for one application iteration. Filter them before
// routing cameras, commands or metrics, including late reports after a switch.
struct StatusInputs {
  PrinterSnapshot local;
  BambuCloudSnapshot cloud;
  bool local_enabled;
  SourceMode mode;
  std::string serial;

  StatusInputs(PrinterSnapshot local, BambuCloudSnapshot cloud, bool local_enabled,
               SourceMode mode, const std::string& serial);
};

PrinterSnapshot merge_status_sources(const StatusInputs& sources, uint64_t now_ms,
                                     bool wifi_connected, const std::string& wifi_ip,
                                     StatusHistory& history);

}  // namespace printsphere
