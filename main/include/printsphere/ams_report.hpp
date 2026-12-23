#pragma once

#include "printsphere/printer_report.hpp"

namespace printsphere {

// Apply after the sensor report has identified the current extruder.
// Readers can keep their previous snapshot while a sparse update is merged.
void apply_ams_report(const cJSON* root, const cJSON* print, int active_nozzle,
                      ReportState& state, std::shared_ptr<AmsSnapshot>& snapshot);

}  // namespace printsphere
