#include "printsphere/printer_report.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string_view>

#include "cJSON.h"
#include "printsphere/bambu_status.hpp"
#include "printsphere/error_lookup.hpp"
#include "printsphere/status_resolver.hpp"
#include "printsphere/utf8.hpp"

namespace printsphere {
namespace {

using Keys = std::initializer_list<const char*>;
using Lifecycle = PrintLifecycleState;

const cJSON* field(const cJSON* object, const char* key, bool ignore_case = false) {
  return ignore_case ? cJSON_GetObjectItem(object, key) : cJSON_GetObjectItemCaseSensitive(object, key);
}

std::string text_field(const cJSON* object, Keys keys) {
  for (const char* key : keys) {
    const auto* item = field(object, key);
    if (cJSON_IsString(item) && item->valuestring && *item->valuestring) {
      return item->valuestring;
    }
  }
  return {};
}

std::optional<double> number(const cJSON* object, Keys keys, double upper, bool integer = true,
                             bool ignore_case = false) {
  for (const char* key : keys) {
    const auto* item = field(object, key, ignore_case);
    double value;
    if (cJSON_IsNumber(item)) {
      value = item->valuedouble;
    } else if (cJSON_IsString(item) && item->valuestring) {
      char* end = nullptr;
      value = std::strtod(item->valuestring, &end);
      if (end == item->valuestring || *end) continue;
    } else {
      continue;
    }
    if (!std::isfinite(value) || value < 0 || value > upper) continue;
    if (!integer || value == std::floor(value)) return value;
  }
  return {};
}

// MQTT reports use either integer values, zero-padded hex words or 0x-prefixed
// strings. Decode the two HMS words separately to retain all 64 bits.
std::optional<uint64_t> unsigned_code(const cJSON* item) {
  if (cJSON_IsNumber(item)) {
    const double n = item->valuedouble;
    if (n >= 0 && n <= 9007199254740991.0 && std::floor(n) == n) return static_cast<uint64_t>(n);
    return {};
  }
  if (!cJSON_IsString(item) || !item->valuestring) return {};
  std::string_view text(item->valuestring);
  const bool hex = text.substr(0, 2) == "0x" || text.substr(0, 2) == "0X";
  if (hex) text.remove_prefix(2);
  const int base = hex || text.size() == 8 || text.size() == 16 ? 16 : 10;
  uint64_t value = 0;
  const auto* end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, value, base);
  if (result.ec != std::errc{} || result.ptr != end) return {};
  return value;
}

std::optional<uint64_t> code_field(const cJSON* object, Keys keys) {
  for (const char* key : keys) {
    if (auto code = unsigned_code(field(object, key))) return code;
  }
  return {};
}

std::optional<uint64_t> hms_code(const cJSON* item) {
  if (!cJSON_IsObject(item)) {
    if (auto code = unsigned_code(item); code && *code > UINT32_MAX) return code;
    return {};
  }
  const auto full = code_field(item, {"ecode", "hms_code", "hmsCode", "full_code", "fullCode"});
  if (full && *full > UINT32_MAX) return full;
  const auto code = code_field(item, {"code", "err_code", "errCode", "alarm_code", "alarmCode"});
  if (!code || *code > UINT32_MAX) return code;
  auto attr = code_field(item, {"attr", "hms_attr", "hmsAttr"});
  if (attr && *attr <= UINT32_MAX) return (*attr << 32U) | *code;
  return {};
}

std::optional<HmsReport> parse_hms_alerts(const cJSON* item);

std::optional<HmsReport> hms_fields(const cJSON* data, bool ignore_case = false) {
  for (auto object : {data, field(data, "device")}) {
    if (!cJSON_IsObject(object)) continue;
    for (auto key : {"hms", "hms_list", "hmsList", "hms_errors", "hmsErrors", "hms_alerts", "hmsAlerts"}) {
      if (auto hms = parse_hms_alerts(field(object, key, ignore_case))) return hms;
    }
    if (auto count = number(object, {"hms_count", "hmsCount", "hms_alert_count", "hmsAlertCount"},
                            UINT16_MAX, true, ignore_case)) {
      return HmsReport{static_cast<uint16_t>(*count), {}};
    }
  }
  return {};
}

std::string job_identifier(const cJSON* print) {
  for (const char* key : {"subtask_id", "subtaskId", "task_id", "taskId"}) {
    const auto* id = field(print, key);
    if (cJSON_IsString(id) && id->valuestring && *id->valuestring &&
        std::strcmp(id->valuestring, "0") != 0 && std::strlen(id->valuestring) <= 64) {
      return id->valuestring;
    }
    if (cJSON_IsNumber(id) && id->valuedouble > 0 && id->valuedouble <= 9007199254740991.0 &&
        std::floor(id->valuedouble) == id->valuedouble) {
      return std::to_string(static_cast<uint64_t>(id->valuedouble));
    }
  }
  return {};
}

std::string job_name(std::string name) {
  const auto slash = name.find_last_of("/\\");
  if (slash != std::string::npos) name.erase(0, slash + 1);
  for (const char* suffix : {".gcode.3mf", ".3mf", ".gcode"}) {
    const auto n = std::strlen(suffix);
    if (name.size() >= n && name.compare(name.size() - n, n, suffix) == 0) {
      name.resize(name.size() - n);
      break;
    }
  }
  return utf8_truncate_bytes(name, 95);
}

bool terminal(Lifecycle value) {
  return value == Lifecycle::kIdle || value == Lifecycle::kFinished || value == Lifecycle::kError;
}

void clear_metrics(ReportState& state) {
  state.metric_times = {};
  state.current_layer = state.total_layers = 0;
  state.progress_percent = 0;
  state.progress_is_download_related = false;
  state.remaining_seconds = 0;
}

template <size_t N>
void write_text(std::array<char, N>& dest, const std::string& value) {
  utf8_copy_c_str(dest.data(), dest.size(), value);
}

std::string report_stage(const ReportState& state, const PrinterReport& patch, bool advanced) {
  const std::string status = state.raw_status.data();
  const std::string previous = state.raw_stage.data();
  const auto lifecycle = lifecycle_from_bambu_status(status);
  if (terminal(lifecycle)) return bambu_default_stage_label_for_status(status);

  std::string stage = patch.stage;
  if (state.ams_status_main == 1 && (stage.empty() || stage == "printing")) {
    stage = "changing_filament";
  }
  if (stage.empty() && is_filament_stage(previous)) {
    const bool seated = state.hw_switch_state == 1 && state.tray_now >= 0 &&
                        state.tray_now == state.tray_tar && state.ams_status_main != 1;
    if (!seated) stage = previous;
  }
  if (lifecycle == Lifecycle::kPaused && (stage.empty() || stage == "printing")) return "Paused";
  if (stage == "changing_filament") {
    const bool arrived = state.tray_now >= 0 && state.tray_now == state.tray_tar;
    if (state.hw_switch_state == 0) {
      return arrived || state.tray_tar == 254 ? "filament_loading" : "filament_unloading";
    }
    if (state.hw_switch_state == 1 && state.tray_now >= 0 && state.tray_tar >= 0 && !arrived) {
      return "filament_unloading";
    }
  }
  // RUNNING can describe chamber heating. Keep an explicit setup stage until
  // the printer gives a different stage or advances the actual print.
  if (stage.empty() && lifecycle == Lifecycle::kPrinting && !advanced &&
      is_post_download_handoff_stage(previous, status) && !is_filament_stage(previous)) {
    return previous;
  }
  if (!stage.empty()) return stage;
  if (patch.status.empty() && !advanced && !previous.empty() && !is_filament_stage(previous)) {
    return previous;
  }
  return bambu_default_stage_label_for_status(status);
}

void apply_alerts(ReportState& state, const PrinterReport& patch, Lifecycle previous, Lifecycle next,
                  bool new_job, bool was_filament) {
  const bool resumed = previous == Lifecycle::kPaused && next == Lifecycle::kPrinting;
  const bool ended = previous != next && (next == Lifecycle::kIdle || next == Lifecycle::kFinished);
  const bool reset = new_job || resumed || ended;
  const bool filament = is_filament_stage(state.raw_stage.data());
  if (reset || (was_filament && !filament)) state.print_error_code = 0;
  if (reset) {
    state.hms_codes.clear();
    state.hms_alert_count = 0;
  }
  if (patch.print_error) {
    // Both are user cancellation acknowledgements.
    const int code = *patch.print_error;
    state.print_error_code = code == 0x0300400C || code == 0x0500400E ? 0 : code;
  }
  if (patch.hms) {
    const auto& hms = *patch.hms;
    // A count-only patch does not identify a different alert when the count
    // is unchanged. An explicit empty list or zero clears the old codes.
    if (!hms.codes.empty() || !hms.count || hms.count != state.hms_alert_count) {
      state.hms_codes = hms.codes;
    }
    state.hms_alert_count = hms.count;
  }
  const auto status = normalize_bambu_status_token(state.raw_status.data());
  state.non_error_stop = !state.print_error_code && !state.hms_alert_count &&
      (status.find("FAIL") != std::string::npos || status.find("CANCEL") != std::string::npos);
  const auto stage = normalize_bambu_status_token(state.raw_stage.data());
  const bool pause_fault = next == Lifecycle::kPaused &&
      ((stage.rfind("PAUSED", 0) == 0 && stage != "PAUSED" && stage != "PAUSEDUSER" &&
        stage != "PAUSEDUSERGCODE") ||
       (previous == Lifecycle::kPaused && !new_job && state.has_error && !patch.print_error));
  // During a filament change a non-zero print_error is a user prompt.
  state.has_error = (next == Lifecycle::kError && !state.non_error_stop) ||
                    (state.print_error_code != 0 && !filament) || pause_fault;
  state.lifecycle = state.non_error_stop ? Lifecycle::kIdle : state.has_error ? Lifecycle::kError : next;
}

std::optional<HmsReport> parse_hms_alerts(const cJSON* item) {
  if (!item) return {};
  HmsReport hms;
  bool valid = false;
  auto append = [&](uint64_t code) {
    valid = true;
    if (!code || is_hms_suppressed(code)) return;
    if (std::find(hms.codes.begin(), hms.codes.end(), code) == hms.codes.end()) hms.codes.push_back(code);
  };
  if (auto direct = hms_code(item)) {
    append(*direct);
  } else if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
    valid = !item->child;
    for (auto* child = item->child; child; child = child->next) {
      if (auto code = hms_code(child)) append(*code);
    }
  } else if (auto count = unsigned_code(item); count && *count <= UINT16_MAX) {
    return HmsReport{static_cast<uint16_t>(*count), {}};
  }
  if (!valid) return {};
  hms.count = static_cast<uint16_t>(hms.codes.size());
  return hms;
}

void read_status(PrinterReport& report, const cJSON* data, bool preview) {
  if (report.status.empty()) {
    report.status = text_field(data, {"gcode_state", "status", "task_status", "taskStatus",
        "task_state", "taskState", "print_status", "printStatus", "state"});
  }
  if (report.stage.empty()) {
    const auto* stage = field(data, "stage");
    report.stage = text_field(data, {"current_stage", "currentStage", "stage_name", "stageName", "stage"});
    if (report.stage.empty()) report.stage = text_field(stage, {"name", "stage"});
    auto id = number(stage, {"_id"}, 255);
    if (!id) id = number(data, {"stg_cur", "stage", "current_stage", "currentStage"}, 255);
    if (id) report.stage_id = static_cast<int>(*id);
    const std::string token = normalize_bambu_status_token(report.stage);
    if (token.empty() || (!preview && token == "IDLE") || token == "STATUS" || token == "STAGE" ||
        token == "UNKNOWN" || token == "NONE" || token.find_first_not_of("0123456789") == std::string::npos) {
      report.stage = !id || report.stage_id == 255 ? "" : bambu_stage_label_from_id(report.stage_id);
    }
  }
}

void read_measurements(PrinterReport& report, const cJSON* data, bool ignore_case = false) {
  auto measurement = [&](Keys keys, double upper, bool integer = true) {
    return number(data, keys, upper, integer, ignore_case);
  };
  if (!report.progress) {
    report.progress = measurement({"mc_percent", "percent", "progress", "task_progress",
                                   "taskProgress", "print_progress", "printProgress", "printPercent"}, 100, false);
    if (!report.progress) {
      if (auto fraction = measurement({"progress_fraction"}, 1, false)) {
        report.progress = *fraction * 100;
      }
    }
  }
  if (!report.download) {
    report.download = measurement({"gcode_file_prepare_percent", "gcodeFilePreparePercent",
        "prepare_percent", "preparePercent", "gcode_prepare_percent", "gcodePreparePercent",
        "download_progress", "downloadProgress", "model_download_progress",
        "modelDownloadProgress"}, 100, false);
  }
  if (!report.current_layer) {
    report.current_layer = measurement({"layer_num", "current_layer", "currentLayer", "layer"}, UINT16_MAX);
  }
  if (!report.total_layers) {
    report.total_layers = measurement({"total_layer_num", "total_layers", "totalLayers",
                                       "layer_count", "layerCount"}, UINT16_MAX);
  }
  if (!report.remaining) {
    if (auto minutes = measurement({"mc_remaining_time", "remaining_minutes",
                                     "remainingMinutes", "remain_time"}, UINT32_MAX / 60)) {
      report.remaining = static_cast<uint32_t>(*minutes) * 60U;
    } else {
      report.remaining = measurement({"remaining_seconds", "remainingSeconds", "remaining_time",
                                       "remainingTime", "mc_left_time"}, UINT32_MAX);
    }
  }
  if (!report.hms) report.hms = hms_fields(data, ignore_case);
}

// Some older cloud tasks place measurements in nested maps or arrays.
// Only fill missing fields here. Never infer status from an unrelated child.
void read_nested_measurements(PrinterReport& report, const cJSON* node, int depth = 0) {
  if (!node || depth > 12) return;
  if (cJSON_IsObject(node)) read_measurements(report, node, true);
  for (auto* child = node->child; child; child = child->next) {
    if (cJSON_IsObject(child) || cJSON_IsArray(child)) read_nested_measurements(report, child, depth + 1);
  }
}

bool stale_preview_failure(const PrinterReport& report, const std::string& print_type) {
  if (!bambu_status_is_failed(report.status) || (report.hms && report.hms->count)) return false;
  const auto stage = normalize_bambu_status_token(report.stage);
  const auto type = normalize_bambu_status_token(print_type);
  return stage.find("IDLE") != std::string::npos || stage.find("READY") != std::string::npos ||
         type == "IDLE" || (stage.empty() && type == "CLOUD");
}

}  // namespace

PreviewCandidate parse_preview_candidate(const cJSON* task) {
  const auto* history = field(task, "print_history_info");
  if (!cJSON_IsObject(history)) history = field(task, "printHistoryInfo");
  PrinterReport report;
  std::string print_type;
  for (auto* source : {task, history, field(history, "subtask")}) {
    if (!cJSON_IsObject(source)) continue;
    read_status(report, source, true);
    read_measurements(report, source);
    if (print_type.empty()) print_type = text_field(source, {"print_type", "printType", "task_type",
                                                            "taskType", "subtask_type", "subtaskType"});
  }
  read_nested_measurements(report, task);
  const auto lifecycle = stale_preview_failure(report, print_type)
      ? Lifecycle::kIdle : lifecycle_from_bambu_status(report.status);
  const bool has_metrics = report.progress.value_or(report.download.value_or(0)) > 0 ||
                           report.remaining.value_or(0) || report.current_layer.value_or(0) ||
                           report.total_layers.value_or(0);
  return {lifecycle, has_metrics};
}

PrinterReport parse_printer_report(const cJSON* print) {
  PrinterReport report;
  for (const auto* data : {print, field(print, "print")}) {
    if (!cJSON_IsObject(data)) continue;
    read_status(report, data, false);
    read_measurements(report, data);
    if (report.job_id.empty()) report.job_id = job_identifier(data);
    if (report.job_name.empty()) report.job_name = job_name(text_field(data, {"subtask_name", "gcode_file"}));
    if (!report.print_error) {
      auto code = code_field(data, {"print_error", "printError", "print_error_code", "printErrorCode",
                                    "error_code", "errorCode"});
      if (code && *code <= UINT32_MAX) report.print_error = static_cast<int>(*code);
    }
    if (!report.ams_status_main) {
      if (auto ams = number(data, {"ams_status"}, UINT32_MAX)) {
        report.ams_status_main = (static_cast<uint32_t>(*ams) >> 8) & 255;
      }
    }
  }
  return report;
}

void apply_printer_report(ReportState& state, const PrinterReport& patch, uint64_t now_ms) {
  const auto previous = lifecycle_from_bambu_status(state.raw_status.data());
  const auto next = patch.status.empty() ? previous : lifecycle_from_bambu_status(patch.status);
  const bool was_filament = is_filament_stage(state.raw_stage.data());
  const bool ids_known = !state.job_id.empty() && !patch.job_id.empty();
  const bool changed = ids_known ? state.job_id != patch.job_id :
      (!patch.job_name.empty() && state.job_name[0] && patch.job_name != state.job_name.data());
  const bool started = terminal(previous) && (next == Lifecycle::kPreparing || next == Lifecycle::kPrinting);
  if (changed || started) {
    clear_metrics(state);
    state.job_id.clear();
    state.job_name = {};
    state.raw_stage = {};
    state.ams_status_main = -1;
  }
  if (!patch.job_id.empty()) state.job_id = patch.job_id;
  if (!patch.job_name.empty()) write_text(state.job_name, patch.job_name);
  if (patch.ams_status_main) state.ams_status_main = *patch.ams_status_main;
  if (!patch.status.empty()) write_text(state.raw_status, patch.status);
  if (!patch.has_core_status() && !patch.ams_status_main && !was_filament) {
    if (changed || patch.print_error || patch.hms) apply_alerts(state, patch, previous, next, changed, false);
    return;
  }

  const bool advanced = (patch.current_layer && *patch.current_layer > state.current_layer) ||
      (patch.progress && *patch.progress > state.progress_percent + 0.5f);
  const std::string stage = report_stage(state, patch, advanced);
  write_text(state.raw_stage, stage);
  write_text(state.stage, stage);
  apply_alerts(state, patch, previous, next, changed || started, was_filament);
  if (terminal(next)) {
    clear_metrics(state);
    if (next == Lifecycle::kFinished) {
      state.progress_percent = 100;
      state.metric_times.progress = now_ms;
    }
    return;
  }

  const bool downloading = is_download_stage(stage, state.raw_status.data());
  const bool use_download = patch.download && (downloading ||
      (next == Lifecycle::kPreparing && !is_post_download_handoff_stage(stage, state.raw_status.data())));
  if (state.progress_is_download_related && !use_download && !downloading &&
      (next == Lifecycle::kPrinting || is_post_download_handoff_stage(stage, state.raw_status.data()))) {
    state.progress_percent = 0;
    state.progress_is_download_related = false;
    state.metric_times.progress = 0;
  }
  if (use_download || patch.progress) {
    state.progress_percent = use_download ? *patch.download : *patch.progress;
    state.progress_is_download_related = use_download;
    state.metric_times.progress = now_ms;
  }
  if (patch.remaining) {
    state.remaining_seconds = *patch.remaining;
    state.metric_times.remaining = now_ms;
  }
  if (patch.current_layer) {
    state.current_layer = *patch.current_layer;
    state.metric_times.current_layer = now_ms;
  }
  if (patch.total_layers) {
    state.total_layers = *patch.total_layers;
    state.metric_times.total_layers = now_ms;
  }
}

std::string report_detail(const ReportState& state, PrinterModel model) {
  if (state.lifecycle != Lifecycle::kFinished || state.print_error_code) {
    auto detail = format_resolved_error_detail(state.print_error_code, state.hms_codes, state.hms_alert_count, model);
    if (!detail.empty()) return detail;
  }
  if (state.lifecycle == Lifecycle::kPrinting && state.job_name[0]) return state.job_name.data();
  return state.stage.data();
}

}  // namespace printsphere
