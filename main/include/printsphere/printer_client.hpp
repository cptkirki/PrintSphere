#pragma once
#include "printsphere/command_tracker.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>

#include "esp_err.h"
#include "mqtt_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "printsphere/config_store.hpp"
#include "printsphere/mqtt_fragments.hpp"
#include "printsphere/mqtt_telemetry.hpp"
#include "printsphere/mqtt_retry.hpp"
#include "printsphere/printer_report.hpp"

struct cJSON;

namespace printsphere {

class PrinterClient {
 public:
  PrinterClient() = default;

  void configure(PrinterConnection connection);
  bool is_configured() const;
  // Notify the client about Wi-Fi station link state. A transition from
  // not-ready → ready also acts as an implicit presence hint (see
  // notify_cloud_presence()) so that we don't sit in a 30 s backoff window when
  // Wi-Fi comes back.
  void set_network_ready(bool ready);
  // Hook driven by the Bambu Cloud MQTT feed: when the cloud reports that the
  // printer has just come back online (`client.connected`), we can short-circuit
  // the current reconnect backoff and attempt a local connection immediately
  // instead of waiting for the next TCP-probe cycle. Called with online=false
  // on `client.disconnected` for logging / future offline handling. Safe to
  // call from the cloud MQTT task context; only touches atomics.
  void notify_cloud_presence(bool online);
  bool queue_command(const PrinterCommand& request);
  esp_err_t start();
  PrinterSnapshot snapshot() const;
  // Reconnect-storm telemetry snapshot (safe from any task).
  MqttTelemetry mqtt_telemetry() const;
  struct LocalPrinterRuntimeState : ReportState {
    PrinterConnectionState connection = PrinterConnectionState::kBooting;
    PrinterModel local_model = PrinterModel::kUnknown;
    SourceCapabilities local_capabilities{};
    bool local_configured = false;
    bool local_connected = false;
    uint64_t local_last_update_ms = 0;
    bool local_mqtt_signature_required = false;
    bool print_active = false;
    bool warn_hms = false;
    bool show_stop_banner = false;
    std::array<char, 96> detail{};
    std::array<char, 24> resolved_serial{};
    std::array<char, 128> gcode_file{};
    std::array<char, 96> camera_rtsp_url{};
  };
 private:
  CommandTracker command_tracker_{};
  static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id,
                                 void* event_data);
  static void task_entry(void* context);
  void handle_mqtt_event(esp_mqtt_event_handle_t event);
  void handle_report_payload(const char* payload, size_t length);
  void task_loop();
  void stop_client();
  void process_command();
  PrinterConnection desired_connection() const;
  void set_waiting_snapshot(const PrinterConnection& connection);
  bool publish_request(const char* payload);
  void request_initial_sync();
  static std::string preview_hint_for(const std::string& gcode_file);
  static std::string json_string(const cJSON* object, const char* key,
                                 const std::string& fallback = {});
  LocalPrinterRuntimeState runtime_state_copy() const;
  void store_runtime_state(LocalPrinterRuntimeState&& runtime, bool notify_task);
  void publish_runtime_snapshot();
  PrinterSnapshot build_snapshot_from_runtime(const LocalPrinterRuntimeState& runtime) const;
  void wake_task();

  mutable std::mutex config_mutex_{};
  PrinterConnection desired_connection_{};
  PrinterConnection active_connection_{};
  PrinterStateStore state_{};
  mutable std::mutex runtime_mutex_{};
  LocalPrinterRuntimeState runtime_state_{};
  TaskHandle_t task_handle_ = nullptr;
  esp_mqtt_client_handle_t client_ = nullptr;
  std::string client_id_{};
  std::string report_topic_{};
  std::string request_topic_{};
  MqttFragments incoming_;
  std::atomic<bool> mqtt_connected_{false};
  // Used to classify errors within the current session.
  std::atomic<bool> session_ever_established_{false};
  std::atomic<bool> received_payload_{false};
  std::atomic<bool> subscription_acknowledged_{false};
  std::atomic<bool> initial_sync_sent_{false};
  std::atomic<bool> delayed_pushall_sent_{false};
  std::atomic<bool> first_payload_observed_{false};
  std::atomic<bool> network_ready_{false};
  std::atomic<bool> reconfigure_requested_{false};
  std::atomic<bool> presence_hint_{false};
  std::atomic<bool> session_ready_{false};
  std::atomic<uint32_t> last_message_tick_{0};
  std::atomic<uint32_t> initial_sync_tick_{0};
  std::atomic<uint32_t> connection_state_tick_{0};
  std::atomic<uint32_t> watchdog_probe_tick_{0};
  std::atomic<uint32_t> periodic_pushall_tick_{0};
  std::atomic<bool> runtime_dirty_{false};
  std::atomic<uint32_t> consecutive_mqtt_errors_{0};
  std::atomic<uint64_t> retry_deadline_ms_{0};
  std::atomic<uint32_t> mqtt_total_failures_{0};
  std::atomic<uint32_t> mqtt_total_successes_{0};
  MqttHandshake handshake_{};
  MqttAttempt attempt_{};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> transport_failed_{false};
  std::atomic<bool> job_seen_{false};
  std::atomic<uint64_t> mqtt_last_success_ms_{0};
  std::atomic<uint64_t> mqtt_last_failure_ms_{0};
  std::atomic<uint32_t> mqtt_current_backoff_ms_{0};
};

}  // namespace printsphere
