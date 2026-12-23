#pragma once

#include "printsphere/command_tracker.hpp"
#include "printsphere/printer_report.hpp"

namespace printsphere {

// Both topics carry either a direct print object or a pushall envelope.
const cJSON* print_object(const cJSON* root);

// One ordered update of one source's state. Sensor selection must precede
// AMS resolution, which in turn supplies the lifecycle's filament signals.
PrinterReport apply_mqtt_report(const cJSON* root, const cJSON* print, ReportState& state,
                                uint64_t now_ms, CommandTracker& commands);

}  // namespace printsphere
