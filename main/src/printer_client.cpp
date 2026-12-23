#include "printsphere/utf8.hpp"
#include "printsphere/printer_client.hpp"
#include "printsphere/client_task.hpp"
#include "printsphere/memory.hpp"
#include "printsphere/mqtt_command.hpp"
#include "printsphere/mqtt_report.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <inttypes.h>
#include <utility>

#include "cJSON.h"
#include "printsphere/bambu_status.hpp"
#include "printsphere/bambu_tls.hpp"
#include "printsphere/time_sync.hpp"
#include "printsphere/error_lookup.hpp"
#include "printsphere/status_resolver.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"

namespace printsphere {

namespace {

constexpr char kTag[] = "printsphere.printer";

constexpr char kGetVersion[] = "{\"info\":{\"sequence_id\":\"0\",\"command\":\"get_version\"}}";
constexpr char kPushAll[] = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}";
constexpr char kStartPush[] = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"start\"}}";
constexpr uint32_t kDelayedPushallMs = 3000;
constexpr uint32_t kInitialSyncTimeoutMs = 12000;
// Periodic full-status re-sync while a job is live. Diff-based local reports
// can silently drop fields (stg_cur, layer_num) on some firmwares, leaving
// stale values latched. A pushall is one small MQTT publish (no TLS setup);
// the response is a full status document that re-syncs everything.
constexpr uint32_t kPeriodicPushallMs = 60000;
// Watchdog timing: with keepalive=20s, a stalled LAN session is detected within
// ~40s of silence. If the printer goes quiet despite a live TCP session we first
// poke it with a start-push request (matches ha-bambulab's watchdog behaviour);
// only if it still stays silent do we force a reconnect.
constexpr uint32_t kNoDataProbeMs = 30000;
constexpr uint32_t kNoDataReconnectMs = 15000;
constexpr uint32_t kDisconnectedStallMs = 20000;

uint64_t now_ms() {
  return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

template <size_t N>
void copy_text(std::array<char, N>* target, const std::string& value) {
  if (target == nullptr) {
    return;
  }
  utf8_copy_c_str(target->data(), target->size(), value);
}

template <size_t N>
void copy_text(std::array<char, N>* target, const char* value) {
  if (target == nullptr) {
    return;
  }
  utf8_copy_c_str(target->data(), target->size(), value != nullptr ? value : "");
}

template <size_t N>
std::string text_string(const std::array<char, N>& value) {
  return value.data();
}

template <size_t N>
bool has_text(const std::array<char, N>& value) {
  return value[0] != '\0';
}

bool tick_elapsed(uint32_t start_tick, uint32_t now_tick, TickType_t duration) {
  if (start_tick == 0) {
    return false;
  }
  return static_cast<int32_t>(now_tick - start_tick) >= static_cast<int32_t>(duration);
}

void log_heap_status(const char* context) {
  memory::log_heap(kTag, context);
}

std::string make_client_id() {
  char buffer[48] = {};
  std::snprintf(buffer, sizeof(buffer), "printsphere-%08" PRIx32 "%08" PRIx32,
                esp_random(), esp_random());
  return buffer;
}

const char* connect_return_code_name(esp_mqtt_connect_return_code_t code) {
  switch (code) {
    case MQTT_CONNECTION_ACCEPTED:
      return "accepted";
    case MQTT_CONNECTION_REFUSE_PROTOCOL:
      return "wrong protocol";
    case MQTT_CONNECTION_REFUSE_ID_REJECTED:
      return "client id rejected";
    case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
      return "server unavailable";
    case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
      return "bad username";
    case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
      return "not authorized";
    default:
      return "unknown";
  }
}

const char* wifi_second_channel_name(wifi_second_chan_t second) {
  switch (second) {
    case WIFI_SECOND_CHAN_ABOVE:
      return "above";
    case WIFI_SECOND_CHAN_BELOW:
      return "below";
    case WIFI_SECOND_CHAN_NONE:
    default:
      return "none";
  }
}

const char* wifi_rssi_quality_label(int8_t rssi) {
  if (rssi >= -55) {
    return "excellent";
  }
  if (rssi >= -67) {
    return "good";
  }
  if (rssi >= -75) {
    return "fair";
  }
  if (rssi >= -82) {
    return "weak";
  }
  return "very weak";
}

const char* socket_errno_label(int err) {
  switch (err) {
    case 0:
      return "ok";
    case EINPROGRESS:
      return "in progress";
    case ETIMEDOUT:
      return "timeout";
    case ECONNREFUSED:
      return "connection refused";
    case EHOSTUNREACH:
      return "host unreachable";
    case ENETUNREACH:
      return "network unreachable";
    case ECONNRESET:
      return "connection reset";
    default:
      return "socket error";
  }
}

void log_wifi_link_diagnostics(const char* context) {
  wifi_ap_record_t ap = {};
  const esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
  if (err != ESP_OK) {
    ESP_LOGW(kTag, "%s Wi-Fi link info unavailable: %s",
             context != nullptr ? context : "MQTT", esp_err_to_name(err));
    return;
  }

  ESP_LOGW(kTag,
           "%s Wi-Fi link: rssi=%d dBm (%s) channel=%u second=%s",
           context != nullptr ? context : "MQTT", static_cast<int>(ap.rssi),
           wifi_rssi_quality_label(ap.rssi), static_cast<unsigned int>(ap.primary),
           wifi_second_channel_name(ap.second));
}

std::string json_string_local(const cJSON* object, const char* key,
                              const std::string& fallback = {}) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!cJSON_IsString(item) || item->valuestring == nullptr) {
    return fallback;
  }
  return item->valuestring;
}

const cJSON* child_object_local(const cJSON* object, const char* key) {
  if (object == nullptr || key == nullptr) {
    return nullptr;
  }
  const cJSON* child = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsObject(child) ? child : nullptr;
}

const cJSON* child_array_local(const cJSON* object, const char* key) {
  if (object == nullptr || key == nullptr) {
    return nullptr;
  }
  const cJSON* child = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsArray(child) ? child : nullptr;
}

PrinterModel detect_printer_model(const cJSON* modules, PrinterModel fallback) {
  if (!cJSON_IsArray(modules)) {
    return fallback;
  }

  const int count = cJSON_GetArraySize(modules);
  for (int i = 0; i < count; ++i) {
    const cJSON* module = cJSON_GetArrayItem(modules, i);
    if (!cJSON_IsObject(module)) {
      continue;
    }

    const PrinterModel model =
        bambu_model_from_product_name(json_string_local(module, "product_name",
                                                        json_string_local(module, "productName", {})));
    if (model != PrinterModel::kUnknown) {
      return model;
    }
  }

  for (int i = 0; i < count; ++i) {
    const cJSON* module = cJSON_GetArrayItem(modules, i);
    if (!cJSON_IsObject(module)) {
      continue;
    }

    const std::string hw_ver = json_string_local(module, "hw_ver", {});
    const std::string project_name = json_string_local(module, "project_name", {});
    if (hw_ver == "AP02") {
      return PrinterModel::kX1E;
    }
    if (project_name == "N1") {
      return PrinterModel::kA1Mini;
    }
    if (hw_ver == "AP04") {
      if (project_name == "C11") {
        return PrinterModel::kP1P;
      }
      if (project_name == "C12") {
        return PrinterModel::kP1S;
      }
    }
    if (hw_ver == "AP05") {
      if (project_name == "N2S") {
        return PrinterModel::kA1;
      }
      if (project_name.empty()) {
        return PrinterModel::kX1C;
      }
    }
  }

  return fallback;
}

PrinterModel detect_printer_model_from_payload(const cJSON* object, PrinterModel fallback) {
  if (!cJSON_IsObject(object)) {
    return fallback;
  }

  const char* keys[] = {"product_name", "productName", "printer_model",
                        "printerModel", "model",        "series"};
  for (const char* key : keys) {
    if (const PrinterModel model = bambu_model_from_product_name(json_string_local(object, key, {}));
        model != PrinterModel::kUnknown) {
      return model;
    }
  }

  return fallback;
}

std::string extract_rtsp_url(const cJSON* print, const std::string& fallback) {
  const cJSON* ipcam = child_object_local(print, "ipcam");
  const std::string rtsp_url =
      json_string_local(ipcam, "rtsp_url", json_string_local(ipcam, "rtspUrl", {}));
  if (rtsp_url == "disable") {
    return {};
  }
  if (!rtsp_url.empty()) {
    return rtsp_url;
  }
  return fallback;
}

bool parse_signature_required(const cJSON* print, bool fallback) {
  const std::string fun = json_string_local(print, "fun", {});
  if (fun.empty()) {
    return fallback;
  }

  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(fun.c_str(), &end, 16);
  if (end == nullptr || *end != '\0') {
    return fallback;
  }

  return (parsed & 0x20000000ULL) != 0ULL;
}

void update_local_runtime_metadata(PrinterClient::LocalPrinterRuntimeState* runtime, bool configured,
                                   bool connected) {
  if (runtime == nullptr) {
    return;
  }

  runtime->local_configured = configured;
  runtime->local_connected = connected;
  runtime->local_capabilities = default_local_capabilities_for_model(runtime->local_model);
  if (has_text(runtime->camera_rtsp_url)) {
    runtime->local_capabilities.camera_rtsp = true;
  }
  if (runtime->local_mqtt_signature_required) {
    runtime->local_capabilities.developer_mode_required = true;
  }
  runtime->local_last_update_ms = now_ms();
}

}  // namespace

void PrinterClient::configure(PrinterConnection connection) {
  if (connection.mqtt_username.empty()) {
    connection.mqtt_username = "bblp";
  }
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    desired_connection_ = std::move(connection);
    reconfigure_requested_ = true;
  }
  wake_task();
}

bool PrinterClient::is_configured() const {
  return desired_connection().is_ready();
}

bool PrinterClient::queue_command(const PrinterCommand& request) {
  std::lock_guard<std::mutex> lock(runtime_mutex_);
  if (stopping_ || reconfigure_requested_ || !network_ready_ ||
      !mqtt_connected_ || !subscription_acknowledged_) return false;
  if (!request.light && runtime_state_.local_mqtt_signature_required) return false;
  const auto& state = runtime_state_;
  if (!request.can_send(job_seen_, received_payload_, state.core_status_updated_ms, now_ms()) ||
      !request.matches(state.resolved_serial.data(), state.job_id, state.job_name.data(),
                       state.lifecycle) || !command_tracker_.queue(request, now_ms())) return false;
  wake_task();
  return true;
}

PrinterConnection PrinterClient::desired_connection() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return desired_connection_;
}

esp_err_t PrinterClient::start() {
  return start_client_task(&PrinterClient::task_entry, "printer_client", 8192, this, 5, task_handle_);
}

void PrinterClient::mqtt_event_handler(void* handler_args, esp_event_base_t, int32_t,
                                       void* event_data) {
  auto* client = static_cast<PrinterClient*>(handler_args);
  if (client == nullptr || event_data == nullptr) {
    return;
  }

  client->handle_mqtt_event(static_cast<esp_mqtt_event_handle_t>(event_data));
}

void PrinterClient::task_entry(void* context) {
  static_cast<PrinterClient*>(context)->task_loop();
}

PrinterSnapshot PrinterClient::snapshot() const {
  auto state = state_.snapshot();
  const auto command = command_tracker_.snapshot(now_ms());
  state.command_pending = command.busy;
  state.command_detail = command.detail;
  return state;
}

PrinterClient::LocalPrinterRuntimeState PrinterClient::runtime_state_copy() const {
  std::lock_guard<std::mutex> lock(runtime_mutex_);
  return runtime_state_;
}

void PrinterClient::store_runtime_state(LocalPrinterRuntimeState&& runtime, bool notify_task) {
  {
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    runtime_state_ = std::move(runtime);
  }
  runtime_dirty_ = true;
  if (notify_task) {
    wake_task();
  }
}

void PrinterClient::publish_runtime_snapshot() {
  const LocalPrinterRuntimeState runtime = runtime_state_copy();
  state_.set_snapshot(build_snapshot_from_runtime(runtime));
}

PrinterSnapshot PrinterClient::build_snapshot_from_runtime(
    const LocalPrinterRuntimeState& runtime) const {
  PrinterSnapshot snapshot;
  snapshot.connection = runtime.connection;
  snapshot.lifecycle = runtime.lifecycle;
  snapshot.stage = text_string(runtime.stage);
  snapshot.detail = text_string(runtime.detail);
  snapshot.raw_status = text_string(runtime.raw_status);
  snapshot.raw_stage = text_string(runtime.raw_stage);
  snapshot.resolved_serial = text_string(runtime.resolved_serial);
  snapshot.job_name = text_string(runtime.job_name);
  snapshot.job_id = runtime.job_id;
  snapshot.metric_times = runtime.metric_times;
  snapshot.gcode_file = text_string(runtime.gcode_file);
  snapshot.preview_hint = preview_hint_for(snapshot.gcode_file);
  snapshot.camera_rtsp_url = text_string(runtime.camera_rtsp_url);
  snapshot.progress_percent = runtime.progress_percent;
  snapshot.progress_is_download_related = runtime.progress_is_download_related;
  snapshot.nozzle_temp_c = runtime.nozzle_temp_c;
  snapshot.nozzle_temp_known = runtime.nozzle_temp_updated_ms != 0 &&
      now_ms() - runtime.nozzle_temp_updated_ms <= 300000;
  snapshot.bed_temp_c = runtime.bed_temp_c;
  snapshot.bed_temp_known = runtime.bed_temp_updated_ms != 0 &&
      now_ms() - runtime.bed_temp_updated_ms <= 300000;
  snapshot.chamber_temp_c = runtime.chamber_temp_c;
  snapshot.chamber_temp_known = runtime.chamber_temp_updated_ms != 0 &&
      now_ms() - runtime.chamber_temp_updated_ms <= 300000;
  snapshot.secondary_nozzle_temp_c = runtime.secondary_nozzle_temp_c;
  snapshot.secondary_nozzle_temp_known = runtime.secondary_nozzle_temp_updated_ms != 0 &&
      now_ms() - runtime.secondary_nozzle_temp_updated_ms <= 300000;
  snapshot.active_nozzle_index = runtime.active_nozzle_index;
  snapshot.chamber_light_supported = runtime.chamber_light_supported;
  snapshot.chamber_light_state_known = runtime.chamber_light_state_known;
  snapshot.chamber_light_on = runtime.chamber_light_on;
  snapshot.remaining_seconds = runtime.remaining_seconds;
  snapshot.current_layer = runtime.current_layer;
  snapshot.total_layers = runtime.total_layers;
  snapshot.print_error_code = runtime.print_error_code;
  snapshot.hms_codes = runtime.hms_codes;
  snapshot.hms_alert_count = runtime.hms_alert_count;
  snapshot.local_configured = runtime.local_configured;
  snapshot.local_connected = runtime.local_connected;
  snapshot.local_last_update_ms = runtime.core_status_updated_ms;
  snapshot.local_model = runtime.local_model;
  snapshot.local_capabilities = runtime.local_capabilities;
  snapshot.local_mqtt_signature_required = runtime.local_mqtt_signature_required;
  snapshot.has_error = runtime.has_error;
  snapshot.print_active = runtime.print_active;
  snapshot.warn_hms = runtime.warn_hms;
  snapshot.non_error_stop = runtime.non_error_stop;
  snapshot.show_stop_banner = runtime.show_stop_banner;
  snapshot.hw_switch_state = runtime.hw_switch_state;
  snapshot.tray_now = runtime.tray_now;
  snapshot.tray_tar = runtime.tray_tar;
  snapshot.ams_status_main = runtime.ams_status_main;
  snapshot.ams = runtime.ams;
  return snapshot;
}

void PrinterClient::wake_task() {
  if (task_handle_ != nullptr) {
    xTaskNotifyGive(task_handle_);
  }
}

void PrinterClient::handle_mqtt_event(esp_mqtt_event_handle_t event) {
  if (stopping_ || event == nullptr || client_ == nullptr || event->client != client_) {
    return;
  }

  switch (static_cast<esp_mqtt_event_id_t>(event->event_id)) {
    case MQTT_EVENT_BEFORE_CONNECT:
      attempt_.begin(now_ms(), heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
      break;

    case MQTT_EVENT_CONNECTED: {
      attempt_.finish(now_ms());
      handshake_.release();
      const uint64_t connect_started_ms =
          attempt_.started_ms();
      const uint64_t connect_elapsed_ms =
          connect_started_ms != 0 ? now_ms() - connect_started_ms : 0;
      mqtt_total_successes_.fetch_add(1, std::memory_order_relaxed);
      mqtt_last_success_ms_.store(now_ms(), std::memory_order_relaxed);
      mqtt_current_backoff_ms_.store(0, std::memory_order_relaxed);
      mqtt_connected_ = true;
      session_ever_established_ = true;
      received_payload_ = false;
      subscription_acknowledged_ = false;
      initial_sync_sent_ = false;
      delayed_pushall_sent_ = false;
      first_payload_observed_ = false;
      initial_sync_tick_ = 0;
      connection_state_tick_ = xTaskGetTickCount();
      watchdog_probe_tick_ = 0;
      last_message_tick_ = xTaskGetTickCount();

      const int msg_id = esp_mqtt_client_subscribe(client_, report_topic_.c_str(), 1);
      if (msg_id < 0) {
        ESP_LOGW(kTag, "Failed to subscribe to %s", report_topic_.c_str());
        transport_failed_ = true;
        wake_task();
        break;
      } else {
        ESP_LOGI(kTag, "Subscribed request queued for %s (msg_id=%d)", report_topic_.c_str(),
                 msg_id);
      }

      LocalPrinterRuntimeState runtime = runtime_state_copy();
      std::string active_host;
      std::string active_serial;
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        active_host = active_connection_.host;
        active_serial = active_connection_.serial;
      }
      runtime.connection = PrinterConnectionState::kOnline;
      runtime.core_status_updated_ms = 0;
      runtime.lifecycle = PrintLifecycleState::kUnknown;
      copy_text(&runtime.raw_status, "");
      copy_text(&runtime.raw_stage, "");
      copy_text(&runtime.stage, "connected");
      copy_text(&runtime.detail, "Connected to local Bambu MQTT, waiting for subscribe ack");
      copy_text(&runtime.resolved_serial, active_serial);
      runtime.print_error_code = 0;
      runtime.hms_codes.clear();
      runtime.hms_alert_count = 0;
      runtime.has_error = false;
      runtime.warn_hms = false;
      runtime.print_active = false;
      runtime.non_error_stop = false;
      runtime.show_stop_banner = false;
      update_local_runtime_metadata(&runtime, true, true);
      store_runtime_state(std::move(runtime), true);
      ESP_LOGI(kTag, "Connected to %s (connect_elapsed=%llums)",
               active_host.c_str(), static_cast<unsigned long long>(connect_elapsed_ms));
      break;
    }

    case MQTT_EVENT_SUBSCRIBED: {
      if (event->error_handle &&
          event->error_handle->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) {
        ESP_LOGW(kTag, "Local broker refused subscription");
        transport_failed_ = true;
        wake_task();
        break;
      }
      subscription_acknowledged_ = true;
      initial_sync_sent_ = true;
      delayed_pushall_sent_ = false;
      initial_sync_tick_ = xTaskGetTickCount();
      watchdog_probe_tick_ = 0;

      LocalPrinterRuntimeState runtime = runtime_state_copy();
      runtime.connection = PrinterConnectionState::kOnline;
      runtime.lifecycle = PrintLifecycleState::kUnknown;
      copy_text(&runtime.raw_status, "");
      copy_text(&runtime.raw_stage, "");
      copy_text(&runtime.stage, "subscribed");
      copy_text(&runtime.detail, "MQTT subscribed, requesting printer sync");
      runtime.print_error_code = 0;
      runtime.hms_codes.clear();
      runtime.hms_alert_count = 0;
      runtime.has_error = false;
      runtime.warn_hms = false;
      runtime.print_active = false;
      runtime.non_error_stop = false;
      runtime.show_stop_banner = false;
      update_local_runtime_metadata(&runtime, true, true);
      store_runtime_state(std::move(runtime), true);

      ESP_LOGI(kTag, "MQTT subscribe acknowledged (msg_id=%d), sending get_version + start",
               event->msg_id);
      request_initial_sync();
      break;
    }

    case MQTT_EVENT_DISCONNECTED: {
      incoming_.reset();
      // ERROR is often followed by DISCONNECTED for the same failed attempt.
      if (transport_failed_) break;
      const uint64_t connect_started_ms =
          attempt_.started_ms();
      const uint64_t connect_elapsed_ms =
          connect_started_ms != 0 ? now_ms() - connect_started_ms : 0;
      const bool was_connected = mqtt_connected_.exchange(false);
      attempt_.finish(now_ms());
      subscription_acknowledged_ = false;
      initial_sync_sent_ = false;
      delayed_pushall_sent_ = false;
      initial_sync_tick_ = 0;
      if (was_connected || connection_state_tick_.load() == 0) {
        connection_state_tick_ = xTaskGetTickCount();
      }
      watchdog_probe_tick_ = 0;
      // Preserve last-known data for a brief interruption.
      LocalPrinterRuntimeState runtime = runtime_state_copy();
      runtime.connection = PrinterConnectionState::kConnecting;
      update_local_runtime_metadata(&runtime, true, false);
      store_runtime_state(std::move(runtime), true);
      ESP_LOGW(kTag, "MQTT disconnected (was_connected=%d connect_elapsed=%llums)",
               was_connected, static_cast<unsigned long long>(connect_elapsed_ms));
      log_wifi_link_diagnostics("MQTT disconnected");
      transport_failed_ = true;
      wake_task();
      break;
    }

    case MQTT_EVENT_DATA: {
      const bool accepted = incoming_.receive(*event, report_topic_, [this](const char* data, size_t size) {
        const bool first_payload = !first_payload_observed_.exchange(true);
        if (first_payload) {
          log_heap_status("Before first MQTT payload");
        }
        last_message_tick_ = xTaskGetTickCount();
        watchdog_probe_tick_ = 0;
        handle_report_payload(data, size);
        if (first_payload) {
          log_heap_status("After first MQTT payload");
        }
      });
      if (!accepted && event->current_data_offset == 0) {
        ESP_LOGW(kTag, "Dropped MQTT report (%d bytes)", event->total_data_len);
      }
      break;
    }

    case MQTT_EVENT_ERROR: {
      incoming_.reset();
      const uint64_t connect_started_ms =
          attempt_.started_ms();
      const uint64_t connect_elapsed_ms =
          connect_started_ms != 0 ? now_ms() - connect_started_ms : 0;
      const bool had_established_session =
          session_ever_established_.load(std::memory_order_relaxed);
      const bool was_connected = mqtt_connected_.exchange(false);
      attempt_.finish(now_ms());
      subscription_acknowledged_ = false;
      initial_sync_sent_ = false;
      delayed_pushall_sent_ = false;
      initial_sync_tick_ = 0;
      if (was_connected || connection_state_tick_.load() == 0) {
        connection_state_tick_ = xTaskGetTickCount();
      }
      watchdog_probe_tick_ = 0;
      log_heap_status("MQTT error");
      log_wifi_link_diagnostics("MQTT error");

      // Determine whether this is a permanent auth error or a transient transport error.
      bool is_auth_error = false;
      const auto* error = event->error_handle;
      if (error != nullptr && error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        is_auth_error = true;
      }
      const bool is_transport_error =
          error != nullptr && error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT;
      const int transport_sock_errno =
          is_transport_error ? error->esp_transport_sock_errno : 0;

      if (is_auth_error) {
        // Auth errors: show immediately — user must fix credentials.
        LocalPrinterRuntimeState runtime = runtime_state_copy();
        runtime.connection = PrinterConnectionState::kError;
        runtime.lifecycle = PrintLifecycleState::kError;
        copy_text(&runtime.raw_status, "");
        copy_text(&runtime.raw_stage, "");
        copy_text(&runtime.stage, "mqtt-auth");
        runtime.print_error_code = 0;
        runtime.hms_codes.clear();
        runtime.hms_alert_count = 0;
        runtime.has_error = true;
        runtime.warn_hms = false;
        runtime.print_active = false;
        runtime.non_error_stop = false;
        runtime.show_stop_banner = false;

        if (error->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED) {
          copy_text(&runtime.detail, "MQTT auth rejected; verify access code");
        } else if (error->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME) {
          copy_text(&runtime.detail, "MQTT username rejected");
        } else {
          copy_text(&runtime.detail,
                    std::string("MQTT refused: ") +
                        connect_return_code_name(error->connect_return_code));
        }
        ESP_LOGE(kTag, "MQTT refused by broker: %s",
                 connect_return_code_name(error->connect_return_code));

        update_local_runtime_metadata(&runtime, true, false);
        store_runtime_state(std::move(runtime), true);
      } else {
        // Transport errors: grace period — preserve last-known state, just mark connecting.
        // The task loop will escalate to error if reconnection stalls (kDisconnectedStallMs).
        if (error != nullptr) {
          if (is_transport_error) {
            ESP_LOGE(kTag,
                     "MQTT transport error: type=%d connect_elapsed=%llums esp_err=%s "
                     "tls=0x%x verify=0x%x sock_errno=%d/%s",
                     static_cast<int>(error->error_type),
                     static_cast<unsigned long long>(connect_elapsed_ms),
                     esp_err_to_name(error->esp_tls_last_esp_err), error->esp_tls_stack_err,
                     error->esp_tls_cert_verify_flags, transport_sock_errno,
                     socket_errno_label(transport_sock_errno));
          } else {
            ESP_LOGE(kTag, "MQTT event error type=%d", static_cast<int>(error->error_type));
          }
        } else {
          ESP_LOGE(kTag, "MQTT event error without details");
        }
        std::string active_host;
        {
          std::lock_guard<std::mutex> lock(config_mutex_);
          active_host = active_connection_.host;
        }
        LocalPrinterRuntimeState runtime = runtime_state_copy();
        if (!had_established_session && is_transport_error &&
            transport_sock_errno == ECONNREFUSED) {
          runtime.connection = PrinterConnectionState::kError;
          runtime.lifecycle = PrintLifecycleState::kError;
          copy_text(&runtime.raw_status, "");
          copy_text(&runtime.raw_stage, "");
          copy_text(&runtime.stage, "mqtt-port-closed");
          copy_text(&runtime.detail, "Printer reachable but MQTT port closed");
          runtime.print_error_code = 0;
          runtime.hms_codes.clear();
          runtime.hms_alert_count = 0;
          runtime.has_error = true;
          runtime.warn_hms = false;
          runtime.print_active = false;
          runtime.non_error_stop = false;
          runtime.show_stop_banner = false;
        } else if (!had_established_session && is_transport_error &&
                   (transport_sock_errno == ETIMEDOUT ||
                    transport_sock_errno == EHOSTUNREACH ||
                    transport_sock_errno == ENETUNREACH)) {
          runtime.connection = PrinterConnectionState::kError;
          runtime.lifecycle = PrintLifecycleState::kError;
          copy_text(&runtime.raw_status, "");
          copy_text(&runtime.raw_stage, "");
          copy_text(&runtime.stage, "printer-offline");
          copy_text(&runtime.detail, std::string("Printer not responding at ") + active_host);
          runtime.print_error_code = 0;
          runtime.hms_codes.clear();
          runtime.hms_alert_count = 0;
          runtime.has_error = true;
          runtime.warn_hms = false;
          runtime.print_active = false;
          runtime.non_error_stop = false;
          runtime.show_stop_banner = false;
        } else {
          runtime.connection = PrinterConnectionState::kConnecting;
        }
        update_local_runtime_metadata(&runtime, true, false);
        store_runtime_state(std::move(runtime), true);
      }

      transport_failed_ = true;
      wake_task();
      break;
    }

    default:
      break;
  }
}

void PrinterClient::handle_report_payload(const char* payload, size_t length) {
  cJSON* root = cJSON_ParseWithLength(payload, length);
  if (root == nullptr) {
    ESP_LOGW(kTag, "Failed to parse MQTT payload");
    return;
  }

  if (const auto* print = print_object(root)) {
    LocalPrinterRuntimeState runtime = runtime_state_copy();
    std::string active_serial;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      active_serial = active_connection_.serial;
    }
    const int previous_print_error_code = runtime.print_error_code;
    const uint16_t previous_hms_alert_count = runtime.hms_alert_count;
    const bool previous_error = runtime.has_error;
    const auto report = apply_mqtt_report(root, print, runtime, now_ms(), command_tracker_);
    runtime.connection = PrinterConnectionState::kOnline;
    runtime.local_model = detect_printer_model_from_payload(print, runtime.local_model);
    runtime.chamber_light_supported =
        runtime.chamber_light_supported || printer_model_has_chamber_light(runtime.local_model);
    copy_text(&runtime.camera_rtsp_url,
              extract_rtsp_url(print, text_string(runtime.camera_rtsp_url)));
    runtime.local_mqtt_signature_required =
        parse_signature_required(print, runtime.local_mqtt_signature_required);
    if (!has_text(runtime.resolved_serial)) {
      copy_text(&runtime.resolved_serial, active_serial);
    }

    const std::string previous_preview_hint = preview_hint_for(text_string(runtime.gcode_file));
    const std::string gcode_file = json_string(print, "gcode_file", text_string(runtime.gcode_file));
    if (!gcode_file.empty()) {
      copy_text(&runtime.gcode_file, gcode_file);
    }
    const std::string preview_hint = preview_hint_for(text_string(runtime.gcode_file));
    if (!preview_hint.empty() && preview_hint != previous_preview_hint) {
      ESP_LOGI(kTag, "Preview candidate: %s", preview_hint.c_str());
    }

    runtime.warn_hms = false;
    runtime.show_stop_banner = false;
    runtime.print_active = false;
    const auto detail = report_detail(runtime, runtime.local_model);
    if (!detail.empty()) {
      copy_text(&runtime.detail, detail);
    } else if (!has_text(runtime.detail) || report.print_error || report.hms) {
      copy_text(&runtime.detail, "Status payload received");
    }
    update_local_runtime_metadata(&runtime, true, true);

    const int print_error_code = runtime.print_error_code;
    if ((print_error_code != previous_print_error_code ||
         runtime.hms_alert_count != previous_hms_alert_count ||
         (runtime.has_error && !previous_error)) &&
        (print_error_code || runtime.hms_alert_count || runtime.has_error)) {
      ESP_LOGW(kTag, "Local printer alert: status=%s stage=%s stg_cur=%d print_error=%d hms=%u",
               text_string(runtime.raw_status).c_str(), text_string(runtime.stage).c_str(),
               report.stage_id, print_error_code, static_cast<unsigned int>(runtime.hms_alert_count));
    }
    store_runtime_state(std::move(runtime), true);
    if (report.has_core_status() && !received_payload_.exchange(true)) session_ready_ = true;
    if (!report.job_id.empty() || !report.job_name.empty()) job_seen_ = true;
    cJSON_Delete(root);
    return;
  }

  const cJSON* info = cJSON_GetObjectItemCaseSensitive(root, "info");
  if (cJSON_IsObject(info)) {
    LocalPrinterRuntimeState runtime = runtime_state_copy();
    runtime.connection = PrinterConnectionState::kOnline;
    std::string active_serial;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      active_serial = active_connection_.serial;
    }
    const cJSON* modules = child_array_local(info, "module");
    if (modules == nullptr) {
      modules = child_array_local(info, "modules");
    }
    runtime.local_model = detect_printer_model(
        modules, detect_printer_model_from_payload(info, runtime.local_model));
    runtime.chamber_light_supported =
        runtime.chamber_light_supported || printer_model_has_chamber_light(runtime.local_model);
    // Module serials can identify a toolhead or AMS. The subscribed
    // device/<serial>/report topic owns the printer identity.
    copy_text(&runtime.resolved_serial, active_serial);
    if (text_string(runtime.detail) == "Connecting to local Bambu MQTT" ||
        !has_text(runtime.detail)) {
      copy_text(&runtime.detail,
                std::string("Printer info received (") + to_string(runtime.local_model) + ")");
    }
    update_local_runtime_metadata(&runtime, true, true);
    store_runtime_state(std::move(runtime), true);
  }
  cJSON_Delete(root);
}

void PrinterClient::stop_client() {
  stopping_ = true;
  if (client_ != nullptr) {
    // Stop synchronously before clearing state touched by event callbacks.
    if (esp_mqtt_client_stop(client_) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(300));
    esp_mqtt_client_destroy(client_);
    client_ = nullptr;
    log_heap_status("After MQTT client destroy");
  }
  handshake_.release();
  mqtt_connected_ = false;
  command_tracker_.reset();
  transport_failed_ = false;
  session_ready_ = false;
  job_seen_ = false;
  session_ever_established_ = false;
  received_payload_ = false;
  subscription_acknowledged_ = false;
  initial_sync_sent_ = false;
  delayed_pushall_sent_ = false;
  first_payload_observed_ = false;
  last_message_tick_ = 0;
  initial_sync_tick_ = 0;
  connection_state_tick_ = 0;
  watchdog_probe_tick_ = 0;
  periodic_pushall_tick_ = 0;
  incoming_.reset();
}

void PrinterClient::process_command() {
  if (!command_tracker_.queued()) return;
  const uint32_t sequence = (esp_random() & 0x7fffffffU) | 1U;
  std::optional<PrinterCommand> request;
  PrinterModel model;
  {
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    const auto& state = runtime_state_;
    model = state.local_model;
    request = command_tracker_.take(sequence, now_ms(), [&](const PrinterCommand& cmd) {
      return cmd.can_send(job_seen_, received_payload_, state.core_status_updated_ms, now_ms()) &&
             (cmd.light || !state.local_mqtt_signature_required) &&
             cmd.matches(active_connection_.serial, state.job_id, state.job_name.data(), state.lifecycle);
    });
  }
  if (!request) return;
  const bool ok = !stopping_ && !reconfigure_requested_ && network_ready_ &&
                  mqtt_connected_ && subscription_acknowledged_ && client_ &&
                  publish_mqtt_command(client_, request_topic_, *request, sequence, model);
  command_tracker_.published(sequence, ok, !request->light);
}

MqttTelemetry PrinterClient::mqtt_telemetry() const {
  MqttTelemetry t{};
  t.consecutive_failures = consecutive_mqtt_errors_;
  t.total_failures = mqtt_total_failures_.load(std::memory_order_relaxed);
  t.total_successes = mqtt_total_successes_.load(std::memory_order_relaxed);
  attempt_.report(t, now_ms(), retry_deadline_ms_.load());
  t.last_success_ms = mqtt_last_success_ms_.load(std::memory_order_relaxed);
  t.last_failure_ms = mqtt_last_failure_ms_.load(std::memory_order_relaxed);
  t.current_backoff_ms = mqtt_current_backoff_ms_.load(std::memory_order_relaxed);
  t.connected = mqtt_connected_.load(std::memory_order_relaxed);
  return t;
}

void PrinterClient::notify_cloud_presence(bool online) {
  if (online && !mqtt_connected_) {
    presence_hint_ = true;
    wake_task();
  }
}

void PrinterClient::set_network_ready(bool ready) {
  if (network_ready_.exchange(ready) == ready) return;
  if (ready) presence_hint_ = true;
  wake_task();
}

void PrinterClient::task_loop() {
  PrinterConnection connection;
  LocalRetry retry;
  const auto clear_retry = [&]() {
    retry = {};
    retry_deadline_ms_ = 0;
    consecutive_mqtt_errors_ = 0;
    mqtt_current_backoff_ms_ = 0;
  };
  const auto park = [&]() {
    stop_client();
    const auto now = now_ms();
    const uint32_t delay = retry.fail(now);
    mqtt_last_failure_ms_ = now;
    ++mqtt_total_failures_;
    consecutive_mqtt_errors_ = retry.failures;
    mqtt_current_backoff_ms_ = delay;
    retry_deadline_ms_ = retry.deadline_ms;
    ESP_LOGW(kTag, "Local MQTT stopped, next attempt in %u ms", static_cast<unsigned>(delay));
    // A watchdog can also park a connected client.
    {
      std::lock_guard<std::mutex> lock(runtime_mutex_);
      runtime_state_.local_connected = false;
      if (runtime_state_.connection == PrinterConnectionState::kOnline) {
        runtime_state_.connection = PrinterConnectionState::kConnecting;
      }
    }
    publish_runtime_snapshot();
  };

  while (true) {
    if (reconfigure_requested_) {
      stop_client();
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        connection = desired_connection_;
        reconfigure_requested_ = false;
      }
      clear_retry();
      // The old MQTT task has joined. No late callback can populate this
      // new profile with the old model, AMS, job or command permissions.
      set_waiting_snapshot(connection);
    }
    if (runtime_dirty_.exchange(false)) publish_runtime_snapshot();
    if (session_ready_.exchange(false)) clear_retry();
    if (transport_failed_) {
      park();
      continue;
    }
    if (presence_hint_.exchange(false) && client_ == nullptr) clear_retry();
    uint32_t now = xTaskGetTickCount();
    if (!connection.is_ready()) {
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        active_connection_ = {};
      }
      report_topic_.clear();
      request_topic_.clear();
      client_id_.clear();
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
      continue;
    }

    if (!network_ready_.load()) {
      stop_client();
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        active_connection_ = connection;
      }

      LocalPrinterRuntimeState waiting = runtime_state_copy();
      waiting.connection = PrinterConnectionState::kConnecting;
      waiting.lifecycle = PrintLifecycleState::kUnknown;
      copy_text(&waiting.raw_status, "");
      copy_text(&waiting.raw_stage, "");
      copy_text(&waiting.stage, "wifi");
      copy_text(&waiting.detail, "Waiting for Wi-Fi IP");
      waiting.has_error = false;
      waiting.non_error_stop = false;
      waiting.show_stop_banner = false;
      copy_text(&waiting.resolved_serial, connection.serial);
      update_local_runtime_metadata(&waiting, true, false);
      store_runtime_state(std::move(waiting), false);
      publish_runtime_snapshot();
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    if (const auto wait = retry.remaining(now_ms()); wait != 0) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
      continue;
    }
    retry_deadline_ms_ = 0;
    mqtt_current_backoff_ms_ = 0;
    if (client_ == nullptr && !time_sync::clock_ready()) {
      auto waiting = runtime_state_copy();
      copy_text(&waiting.detail, "Waiting for network time (NTP)");
      store_runtime_state(std::move(waiting), false);
      publish_runtime_snapshot();
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      continue;
    }
    if (client_ == nullptr) {
      if (!handshake_.acquire()) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        active_connection_ = connection;
      }
      report_topic_ = "device/" + connection.serial + "/report";
      request_topic_ = "device/" + connection.serial + "/request";
      client_id_ = make_client_id();

      LocalPrinterRuntimeState runtime = runtime_state_copy();
      runtime.connection = PrinterConnectionState::kConnecting;
      runtime.core_status_updated_ms = 0;
      runtime.lifecycle = PrintLifecycleState::kUnknown;
      copy_text(&runtime.raw_status, "");
      copy_text(&runtime.raw_stage, "");
      copy_text(&runtime.stage, "mqtt");
      copy_text(&runtime.detail, "Connecting to local Bambu MQTT");
      copy_text(&runtime.resolved_serial, connection.serial);
      runtime.print_error_code = 0;
      runtime.hms_codes.clear();
      runtime.hms_alert_count = 0;
      runtime.has_error = false;
      runtime.warn_hms = false;
      runtime.print_active = false;
      runtime.non_error_stop = false;
      runtime.show_stop_banner = false;
      update_local_runtime_metadata(&runtime, true, false);
      store_runtime_state(std::move(runtime), false);
      publish_runtime_snapshot();

      ESP_LOGI(kTag, "Connecting to printer MQTT %s:%u (serial=%s, user=%s)",
               connection.host.c_str(), static_cast<unsigned int>(connection.mqtt_port),
               connection.serial.c_str(), connection.mqtt_username.c_str());

      esp_mqtt_client_config_t mqtt_cfg = {};
      mqtt_cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
      const std::string& local_ca_bundle = bambu_ca_bundle();
      mqtt_cfg.broker.verification.certificate = local_ca_bundle.c_str();
      mqtt_cfg.broker.verification.certificate_len = local_ca_bundle.size() + 1U;
      mqtt_cfg.broker.verification.skip_cert_common_name_check = true;
      mqtt_cfg.credentials.client_id = client_id_.c_str();
      // Shorter keepalive helps detect stalled LAN sessions faster. Bambu
      // tooling commonly uses a very short keepalive; 20s is a pragmatic
      // compromise for the ESP32 radio and router/NAT behavior.
      mqtt_cfg.session.keepalive = 20;
      mqtt_cfg.session.disable_clean_session = false;
      mqtt_cfg.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
      mqtt_cfg.buffer.size = 16384;
      mqtt_cfg.buffer.out_size = 4096;
      mqtt_cfg.task.stack_size = 10240;
      mqtt_cfg.network.timeout_ms = 20000;
      mqtt_cfg.network.disable_auto_reconnect = true;
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        mqtt_cfg.broker.address.hostname = active_connection_.host.c_str();
        mqtt_cfg.broker.address.port = active_connection_.mqtt_port;
        mqtt_cfg.credentials.username = active_connection_.mqtt_username.c_str();
        mqtt_cfg.credentials.authentication.password = active_connection_.access_code.c_str();
      }

      log_heap_status("Before MQTT client init");
      ESP_LOGI(kTag,
               "MQTT config: host=%s port=%u client_id=%s keepalive=%d timeout=%d "
               "buffer=%d/%d cert_bytes=%u user=%s access_code_len=%u",
               connection.host.c_str(), static_cast<unsigned>(connection.mqtt_port),
               client_id_.c_str(), mqtt_cfg.session.keepalive,
               mqtt_cfg.network.timeout_ms, mqtt_cfg.buffer.size,
               mqtt_cfg.buffer.out_size, static_cast<unsigned>(local_ca_bundle.size()),
               connection.mqtt_username.c_str(),
               static_cast<unsigned>(connection.access_code.size()));
      client_ = esp_mqtt_client_init(&mqtt_cfg);
      if (client_ == nullptr) {
        LocalPrinterRuntimeState failed = runtime_state_copy();
        failed.connection = PrinterConnectionState::kError;
        failed.lifecycle = PrintLifecycleState::kError;
        copy_text(&failed.raw_status, "");
        copy_text(&failed.raw_stage, "");
        copy_text(&failed.stage, "mqtt-init");
        copy_text(&failed.detail, "Failed to create MQTT client");
        failed.has_error = true;
        failed.non_error_stop = false;
        failed.show_stop_banner = false;
        copy_text(&failed.resolved_serial, connection.serial);
        update_local_runtime_metadata(&failed, true, false);
        store_runtime_state(std::move(failed), false);
        publish_runtime_snapshot();
        park();
        continue;
      }

      log_heap_status("Before MQTT task creation");
      stopping_ = false;
      if (esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY,
                                         &PrinterClient::mqtt_event_handler, this) != ESP_OK ||
          esp_mqtt_client_start(client_) != ESP_OK) {
        LocalPrinterRuntimeState failed = runtime_state_copy();
        failed.connection = PrinterConnectionState::kError;
        failed.lifecycle = PrintLifecycleState::kError;
        copy_text(&failed.raw_status, "");
        copy_text(&failed.raw_stage, "");
        copy_text(&failed.stage, "mqtt-start");
        copy_text(&failed.detail, "Failed to start MQTT client");
        failed.has_error = true;
        failed.non_error_stop = false;
        failed.show_stop_banner = false;
        copy_text(&failed.resolved_serial, connection.serial);
        update_local_runtime_metadata(&failed, true, false);
        store_runtime_state(std::move(failed), false);
        publish_runtime_snapshot();
        esp_mqtt_client_destroy(client_);
        client_ = nullptr;
        park();
        continue;
      }

      connection_state_tick_ = xTaskGetTickCount();
      last_message_tick_ = xTaskGetTickCount();
      now = xTaskGetTickCount();
    }

    if (mqtt_connected_ && subscription_acknowledged_ && initial_sync_sent_ && !received_payload_ &&
        !delayed_pushall_sent_) {
      const uint32_t initial_sync_tick = initial_sync_tick_.load();
      if (tick_elapsed(initial_sync_tick, now, pdMS_TO_TICKS(kDelayedPushallMs))) {
        ESP_LOGW(kTag, "No status payload received after subscribe, sending delayed pushall");
        publish_request(kPushAll);
        delayed_pushall_sent_ = true;
      }
    }

    if (mqtt_connected_ && subscription_acknowledged_ && initial_sync_sent_ && !received_payload_ &&
        delayed_pushall_sent_) {
      const uint32_t initial_sync_tick = initial_sync_tick_.load();
      if (tick_elapsed(initial_sync_tick, now, pdMS_TO_TICKS(kInitialSyncTimeoutMs))) {
        ESP_LOGW(kTag, "Still no status payload after delayed pushall, forcing reconnect");
        park();
        continue;
      }
    }

    if (mqtt_connected_ && subscription_acknowledged_ && received_payload_) {
      const uint32_t last = last_message_tick_.load();
      if (tick_elapsed(last, now, pdMS_TO_TICKS(kNoDataProbeMs))) {
        const uint32_t probe_tick = watchdog_probe_tick_.load();
        if (probe_tick == 0) {
          ESP_LOGW(kTag, "No MQTT data for %us, sending keepalive start request",
                   static_cast<unsigned>(kNoDataProbeMs / 1000U));
          publish_request(kStartPush);
          watchdog_probe_tick_ = now;
        } else if (tick_elapsed(probe_tick, now, pdMS_TO_TICKS(kNoDataReconnectMs))) {
          ESP_LOGW(kTag, "Still no MQTT data after keepalive probe, forcing reconnect");
          park();
          continue;
        }
      } else {
        watchdog_probe_tick_ = 0;
      }
    }

    if (client_ != nullptr && (!mqtt_connected_ || !subscription_acknowledged_)) {
      const uint32_t state_tick = connection_state_tick_.load();
      if (tick_elapsed(state_tick, now, pdMS_TO_TICKS(kDisconnectedStallMs))) {
        ESP_LOGW(kTag, "MQTT client stayed disconnected too long, forcing rebuild");
        park();
        continue;
      }
    }

    process_command();

    // Periodic pushall safety net: while a job is live, request a full status
    // snapshot at a slow cadence so latched values (stage, layer, AMS) re-sync
    // even when an incremental diff update was missed.
    if (mqtt_connected_ && subscription_acknowledged_ && received_payload_) {
      const uint32_t last_pushall = periodic_pushall_tick_.load();
      if (last_pushall == 0) {
        periodic_pushall_tick_ = now;
      } else if (tick_elapsed(last_pushall, now, pdMS_TO_TICKS(kPeriodicPushallMs))) {
        const LocalPrinterRuntimeState runtime = runtime_state_copy();
        const bool job_live = runtime.lifecycle == PrintLifecycleState::kPreparing ||
                              runtime.lifecycle == PrintLifecycleState::kPrinting ||
                              runtime.lifecycle == PrintLifecycleState::kPaused;
        if (job_live || runtime.core_status_updated_ms == 0 ||
            now_ms() - runtime.core_status_updated_ms > 90000) {
          ESP_LOGD(kTag, "Periodic pushall (job live) to re-sync latched fields");
          publish_request(kPushAll);
        }
        periodic_pushall_tick_ = now;
      }
    } else {
      periodic_pushall_tick_ = 0;
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
  }
}

void PrinterClient::set_waiting_snapshot(const PrinterConnection& connection) {
  LocalPrinterRuntimeState runtime;
  if (!connection.is_ready()) {
    runtime.connection = PrinterConnectionState::kWaitingForCredentials;
    runtime.lifecycle = PrintLifecycleState::kUnknown;
    copy_text(&runtime.stage, "setup");
    copy_text(&runtime.detail, "Need printer host, serial and access code");
  } else {
    runtime.connection = PrinterConnectionState::kReadyForLanConnect;
    runtime.lifecycle = PrintLifecycleState::kIdle;
    copy_text(&runtime.stage, "ready");
    copy_text(&runtime.detail, "Printer credentials loaded");
  }
  copy_text(&runtime.resolved_serial, connection.serial);
  update_local_runtime_metadata(&runtime, connection.is_ready(), false);
  store_runtime_state(std::move(runtime), false);
  publish_runtime_snapshot();
}

bool PrinterClient::publish_request(const char* payload) {
  if (!mqtt_connected_ || client_ == nullptr || payload == nullptr) {
    return false;
  }

  const int msg_id = esp_mqtt_client_publish(client_, request_topic_.c_str(), payload, 0, 1, 0);
  if (msg_id < 0) {
    ESP_LOGW(kTag, "Failed to publish to %s", request_topic_.c_str());
    return false;
  }
  return true;
}

void PrinterClient::request_initial_sync() {
  publish_request(kGetVersion);
  publish_request(kStartPush);
}

std::string PrinterClient::preview_hint_for(const std::string& gcode_file) {
  if (gcode_file.empty()) {
    return {};
  }

  std::string hint = gcode_file;
  std::replace(hint.begin(), hint.end(), '\\', '/');

  const char* suffixes[] = {".gcode.3mf", ".3mf", ".gcode"};
  for (const char* suffix : suffixes) {
    const size_t suffix_len = std::strlen(suffix);
    if (hint.size() >= suffix_len &&
        hint.compare(hint.size() - suffix_len, suffix_len, suffix) == 0) {
      hint.resize(hint.size() - suffix_len);
      hint += ".png";
      return hint;
    }
  }

  const size_t dot = hint.find_last_of('.');
  if (dot != std::string::npos) {
    hint.resize(dot);
  }
  hint += ".png";
  return hint;
}

std::string PrinterClient::json_string(const cJSON* object, const char* key,
                                       const std::string& fallback) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!cJSON_IsString(item) || item->valuestring == nullptr) {
    return fallback;
  }

  return item->valuestring;
}

}  // namespace printsphere
