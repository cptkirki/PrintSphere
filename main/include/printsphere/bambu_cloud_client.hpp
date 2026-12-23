#pragma once
#include "printsphere/command_tracker.hpp"
#include "printsphere/latest_mailbox.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "printsphere/config_store.hpp"
#include "printsphere/mqtt_fragments.hpp"
#include "printsphere/mqtt_telemetry.hpp"
#include "printsphere/mqtt_retry.hpp"
#include "printsphere/cloud_snapshot.hpp"
#include "printsphere/printer_report.hpp"

struct cJSON;

namespace printsphere {

struct CloudDeviceInfo {
  std::string serial;
  std::string display_name;
  PrinterModel model = PrinterModel::kUnknown;
  bool online = false;
};

class BambuCloudClient {
 public:
  BambuCloudClient() = default;

  struct CloudLiveRuntimeState : ReportState {
    bool configured = false;
    bool connected = false;
    uint64_t last_update_ms = 0;
    PrinterModel model = PrinterModel::kUnknown;
    SourceCapabilities capabilities{};
    CloudSetupStage setup_stage = CloudSetupStage::kIdle;
    std::array<char, 96> detail{};
    std::array<char, 24> resolved_serial{};
  };
  struct CloudRestRuntimeState {
    int http_status = 0;
    std::string http_failure;
    bool configured = false;
    bool session_ready = false;
    bool verification_required = false;
    bool tfa_required = false;
    bool printer_online = false;
    uint64_t last_update_ms = 0;
    PrinterModel model = PrinterModel::kUnknown;
    SourceCapabilities capabilities{};
    CloudSetupStage setup_stage = CloudSetupStage::kIdle;
    bool chamber_light_supported = false;
    std::array<char, 96> detail{};
    std::array<char, 24> resolved_serial{};
    bool has_preview_url = false;
    std::shared_ptr<std::vector<uint8_t>> preview_blob{};
    std::string preview_title{};
    // Slicer estimates from the most recent task descriptor; 0 when unknown.
    float estimated_filament_weight_g = 0.0f;
    float estimated_filament_length_mm = 0.0f;
  };

  void set_config_store(const ConfigStore* config_store) { config_store_ = config_store; }
  void configure(BambuCloudCredentials credentials, std::string printer_serial);
  void set_network_ready(bool ready) { network_ready_.store(ready); }
  // Invoked whenever a `client.connected` / `client.disconnected` event for the
  // currently-bound printer arrives on the Bambu Cloud MQTT feed. Used by the
  // local PrinterClient to reconnect immediately when the printer comes back
  // online instead of waiting for the next TCP-probe cycle.
  // Callback is invoked from the cloud MQTT event task — keep handlers short
  // and non-blocking.
  void set_printer_presence_callback(std::function<void(bool online)> cb) {
    printer_presence_callback_ = std::move(cb);
  }
  void set_low_power_mode(bool enabled) { low_power_mode_.store(enabled); }
  void set_fetch_paused(bool paused);
  void set_live_mqtt_enabled(bool enabled) {
    const bool previous = live_mqtt_enabled_.exchange(enabled);
    if (!enabled) {
      mqtt_stop_requested_ = true;
    }
    if ((previous != enabled || !enabled) && task_handle_ != nullptr) {
      xTaskNotifyGive(task_handle_);
    }
  }
  void set_preview_fetch_enabled(bool enabled);
  uint32_t operation_id() const { return operation_id_.load(); }
  void request_reload_from_store() {
    operation_id_.fetch_add(1);
    reload_requested_.store(true);
    if (task_handle_ != nullptr) {
      xTaskNotifyGive(task_handle_);
    }
  }
  void submit_verification_code(std::string code);
  bool queue_command(const PrinterCommand& request);
  esp_err_t start();
  BambuCloudSnapshot snapshot() const;
  BambuCloudSnapshot refreshed_snapshot();
  std::vector<CloudDeviceInfo> get_cloud_devices() const;
  // Reconnect-storm telemetry snapshot for the cloud MQTT session.
  MqttTelemetry mqtt_telemetry() const;

 private:
  CommandTracker command_tracker_{};
  enum class AuthMode : uint8_t {
    kPassword,
    kEmailCode,
    kTfaCode,
  };

  static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id,
                                 void* event_data);
  static void task_entry(void* context);

  void apply_configuration(BambuCloudCredentials credentials, std::string printer_serial);
  void handle_mqtt_event(esp_mqtt_event_handle_t event);
  void stop_mqtt_client();
  void process_command();
  void task_loop();
  bool login();
  bool authenticate_with_password();
  bool authenticate_with_email_code(const std::string& code);
  bool authenticate_with_tfa_code(const std::string& code);
  bool ensure_cloud_mqtt_identity();
  bool ensure_mqtt_client_started();
  void arm_mqtt_start_backoff(const char* reason);
  void request_initial_sync();
  bool publish_request(const char* payload);
  void handle_report_payload(const char* payload, size_t length);
  bool fetch_bindings();
  bool fetch_latest_preview(bool allow_preview_download);
  std::shared_ptr<std::vector<uint8_t>> download_preview_image(const std::string& url);
  bool request_email_verification_code();
  bool request_sms_verification_code();
  bool request_verification_code();
  bool perform_json_request(const std::string& url, const char* method,
                            const std::string& request_body, const std::string& bearer_token,
                            int* status_code, std::string* response_body,
                            const std::string& csrf = {}, std::string* response_token = nullptr,
                            std::string* response_csrf = nullptr);
  std::string http_failure_detail(const char* context) const;
  void accept_token(const std::string& token, int expires_in);
  bool token_has_expired() const;
  void set_snapshot(BambuCloudSnapshot snapshot);
  AuthMode auth_mode() const;
  bool waiting_for_user_code() const;
  std::string pending_verification_code() const;
  void set_auth_mode(AuthMode mode, std::string tfa_key = {});
  void clear_auth_state();
  void clear_pending_code();
  bool persist_access_token() const;
  void clear_persisted_access_token();
  static std::string json_string(const cJSON* object, const char* key,
                                 const std::string& fallback = {});
  static int json_int(const cJSON* object, const char* key, int fallback);
  static float json_number(const cJSON* object, const char* key, float fallback);
  static bool json_bool(const cJSON* object, const char* key, bool fallback);
  static std::string extract_cover_url(const cJSON* item);
  static std::string extract_title(const cJSON* item);
  static std::string extract_device_serial(const cJSON* item);
  // Slicer-derived total filament estimate for a Bambu Cloud task (grams).
  // Returns 0 when the field is missing or non-numeric (older firmware,
  // local-only mode, etc.).
  static float extract_filament_weight_g(const cJSON* item);
  // Slicer-derived total filament length estimate for a Bambu Cloud task (mm).
  // Returns 0 when missing.
  static float extract_filament_length_mm(const cJSON* item);
  static const cJSON* child_object(const cJSON* object, const char* key);
  static const cJSON* child_array(const cJSON* object, const char* key);
  CloudLiveRuntimeState live_runtime_copy() const;
  void store_live_runtime(CloudLiveRuntimeState&& runtime, bool notify_task);
  CloudRestRuntimeState rest_runtime_copy() const;
  void store_rest_runtime(CloudRestRuntimeState&& runtime, bool notify_task);
  void publish_combined_snapshot();
  void apply_cloud_session_state(bool configured, bool connected, bool verification_required,
                                 bool tfa_required, const std::string& detail,
                                 bool session_ready, bool clear_live_state);
  void apply_cloud_token_expired_state();

  mutable std::mutex mutex_{};
  BambuCloudSnapshot snapshot_{};
  mutable std::mutex live_runtime_mutex_{};
  CloudLiveRuntimeState live_runtime_{};
  mutable std::mutex rest_runtime_mutex_{};
  CloudRestRuntimeState rest_runtime_{};
  mutable std::mutex cloud_devices_mutex_{};
  std::vector<CloudDeviceInfo> cloud_devices_{};
  mutable std::mutex pending_config_mutex_{};
  BambuCloudCredentials pending_credentials_{};
  std::string pending_printer_serial_{};
  const ConfigStore* config_store_ = nullptr;
  BambuCloudCredentials credentials_{};
  std::string requested_serial_{};
  std::string resolved_serial_{};
  std::string access_token_{};
  std::string mqtt_username_{};
  int64_t token_expiry_us_ = 0;
  int64_t token_expiry_utc_ = 0;
  policy::RetryBudget http_budget_{};
  policy::RetryBudget auth_budget_{};
  policy::RetryBudget binding_budget_{};
  policy::RetryBudget preview_budget_{};
  policy::RetryBudget core_sync_budget_{};
  bool password_attempt_allowed_ = true;
  policy::HttpFailure last_http_failure_ = policy::HttpFailure::kNone;
  int last_http_status_ = 0;
  esp_err_t last_transport_error_ = ESP_OK;
  std::atomic<uint32_t> operation_id_{0};
  std::atomic<uint32_t> active_operation_id_{0};
  TaskHandle_t task_handle_ = nullptr;
  esp_mqtt_client_handle_t mqtt_client_ = nullptr;
  std::string mqtt_client_id_{};
  std::string mqtt_report_topic_{};
  std::string mqtt_bound_serial_{};
  BambuCloudCredentials mqtt_bound_owner_{};
  std::string mqtt_last_lan_host_{};
  struct LanDiscovery {
    PrinterProfile profile;
    BambuCloudCredentials owner;
  };
  LatestMailbox<LanDiscovery> lan_discovery_;
  std::string mqtt_request_topic_{};
  MqttFragments incoming_;
  std::atomic<bool> mqtt_connected_{false};
  std::atomic<bool> mqtt_subscription_acknowledged_{false};
  std::atomic<bool> network_ready_{false};
  std::atomic<bool> low_power_mode_{false};
  std::atomic<bool> fetch_paused_{false};
  std::atomic<bool> live_mqtt_enabled_{true};
  std::atomic<bool> preview_fetch_enabled_{false};
  std::atomic<bool> reload_requested_{false};
  std::atomic<bool> reconfigure_requested_{false};
  std::atomic<bool> mqtt_stop_requested_{false};
  std::atomic<bool> received_live_payload_{false};
  std::atomic<bool> initial_sync_sent_{false};
  std::function<void(bool online)> printer_presence_callback_{};
  std::atomic<bool> delayed_start_sent_{false};
  std::atomic<uint32_t> initial_sync_tick_{0};
  std::atomic<bool> live_runtime_dirty_{false};
  std::atomic<bool> rest_runtime_dirty_{false};
  std::atomic<bool> mqtt_auth_recovery_requested_{false};
  std::atomic<int> mqtt_auth_connect_return_code_{
      static_cast<int>(MQTT_CONNECTION_ACCEPTED)};
  std::atomic<int64_t> mqtt_auth_retry_not_before_us_{0};
  // Exponential backoff applied when esp_mqtt_client_init/start fails (most
  // commonly because internal heap is too low to spawn the 10 KB MQTT task,
  // e.g. when the printer is off and many transports queue up). Without this
  // gate the cloud task would call esp_mqtt_client_start() ~once per second
  // and spam the log with "Error create mqtt task".
  std::atomic<int64_t> mqtt_start_backoff_until_us_{0};
  uint32_t mqtt_start_backoff_attempts_{0};
  // Reconnect-storm telemetry counters (see MqttTelemetry).
  std::atomic<uint32_t> mqtt_consecutive_failures_{0};
  std::atomic<uint32_t> mqtt_total_failures_{0};
  std::atomic<uint32_t> mqtt_total_successes_{0};
  uint64_t mqtt_start_ms_ = 0;  // worker-owned, includes pre-callback initialization
  MqttHandshake handshake_{};
  MqttAttempt attempt_{};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> transport_failed_{false};
  std::atomic<bool> job_seen_{false};
  std::atomic<uint64_t> mqtt_last_success_ms_{0};
  std::atomic<uint64_t> mqtt_last_failure_ms_{0};
  std::atomic<uint32_t> mqtt_current_backoff_ms_{0};
  mutable std::mutex auth_mutex_{};
  AuthMode auth_mode_ = AuthMode::kPassword;
  std::string tfa_key_{};
  std::string pending_verification_code_{};
  std::string cached_preview_url_{};
  std::shared_ptr<std::vector<uint8_t>> cached_preview_blob_{};
};

}  // namespace printsphere
