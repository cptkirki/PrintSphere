#include "printsphere/tls_io.hpp"
#include "printsphere/cloud_lan.hpp"
#include "printsphere/utf8.hpp"
#include "printsphere/bambu_cloud_client.hpp"
#include "printsphere/client_task.hpp"
#include "printsphere/memory.hpp"
#include "printsphere/mqtt_command.hpp"
#include "printsphere/mqtt_report.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "cJSON.h"
#include "printsphere/bambu_status.hpp"
#include "printsphere/error_lookup.hpp"
#include "printsphere/status_resolver.hpp"
#include "esp_crt_bundle.h"
#include "printsphere/time_sync.hpp"
#include <ctime>
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_tls.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mbedtls/base64.h"

namespace printsphere {

namespace {

constexpr char kTag[] = "printsphere.cloud";
constexpr char kLoginPath[] = "/v1/user-service/user/login";
constexpr char kTfaLoginPath[] = "/api/sign-in/tfa";
constexpr char kEmailCodePath[] = "/v1/user-service/user/sendemail/code";
constexpr char kSmsCodePath[] = "/v1/user-service/user/sendsmscode";
constexpr char kBindPath[] = "/v1/iot-service/api/user/bind";
constexpr char kPreferencePath[] = "/v1/design-user-service/my/preference";
constexpr char kTasksPath[] = "/v1/user-service/my/tasks?limit=10";
constexpr uint16_t kCloudMqttPort = 8883;
constexpr char kGetVersion[] = "{\"info\":{\"sequence_id\":\"0\",\"command\":\"get_version\"}}";
constexpr char kPushAll[] = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}";
constexpr size_t kMaxPreviewBytes = 256 * 1024;
constexpr size_t kPreviewPersistentReserveBytes = 20 * 1024;
constexpr size_t kPreviewRangeChunkBytes = 4 * 1024;
constexpr TickType_t kCloudInitialSyncRetryDelay = pdMS_TO_TICKS(3000);
constexpr TickType_t kCloudInitialSyncTimeout = pdMS_TO_TICKS(12000);
constexpr TickType_t kCloudInitialSyncBackoffShort = pdMS_TO_TICKS(15000);
constexpr TickType_t kCloudInitialSyncBackoffMedium = pdMS_TO_TICKS(30000);
constexpr TickType_t kCloudInitialSyncBackoffLong = pdMS_TO_TICKS(60000);
constexpr TickType_t kCloudInitialSyncBackoffMax = pdMS_TO_TICKS(180000);
constexpr TickType_t kCloudStatusPollIdle = pdMS_TO_TICKS(30000);
constexpr TickType_t kCloudStatusPollActive = pdMS_TO_TICKS(5000);
constexpr TickType_t kCloudStatusPollLowPower = pdMS_TO_TICKS(180000);
constexpr TickType_t kCloudInitialPreviewDelay = pdMS_TO_TICKS(8000);
constexpr TickType_t kCloudPreviewWakePoll = pdMS_TO_TICKS(2000);
constexpr int64_t kCloudPreviewRetryBackoffUs = 30000000LL;
constexpr int kCloudAuthRetryBackoffSeconds = 30;
constexpr int64_t kCloudAuthRetryBackoffUs =
    static_cast<int64_t>(kCloudAuthRetryBackoffSeconds) * 1000000LL;
constexpr uint64_t kCloudLiveDataFreshMs = 120000ULL;
constexpr size_t kMaxJsonResponseBytes = 96U * 1024U;

struct HttpHeaderContext {
  std::string token;
  std::string csrf;
  std::string content_type;
  uint32_t retry_after = 0;
};
esp_err_t cloud_header_handler(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_HEADER || !event->user_data ||
      !event->header_key || !event->header_value) return ESP_OK;
  auto& context = *static_cast<HttpHeaderContext*>(event->user_data);
  const std::string value(event->header_value);
  if (strcasecmp(event->header_key, "Content-Type") == 0) context.content_type = value;
  if (strcasecmp(event->header_key, "Retry-After") == 0) {
    context.retry_after = policy::retry_after_seconds(value, static_cast<int64_t>(std::time(nullptr)));
  }
  if (strcasecmp(event->header_key, "Set-Cookie") == 0 && value.size() <= 8192) {
    const auto separator = value.find(';');
    const std::string pair = value.substr(0, separator);
    if (pair.rfind("token=", 0) == 0 && pair.size() > 6) context.token = pair.substr(6);
    if (pair.rfind("bbl_csrf_token=", 0) == 0) context.csrf = pair.substr(15);
  }
  return ESP_OK;
}
void set_cloud_headers(esp_http_client_handle_t client) {
  esp_http_client_set_header(client, "User-Agent", "PrintSphere/" PRINTSPHERE_RELEASE_VERSION);
  esp_http_client_set_header(client, "X-BBL-Client-Name", "PrintSphere");
  esp_http_client_set_header(client, "X-BBL-Client-Type", "monitor");
  esp_http_client_set_header(client, "X-BBL-Client-Version", PRINTSPHERE_RELEASE_VERSION);
  esp_http_client_set_header(client, "Accept", "application/json");
  esp_http_client_set_header(client, "Accept-Encoding", "identity");
  esp_http_client_set_header(client, "Content-Type", "application/json");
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

void log_wifi_link_diagnostics(const char* context) {
  wifi_ap_record_t ap = {};
  const esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
  if (err != ESP_OK) {
    ESP_LOGW(kTag, "%s Wi-Fi link info unavailable: %s",
             context != nullptr ? context : "Cloud MQTT", esp_err_to_name(err));
    return;
  }

  ESP_LOGW(kTag,
           "%s Wi-Fi link: rssi=%d dBm (%s) channel=%u second=%s",
           context != nullptr ? context : "Cloud MQTT", static_cast<int>(ap.rssi),
           wifi_rssi_quality_label(ap.rssi), static_cast<unsigned int>(ap.primary),
           wifi_second_channel_name(ap.second));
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



const char* ram_region(const void* ptr) {
  if (ptr == nullptr) return "null";
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
  return esp_ptr_external_ram(ptr) ? "psram" : "internal";
#else
  return "internal";
#endif
}

size_t allocated_size(const void* ptr) {
  return ptr == nullptr ? 0U : heap_caps_get_allocated_size(const_cast<void*>(ptr));
}

void log_heap_diag(const char* context) {
  ESP_LOGV(kTag,
           "[RAM] %s: int_free=%u int_largest=%u dma_free=%u dma_largest=%u "
           "psram_free=%u psram_largest=%u",
           context != nullptr ? context : "-",
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
}

void log_blob_diag(const char* context, const std::shared_ptr<std::vector<uint8_t>>& blob) {
  const void* data = blob && !blob->empty() ? blob->data() : nullptr;
  ESP_LOGV(kTag,
           "[RAM] %s: size=%u capacity=%u alloc=%u ram=%s data=%p",
           context != nullptr ? context : "-",
           static_cast<unsigned>(blob ? blob->size() : 0U),
           static_cast<unsigned>(blob ? blob->capacity() : 0U),
           static_cast<unsigned>(allocated_size(data)),
           ram_region(data), data);
  log_heap_diag(context);
}

TickType_t cloud_initial_sync_backoff(uint32_t failures) {
  if (failures <= 1U) {
    return kCloudInitialSyncBackoffShort;
  }
  if (failures <= 2U) {
    return kCloudInitialSyncBackoffMedium;
  }
  if (failures <= 4U) {
    return kCloudInitialSyncBackoffLong;
  }
  return kCloudInitialSyncBackoffMax;
}

const char* cloud_api_base(CloudRegion region) {
  switch (region) {
    case CloudRegion::kCN:
      return "https://api.bambulab.cn";
    case CloudRegion::kUS:
    case CloudRegion::kEU:
    default:
      return "https://api.bambulab.com";
  }
}

const char* cloud_site_base(CloudRegion region) {
  switch (region) {
    case CloudRegion::kCN:
      return "https://bambulab.cn";
    case CloudRegion::kUS:
    case CloudRegion::kEU:
    default:
      return "https://bambulab.com";
  }
}

const char* cloud_mqtt_host(CloudRegion region) {
  switch (region) {
    case CloudRegion::kCN:
      return "cn.mqtt.bambulab.com";
    case CloudRegion::kUS:
    case CloudRegion::kEU:
    default:
      return "us.mqtt.bambulab.com";
  }
}

CloudSetupStage setup_stage_for_session_state(bool configured, bool connected,
                                              bool verification_required, bool tfa_required,
                                              bool session_ready,
                                              const std::string& detail) {
  if (!configured) {
    return CloudSetupStage::kIdle;
  }
  if (verification_required) {
    return tfa_required ? CloudSetupStage::kTfaRequired
                        : CloudSetupStage::kEmailCodeRequired;
  }
  if (connected) {
    return CloudSetupStage::kConnected;
  }
  const std::string normalized = normalize_bambu_status_token(detail);
  if (normalized == "LOGGING IN TO BAMBU CLOUD") {
    return CloudSetupStage::kLoggingIn;
  }
  if (normalized.find("FAILED") != std::string::npos ||
      normalized.find("REJECTED") != std::string::npos ||
      normalized.find("INCORRECT") != std::string::npos ||
      normalized.find("EXPIRED") != std::string::npos ||
      normalized.find("TOKEN EXPIRED") != std::string::npos) {
    return CloudSetupStage::kFailed;
  }
  if (session_ready) {
    return CloudSetupStage::kBindingPrinter;
  }
  return CloudSetupStage::kIdle;
}

std::string cloud_api_url(CloudRegion region, const char* path) {
  return std::string(cloud_api_base(region)) + (path != nullptr ? path : "");
}

std::string cloud_site_url(CloudRegion region, const char* path) {
  return std::string(cloud_site_base(region)) + (path != nullptr ? path : "");
}

struct PreviewDownloadContext {
  std::vector<uint8_t>* buffer = nullptr;
  size_t max_bytes = 0;
  bool overflow = false;
};

struct ParsedHttpsUrl {
  std::string host;
  std::string target;
  int port = 443;
};

std::string preview_cache_key(const std::string& url) {
  const std::string::size_type query_pos = url.find('?');
  if (query_pos == std::string::npos) {
    return url;
  }
  return url.substr(0, query_pos);
}

bool prefers_ranged_preview_download(const std::string& url) {
  return url.find("amazonaws.com/") != std::string::npos &&
         url.find("X-Amz-Algorithm=") != std::string::npos;
}

esp_err_t preview_http_event_handler(esp_http_client_event_t* event) {
  auto* context = static_cast<PreviewDownloadContext*>(event->user_data);
  if (context == nullptr || context->buffer == nullptr) {
    return ESP_OK;
  }

  if (event->event_id != HTTP_EVENT_ON_DATA || event->data == nullptr || event->data_len <= 0) {
    return ESP_OK;
  }

  if (context->buffer->empty()) {
    const int64_t content_length = esp_http_client_get_content_length(event->client);
    if (content_length > 0 && content_length <= static_cast<int64_t>(context->max_bytes)) {
      context->buffer->reserve(static_cast<size_t>(content_length));
    }
  }

  const size_t next_size = context->buffer->size() + static_cast<size_t>(event->data_len);
  if (next_size > context->max_bytes) {
    context->overflow = true;
    return ESP_FAIL;
  }

  const auto* data = static_cast<const uint8_t*>(event->data);
  context->buffer->insert(context->buffer->end(), data, data + event->data_len);
  return ESP_OK;
}

bool parse_https_url(const std::string& url, ParsedHttpsUrl* parsed) {
  if (parsed == nullptr) {
    return false;
  }

  constexpr std::string_view kHttpsPrefix = "https://";
  if (!url.starts_with(kHttpsPrefix)) {
    return false;
  }

  const size_t authority_start = kHttpsPrefix.size();
  const size_t path_start = url.find('/', authority_start);
  const std::string authority =
      (path_start == std::string::npos) ? url.substr(authority_start)
                                        : url.substr(authority_start, path_start - authority_start);
  if (authority.empty()) {
    return false;
  }

  const size_t colon_pos = authority.rfind(':');
  if (colon_pos != std::string::npos) {
    parsed->host = authority.substr(0, colon_pos);
    const std::string port_text = authority.substr(colon_pos + 1);
    if (parsed->host.empty() || port_text.empty()) {
      return false;
    }
    parsed->port = std::atoi(port_text.c_str());
    if (parsed->port <= 0) {
      return false;
    }
  } else {
    parsed->host = authority;
    parsed->port = 443;
  }

  parsed->target = (path_start == std::string::npos) ? "/" : url.substr(path_start);
  return !parsed->host.empty() && !parsed->target.empty();
}

std::string header_value_ci(std::string_view headers, std::string_view key) {
  std::string lower_headers(headers);
  std::transform(lower_headers.begin(), lower_headers.end(), lower_headers.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  std::string lower_key(key);
  std::transform(lower_key.begin(), lower_key.end(), lower_key.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  lower_key += ":";

  const size_t key_pos = lower_headers.find(lower_key);
  if (key_pos == std::string::npos) {
    return {};
  }

  const size_t value_start = key_pos + lower_key.size();
  const size_t value_end = lower_headers.find("\r\n", value_start);
  const size_t slice_end = (value_end == std::string::npos) ? headers.size() : value_end;

  std::string value(headers.substr(value_start, slice_end - value_start));
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.erase(value.begin());
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  return value;
}

int parse_status_code(std::string_view status_line) {
  const size_t first_space = status_line.find(' ');
  if (first_space == std::string::npos) {
    return 0;
  }
  const size_t second_space = status_line.find(' ', first_space + 1);
  const std::string code_text =
      std::string(status_line.substr(first_space + 1, second_space - (first_space + 1)));
  return std::atoi(code_text.c_str());
}

int lifecycle_priority(PrintLifecycleState lifecycle) {
  switch (lifecycle) {
    case PrintLifecycleState::kPrinting:
      return 600;
    case PrintLifecycleState::kPreparing:
      return 500;
    case PrintLifecycleState::kPaused:
      return 450;
    case PrintLifecycleState::kError:
      return 300;
    case PrintLifecycleState::kFinished:
      return 200;
    case PrintLifecycleState::kIdle:
      return 100;
    case PrintLifecycleState::kUnknown:
    default:
      return 0;
  }
}

uint64_t now_ms() {
  return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

SourceCapabilities cloud_live_capabilities() {
  SourceCapabilities capabilities;
  capabilities.status = true;
  capabilities.metrics = true;
  capabilities.temperatures = true;
  capabilities.hms = true;
  capabilities.print_error = true;
  return capabilities;
}

SourceCapabilities cloud_rest_capabilities() {
  SourceCapabilities capabilities;
  capabilities.preview = true;
  return capabilities;
}

SourceCapabilities merge_capabilities(const SourceCapabilities& primary,
                                      const SourceCapabilities& secondary) {
  SourceCapabilities merged;
  merged.status = primary.status || secondary.status;
  merged.metrics = primary.metrics || secondary.metrics;
  merged.temperatures = primary.temperatures || secondary.temperatures;
  merged.preview = primary.preview || secondary.preview;
  merged.hms = primary.hms || secondary.hms;
  merged.print_error = primary.print_error || secondary.print_error;
  merged.camera_jpeg_socket = primary.camera_jpeg_socket || secondary.camera_jpeg_socket;
  merged.camera_rtsp = primary.camera_rtsp || secondary.camera_rtsp;
  merged.developer_mode_required =
      primary.developer_mode_required || secondary.developer_mode_required;
  return merged;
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

bool is_recent_live_data(uint64_t last_update_ms) {
  if (last_update_ms == 0) {
    return false;
  }
  const uint64_t current_ms = now_ms();
  if (current_ms < last_update_ms) {
    return false;
  }
  return (current_ms - last_update_ms) <= kCloudLiveDataFreshMs;
}

bool split_jwt_payload(const std::string& token, std::string* payload_b64) {
  if (payload_b64 == nullptr) {
    return false;
  }

  const size_t first_dot = token.find('.');
  if (first_dot == std::string::npos) {
    return false;
  }
  const size_t second_dot = token.find('.', first_dot + 1U);
  if (second_dot == std::string::npos || second_dot <= first_dot + 1U) {
    return false;
  }

  *payload_b64 = token.substr(first_dot + 1U, second_dot - first_dot - 1U);
  return !payload_b64->empty();
}

std::string decode_username_from_access_token(const std::string& token) {
  std::string payload_b64;
  if (!split_jwt_payload(token, &payload_b64)) {
    return {};
  }

  std::replace(payload_b64.begin(), payload_b64.end(), '-', '+');
  std::replace(payload_b64.begin(), payload_b64.end(), '_', '/');
  while ((payload_b64.size() % 4U) != 0U) {
    payload_b64.push_back('=');
  }

  std::vector<unsigned char> decoded(payload_b64.size());
  size_t decoded_len = 0;
  const int decode_result =
      mbedtls_base64_decode(decoded.data(), decoded.size(), &decoded_len,
                            reinterpret_cast<const unsigned char*>(payload_b64.data()),
                            payload_b64.size());
  if (decode_result != 0 || decoded_len == 0U) {
    return {};
  }

  const std::string payload(reinterpret_cast<const char*>(decoded.data()), decoded_len);
  cJSON* root = cJSON_ParseWithLength(payload.data(), payload.size());
  if (root == nullptr) {
    return {};
  }

  std::string username;
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "username");
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    username = item->valuestring;
  }
  if (username.empty()) {
    int64_t uid = -1;
    const cJSON* uid_item = cJSON_GetObjectItemCaseSensitive(root, "uid");
    if (cJSON_IsNumber(uid_item)) {
      uid = static_cast<int64_t>(uid_item->valuedouble);
    } else if (cJSON_IsString(uid_item) && uid_item->valuestring != nullptr) {
      uid = std::strtoll(uid_item->valuestring, nullptr, 10);
    }
    if (uid > 0) {
      username = "u_" + std::to_string(uid);
    }
  }
  cJSON_Delete(root);
  return username;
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

bool parse_int_text(const char* text, int* value) {
  if (text == nullptr || value == nullptr) {
    return false;
  }

  while (*text != '\0' && std::isspace(static_cast<unsigned char>(*text)) != 0) {
    ++text;
  }
  const char* start = text;
  if (*start == '\0') {
    return false;
  }

  const char* digits = start;
  if (*digits == '+' || *digits == '-') {
    ++digits;
  }
  if (*digits == '\0') {
    return false;
  }

  bool all_hex = true;
  size_t digit_count = 0;
  for (const char* cursor = digits; *cursor != '\0'; ++cursor) {
    if (std::isspace(static_cast<unsigned char>(*cursor)) != 0) {
      break;
    }
    if (!std::isxdigit(static_cast<unsigned char>(*cursor))) {
      all_hex = false;
      break;
    }
    ++digit_count;
  }

  const bool explicit_hex = (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'));
  const int base = (explicit_hex || (all_hex && digit_count >= 8U)) ? 16 : 10;
  char* end = nullptr;
  long parsed = std::strtol(start, &end, base);
  if (end == nullptr || end == start) {
    return false;
  }
  *value = static_cast<int>(parsed);
  return true;
}

bool json_int_like(const cJSON* item, int* value) {
  if (item == nullptr || value == nullptr) {
    return false;
  }
  if (cJSON_IsNumber(item)) {
    *value = item->valueint;
    return true;
  }
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    return parse_int_text(item->valuestring, value);
  }
  return false;
}

bool json_float_like(const cJSON* item, float* value) {
  if (item == nullptr || value == nullptr) {
    return false;
  }
  if (cJSON_IsNumber(item)) {
    *value = static_cast<float>(item->valuedouble);
    return true;
  }
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    char* end = nullptr;
    const float parsed = std::strtof(item->valuestring, &end);
    if (end != nullptr && end != item->valuestring) {
      *value = parsed;
      return true;
    }
  }
  return false;
}

const cJSON* child_object_local(const cJSON* object, const char* key) {
  if (object == nullptr || key == nullptr) {
    return nullptr;
  }
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsObject(item) ? item : nullptr;
}

PrinterModel detect_cloud_model(const cJSON* item, PrinterModel fallback) {
  if (item == nullptr) {
    return fallback;
  }

  const cJSON* print_history = child_object_local(item, "print_history_info") != nullptr
                                   ? child_object_local(item, "print_history_info")
                                   : child_object_local(item, "printHistoryInfo");
  const cJSON* subtask = print_history != nullptr ? child_object_local(print_history, "subtask") : nullptr;
  const char* keys[] = {"dev_product_name", "device_name",  "product_name", "productName",
                        "printer_type",     "printerType",  "model",        "series",
                        "name"};

  for (const cJSON* source : {item, print_history, subtask}) {
    if (source == nullptr) {
      continue;
    }
    for (const char* key : keys) {
      if (const PrinterModel model = bambu_model_from_product_name(json_string_local(source, key, {}));
          model != PrinterModel::kUnknown) {
        return model;
      }
    }
  }

  return fallback;
}

}  // namespace

const char* to_string(CloudSetupStage stage) {
  switch (stage) {
    case CloudSetupStage::kLoggingIn:
      return "logging_in";
    case CloudSetupStage::kEmailCodeRequired:
      return "email_code_required";
    case CloudSetupStage::kTfaRequired:
      return "tfa_required";
    case CloudSetupStage::kCodeSubmitted:
      return "code_submitted";
    case CloudSetupStage::kBindingPrinter:
      return "binding_printer";
    case CloudSetupStage::kConnectingMqtt:
      return "connecting_mqtt";
    case CloudSetupStage::kConnected:
      return "connected";
    case CloudSetupStage::kFailed:
      return "failed";
    case CloudSetupStage::kIdle:
    default:
      return "idle";
  }
}

void BambuCloudClient::configure(BambuCloudCredentials credentials, std::string printer_serial) {
  operation_id_.fetch_add(1);
  const bool can_apply_inline =
      task_handle_ == nullptr || xTaskGetCurrentTaskHandle() == task_handle_;
  if (!can_apply_inline) {
    {
      std::lock_guard<std::mutex> lock(pending_config_mutex_);
      pending_credentials_ = std::move(credentials);
      pending_printer_serial_ = std::move(printer_serial);
      reconfigure_requested_ = true;
    }
    xTaskNotifyGive(task_handle_);
    return;
  }

  apply_configuration(std::move(credentials), std::move(printer_serial));
}

void BambuCloudClient::apply_configuration(BambuCloudCredentials credentials,
                                           std::string printer_serial) {
  stop_mqtt_client();
  mqtt_consecutive_failures_ = 0;
  mqtt_start_backoff_until_us_ = 0;
  mqtt_current_backoff_ms_ = 0;
  mqtt_start_backoff_attempts_ = 0;
  active_operation_id_ = operation_id_.load();
  credentials_ = std::move(credentials);
  requested_serial_ = std::move(printer_serial);
  resolved_serial_.clear();
  { std::lock_guard<std::mutex> lock(cloud_devices_mutex_); cloud_devices_.clear(); }
  cached_preview_url_.clear();
  cached_preview_blob_.reset();
  clear_auth_state();
  password_attempt_allowed_ = true;
  binding_budget_.reset(); preview_budget_.reset();
  mqtt_username_.clear();
  mqtt_auth_recovery_requested_ = false;
  mqtt_auth_connect_return_code_ = static_cast<int>(MQTT_CONNECTION_ACCEPTED);
  mqtt_auth_retry_not_before_us_ = 0;

  access_token_.clear();
  token_expiry_us_ = 0;
  if (config_store_ != nullptr) {
    access_token_ = config_store_->load_cloud_access_token();
    if (!access_token_.empty()) {
      accept_token(access_token_, 0);
      const int64_t stored_expiry = config_store_->load_cloud_token_expiry();
      if (stored_expiry > 0) token_expiry_utc_ = stored_expiry;
    }
  }

  BambuCloudSnapshot snapshot;
  snapshot.operation_id = active_operation_id_.load();
  snapshot.configured = credentials_.can_password_login() || !access_token_.empty();
  snapshot.connected = false;
  snapshot.session_connected = !access_token_.empty();
  if (!snapshot.configured) {
    snapshot.detail = credentials_.has_identity() ? "Bambu Cloud password required in setup portal"
                                                  : "Cloud login not configured";
    snapshot.setup_stage = CloudSetupStage::kIdle;
  } else if (!access_token_.empty()) {
    snapshot.detail = "Restored Bambu Cloud session";
    snapshot.setup_stage = CloudSetupStage::kBindingPrinter;
  } else {
    snapshot.detail = "Waiting for Wi-Fi for Bambu Cloud";
    snapshot.setup_stage = CloudSetupStage::kIdle;
  }
  snapshot.capabilities = merge_capabilities(cloud_live_capabilities(), cloud_rest_capabilities());
  snapshot.resolved_serial = requested_serial_;
  const BambuCloudSnapshot initial_snapshot = snapshot;
  set_snapshot(std::move(snapshot));

  CloudLiveRuntimeState runtime{};
  runtime.configured = initial_snapshot.configured;
  runtime.connected = false;
  runtime.setup_stage = CloudSetupStage::kIdle;
  runtime.model = initial_snapshot.model;
  runtime.capabilities = cloud_live_capabilities();
  copy_text(&runtime.detail, initial_snapshot.detail);
  copy_text(&runtime.resolved_serial, initial_snapshot.resolved_serial);
  {
    std::lock_guard<std::mutex> lock(live_runtime_mutex_);
    live_runtime_ = runtime;
  }
  live_runtime_dirty_ = false;

  CloudRestRuntimeState rest{};
  rest.configured = initial_snapshot.configured;
  rest.session_ready = false;
  rest.verification_required = false;
  rest.tfa_required = false;
  rest.setup_stage = initial_snapshot.setup_stage;
  rest.model = initial_snapshot.model;
  rest.capabilities = cloud_rest_capabilities();
  copy_text(&rest.detail, initial_snapshot.detail);
  copy_text(&rest.resolved_serial, initial_snapshot.resolved_serial);
  {
    std::lock_guard<std::mutex> lock(rest_runtime_mutex_);
    rest_runtime_ = std::move(rest);
  }
  rest_runtime_dirty_ = false;
}

void BambuCloudClient::submit_verification_code(std::string code) {
  active_operation_id_ = operation_id_.fetch_add(1) + 1;
  {
    std::lock_guard<std::mutex> lock(auth_mutex_);
    pending_verification_code_ = std::move(code);
  }
  CloudRestRuntimeState rest = rest_runtime_copy();
  rest.configured = true;
  rest.session_ready = false;
  rest.verification_required = false;
  rest.tfa_required = false;
  rest.setup_stage = CloudSetupStage::kCodeSubmitted;
  rest.last_update_ms = now_ms();
  copy_text(&rest.detail, auth_mode() == AuthMode::kTfaCode ? "Submitting Bambu Cloud 2FA code"
                                                            : "Submitting Bambu Cloud verification code");
  store_rest_runtime(std::move(rest), false);
  publish_combined_snapshot();
  if (task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != task_handle_) {
    xTaskNotifyGive(task_handle_);
  }
}

void BambuCloudClient::set_fetch_paused(bool paused) {
  const bool previous = fetch_paused_.exchange(paused);
  if (previous && !paused && task_handle_ != nullptr) {
    xTaskNotifyGive(task_handle_);
  }
}

void BambuCloudClient::set_preview_fetch_enabled(bool enabled) {
  const bool previous = preview_fetch_enabled_.exchange(enabled);
  if (!previous && enabled && task_handle_ != nullptr) {
    xTaskNotifyGive(task_handle_);
  }
}

esp_err_t BambuCloudClient::start() {
  return start_client_task(&BambuCloudClient::task_entry, "bambu_cloud", 16384, this, 4, task_handle_);
}

BambuCloudSnapshot BambuCloudClient::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto result = snapshot_;
  const auto command = command_tracker_.snapshot(now_ms());
  result.command_pending = command.busy;
  result.command_detail = command.detail;
  return result;
}

BambuCloudSnapshot BambuCloudClient::refreshed_snapshot() {
  publish_combined_snapshot();
  return snapshot();
}

std::vector<CloudDeviceInfo> BambuCloudClient::get_cloud_devices() const {
  std::lock_guard<std::mutex> lock(cloud_devices_mutex_);
  return cloud_devices_;
}

BambuCloudClient::CloudLiveRuntimeState BambuCloudClient::live_runtime_copy() const {
  std::lock_guard<std::mutex> lock(live_runtime_mutex_);
  return live_runtime_;
}

void BambuCloudClient::store_live_runtime(CloudLiveRuntimeState&& runtime, bool notify_task) {
  {
    std::lock_guard<std::mutex> lock(live_runtime_mutex_);
    live_runtime_ = std::move(runtime);
  }
  live_runtime_dirty_ = true;
  const bool cross_task =
      notify_task && task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != task_handle_;
  if (cross_task) {
    publish_combined_snapshot();
    xTaskNotifyGive(task_handle_);
  }
}

BambuCloudClient::CloudRestRuntimeState BambuCloudClient::rest_runtime_copy() const {
  std::lock_guard<std::mutex> lock(rest_runtime_mutex_);
  return rest_runtime_;
}

void BambuCloudClient::store_rest_runtime(CloudRestRuntimeState&& runtime, bool notify_task) {
  {
    std::lock_guard<std::mutex> lock(rest_runtime_mutex_);
    rest_runtime_ = std::move(runtime);
  }
  rest_runtime_dirty_ = true;
  const bool cross_task =
      notify_task && task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != task_handle_;
  if (cross_task) {
    publish_combined_snapshot();
  }
  if (cross_task) {
    xTaskNotifyGive(task_handle_);
  }
}

void BambuCloudClient::apply_cloud_session_state(bool configured, bool connected,
                                                 bool verification_required, bool tfa_required,
                                                 const std::string& detail, bool session_ready,
                                                 bool clear_live_state) {
  const uint64_t update_ms = now_ms();
  const std::string serial = !resolved_serial_.empty() ? resolved_serial_ : requested_serial_;

  CloudRestRuntimeState rest = rest_runtime_copy();
  rest.configured = configured;
  rest.session_ready = session_ready;
  rest.verification_required = verification_required;
  rest.tfa_required = tfa_required;
  rest.setup_stage =
      setup_stage_for_session_state(configured, connected, verification_required, tfa_required,
                                    session_ready, detail);
  rest.last_update_ms = update_ms;
  rest.http_status = last_http_status_;
  rest.http_failure = policy::failure_name(last_http_failure_);
  rest.capabilities = cloud_rest_capabilities();
  copy_text(&rest.detail, detail);
  if (!serial.empty()) {
    copy_text(&rest.resolved_serial, serial);
  }
  store_rest_runtime(std::move(rest), false);

  CloudLiveRuntimeState live = live_runtime_copy();
  live.configured = configured;
  live.connected = connected;
  live.setup_stage = connected ? CloudSetupStage::kConnected : CloudSetupStage::kIdle;
  live.last_update_ms = update_ms;
  live.capabilities = cloud_live_capabilities();
  if (!serial.empty()) {
    copy_text(&live.resolved_serial, serial);
  }
  if (clear_live_state) {
    live.core_status_updated_ms = 0;
    static_cast<ReportState&>(live) = {};
    live.nozzle_temp_c = 0.0f;
    live.nozzle_temp_updated_ms = 0;
    live.bed_temp_c = 0.0f;
    live.bed_temp_updated_ms = 0;
    live.chamber_temp_c = 0.0f;
    live.chamber_temp_updated_ms = 0;
    live.secondary_nozzle_temp_c = 0.0f;
    live.secondary_nozzle_temp_updated_ms = 0;
    live.non_error_stop = false;
    live.print_error_code = 0;
    live.ams.reset();
    live.hms_codes.clear();
    live.hms_alert_count = 0;
    live.has_error = false;
  }
  copy_text(&live.detail, detail);
  store_live_runtime(std::move(live), false);
  publish_combined_snapshot();
}

void BambuCloudClient::apply_cloud_token_expired_state() {
  apply_cloud_session_state(true, false, false, false, "Bambu Cloud token expired", false, true);
}

void BambuCloudClient::publish_combined_snapshot() {
  const CloudRestRuntimeState rest = rest_runtime_copy();
  const CloudLiveRuntimeState live = live_runtime_copy();
  const bool live_has_recent_data =
      is_recent_live_data(live.core_status_updated_ms);
  const bool live_has_recent_state =
      live.connected || live_has_recent_data;
  const SourceCapabilities live_capabilities =
      live_has_recent_state ? live.capabilities : SourceCapabilities{};
  BambuCloudSnapshot current = snapshot();

  current.http_status = rest.http_status;
  current.http_failure = rest.http_failure;
  current.operation_id = active_operation_id_.load();
  current.configured = rest.configured || live.configured;
  current.connected = live.connected && live_has_recent_data;
  current.printer_online = (rest.session_ready && rest.printer_online) || live_has_recent_data;
  current.session_connected =
      (rest.configured && rest.session_ready && !rest.verification_required && !rest.tfa_required) ||
      current.connected || mqtt_connected_.load() || mqtt_subscription_acknowledged_.load();
  current.verification_required = rest.verification_required;
  current.tfa_required = rest.tfa_required;
  current.setup_stage = rest.setup_stage;
  if (rest.last_update_ms != 0) {
    current.last_update_ms = rest.last_update_ms;
  }
  current.live_data_last_update_ms = live.core_status_updated_ms;
  if (live.model != PrinterModel::kUnknown) {
    current.model = live.model;
  } else if (rest.model != PrinterModel::kUnknown) {
    current.model = rest.model;
  }
  current.capabilities = merge_capabilities(rest.capabilities, live_capabilities);
  if (has_text(rest.detail)) {
    current.detail = text_string(rest.detail);
  }
  if (has_text(rest.resolved_serial)) {
    current.resolved_serial = text_string(rest.resolved_serial);
  }
  current.chamber_light_supported = rest.chamber_light_supported;
  current.has_preview_url = rest.has_preview_url;
  current.preview_blob = rest.preview_blob;
  current.preview_title = rest.preview_title;
  current.estimated_filament_weight_g = rest.estimated_filament_weight_g;
  current.estimated_filament_length_mm = rest.estimated_filament_length_mm;
  if (current.preview_title.empty() && has_text(live.job_name)) {
    current.preview_title = text_string(live.job_name);
  }
  current.print_error_code = 0;
  current.hms_codes.clear();
  current.hms_alert_count = 0;
  current.has_error = false;
  current.non_error_stop = false;

  if (live_has_recent_state && live.last_update_ms != 0) {
    current.last_update_ms = live.last_update_ms;
  }
  if (live_has_recent_state && live.setup_stage != CloudSetupStage::kIdle) {
    current.setup_stage = live.setup_stage;
  }
  if (live_has_recent_state && has_text(live.detail)) {
    current.detail = text_string(live.detail);
  }
  if (live_has_recent_state && has_text(live.resolved_serial)) {
    current.resolved_serial = text_string(live.resolved_serial);
  }
  current.job_id = live.job_id;
  current.job_name = live.job_name.data();
  current.metric_times = live.metric_times;
  current.raw_status = live.raw_status.data();
  current.raw_stage = live.raw_stage.data();
  if (live_has_recent_data && has_text(live.stage)) {
    current.stage = text_string(live.stage);
  }
  if (live_has_recent_data) {
    current.hw_switch_state = live.hw_switch_state;
    current.tray_now = live.tray_now;
    current.tray_tar = live.tray_tar;
    current.ams_status_main = live.ams_status_main;
    current.ams = live.ams;
  } else {
    current.hw_switch_state = -1;
    current.tray_now = -1;
    current.tray_tar = -1;
    current.ams_status_main = -1;
    current.ams.reset();
  }
  if (live_has_recent_state &&
      (live.core_status_updated_ms != 0 || live.progress_percent > 0.0f ||
      live.lifecycle == PrintLifecycleState::kFinished ||
      live.lifecycle == PrintLifecycleState::kIdle ||
      live.lifecycle == PrintLifecycleState::kError)) {
    current.progress_percent = live.progress_percent;
    current.progress_is_download_related = live.progress_is_download_related;
    current.remaining_seconds = live.remaining_seconds;
    current.current_layer = live.current_layer;
    current.total_layers = live.total_layers;
    current.print_error_code = live.print_error_code;
    current.hms_codes = live.hms_codes;
    current.hms_alert_count = live.hms_alert_count;
    current.lifecycle = live.lifecycle;
    current.has_error = live.has_error;
    current.non_error_stop = live.non_error_stop;
  }
  if (live_has_recent_state && (live.nozzle_temp_updated_ms != 0 || live.nozzle_temp_c > 0.0f)) {
    current.nozzle_temp_c = live.nozzle_temp_c;
    current.nozzle_temp_last_update_ms = live.nozzle_temp_updated_ms;
  }
  if (live_has_recent_state && live.active_nozzle_index >= 0) {
    current.active_nozzle_index = live.active_nozzle_index;
  }
  if (live_has_recent_state &&
      (live.secondary_nozzle_temp_updated_ms != 0 || live.secondary_nozzle_temp_c > 0.0f)) {
    current.secondary_nozzle_temp_c = live.secondary_nozzle_temp_c;
    current.secondary_nozzle_temp_last_update_ms = live.secondary_nozzle_temp_updated_ms;
  }
  if (live_has_recent_state && (live.bed_temp_updated_ms != 0 || live.bed_temp_c > 0.0f)) {
    current.bed_temp_c = live.bed_temp_c;
    current.bed_temp_last_update_ms = live.bed_temp_updated_ms;
  }
  if (live_has_recent_state &&
      (live.chamber_temp_updated_ms != 0 || live.chamber_temp_c > 0.0f)) {
    current.chamber_temp_c = live.chamber_temp_c;
    current.chamber_temp_last_update_ms = live.chamber_temp_updated_ms;
  }
  if (live_has_recent_state &&
      (live.chamber_light_supported || live.chamber_light_state_known)) {
    current.chamber_light_supported = current.chamber_light_supported || live.chamber_light_supported;
    current.chamber_light_state_known = live.chamber_light_state_known;
    current.chamber_light_on = live.chamber_light_on;
  }
  if (current.verification_required) {
    current.setup_stage =
        current.tfa_required ? CloudSetupStage::kTfaRequired
                             : CloudSetupStage::kEmailCodeRequired;
  } else if (mqtt_subscription_acknowledged_.load()) {
    current.setup_stage = CloudSetupStage::kConnected;
  } else if (mqtt_connected_.load()) {
    current.setup_stage = CloudSetupStage::kConnectingMqtt;
  } else if (current.connected) {
    current.setup_stage = CloudSetupStage::kConnectingMqtt;
  } else if (rest.session_ready) {
    current.setup_stage = CloudSetupStage::kBindingPrinter;
  }

  const bool stage_is_stale_connection =
      current.stage == "subscribed" || current.stage == "connected" ||
      current.stage == "mqtt";
  const uint32_t sync_tick = initial_sync_tick_.load();
  const bool cloud_mqtt_waiting_without_data =
      mqtt_subscription_acknowledged_.load() && !received_live_payload_.load() &&
      sync_tick != 0 &&
      (xTaskGetTickCount() - sync_tick) >= kCloudInitialSyncTimeout;
  if ((current.stage.empty() || stage_is_stale_connection) && !live_has_recent_data &&
      (!rest.printer_online || cloud_mqtt_waiting_without_data)) {
    current.stage = "offline";
    if (current.lifecycle == PrintLifecycleState::kUnknown) {
      current.lifecycle = PrintLifecycleState::kIdle;
    }
  }

  set_snapshot(std::move(current));
}

bool BambuCloudClient::queue_command(const PrinterCommand& request) {
  std::lock_guard<std::mutex> lock(live_runtime_mutex_);
  if (stopping_ || reconfigure_requested_ || reload_requested_ || mqtt_stop_requested_ ||
      !live_mqtt_enabled_ || !network_ready_ ||
      !mqtt_connected_ || !mqtt_subscription_acknowledged_) return false;
  const auto& state = live_runtime_;
  if (!request.can_send(job_seen_, received_live_payload_, state.core_status_updated_ms, now_ms()) ||
      !request.matches(state.resolved_serial.data(), state.job_id, state.job_name.data(),
                       state.lifecycle) || !command_tracker_.queue(request, now_ms())) return false;
  if (task_handle_) xTaskNotifyGive(task_handle_);
  return true;
}

void BambuCloudClient::mqtt_event_handler(void* handler_args, esp_event_base_t base,
                                          int32_t event_id, void* event_data) {
  (void)base;
  (void)event_id;
  auto* client = static_cast<BambuCloudClient*>(handler_args);
  if (client != nullptr && event_data != nullptr) {
    client->handle_mqtt_event(static_cast<esp_mqtt_event_handle_t>(event_data));
  }
}

void BambuCloudClient::handle_mqtt_event(esp_mqtt_event_handle_t event) {
  if (stopping_ || event == nullptr || mqtt_client_ == nullptr || event->client != mqtt_client_) {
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
      mqtt_connected_ = true;
      // Reset only after a stable connection has delivered status data.
      mqtt_total_successes_.fetch_add(1, std::memory_order_relaxed);
      mqtt_last_success_ms_.store(now_ms(), std::memory_order_relaxed);
      mqtt_current_backoff_ms_.store(0, std::memory_order_relaxed);
      mqtt_subscription_acknowledged_ = false;
      received_live_payload_ = false;
      job_seen_ = false;
      initial_sync_sent_ = false;
      delayed_start_sent_ = false;
      initial_sync_tick_ = 0;
      const int msg_id = esp_mqtt_client_subscribe(mqtt_client_, mqtt_report_topic_.c_str(), 1);
      if (msg_id >= 0) {
        ESP_LOGI(kTag, "Cloud MQTT subscribe queued for %s (msg_id=%d)",
                 mqtt_report_topic_.c_str(), msg_id);
      } else {
        ESP_LOGW(kTag, "Cloud MQTT subscribe failed for %s", mqtt_report_topic_.c_str());
        transport_failed_ = true;
        if (task_handle_) xTaskNotifyGive(task_handle_);
        break;
      }
      CloudLiveRuntimeState runtime = live_runtime_copy();
      runtime.configured = true;
      runtime.connected = true;
      runtime.capabilities = cloud_live_capabilities();
      runtime.setup_stage = CloudSetupStage::kConnectingMqtt;
      runtime.last_update_ms = now_ms();
      runtime.core_status_updated_ms = 0;
      copy_text(&runtime.stage, "connected");
      copy_text(&runtime.detail, "Connected to Bambu Cloud MQTT, waiting for subscribe ack");
      const std::string serial = mqtt_bound_serial_;
      if (!serial.empty()) {
        copy_text(&runtime.resolved_serial, serial);
      }
      store_live_runtime(std::move(runtime), true);
      break;
    }

    case MQTT_EVENT_SUBSCRIBED: {
      if (event->error_handle &&
          event->error_handle->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) {
        ESP_LOGW(kTag, "Cloud broker refused subscription");
        transport_failed_ = true;
        if (task_handle_) xTaskNotifyGive(task_handle_);
        break;
      }
      mqtt_subscription_acknowledged_ = true;
      initial_sync_sent_ = true;
      delayed_start_sent_ = false;
      initial_sync_tick_ = xTaskGetTickCount();
      {
        CloudLiveRuntimeState runtime = live_runtime_copy();
        runtime.configured = true;
        runtime.connected = true;
        runtime.capabilities = cloud_live_capabilities();
        runtime.setup_stage = CloudSetupStage::kConnectingMqtt;
        runtime.last_update_ms = now_ms();
        copy_text(&runtime.stage, "subscribed");
        copy_text(&runtime.detail, "Cloud MQTT subscribed, requesting printer sync");
        const std::string serial = mqtt_bound_serial_;
        if (!serial.empty()) {
          copy_text(&runtime.resolved_serial, serial);
        }
        store_live_runtime(std::move(runtime), true);
      }
      ESP_LOGI(kTag, "Cloud MQTT subscribe acknowledged (msg_id=%d), requesting sync",
               event->msg_id);
      request_initial_sync();
      break;
    }

    case MQTT_EVENT_DATA: {
      const bool accepted = incoming_.receive(
          *event, mqtt_report_topic_,
          [this](const char* data, size_t size) { handle_report_payload(data, size); });
      if (!accepted && event->current_data_offset == 0) {
        ESP_LOGW(kTag, "Dropped cloud MQTT report (%d bytes)", event->total_data_len);
      }
      break;
    }

    case MQTT_EVENT_DISCONNECTED:
    case MQTT_EVENT_ERROR:
      incoming_.reset();
      if (transport_failed_ || mqtt_auth_recovery_requested_) break;
      attempt_.finish(now_ms());
      mqtt_connected_ = false;
      mqtt_subscription_acknowledged_ = false;
      received_live_payload_ = false;
      job_seen_ = false;
      initial_sync_sent_ = false;
      delayed_start_sent_ = false;
      initial_sync_tick_ = 0;
      {
        // Grace period: preserve last-known state. Only mark disconnected, not failed.
        // The cloud reconnect loop will handle retries transparently.
        CloudLiveRuntimeState runtime = live_runtime_copy();
        runtime.configured = true;
        runtime.connected = false;
        runtime.setup_stage = CloudSetupStage::kIdle;
        store_live_runtime(std::move(runtime), true);
      }
      if (const auto* error = event->error_handle;
          event->event_id == MQTT_EVENT_ERROR && error != nullptr &&
          error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED &&
          (error->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME ||
           error->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED)) {
        const esp_mqtt_connect_return_code_t code = error->connect_return_code;
        mqtt_auth_connect_return_code_ = static_cast<int>(code);
        mqtt_auth_retry_not_before_us_ =
            esp_timer_get_time() + kCloudAuthRetryBackoffUs;
        mqtt_auth_recovery_requested_ = true;
        ESP_LOGW(kTag, "Cloud MQTT refused by broker: %s", connect_return_code_name(code));
        if (task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != task_handle_) {
          xTaskNotifyGive(task_handle_);
        }
        break;
      }
      transport_failed_ = true;
      if (task_handle_) xTaskNotifyGive(task_handle_);
      if (const auto* error = event->error_handle;
          event->event_id == MQTT_EVENT_ERROR && error != nullptr &&
          error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        constexpr auto kInternal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        ESP_LOGW(kTag, "Cloud MQTT transport error: esp=%s sock_errno=%d int_free=%u int_largest=%u",
                 esp_err_to_name(error->esp_tls_last_esp_err), error->esp_transport_sock_errno,
                 static_cast<unsigned>(heap_caps_get_free_size(kInternal)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(kInternal)));
      } else {
        ESP_LOGW(kTag, "Cloud MQTT transport disconnected");
      }
      log_wifi_link_diagnostics("Cloud MQTT error");
      break;

    default:
      break;
  }
}

void BambuCloudClient::stop_mqtt_client() {
  if (task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != task_handle_) {
    mqtt_stop_requested_ = true;
    xTaskNotifyGive(task_handle_);
    return;
  }

  stopping_ = true;
  if (mqtt_client_ != nullptr) {
    // Successful stop joins the MQTT task. Allow an early startup failure
    // to unwind if there was no running task to join.
    if (esp_mqtt_client_stop(mqtt_client_) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(300));
    esp_mqtt_client_destroy(mqtt_client_);
    mqtt_client_ = nullptr;
    log_heap_diag("cloud mqtt after client destroy");
    std::lock_guard<std::mutex> lock(live_runtime_mutex_);
    live_runtime_.connected = false;
    live_runtime_dirty_ = true;
  }
  handshake_.release();
  transport_failed_ = false;
  command_tracker_.reset();
  mqtt_connected_ = false;
  mqtt_subscription_acknowledged_ = false;
  received_live_payload_ = false;
  initial_sync_sent_ = false;
  delayed_start_sent_ = false;
  initial_sync_tick_ = 0;
  incoming_.reset();
  mqtt_client_id_.clear();
  mqtt_report_topic_.clear();
  mqtt_request_topic_.clear();
}

void BambuCloudClient::process_command() {
  if (!command_tracker_.queued()) return;
  const uint32_t sequence = (esp_random() & 0x7fffffffU) | 1U;
  std::optional<PrinterCommand> request;
  PrinterModel model;
  {
    std::lock_guard<std::mutex> lock(live_runtime_mutex_);
    const auto& state = live_runtime_;
    model = state.model;
    request = command_tracker_.take(sequence, now_ms(), [&](const PrinterCommand& cmd) {
      return cmd.can_send(job_seen_, received_live_payload_, state.core_status_updated_ms, now_ms()) &&
             cmd.matches(mqtt_bound_serial_, state.job_id, state.job_name.data(), state.lifecycle);
    });
  }
  if (!request) return;
  const bool ok = !stopping_ && !reconfigure_requested_ && network_ready_ &&
                  !reload_requested_ && !mqtt_stop_requested_ && live_mqtt_enabled_ && mqtt_connected_ &&
                  mqtt_subscription_acknowledged_ && mqtt_client_ &&
                  publish_mqtt_command(mqtt_client_, mqtt_request_topic_, *request, sequence, model);
  command_tracker_.published(sequence, ok, !request->light);
  if (ok && request->light) publish_request(kPushAll);
}

bool BambuCloudClient::ensure_cloud_mqtt_identity() {
  if (!mqtt_username_.empty()) {
    return true;
  }
  if (access_token_.empty()) {
    return false;
  }

  std::string username = decode_username_from_access_token(access_token_);
  if (username.empty()) {
    int status_code = 0;
    std::string response_body;
    if (!perform_json_request(cloud_api_url(credentials_.region, kPreferencePath), "GET", {},
                              access_token_, &status_code,
                              &response_body)) {
      ESP_LOGW(kTag, "Cloud MQTT identity lookup via preference API failed");
      return false;
    }
    if (last_http_failure_ == policy::HttpFailure::kUnauthorized) {
      clear_persisted_access_token();
      access_token_.clear();
      token_expiry_us_ = 0;
      mqtt_username_.clear();
      stop_mqtt_client();
      apply_cloud_token_expired_state();
      return false;
    }
    if (status_code >= 200 && status_code < 300) {
      cJSON* root = cJSON_Parse(response_body.c_str());
      if (root != nullptr) {
        const cJSON* data = child_object(root, "data");
        int64_t uid = -1;
        for (const char* key : {"uid", "uidStr"}) {
          if (uid > 0) break;
          for (const cJSON* obj : {static_cast<const cJSON*>(root), data}) {
            if (obj == nullptr) continue;
            const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
            if (cJSON_IsNumber(item)) {
              uid = static_cast<int64_t>(item->valuedouble);
            } else if (cJSON_IsString(item) && item->valuestring != nullptr) {
              uid = std::strtoll(item->valuestring, nullptr, 10);
            }
            if (uid > 0) break;
          }
        }
        if (uid > 0) {
          username = "u_" + std::to_string(uid);
        }
        cJSON_Delete(root);
      }
    }
  }

  if (username.empty()) {
    ESP_LOGW(kTag, "Unable to derive Bambu Cloud MQTT username from token");
    return false;
  }

  mqtt_username_ = std::move(username);
  return true;
}

void BambuCloudClient::arm_mqtt_start_backoff(const char* reason) {
  // Exponential backoff: 5s, 10s, 20s, 40s, capped at 60s. The attempt counter
  // is reset on a successful start (see ensure_mqtt_client_started()).
  ++mqtt_start_backoff_attempts_;
  static constexpr int64_t kStepUs[] = {
      5 * 1000 * 1000LL,
      10 * 1000 * 1000LL,
      20 * 1000 * 1000LL,
      40 * 1000 * 1000LL,
      60 * 1000 * 1000LL,
  };
  const size_t idx = mqtt_start_backoff_attempts_ - 1 < (sizeof(kStepUs) / sizeof(kStepUs[0]))
                         ? mqtt_start_backoff_attempts_ - 1
                         : (sizeof(kStepUs) / sizeof(kStepUs[0])) - 1;
  const int64_t delay_us = kStepUs[idx];
  mqtt_start_backoff_until_us_.store(esp_timer_get_time() + delay_us);
  mqtt_current_backoff_ms_.store(static_cast<uint32_t>(delay_us / 1000), std::memory_order_relaxed);
  ESP_LOGW(kTag, "Cloud MQTT %s failed (attempt %u) — backing off for %lld s",
           reason ? reason : "?", static_cast<unsigned>(mqtt_start_backoff_attempts_),
           static_cast<long long>(delay_us / 1000000));
}

MqttTelemetry BambuCloudClient::mqtt_telemetry() const {
  MqttTelemetry t{};
  t.consecutive_failures = mqtt_consecutive_failures_.load(std::memory_order_relaxed);
  t.total_failures = mqtt_total_failures_.load(std::memory_order_relaxed);
  t.total_successes = mqtt_total_successes_.load(std::memory_order_relaxed);
  attempt_.report(t, now_ms(), mqtt_start_backoff_until_us_.load() / 1000);
  t.last_success_ms = mqtt_last_success_ms_.load(std::memory_order_relaxed);
  t.last_failure_ms = mqtt_last_failure_ms_.load(std::memory_order_relaxed);
  t.current_backoff_ms = mqtt_current_backoff_ms_.load(std::memory_order_relaxed);
  t.connected = mqtt_connected_.load(std::memory_order_relaxed);
  return t;
}

bool BambuCloudClient::ensure_mqtt_client_started() {
  const std::string& serial = !resolved_serial_.empty() ? resolved_serial_ : requested_serial_;
  if (!network_ready_.load() || access_token_.empty() || mqtt_username_.empty() || serial.empty()) {
    if (network_ready_.load() && !access_token_.empty() &&
        (mqtt_username_.empty() || serial.empty())) {
      ESP_LOGW(kTag, "Cloud MQTT start deferred (username_ready=%s serial_ready=%s)",
               mqtt_username_.empty() ? "no" : "yes", serial.empty() ? "no" : "yes");
    }
    stop_mqtt_client();
    return false;
  }

  // Honour the start-failure backoff (printer-off / low-heap scenario). We
  // only block when the client is currently absent — an existing connected
  // client must never be torn down by this gate.
  if (mqtt_client_ == nullptr) {
    const int64_t now_us = esp_timer_get_time();
    const int64_t backoff_until = mqtt_start_backoff_until_us_.load();
    if (backoff_until != 0 && now_us < backoff_until) {
      return false;
    }
  }

  if (cloud_mqtt_needs_rebind(mqtt_client_ != nullptr, mqtt_bound_serial_, serial)) {
    stop_mqtt_client();
  }

  if (mqtt_client_ != nullptr) {
    return true;
  }

  if (!handshake_.acquire()) return false;
  mqtt_client_id_ = "printsphere-cloud-" + std::to_string(static_cast<unsigned int>(esp_random()));
  mqtt_bound_serial_ = serial;
  mqtt_bound_owner_ = {credentials_.email, {}, credentials_.region};
  mqtt_last_lan_host_.clear();
  mqtt_report_topic_ = "device/" + serial + "/report";
  mqtt_request_topic_ = "device/" + serial + "/request";

  esp_mqtt_client_config_t mqtt_cfg = {};
  mqtt_cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
  const char* mqtt_host = cloud_mqtt_host(credentials_.region);
  mqtt_cfg.broker.address.hostname = mqtt_host;
  mqtt_cfg.broker.address.port = kCloudMqttPort;
  mqtt_cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
  mqtt_cfg.credentials.client_id = mqtt_client_id_.c_str();
  mqtt_cfg.credentials.username = mqtt_username_.c_str();
  mqtt_cfg.credentials.authentication.password = access_token_.c_str();
  mqtt_cfg.session.keepalive = 30;
  mqtt_cfg.session.disable_clean_session = false;
  mqtt_cfg.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  mqtt_cfg.buffer.size = 16384;
  mqtt_cfg.buffer.out_size = 4096;
  mqtt_cfg.task.stack_size = 10240;
  mqtt_cfg.network.timeout_ms = 10000;
  mqtt_cfg.network.disable_auto_reconnect = true;

  memory::log_heap(kTag, "Before cloud MQTT client init");
  mqtt_client_ = esp_mqtt_client_init(&mqtt_cfg);
  if (mqtt_client_ == nullptr) {
    ESP_LOGW(kTag, "Failed to create Bambu Cloud MQTT client");
    log_heap_diag("cloud mqtt client init failed");
    handshake_.release();
    arm_mqtt_start_backoff("init");
    return false;
  }
  log_heap_diag("cloud mqtt after client init");

  mqtt_start_ms_ = now_ms();
  stopping_ = false;
  if (esp_mqtt_client_register_event(mqtt_client_, MQTT_EVENT_ANY,
                                     &BambuCloudClient::mqtt_event_handler, this) != ESP_OK ||
      esp_mqtt_client_start(mqtt_client_) != ESP_OK) {
    ESP_LOGW(kTag, "Failed to start Bambu Cloud MQTT client");
    esp_mqtt_client_destroy(mqtt_client_);
    mqtt_client_ = nullptr;
    log_heap_diag("cloud mqtt client start failed");
    handshake_.release();
    arm_mqtt_start_backoff("start");
    return false;
  }
  log_heap_diag("cloud mqtt after client start");

  // Successful start: clear any previous failure backoff.
  mqtt_start_backoff_attempts_ = 0;
  mqtt_start_backoff_until_us_.store(0);
  mqtt_current_backoff_ms_ = 0;

  ESP_LOGI(kTag, "Connecting to Bambu Cloud MQTT %s:%u (serial=%s, user=%s)", mqtt_host,
           static_cast<unsigned int>(kCloudMqttPort), serial.c_str(), mqtt_username_.c_str());
  return true;
}

bool BambuCloudClient::publish_request(const char* payload) {
  if (payload == nullptr || mqtt_client_ == nullptr || !mqtt_connected_.load() ||
      !mqtt_subscription_acknowledged_.load()) {
    return false;
  }

  const int msg_id = esp_mqtt_client_publish(mqtt_client_, mqtt_request_topic_.c_str(), payload, 0,
                                             1, 0);
  if (msg_id < 0) {
    ESP_LOGW(kTag, "Failed to publish cloud MQTT request to %s", mqtt_request_topic_.c_str());
    return false;
  }
  return true;
}

void BambuCloudClient::request_initial_sync() {
  publish_request(kGetVersion);
  publish_request(kPushAll);
}

void BambuCloudClient::handle_report_payload(const char* payload, size_t length) {
  cJSON* root = cJSON_ParseWithLength(payload, length);
  if (root == nullptr) {
    ESP_LOGW(kTag, "Cloud MQTT payload JSON parse failed");
    return;
  }

  if (const auto* print = print_object(root)) {
    CloudLiveRuntimeState runtime = live_runtime_copy();
    runtime.last_update_ms = now_ms();
    const auto report = apply_mqtt_report(root, print, runtime, runtime.last_update_ms, command_tracker_);
    if (report.has_core_status()) {
      initial_sync_sent_ = false;
      delayed_start_sent_ = false;
      initial_sync_tick_ = 0;
    }

    runtime.configured = true;
    runtime.connected = true;
    runtime.capabilities = cloud_live_capabilities();
    runtime.setup_stage = CloudSetupStage::kConnected;
    const uint64_t connected_ms = mqtt_last_success_ms_.load();
    if (report.has_core_status() && connected_ms && runtime.last_update_ms - connected_ms >= 60000)
      mqtt_consecutive_failures_ = 0;

    runtime.model = detect_cloud_model(print, runtime.model);
    runtime.chamber_light_supported =
        runtime.chamber_light_supported || printer_model_has_chamber_light(runtime.model);
    const auto& resolved_serial = mqtt_bound_serial_;
    const auto lan_host = cloud_lan_host(print);
    if (!resolved_serial.empty() && !lan_host.empty() && lan_host != mqtt_last_lan_host_) {
      auto hint = std::make_shared<LanDiscovery>();
      hint->profile.serial = resolved_serial;
      hint->profile.host = lan_host;
      hint->owner = mqtt_bound_owner_;
      lan_discovery_.publish(std::move(hint));
      mqtt_last_lan_host_ = lan_host;
    }
    if (!resolved_serial.empty()) {
      copy_text(&runtime.resolved_serial, resolved_serial);
    }

    const auto detail = report_detail(runtime, runtime.model);
    if (!detail.empty()) {
      copy_text(&runtime.detail, detail);
    } else if (!has_text(runtime.detail) || report.print_error || report.hms) {
      copy_text(&runtime.detail, "Connected to Bambu Cloud");
    }
    store_live_runtime(std::move(runtime), true);
    if (report.has_core_status() && !received_live_payload_.exchange(true)) {
      memory::log_heap(kTag, "First cloud MQTT status");
    }
    if (!report.job_id.empty() || !report.job_name.empty()) job_seen_ = true;
    cJSON_Delete(root);
    return;
  }

  const cJSON* info_wrapper = child_object(root, "get_version");
  const cJSON* info =
      cJSON_IsObject(child_object(root, "info")) ? child_object(root, "info")
                                                  : child_object(info_wrapper, "info");
  if (cJSON_IsObject(info)) {
    CloudLiveRuntimeState runtime = live_runtime_copy();
    runtime.configured = true;
    runtime.connected = true;
    runtime.capabilities = cloud_live_capabilities();
    runtime.setup_stage = CloudSetupStage::kConnected;
    runtime.last_update_ms = now_ms();
    runtime.model = detect_cloud_model(info, runtime.model);
    runtime.chamber_light_supported =
        runtime.chamber_light_supported || printer_model_has_chamber_light(runtime.model);
    const auto serial = extract_device_serial(info);
    if (!serial.empty() && serial != mqtt_bound_serial_) {
      ESP_LOGW(kTag, "Ignoring version report for a different printer");
      cJSON_Delete(root);
      return;
    }
    copy_text(&runtime.resolved_serial, mqtt_bound_serial_);
    if (!has_text(runtime.detail)) {
      copy_text(&runtime.detail, "Connected to Bambu Cloud");
    }
    store_live_runtime(std::move(runtime), true);
    cJSON_Delete(root);
    return;
  }

  // Bambu Cloud MQTT sends printer connectivity events on the device-specific report topic.
  // Payload examples:
  //   {"event": {"event": "client.disconnected", "disconnected_at": "1695009168663"}}
  //   {"event": {"event": "client.connected",    "connected_at":    "1695009714757"}}
  // The event arrives ~3-4 minutes after the printer powers off (cloud LWT/session expiry).
  // On reconnect it arrives within seconds of the printer coming online.
  const cJSON* event_wrapper = child_object(root, "event");
  if (cJSON_IsObject(event_wrapper)) {
    const std::string event_type = json_string(event_wrapper, "event", {});
    if (event_type == "client.disconnected") {
      ESP_LOGI(kTag, "Cloud event: printer disconnected — marking offline");
      received_live_payload_ = false;
      job_seen_ = false;
      initial_sync_sent_ = false;
      delayed_start_sent_ = false;
      initial_sync_tick_ = 0;
      CloudRestRuntimeState rest = rest_runtime_copy();
      rest.printer_online = false;
      store_rest_runtime(std::move(rest), false);
      CloudLiveRuntimeState runtime = live_runtime_copy();
      runtime.connected = false;
      copy_text(&runtime.stage, "offline");
      copy_text(&runtime.raw_status, "OFFLINE");
      if (runtime.lifecycle == PrintLifecycleState::kUnknown) {
        runtime.lifecycle = PrintLifecycleState::kIdle;
      }
      copy_text(&runtime.detail, "Printer offline");
      store_live_runtime(std::move(runtime), true);
      if (printer_presence_callback_) {
        printer_presence_callback_(false);
      }
    } else if (event_type == "client.connected") {
      // Note: ha-bambulab resets to offline first before re-onlining, because a client.connected
      // may arrive without a preceding client.disconnected (e.g. after a reboot).  Reset sync
      // state so the task loop re-issues GET_VERSION + PUSH_ALL and we receive fresh data.
      ESP_LOGI(kTag, "Cloud event: printer reconnected — requesting fresh sync");
      received_live_payload_ = false;
      job_seen_ = false;
      initial_sync_sent_ = true;
      delayed_start_sent_ = false;
      initial_sync_tick_ = xTaskGetTickCount();
      // Clear stale HMS/error state so it does not persist across reconnects.
      {
        CloudRestRuntimeState rest = rest_runtime_copy();
        rest.printer_online = true;
        store_rest_runtime(std::move(rest), false);
        CloudLiveRuntimeState runtime = live_runtime_copy();
        runtime.core_status_updated_ms = 0;
        runtime.hms_codes.clear();
        runtime.hms_alert_count = 0;
        runtime.print_error_code = 0;
        runtime.has_error = false;
        store_live_runtime(std::move(runtime), false);
      }
      request_initial_sync();
      if (printer_presence_callback_) {
        printer_presence_callback_(true);
      }
    } else if (!event_type.empty()) {
      ESP_LOGD(kTag, "Cloud event: unknown event type '%s'", event_type.c_str());
    }
    cJSON_Delete(root);
    return;
  }

  cJSON_Delete(root);
}

void BambuCloudClient::task_entry(void* context) {
  static_cast<BambuCloudClient*>(context)->task_loop();
}

void BambuCloudClient::task_loop() {
  const TickType_t task_start_tick = xTaskGetTickCount();
  TickType_t last_preview_fetch_tick = 0;
  int64_t preview_retry_not_before_us = 0;
  bool last_preview_fetch_enabled = false;
  bool last_preview_active_print = false;
  bool preview_refresh_pending = true;
  uint32_t cloud_initial_sync_failures = 0;
  int64_t lan_write_retry_us=0;
  std::shared_ptr<const LanDiscovery> pending_lan_discovery;
  TickType_t cloud_mqtt_restart_not_before_tick = 0;
  while (true) {
    if (auto hint = lan_discovery_.take()) {
      pending_lan_discovery = std::move(hint);
      lan_write_retry_us = 0;
    }
    if (config_store_ && pending_lan_discovery && esp_timer_get_time() >= lan_write_retry_us) {
      const auto& hint = pending_lan_discovery;
      const auto result = config_store_->sync_cloud_printer_profiles({hint->profile}, hint->owner);
      if (result == ESP_OK || result == ESP_ERR_INVALID_STATE) {
        pending_lan_discovery.reset();
      } else {
        lan_write_retry_us = esp_timer_get_time() + 10000000LL;
      }
    }
    if (live_runtime_dirty_.exchange(false)) {
      publish_combined_snapshot();
    }
    if (rest_runtime_dirty_.exchange(false)) {
      publish_combined_snapshot();
    }

    // esp-mqtt can exit before BEFORE_CONNECT (e.g. transport allocation
    // failure). A missing or rejected SUBACK must also release the TLS slot.
    if (mqtt_client_ && !mqtt_subscription_acknowledged_ && now_ms() - mqtt_start_ms_ >= 20000)
      transport_failed_ = true;
    if (transport_failed_ && !mqtt_auth_recovery_requested_) {
      stop_mqtt_client();
      ++mqtt_consecutive_failures_;
      ++mqtt_total_failures_;
      mqtt_last_failure_ms_ = now_ms();
      const uint32_t failures = std::min<uint32_t>(mqtt_consecutive_failures_.load(), 5);
      const uint32_t delay = std::min<uint32_t>(300, 15U << failures) + esp_random() % 16;
      mqtt_start_backoff_until_us_ = esp_timer_get_time() + static_cast<int64_t>(delay) * 1000000;
      mqtt_current_backoff_ms_ = delay * 1000;
    }
    if (mqtt_stop_requested_.exchange(false)) {
      stop_mqtt_client();
      cloud_mqtt_restart_not_before_tick = 0;
    }

    if (reconfigure_requested_) {
      BambuCloudCredentials credentials;
      std::string printer_serial;
      {
        std::lock_guard<std::mutex> lock(pending_config_mutex_);
        credentials = std::move(pending_credentials_);
        printer_serial = std::move(pending_printer_serial_);
        reconfigure_requested_ = false;
      }
      apply_configuration(std::move(credentials), std::move(printer_serial));
      last_preview_fetch_tick = 0;
      preview_retry_not_before_us = 0;
      last_preview_fetch_enabled = false;
      last_preview_active_print = false;
      preview_refresh_pending = true;
      cloud_initial_sync_failures = 0;
      cloud_mqtt_restart_not_before_tick = 0;
      continue;
    }

    if (reload_requested_.exchange(false) && config_store_ != nullptr) {
      apply_configuration(config_store_->load_cloud_credentials(),
                          config_store_->load_active_printer_profile().serial);
      last_preview_fetch_tick = 0;
      preview_retry_not_before_us = 0;
      last_preview_fetch_enabled = false;
      last_preview_active_print = false;
      preview_refresh_pending = true;
      cloud_initial_sync_failures = 0;
      cloud_mqtt_restart_not_before_tick = 0;
    }

    if (mqtt_auth_recovery_requested_.exchange(false)) {
      stop_mqtt_client();
      mqtt_connected_ = false;
      mqtt_subscription_acknowledged_ = false;
      const auto code = static_cast<esp_mqtt_connect_return_code_t>(
          mqtt_auth_connect_return_code_.load());
      access_token_.clear();
      token_expiry_us_ = 0;
      mqtt_username_.clear();

      if (credentials_.can_password_login()) {
        const std::string detail =
            code == MQTT_CONNECTION_REFUSE_BAD_USERNAME
                ? "Bambu Cloud MQTT username rejected; retrying login in " +
                      std::to_string(kCloudAuthRetryBackoffSeconds) + " s"
                : "Bambu Cloud auth rejected; retrying login in " +
                      std::to_string(kCloudAuthRetryBackoffSeconds) + " s";
        apply_cloud_session_state(true, false, false, false, detail, false, true);
      } else {
        clear_persisted_access_token();
        apply_cloud_session_state(
            true, false, false, false,
            code == MQTT_CONNECTION_REFUSE_BAD_USERNAME
                ? "Bambu Cloud MQTT username rejected; please re-login in setup portal"
                : "Bambu Cloud auth rejected; please re-login in setup portal",
            false, true);
      }

      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      continue;
    }

    if (access_token_.empty() && !credentials_.can_password_login()) {
      stop_mqtt_client();
      apply_cloud_session_state(
          false, false, false, false,
          credentials_.has_identity() ? "Bambu Cloud password required in setup portal"
                                      : "Cloud login not configured",
          false, true);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      continue;
    }

    while (!network_ready_.load() && !reconfigure_requested_.load() &&
           !reload_requested_.load() && !mqtt_auth_recovery_requested_.load()) {
      stop_mqtt_client();
      apply_cloud_session_state(true, false, false, false,
                                "Waiting for Wi-Fi for Bambu Cloud", false, true);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
    if (reconfigure_requested_.load() || reload_requested_.load() ||
        mqtt_auth_recovery_requested_.load()) {
      continue;
    }

    if (!time_sync::clock_ready()) {
      apply_cloud_session_state(true, false, false, false, "Waiting for network time (NTP)", false, false);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      continue;
    }
    if (token_has_expired()) {
      stop_mqtt_client();
      access_token_.clear();
      token_expiry_utc_ = 0;
      clear_persisted_access_token();
      password_attempt_allowed_ = true;
      apply_cloud_token_expired_state();
      continue;
    }
    const int64_t now_us = esp_timer_get_time();
    const int64_t auth_retry_not_before_us = mqtt_auth_retry_not_before_us_.load();
    if (auth_retry_not_before_us != 0 && now_us < auth_retry_not_before_us) {
      stop_mqtt_client();
      const int64_t remaining_us = auth_retry_not_before_us - now_us;
      const TickType_t retry_wait =
          pdMS_TO_TICKS(static_cast<uint32_t>(std::max<int64_t>(1, remaining_us / 1000LL)));
      const TickType_t wait_slice =
          retry_wait > pdMS_TO_TICKS(1000) ? pdMS_TO_TICKS(1000) : retry_wait;
      ulTaskNotifyTake(pdTRUE, wait_slice);
      continue;
    }
    if (auth_retry_not_before_us != 0) {
      mqtt_auth_retry_not_before_us_ = 0;
    }

    if (access_token_.empty() || token_has_expired()) {
      stop_mqtt_client();
      mqtt_username_.clear();
      if (waiting_for_user_code() && !pending_verification_code().empty()) {
        apply_cloud_session_state(true, false, true, auth_mode() == AuthMode::kTfaCode,
                                  auth_mode() == AuthMode::kTfaCode
                                      ? "Bambu Cloud requires 2FA code"
                                      : "Bambu Cloud verification code required",
                                  false, true);
      } else if (auth_mode() == AuthMode::kPassword && password_attempt_allowed_) {
        apply_cloud_session_state(true, false, false, false,
                                  "Logging in to Bambu Cloud", false, true);
      }

      if (!login()) {
        const TickType_t retry_delay =
            waiting_for_user_code() ? pdMS_TO_TICKS(1000) : pdMS_TO_TICKS(15000);
        TickType_t waited = 0;
        while (waited < retry_delay && !reload_requested_.load() &&
               !reconfigure_requested_.load()) {
          constexpr TickType_t kRetrySlice = pdMS_TO_TICKS(1000);
          const TickType_t remaining = retry_delay - waited;
          const TickType_t slice = remaining < kRetrySlice ? remaining : kRetrySlice;
          ulTaskNotifyTake(pdTRUE, slice);
          waited += slice;
        }
        continue;
      }
    }

    if (reload_requested_.load() || reconfigure_requested_.load()) continue;
    const bool live_mqtt_enabled = live_mqtt_enabled_.load();
    if (!live_mqtt_enabled) {
      stop_mqtt_client();
      mqtt_connected_ = false;
      mqtt_subscription_acknowledged_ = false;
      cloud_mqtt_restart_not_before_tick = 0;
    } else if (!ensure_cloud_mqtt_identity()) {
      mqtt_connected_ = false;
      mqtt_subscription_acknowledged_ = false;
    } else {
      const TickType_t now_tick_for_restart = xTaskGetTickCount();
      if (cloud_mqtt_restart_not_before_tick != 0 &&
          static_cast<int32_t>(cloud_mqtt_restart_not_before_tick - now_tick_for_restart) > 0) {
        const TickType_t remaining = cloud_mqtt_restart_not_before_tick - now_tick_for_restart;
        const TickType_t wait_slice =
            remaining > pdMS_TO_TICKS(1000) ? pdMS_TO_TICKS(1000) : remaining;
        ulTaskNotifyTake(pdTRUE, wait_slice);
        continue;
      }
      cloud_mqtt_restart_not_before_tick = 0;
      ensure_mqtt_client_started();
    }

    const bool low_power = low_power_mode_.load();
    const bool fetch_paused = fetch_paused_.load();
    const bool preview_fetch_enabled = preview_fetch_enabled_.load();
    const bool waiting_for_live_payload =
        live_mqtt_enabled && mqtt_connected_.load() && mqtt_subscription_acknowledged_.load() &&
        initial_sync_sent_.load() && !received_live_payload_.load();
    const uint32_t initial_sync_tick = initial_sync_tick_.load();
    const TickType_t now_tick = xTaskGetTickCount();
    if (received_live_payload_.load()) {
      cloud_initial_sync_failures = 0;
      cloud_mqtt_restart_not_before_tick = 0;
    }
    if (waiting_for_live_payload && initial_sync_tick != 0 &&
        static_cast<TickType_t>(now_tick - initial_sync_tick) >= kCloudInitialSyncRetryDelay &&
        !delayed_start_sent_.load()) {
      ESP_LOGW(kTag, "No cloud status payload received after subscribe, sending delayed pushall");
      publish_request(kPushAll);
      delayed_start_sent_ = true;
    }
    if (waiting_for_live_payload && initial_sync_tick != 0 && delayed_start_sent_.load() &&
        static_cast<TickType_t>(now_tick - initial_sync_tick) >= kCloudInitialSyncTimeout) {
      ++cloud_initial_sync_failures;
      const TickType_t backoff = cloud_initial_sync_backoff(cloud_initial_sync_failures);
      cloud_mqtt_restart_not_before_tick = now_tick + backoff;
      ESP_LOGW(kTag,
               "Still no cloud status payload after delayed pushall, restarting cloud MQTT "
               "after %u ms backoff",
               static_cast<unsigned>(backoff * portTICK_PERIOD_MS));
      // Treat absence of any cloud push payload after the delayed PUSH_ALL as
      // the printer being offline / powered off. The Bambu Cloud session is
      // alive (subscribe was acknowledged) but the device is not pushing
      // status, which typically means it's powered down or freshly waking up.
      // Keep LAN probing independent of the cloud-presence flag.
      {
        CloudRestRuntimeState rest = rest_runtime_copy();
        if (rest.printer_online) {
          rest.printer_online = false;
          ESP_LOGI(kTag,
                   "Cloud sync timeout: no push data — marking printer offline for hybrid gate");
          store_rest_runtime(std::move(rest), false);
          publish_combined_snapshot();
          if (printer_presence_callback_) {
            printer_presence_callback_(false);
          }
        }
      }
      stop_mqtt_client();
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
      continue;
    }
    process_command();
    // Auxiliary updates are not proof that cached job status is current.
    // Recover a stale baseline without tying REST requests to MQTT traffic.
    if (mqtt_connected_.load() && mqtt_subscription_acknowledged_.load() &&
        !initial_sync_sent_.load() && !snapshot().connected &&
        core_sync_budget_.due(esp_timer_get_time())) {
      core_sync_budget_.defer(esp_timer_get_time(), 120 + esp_random() % 16);
      publish_request(kPushAll);
    }

    const TickType_t status_poll_interval =
        low_power ? kCloudStatusPollLowPower : kCloudStatusPollIdle;
    const bool initial_preview_window_open =
        (now_tick - task_start_tick) >= kCloudInitialPreviewDelay;
    const bool bindings_due = binding_budget_.due(esp_timer_get_time());
    const BambuCloudSnapshot preview_snapshot = snapshot();
    const bool active_print =
        preview_snapshot.lifecycle == PrintLifecycleState::kPreparing ||
        preview_snapshot.lifecycle == PrintLifecycleState::kPrinting ||
        preview_snapshot.lifecycle == PrintLifecycleState::kPaused;
    if ((preview_fetch_enabled && !last_preview_fetch_enabled) ||
        (active_print && !last_preview_active_print)) preview_refresh_pending = true;
    const bool preview_missing =
        !preview_snapshot.has_preview_url || preview_snapshot.preview_blob == nullptr;
    const bool preview_backoff_active =
        preview_retry_not_before_us != 0 && esp_timer_get_time() < preview_retry_not_before_us;
    const bool preview_due =
        preview_budget_.due(esp_timer_get_time()) &&
        preview_fetch_enabled && initial_preview_window_open &&
        !preview_backoff_active &&
        ((last_preview_fetch_tick == 0) || preview_refresh_pending || preview_missing);

    bool bindings_ok = true;
    bool preview_ok = true;
    if (!fetch_paused) {
      // MQTT starts asynchronously. Keep both HTTPS budgets available until
      // its TLS handshake finishes, including a start triggered by discovery.
      if (bindings_due && !handshake_.active()) {
        binding_budget_.defer(esp_timer_get_time(), 300 + esp_random() % 16);
        bindings_ok = fetch_bindings();
        if (bindings_ok && live_mqtt_enabled && ensure_cloud_mqtt_identity()) {
          ensure_mqtt_client_started();
        }
      }
      if (preview_due && !waiting_for_live_payload && !handshake_.active()) {
        preview_budget_.defer(esp_timer_get_time(), 60 + esp_random() % 16);
        preview_ok = fetch_latest_preview(true);
        if (preview_ok) {
          preview_refresh_pending = false;
          last_preview_fetch_tick = now_tick;
          preview_retry_not_before_us = 0;
        } else {
          preview_retry_not_before_us = esp_timer_get_time() + kCloudPreviewRetryBackoffUs;
        }
      }
    }
    last_preview_fetch_enabled = preview_fetch_enabled;
    last_preview_active_print = active_print;

    if (!bindings_ok && !preview_ok) {
      ulTaskNotifyTake(pdTRUE, status_poll_interval);
      continue;
    }

    const BambuCloudSnapshot current = snapshot();
    const bool current_active_print = current.lifecycle == PrintLifecycleState::kPreparing ||
                                      current.lifecycle == PrintLifecycleState::kPrinting ||
                                      current.lifecycle == PrintLifecycleState::kPaused;
    TickType_t next_delay = fetch_paused ? pdMS_TO_TICKS(1000)
                                         : (current_active_print ? kCloudStatusPollActive
                                                                 : status_poll_interval);
    if (!fetch_paused && live_mqtt_enabled && !mqtt_connected_.load() &&
        mqtt_subscription_acknowledged_.load() == false &&
        !access_token_.empty() && !mqtt_username_.empty() &&
        (!resolved_serial_.empty() || !requested_serial_.empty()) &&
        next_delay > pdMS_TO_TICKS(1000)) {
      next_delay = pdMS_TO_TICKS(1000);
    }
    if ((waiting_for_live_payload || (mqtt_client_ && !mqtt_subscription_acknowledged_)) &&
        next_delay > pdMS_TO_TICKS(1000)) {
      next_delay = pdMS_TO_TICKS(1000);
    }
    if (!fetch_paused && preview_due && next_delay > kCloudPreviewWakePoll) {
      next_delay = kCloudPreviewWakePoll;
    }
    ulTaskNotifyTake(pdTRUE, next_delay);
  }
}

bool BambuCloudClient::login() {
  if (!auth_budget_.due(esp_timer_get_time())) return false;
  const AuthMode mode = auth_mode();
  if (mode != AuthMode::kPassword) {
    std::string code;
    {
      std::lock_guard<std::mutex> lock(auth_mutex_);
      code = std::move(pending_verification_code_);
      pending_verification_code_.clear();
    }
    if (code.empty()) return false;
    return mode == AuthMode::kTfaCode ? authenticate_with_tfa_code(code)
                                     : authenticate_with_email_code(code);
  }
  if (!password_attempt_allowed_) return false;
  password_attempt_allowed_ = false;
  return authenticate_with_password();
}

bool BambuCloudClient::authenticate_with_password() {
  cJSON* body = cJSON_CreateObject();
  if (body == nullptr) {
    return false;
  }
  cJSON_AddStringToObject(body, "account", credentials_.email.c_str());
  cJSON_AddStringToObject(body, "password", credentials_.password.c_str());
  cJSON_AddStringToObject(body, "apiError", "");

  char* payload = cJSON_PrintUnformatted(body);
  cJSON_Delete(body);
  if (payload == nullptr) {
    return false;
  }

  const std::string request_body(payload);
  cJSON_free(payload);

  int status_code = 0;
  std::string response_body;
  if (!perform_json_request(cloud_api_url(credentials_.region, kLoginPath), "POST", request_body,
                            {}, &status_code, &response_body)) {
    apply_cloud_session_state(true, false, false, false,
                              http_failure_detail("Login"), false, true);
    return false;
  }

  cJSON* root = cJSON_Parse(response_body.c_str());
  if (root == nullptr) {
    apply_cloud_session_state(true, false, false, false,
                              http_failure_detail("Login response"), false, true);
    return false;
  }

  const cJSON* data = child_object(root, "data");
  const std::string token =
      json_string(root, "accessToken", json_string(data, "accessToken", {}));
  const std::string api_error =
      json_string(root, "apiError", json_string(data, "apiError", json_string(root, "msg", {})));
  const std::string login_type =
      json_string(root, "loginType", json_string(data, "loginType", {}));
  const int expires_in = json_int(root, "expiresIn", json_int(data, "expiresIn", 0));

  if (login_type == "verifyCode") {
    set_auth_mode(AuthMode::kEmailCode);
    const bool is_phone = credentials_.email.find('@') == std::string::npos;
    const bool code_requested = request_verification_code();
    if (!code_requested) {
      ESP_LOGW(kTag, "Bambu Cloud requested verification-code login but sending the code failed");
    }
    apply_cloud_session_state(true, false, true, false,
                              code_requested
                                  ? (is_phone ? "Bambu Cloud sent SMS code; enter it in setup portal"
                                              : "Bambu Cloud sent email code; enter it in setup portal")
                                  : "Bambu Cloud verification code required; request a fresh code in setup portal",
                              false, true);
    cJSON_Delete(root);
    return false;
  }

  if (login_type == "tfa" || !json_string(root, "tfaKey", json_string(data, "tfaKey", {})).empty()) {
    set_auth_mode(AuthMode::kTfaCode, json_string(root, "tfaKey", json_string(data, "tfaKey", {})));
    apply_cloud_session_state(true, false, true, true,
                              "Bambu Cloud requires 2FA code", false, true);
    cJSON_Delete(root);
    return false;
  }

  if (status_code < 200 || status_code >= 300 || token.empty()) {
    apply_cloud_session_state(true, false, false, false,
                              !api_error.empty() ? "Bambu Cloud login failed: " + api_error
                                                 : http_failure_detail("Login"),
                              false, true);
    cJSON_Delete(root);
    return false;
  }

  accept_token(token, expires_in);
  mqtt_username_.clear();
  mqtt_auth_recovery_requested_ = false;
  mqtt_auth_connect_return_code_ = static_cast<int>(MQTT_CONNECTION_ACCEPTED);
  mqtt_auth_retry_not_before_us_ = 0;
  stop_mqtt_client();
  const bool token_persisted = persist_access_token();
  if (token_persisted && config_store_ != nullptr) {
    const esp_err_t clear_err =
        config_store_->save_cloud_credentials(
            {.email = credentials_.email, .password = {}, .region = credentials_.region});
    if (clear_err != ESP_OK) {
      ESP_LOGW(kTag, "Failed to clear persisted cloud password: %s", esp_err_to_name(clear_err));
    }
  }
  clear_auth_state();

  apply_cloud_session_state(true, false, false, false,
                            "Bambu Cloud session ready", true, true);
  ESP_LOGI(kTag, "Bambu Cloud login successful");

  cJSON_Delete(root);
  return true;
}

bool BambuCloudClient::authenticate_with_email_code(const std::string& code) {
  cJSON* body = cJSON_CreateObject();
  if (body == nullptr) {
    return false;
  }
  cJSON_AddStringToObject(body, "account", credentials_.email.c_str());
  cJSON_AddStringToObject(body, "code", code.c_str());

  char* payload = cJSON_PrintUnformatted(body);
  cJSON_Delete(body);
  if (payload == nullptr) {
    return false;
  }

  const std::string request_body(payload);
  cJSON_free(payload);

  int status_code = 0;
  std::string response_body;
  if (!perform_json_request(cloud_api_url(credentials_.region, kLoginPath), "POST", request_body,
                            {}, &status_code, &response_body)) {
    apply_cloud_session_state(true, false, true, false,
                              http_failure_detail("Email/SMS login"), false, true);
    return false;
  }

  cJSON* root = cJSON_Parse(response_body.c_str());
  if (root == nullptr) {
    apply_cloud_session_state(true, false, true, false,
                              http_failure_detail("Email/SMS response"), false, true);
    return false;
  }

  const cJSON* data = child_object(root, "data");
  const std::string token =
      json_string(root, "accessToken", json_string(data, "accessToken", {}));

  if (status_code >= 200 && status_code < 300 && !token.empty()) {
    const int expires_in = json_int(root, "expiresIn", json_int(data, "expiresIn", 0));
    accept_token(token, expires_in);
    mqtt_username_.clear();
    mqtt_auth_recovery_requested_ = false;
    mqtt_auth_connect_return_code_ = static_cast<int>(MQTT_CONNECTION_ACCEPTED);
    mqtt_auth_retry_not_before_us_ = 0;
    stop_mqtt_client();
    const bool token_persisted = persist_access_token();
    if (token_persisted && config_store_ != nullptr) {
      const esp_err_t clear_err =
          config_store_->save_cloud_credentials(
              {.email = credentials_.email, .password = {}, .region = credentials_.region});
      if (clear_err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to clear persisted cloud password: %s",
                 esp_err_to_name(clear_err));
      }
    }
    clear_auth_state();

    apply_cloud_session_state(true, false, false, false,
                              "Bambu Cloud session ready", true, true);
    ESP_LOGI(kTag, "Bambu Cloud login successful with email code");
    cJSON_Delete(root);
    return true;
  }

  const int error_code = json_int(root, "code", json_int(data, "code", -1));
  std::string failed_detail;
  if (status_code == 400 && error_code == 1) {
    clear_pending_code();
    request_verification_code();
    failed_detail = "Bambu Cloud verification code expired; new code requested";
  } else if (status_code == 400 && error_code == 2) {
    clear_pending_code();
    failed_detail = "Bambu Cloud verification code incorrect";
  } else {
    failed_detail = http_failure_detail("Email/SMS code");
  }
  apply_cloud_session_state(true, false, true, false, failed_detail, false, true);
  cJSON_Delete(root);
  return false;
}

bool BambuCloudClient::authenticate_with_tfa_code(const std::string& code) {
  std::string tfa_key;
  { std::lock_guard<std::mutex> lock(auth_mutex_); tfa_key = tfa_key_; }
  if (tfa_key.empty()) {
    apply_cloud_session_state(true, false, true, true, "2FA challenge missing; reconnect your account", false, true);
    return false;
  }
  int status = 0;
  std::string response, csrf;
  const bool csrf_ok = perform_json_request(cloud_site_url(credentials_.region, "/api/csrf"),
      "GET", {}, {}, &status, &response, {}, nullptr, &csrf);
  if (!csrf_ok || status != 204 || csrf.empty()) {
    apply_cloud_session_state(true, false, true, true,
        http_failure_detail("2FA session") + "; reconnect or use an emailed code if available", false, true);
    return false;
  }
  cJSON* body = cJSON_CreateObject();
  if (!body) return false;
  cJSON_AddStringToObject(body, "tfaKey", tfa_key.c_str());
  cJSON_AddStringToObject(body, "tfaCode", code.c_str());
  char* payload = cJSON_PrintUnformatted(body);
  cJSON_Delete(body);
  if (!payload) return false;
  const std::string request(payload);
  cJSON_free(payload);
  std::string token;
  const bool ok = perform_json_request(cloud_site_url(credentials_.region, kTfaLoginPath),
      "POST", request, {}, &status, &response, csrf, &token);
  if (!ok || status != 200 || token.empty()) {
    const std::string detail = status == 400 ? "2FA code rejected; enter a fresh code" : http_failure_detail("2FA");
    apply_cloud_session_state(true, false, true, true, detail, false, true);
    return false;
  }
  accept_token(token, 0);
  mqtt_username_.clear();
  stop_mqtt_client();
  if (persist_access_token() && config_store_) {
    config_store_->save_cloud_credentials({credentials_.email, {}, credentials_.region});
  }
  clear_auth_state();
  apply_cloud_session_state(true, false, false, false, "Bambu Cloud session ready", true, true);
  return true;
}

bool BambuCloudClient::request_email_verification_code() {
  cJSON* body = cJSON_CreateObject();
  if (body == nullptr) {
    return false;
  }
  cJSON_AddStringToObject(body, "email", credentials_.email.c_str());
  cJSON_AddStringToObject(body, "type", "codeLogin");

  char* payload = cJSON_PrintUnformatted(body);
  cJSON_Delete(body);
  if (payload == nullptr) {
    return false;
  }

  const std::string request_body(payload);
  cJSON_free(payload);

  int status_code = 0;
  std::string response_body;
  const bool success = perform_json_request(
      cloud_api_url(credentials_.region, kEmailCodePath), "POST", request_body, {}, &status_code,
      &response_body);
  if (!success) {
    ESP_LOGW(kTag, "Bambu Cloud email-code request failed");
    return false;
  }
  if (status_code < 200 || status_code >= 300) {
    ESP_LOGW(kTag, "Bambu Cloud email-code request rejected: HTTP=%d", status_code);
    return false;
  }
  ESP_LOGI(kTag, "Bambu Cloud email code requested successfully");
  return true;
}

bool BambuCloudClient::request_sms_verification_code() {
  cJSON* body = cJSON_CreateObject();
  if (body == nullptr) {
    return false;
  }
  cJSON_AddStringToObject(body, "phone", credentials_.email.c_str());
  cJSON_AddStringToObject(body, "type", "codeLogin");

  char* payload = cJSON_PrintUnformatted(body);
  cJSON_Delete(body);
  if (payload == nullptr) {
    return false;
  }

  const std::string request_body(payload);
  cJSON_free(payload);

  int status_code = 0;
  std::string response_body;
  const bool success = perform_json_request(
      cloud_api_url(credentials_.region, kSmsCodePath), "POST", request_body, {}, &status_code,
      &response_body);
  if (!success) {
    ESP_LOGW(kTag, "Bambu Cloud SMS-code request failed");
    return false;
  }
  if (status_code < 200 || status_code >= 300) {
    ESP_LOGW(kTag, "Bambu Cloud SMS-code request rejected: HTTP=%d", status_code);
    return false;
  }
  ESP_LOGI(kTag, "Bambu Cloud SMS code requested successfully");
  return true;
}

bool BambuCloudClient::request_verification_code() {
  const bool is_phone = credentials_.email.find('@') == std::string::npos;
  return is_phone ? request_sms_verification_code() : request_email_verification_code();
}

bool BambuCloudClient::fetch_bindings() {
  int status_code = 0;
  std::string response_body;
  if (!perform_json_request(cloud_api_url(credentials_.region, kBindPath), "GET", {},
                            access_token_, &status_code, &response_body)) {
    return false;
  }
  if (last_http_failure_ == policy::HttpFailure::kUnauthorized) {
    clear_persisted_access_token();
    access_token_.clear();
    token_expiry_us_ = 0;
    mqtt_username_.clear();
    stop_mqtt_client();
    apply_cloud_token_expired_state();
    return false;
  }
  if (status_code < 200 || status_code >= 300) {
    auto state = rest_runtime_copy();
    copy_text(&state.detail, http_failure_detail("Cloud metadata"));
    store_rest_runtime(std::move(state), true);
    return false;
  }

  cJSON* root = cJSON_Parse(response_body.c_str());
  if (root == nullptr) {
    return false;
  }

  const cJSON* data = child_object(root, "data");
  const cJSON* devices = child_array(root, "devices");
  if (devices == nullptr && data != nullptr) {
    devices = child_array(data, "devices");
  }
  if (!cJSON_IsArray(devices)) {
    cJSON_Delete(root);
    return false;
  }

  std::string best_serial;
  const cJSON* best_device = nullptr;
  std::vector<CloudDeviceInfo> all_devices;
  std::vector<PrinterProfile> discovered;
  if (cJSON_IsArray(devices)) {
    const int count = cJSON_GetArraySize(devices);
    for (int i = 0; i < count; ++i) {
      const cJSON* item = cJSON_GetArrayItem(devices, i);
      const std::string candidate = extract_device_serial(item);
      if (candidate.empty()) {
        continue;
      }

      CloudDeviceInfo info;
      info.serial = candidate;
      info.model = detect_cloud_model(item, PrinterModel::kUnknown);
      info.online = json_bool(item, "online", true);
      // Try to get a display name from the device object
      info.display_name = json_string(item, "name",
          json_string(item, "dev_product_name",
              json_string(item, "device_name", to_string(info.model))));
      all_devices.push_back(std::move(info));
      PrinterProfile profile;
      profile.serial=candidate;
      profile.display_name=all_devices.back().display_name;
      if(all_devices.back().model!=PrinterModel::kUnknown)
        profile.model=to_string(all_devices.back().model);
      profile.access_code=cloud_lan_access_code(item);
      discovered.push_back(std::move(profile));

      if (!requested_serial_.empty() && candidate == requested_serial_) {
        best_serial = candidate;
        best_device = item;
      }
      if (requested_serial_.empty() && best_device == nullptr) {
        best_serial = candidate;
        best_device = item;
      }
    }
  }
  if (config_store_ != nullptr) {
    const esp_err_t err = config_store_->sync_cloud_printer_profiles(discovered, credentials_);
    if (err != ESP_OK) {
      ESP_LOGW(kTag, "Cloud printer profile sync failed: %s", esp_err_to_name(err));
    }
  }
  ESP_LOGI(kTag, "Cloud account discovery returned %u printers",
           static_cast<unsigned>(all_devices.size()));
  {
    std::lock_guard<std::mutex> lock(cloud_devices_mutex_);
    cloud_devices_ = std::move(all_devices);
  }
  if (!requested_serial_.empty() && best_device == nullptr) {
    auto state = rest_runtime_copy();
    copy_text(&state.detail, "Selected printer is not bound to this cloud account");
    store_rest_runtime(std::move(state), true);
    cJSON_Delete(root);
    return false;
  }

  CloudRestRuntimeState current = rest_runtime_copy();
  current.configured = true;
  current.capabilities = cloud_rest_capabilities();
  current.last_update_ms = now_ms();
  current.session_ready = true;
  current.verification_required = false;
  current.tfa_required = false;
  current.setup_stage = CloudSetupStage::kBindingPrinter;
  const std::string existing_detail =
      has_text(current.detail) ? text_string(current.detail) : std::string{};
  if (!has_text(current.detail) || existing_detail == "Restored Bambu Cloud session" ||
      existing_detail == "Logging in to Bambu Cloud" ||
      existing_detail == "Waiting for Wi-Fi for Bambu Cloud" ||
      existing_detail == "Connected to Bambu Cloud") {
    copy_text(&current.detail, "Bambu Cloud session ready");
  }
  if (!best_serial.empty()) {
    if (cloud_mqtt_needs_rebind(mqtt_client_ != nullptr, mqtt_bound_serial_, best_serial)) {
      stop_mqtt_client();
    }
    resolved_serial_ = best_serial;
    copy_text(&current.resolved_serial, best_serial);
    current.setup_stage = CloudSetupStage::kConnectingMqtt;
  }

  if (best_device != nullptr) {
    current.model = detect_cloud_model(best_device, current.model);
    current.chamber_light_supported =
        printer_model_has_chamber_light(current.model);
    const bool printer_online = json_bool(best_device, "online", true);
    current.printer_online = printer_online;
    if (!has_text(current.detail) || existing_detail == "Restored Bambu Cloud session" ||
        existing_detail == "Logging in to Bambu Cloud" ||
        existing_detail == "Waiting for Wi-Fi for Bambu Cloud" ||
        existing_detail == "Connected to Bambu Cloud" ||
        text_string(current.detail) == "Bambu Cloud session ready" ||
        text_string(current.detail) == "Bambu Cloud session ready, no cover image yet") {
      copy_text(&current.detail,
                printer_online ? "Bambu Cloud session ready" : "Printer offline in Bambu Cloud");
    }
  }

  store_rest_runtime(std::move(current), true);
  publish_combined_snapshot();

  cJSON_Delete(root);
  return true;
}

bool BambuCloudClient::fetch_latest_preview(bool allow_preview_download) {
  int status_code = 0;
  std::string response_body;
  if (!perform_json_request(cloud_api_url(credentials_.region, kTasksPath), "GET", {},
                            access_token_, &status_code, &response_body)) {
    ESP_LOGW(kTag, "Bambu Cloud tasks request failed");
    return false;
  }

  if (last_http_failure_ == policy::HttpFailure::kUnauthorized) {
    clear_persisted_access_token();
    access_token_.clear();
    token_expiry_us_ = 0;
    mqtt_username_.clear();
    stop_mqtt_client();
    apply_cloud_token_expired_state();
    return false;
  }

  if (status_code < 200 || status_code >= 300) {
    auto state = rest_runtime_copy();
    copy_text(&state.detail, http_failure_detail("Cloud metadata"));
    store_rest_runtime(std::move(state), true);
    ESP_LOGW(kTag, "Bambu Cloud tasks request rejected: HTTP %d", status_code);
    return false;
  }

  cJSON* root = cJSON_Parse(response_body.c_str());
  if (root == nullptr) {
    ESP_LOGW(kTag, "Bambu Cloud tasks returned invalid JSON");
    return false;
  }
  // cJSON owns the parsed strings. Release the raw response buffer now.
  std::string{}.swap(response_body);

  const cJSON* data = child_object(root, "data");
  const cJSON* hits = child_array(root, "hits");
  if (hits == nullptr && data != nullptr) {
    hits = child_array(data, "hits");
  }

  std::string selected_cover;
  std::string selected_title;
  const std::string expected_serial = !resolved_serial_.empty() ? resolved_serial_ : requested_serial_;
  const cJSON* selected_item = nullptr;
  int best_priority = -1;
  int64_t best_timestamp = -1;

  if (cJSON_IsArray(hits)) {
    const int count = cJSON_GetArraySize(hits);
    for (int i = 0; i < count; ++i) {
      const cJSON* item = cJSON_GetArrayItem(hits, i);
      const std::string candidate_serial = extract_device_serial(item);
      const bool serial_match = expected_serial.empty() || candidate_serial == expected_serial;
      if (!serial_match) {
        continue;
      }

      const auto candidate = parse_preview_candidate(item);
      const int candidate_priority = lifecycle_priority(candidate.lifecycle);
      const std::string candidate_cover = extract_cover_url(item);
      const std::string candidate_title = extract_title(item);
      const int has_cover_bonus = candidate_cover.empty() ? 0 : 50;
      const int has_title_bonus = candidate_title.empty() ? 0 : 10;
      const int has_metrics_bonus = candidate.has_metrics ? 80 : 0;

      int64_t candidate_timestamp = -1;
      const cJSON* print_history = child_object(item, "print_history_info") != nullptr
                                       ? child_object(item, "print_history_info")
                                       : child_object(item, "printHistoryInfo");
      const cJSON* subtask = print_history != nullptr ? child_object(print_history, "subtask") : nullptr;
      const char* ts_keys[] = {"update_time", "updateTime", "start_time", "startTime",
                               "create_time", "createTime", "end_time", "endTime",
                               "ctime", "mtime", "timestamp", "time"};
      for (const cJSON* source : {item, print_history, subtask}) {
        if (source == nullptr) {
          continue;
        }
        for (const char* key : ts_keys) {
          const int value = json_int(source, key, -1);
          if (value > 0) {
            candidate_timestamp = std::max<int64_t>(candidate_timestamp, value);
          }
        }
      }

      const int candidate_score =
          candidate_priority + has_metrics_bonus + has_cover_bonus + has_title_bonus;
      if (selected_item == nullptr || candidate_score > best_priority ||
          (candidate_score == best_priority && candidate_timestamp > best_timestamp)) {
        selected_item = item;
        best_priority = candidate_score;
        best_timestamp = candidate_timestamp;
      }
    }

    // An unrelated account job is never a fallback for the selected printer.
  }

  if (selected_item != nullptr) {
    selected_cover = extract_cover_url(selected_item);
    selected_title = extract_title(selected_item);
  }
  const float selected_filament_g =
      selected_item != nullptr ? extract_filament_weight_g(selected_item) : 0.0f;
  const float selected_filament_mm =
      selected_item != nullptr ? extract_filament_length_mm(selected_item) : 0.0f;

  CloudRestRuntimeState current = rest_runtime_copy();
  current.capabilities = cloud_rest_capabilities();
  current.last_update_ms = now_ms();
  current.configured = true;
  current.session_ready = true;
  const std::string preview_detail =
      selected_cover.empty() ? "Bambu Cloud session ready, no cover image yet"
                             : "Bambu Cloud preview ready";
  current.model = detect_cloud_model(selected_item, current.model);
  current.chamber_light_supported = printer_model_has_chamber_light(current.model);
  if (!has_text(current.detail) || text_string(current.detail) == "Connected to Bambu Cloud" ||
      text_string(current.detail) == "Connected to Bambu Cloud, no cover image yet" ||
      text_string(current.detail) == "Bambu Cloud session ready" ||
      text_string(current.detail) == "Bambu Cloud session ready, no cover image yet" ||
      text_string(current.detail) == "Bambu Cloud preview ready") {
    copy_text(&current.detail, preview_detail);
  }
  current.has_preview_url = !selected_cover.empty();
  current.preview_title = std::move(selected_title);
  current.estimated_filament_weight_g = selected_filament_g;
  current.estimated_filament_length_mm = selected_filament_mm;
  // One-shot diagnostic: log the filament estimate we extracted from the
  // cloud task descriptor, plus the top-level item keys when nothing was
  // found. Helps confirm whether `weight` / `length` actually appear in the
  // selected item or live under a different path / are absent for this job.
  {
    static float last_logged_weight = -1.0f;
    if (selected_item != nullptr &&
        std::fabs(selected_filament_g - last_logged_weight) > 0.01f) {
      last_logged_weight = selected_filament_g;
      if (selected_filament_g > 0.0f || selected_filament_mm > 0.0f) {
        ESP_LOGI(kTag, "Cloud filament estimate: weight=%.1fg length=%.1fmm",
                 selected_filament_g, selected_filament_mm);
      } else {
        std::string keys;
        for (const cJSON* child = selected_item->child;
             child != nullptr && keys.size() < 256; child = child->next) {
          if (child->string != nullptr) {
            if (!keys.empty()) keys.append(",");
            keys.append(child->string);
          }
        }
        ESP_LOGD(kTag,
                 "Cloud filament estimate missing on selected task (item keys: %s)",
                 keys.c_str());
      }
    }
  }
  // All metadata used by the download has been copied out of the task list.
  cJSON_Delete(root);
  const std::string selected_preview_key = preview_cache_key(selected_cover);
  if (allow_preview_download && !selected_cover.empty() &&
      (selected_preview_key != cached_preview_url_ || cached_preview_blob_ == nullptr)) {
    cached_preview_blob_ = download_preview_image(selected_cover);
    if (cached_preview_blob_ != nullptr) {
      cached_preview_url_ = selected_preview_key;
      log_blob_diag("cloud preview cached", cached_preview_blob_);
    } else {
      ESP_LOGW(kTag, "Cloud preview download failed");
    }
  }
  current.preview_blob = (!selected_cover.empty() && cached_preview_url_ == selected_preview_key)
                             ? cached_preview_blob_
                             : nullptr;
  if (!resolved_serial_.empty()) {
    copy_text(&current.resolved_serial, resolved_serial_);
  }
  store_rest_runtime(std::move(current), true);
  return true;
}

std::shared_ptr<std::vector<uint8_t>> BambuCloudClient::download_preview_image(const std::string& url) {
  if (url.empty()) {
    return nullptr;
  }

  log_heap_diag("cloud preview download start");

  // A different HTTP strategy still needs another socket. Read the transport
  // error before cleanup and leave resource failures to the next preview poll.
  const auto resources_exhausted = [](esp_http_client_handle_t client, esp_err_t error) {
    if (error == ESP_ERR_NO_MEM) return true;
    if (error != ESP_ERR_HTTP_CONNECT) return false;
    const int socket_error = esp_http_client_get_errno(client);
    if (socket_error == ENOBUFS || socket_error == ENOMEM) return true;
    const auto tls_error = esp_http_client_get_and_clear_last_tls_error(client, nullptr, nullptr);
    return tls_error == ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET || tls_error == ESP_ERR_NO_MEM;
  };

  int64_t content_length = 0;
  if (!prefers_ranged_preview_download(url)) {
    auto blob = std::make_shared<std::vector<uint8_t>>();
    blob->reserve(kPreviewPersistentReserveBytes);
    PreviewDownloadContext download_context = {
        .buffer = blob.get(),
        .max_bytes = kMaxPreviewBytes,
        .overflow = false,
    };
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = 20000;
    config.keep_alive_enable = false;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.addr_type = HTTP_ADDR_TYPE_INET;
    config.tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2;
#if CONFIG_MBEDTLS_DYNAMIC_BUFFER
    config.tls_dyn_buf_strategy = HTTP_TLS_DYN_BUF_RX_STATIC;
#endif
    config.event_handler = &preview_http_event_handler;
    config.user_data = &download_context;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
      return nullptr;
    }
    esp_http_client_set_header(client, "Accept", "image/png,image/*;q=0.9,*/*;q=0.1");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "User-Agent", "PrintSphere/1.0");

    const esp_err_t perform_err = esp_http_client_perform(client);
    const int status_code = esp_http_client_get_status_code(client);
    content_length = esp_http_client_get_content_length(client);
    const bool complete = esp_http_client_is_complete_data_received(client);
    const bool defer = resources_exhausted(client, perform_err);
    esp_http_client_cleanup(client);

    if (status_code < 200 || status_code >= 300) {
      ESP_LOGW(kTag, "Preview HTTP rejected with status %d", status_code);
      return nullptr;
    }

    if (content_length > 0 && content_length > static_cast<int64_t>(kMaxPreviewBytes)) {
      ESP_LOGW(kTag, "Preview image too large: %lld bytes", content_length);
      return nullptr;
    }

    if (download_context.overflow) {
      ESP_LOGW(kTag, "Preview image exceeded cache limit");
      return nullptr;
    }

    if (perform_err != ESP_OK && !(complete && !blob->empty())) {
      ESP_LOGW(kTag, "Preview HTTP perform failed: %s (complete=%s, bytes=%u)",
               esp_err_to_name(perform_err), complete ? "true" : "false",
               static_cast<unsigned int>(blob->size()));
      if (defer) return nullptr;
    } else if (!blob->empty()) {
      log_blob_diag("cloud preview direct response", blob);
      return blob;
    }
  }

  auto ranged_blob = std::make_shared<std::vector<uint8_t>>();
  if (content_length > 0 && content_length <= static_cast<int64_t>(kMaxPreviewBytes)) {
    ranged_blob->reserve(std::max(static_cast<size_t>(content_length),
                                  kPreviewPersistentReserveBytes));
  } else {
    ranged_blob->reserve(kPreviewPersistentReserveBytes);
  }

  std::vector<uint8_t> chunk;
  PreviewDownloadContext range_context = {
      .buffer = &chunk,
      .max_bytes = kPreviewRangeChunkBytes + 32,
      .overflow = false,
  };

  esp_http_client_config_t range_config = {};
  range_config.url = url.c_str();
  range_config.method = HTTP_METHOD_GET;
  range_config.timeout_ms = 20000;
  range_config.keep_alive_enable = true;
  range_config.buffer_size = 4096;
  range_config.buffer_size_tx = 1024;
  range_config.crt_bundle_attach = esp_crt_bundle_attach;
  range_config.addr_type = HTTP_ADDR_TYPE_INET;
  range_config.tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2;
#if CONFIG_MBEDTLS_DYNAMIC_BUFFER
  range_config.tls_dyn_buf_strategy = HTTP_TLS_DYN_BUF_RX_STATIC;
#endif
  range_config.event_handler = &preview_http_event_handler;
  range_config.user_data = &range_context;

  esp_http_client_handle_t range_client = esp_http_client_init(&range_config);
  if (range_client == nullptr) {
    ESP_LOGW(kTag, "Preview HTTP range client init failed");
    return nullptr;
  }

  esp_http_client_set_header(range_client, "Accept", "image/png,image/*;q=0.9,*/*;q=0.1");
  esp_http_client_set_header(range_client, "Accept-Encoding", "identity");
  esp_http_client_set_header(range_client, "User-Agent", "PrintSphere/1.0");

  bool range_failed = false;
  chunk.reserve(range_context.max_bytes);
  for (size_t offset = 0; offset < kMaxPreviewBytes; offset += kPreviewRangeChunkBytes) {
    chunk.clear();
    range_context.overflow = false;

    const size_t range_end = offset + kPreviewRangeChunkBytes - 1U;
    char range_header[64] = {};
    std::snprintf(range_header, sizeof(range_header), "bytes=%u-%u",
                  static_cast<unsigned int>(offset), static_cast<unsigned int>(range_end));

    esp_http_client_delete_header(range_client, "Range");
    esp_http_client_set_header(range_client, "Range", range_header);

    const esp_err_t range_err = esp_http_client_perform(range_client);
    if (resources_exhausted(range_client, range_err)) {
      ESP_LOGW(kTag, "Preview deferred: no socket or memory available");
      esp_http_client_cleanup(range_client);
      return nullptr;
    }
    const int range_status = esp_http_client_get_status_code(range_client);
    const bool range_complete = esp_http_client_is_complete_data_received(range_client);

    if (range_status == 416 && !ranged_blob->empty()) {
      break;
    }

    if ((range_status != 206 && range_status != 200) ||
        (range_err != ESP_OK && !(range_complete && !chunk.empty())) || range_context.overflow ||
        chunk.empty()) {
      ESP_LOGW(kTag,
               "Preview HTTP range failed at offset %u: status=%d err=%s complete=%s "
               "bytes=%u",
               static_cast<unsigned int>(offset), range_status, esp_err_to_name(range_err),
               range_complete ? "true" : "false", static_cast<unsigned int>(chunk.size()));
      range_failed = true;
      break;
    }

    if (chunk.size() > kMaxPreviewBytes - ranged_blob->size()) {
      range_failed = true;
      break;
    }
    ranged_blob->insert(ranged_blob->end(), chunk.begin(), chunk.end());

    if ((content_length > 0 && ranged_blob->size() >= static_cast<size_t>(content_length)) ||
        chunk.size() < kPreviewRangeChunkBytes) {
      break;
    }
  }

  esp_http_client_cleanup(range_client);

  if (!range_failed && !ranged_blob->empty()) {
    ESP_LOGI(kTag, "Preview image fetched via HTTP ranges: %u bytes",
             static_cast<unsigned int>(ranged_blob->size()));
    log_blob_diag("cloud preview ranged response", ranged_blob);
    return ranged_blob;
  }
  ranged_blob.reset();
  std::vector<uint8_t>{}.swap(chunk);

  ParsedHttpsUrl parsed = {};
  if (!parse_https_url(url, &parsed)) {
    ESP_LOGW(kTag, "Preview fallback could not parse HTTPS URL");
    return nullptr;
  }

  esp_tls_cfg_t tls_cfg = {};
  tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
  tls_cfg.timeout_ms = 20000;
  tls_cfg.addr_family = ESP_TLS_AF_INET;
  tls_cfg.tls_version = ESP_TLS_VER_TLS_1_2;
#if CONFIG_MBEDTLS_DYNAMIC_BUFFER
  tls_cfg.esp_tls_dyn_buf_strategy = ESP_TLS_DYN_BUF_RX_STATIC;
#endif
  tls_cfg.common_name = parsed.host.c_str();

  esp_tls_t* tls = esp_tls_init();
  if (tls == nullptr) {
    ESP_LOGW(kTag, "Preview TLS fallback init failed");
    return nullptr;
  }

  if (esp_tls_conn_http_new_sync(url.c_str(), &tls_cfg, tls) != 1) {
    ESP_LOGW(kTag, "Preview TLS fallback connect failed");
    esp_tls_conn_destroy(tls);
    return nullptr;
  }

  const std::string request =
      "GET " + parsed.target + " HTTP/1.1\r\nHost: " + parsed.host +
      "\r\nUser-Agent: PrintSphere/1.0\r\nAccept: image/png,image/*;q=0.9,*/*;q=0.1\r\n"
      "Accept-Encoding: identity\r\nConnection: close\r\n\r\n";

  if (!tls_write_until(tls,request.data(),request.size(),esp_timer_get_time()+10000000LL)) {
    ESP_LOGW(kTag, "Preview TLS fallback write failed");
    esp_tls_conn_destroy(tls);
    return nullptr;
  }

  std::vector<uint8_t> response;
  response.reserve(kPreviewPersistentReserveBytes);
  char read_buffer[1024];
  const int64_t read_deadline = esp_timer_get_time()+20000000LL;
  while (response.size() < (kMaxPreviewBytes + 8192)) {
    const ssize_t read = tls_read_until(tls, read_buffer, sizeof(read_buffer), read_deadline);
    if (read > 0) {
      response.insert(response.end(), read_buffer, read_buffer + read);
      continue;
    }
    if (read == 0) {
      break;
    }

    // Preserve servers that close TLS without close_notify after their body.
    // The existing Content-Length check below still rejects short responses.
    if (!response.empty()) break;
    ESP_LOGW(kTag, "Preview TLS fallback read failed or timed out");
    esp_tls_conn_destroy(tls);
    return nullptr;
  }
  esp_tls_conn_destroy(tls);

  if (response.empty()) {
    ESP_LOGW(kTag, "Preview TLS fallback returned no bytes");
    return nullptr;
  }

  const auto header_end_it =
      std::search(response.begin(), response.end(), "\r\n\r\n", "\r\n\r\n" + 4);
  if (header_end_it == response.end()) {
    ESP_LOGW(kTag, "Preview TLS fallback missing HTTP headers");
    return nullptr;
  }

  const size_t header_size =
      static_cast<size_t>(std::distance(response.begin(), header_end_it)) + 4U;
  const std::string headers(response.begin(), response.begin() + header_size);
  const size_t status_line_end = headers.find("\r\n");
  const int fallback_status_code =
      parse_status_code(headers.substr(0, status_line_end == std::string::npos ? headers.size() : status_line_end));
  if (fallback_status_code < 200 || fallback_status_code >= 300) {
    ESP_LOGW(kTag, "Preview TLS fallback rejected with status %d", fallback_status_code);
    return nullptr;
  }

  std::string content_length_text = header_value_ci(headers, "content-length");
  size_t expected_length = 0;
  if (!content_length_text.empty()) {
    expected_length = static_cast<size_t>(std::strtoul(content_length_text.c_str(), nullptr, 10));
    if (expected_length > kMaxPreviewBytes) {
      ESP_LOGW(kTag, "Preview TLS fallback image too large: %u bytes",
               static_cast<unsigned int>(expected_length));
      return nullptr;
    }
  }

  auto fallback_blob = std::make_shared<std::vector<uint8_t>>();
  const auto body_begin = response.begin() + static_cast<ptrdiff_t>(header_size);
  fallback_blob->reserve(std::max(static_cast<size_t>(std::distance(body_begin, response.end())),
                                  kPreviewPersistentReserveBytes));
  fallback_blob->insert(fallback_blob->end(), body_begin, response.end());
  if (fallback_blob->empty()) {
    ESP_LOGW(kTag, "Preview TLS fallback body empty");
    return nullptr;
  }

  if (expected_length > 0 && fallback_blob->size() < expected_length) {
    ESP_LOGW(kTag, "Preview TLS fallback incomplete body: %u/%u bytes",
             static_cast<unsigned int>(fallback_blob->size()),
             static_cast<unsigned int>(expected_length));
    return nullptr;
  }

  ESP_LOGI(kTag, "Preview image fetched via raw TLS fallback: %u bytes",
           static_cast<unsigned int>(fallback_blob->size()));
  log_blob_diag("cloud preview tls fallback response", fallback_blob);
  return fallback_blob;
}

std::string BambuCloudClient::http_failure_detail(const char* context) const {
  std::string result = std::string(context) + ": ";
  switch (last_http_failure_) {
    case policy::HttpFailure::kWaf: result += "blocked by Cloudflare; wait and reconnect"; break;
    case policy::HttpFailure::kCsrf: result += "CSRF session missing or expired"; break;
    case policy::HttpFailure::kRateLimited: result += "rate limited; retry deadline is active"; break;
    case policy::HttpFailure::kUnauthorized: result += "authentication rejected; reconnect account"; break;
    case policy::HttpFailure::kForbidden: result += "access forbidden; saved token retained"; break;
    case policy::HttpFailure::kServer: result += "Bambu service unavailable"; break;
    case policy::HttpFailure::kTransport:
      result += std::string("connection failed (") + esp_err_to_name(last_transport_error_) + ")"; break;
    default: result += "unexpected server response"; break;
  }
  if (last_http_status_) result += " (HTTP " + std::to_string(last_http_status_) + ")";
  return result;
}

void BambuCloudClient::accept_token(const std::string& token, int expires_in) {
  access_token_ = token;
  token_expiry_utc_ = 0;
  token_expiry_us_ = INT64_MAX;
  std::string payload;
  if (split_jwt_payload(token, &payload) && payload.size() <= 16384) {
    std::replace(payload.begin(), payload.end(), '-', '+');
    std::replace(payload.begin(), payload.end(), '_', '/');
    while (payload.size() % 4) payload += '=';
    std::vector<unsigned char> decoded(payload.size());
    size_t length = 0;
    if (mbedtls_base64_decode(decoded.data(), decoded.size(), &length,
        reinterpret_cast<const unsigned char*>(payload.data()), payload.size()) == 0) {
      cJSON* root = cJSON_ParseWithLength(reinterpret_cast<const char*>(decoded.data()), length);
      const cJSON* expiry = cJSON_GetObjectItemCaseSensitive(root, "exp");
      if (cJSON_IsNumber(expiry)) token_expiry_utc_ = static_cast<int64_t>(expiry->valuedouble);
      cJSON_Delete(root);
    }
  }
  if (expires_in > 0) {
    const int64_t absolute = static_cast<int64_t>(std::time(nullptr)) + expires_in;
    if (!token_expiry_utc_ || absolute < token_expiry_utc_) token_expiry_utc_ = absolute;
  }
  // Claims supply scheduling metadata, not signature verification. The server
  // still authenticates this token. Unknown lifetimes remain server-validated.
  password_attempt_allowed_ = true;
  auth_budget_.reset();
}

bool BambuCloudClient::token_has_expired() const {
  return token_expiry_utc_ > 0 && time_sync::clock_ready() &&
      static_cast<int64_t>(std::time(nullptr)) >= token_expiry_utc_ - 30;
}

bool BambuCloudClient::perform_json_request(const std::string& url, const char* method,
    const std::string& request_body, const std::string& bearer_token, int* status_code,
    std::string* response_body, const std::string& csrf, std::string* response_token,
    std::string* response_csrf) {
  if (!status_code || !response_body) return false;
  *status_code = 0;
  response_body->clear();
  if (response_token) response_token->clear();
  if (response_csrf) response_csrf->clear();
  if (!http_budget_.due(esp_timer_get_time())) return false;
  last_http_status_ = 0;
  last_http_failure_ = policy::HttpFailure::kTransport;
  last_transport_error_ = ESP_ERR_INVALID_STATE;
  if (!time_sync::clock_ready()) return false;
  HttpHeaderContext headers;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.timeout_ms = 10000;
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.method = strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET;
  config.disable_auto_redirect = true;
  config.buffer_size = 2048;
  config.buffer_size_tx = static_cast<int>(std::max<size_t>(2048, bearer_token.size() + csrf.size() + 768));
  config.event_handler = cloud_header_handler;
  config.user_data = &headers;
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) { last_transport_error_ = ESP_ERR_NO_MEM; return false; }
  set_cloud_headers(client);
  if (!bearer_token.empty()) {
    const std::string authorization = "Bearer " + bearer_token;
    esp_http_client_set_header(client, "Authorization", authorization.c_str());
  }
  if (!csrf.empty()) {
    const std::string cookie = "bbl_csrf_token=" + csrf;
    esp_http_client_set_header(client, "Cookie", cookie.c_str());
    esp_http_client_set_header(client, "x-bbl-csrf-token", csrf.c_str());
  }
  bool complete = false;
  do {
    last_transport_error_ = esp_http_client_open(client, static_cast<int>(request_body.size()));
    if (last_transport_error_ != ESP_OK) break;
    size_t sent = 0;
    const int64_t write_deadline = esp_timer_get_time()+10000000LL;
    while (sent < request_body.size() && esp_timer_get_time()<write_deadline) {
      const int written = esp_http_client_write(client, request_body.data() + sent,
                                                static_cast<int>(request_body.size() - sent));
      if (written <= 0) break;
      sent += written;
    }
    if (sent != request_body.size()) { last_transport_error_ = ESP_FAIL; break; }
    if (esp_http_client_fetch_headers(client) < 0) { last_transport_error_ = ESP_FAIL; break; }
    *status_code = last_http_status_ = esp_http_client_get_status_code(client);
    const int64_t length = esp_http_client_get_content_length(client);
    if (length > static_cast<int64_t>(kMaxJsonResponseBytes)) break;
    const int64_t deadline = esp_timer_get_time() + 20000000;
    char buffer[1024];
    while (esp_timer_get_time() < deadline) {
      const int count = esp_http_client_read(client, buffer, sizeof(buffer));
      if (count < 0) break;
      if (count == 0) { complete = esp_http_client_is_complete_data_received(client); break; }
      if (response_body->size() + count > kMaxJsonResponseBytes) break;
      response_body->append(buffer, count);
    }
  } while (false);
  if (!complete) {
    int tls_error = 0, verify_flags = 0;
    esp_http_client_get_and_clear_last_tls_error(client, &tls_error, &verify_flags);
    ESP_LOGW(kTag, "Cloud transport failed: esp=%s tls=0x%x verify=0x%x HTTP=%d",
             esp_err_to_name(last_transport_error_), tls_error, verify_flags, last_http_status_);
  }
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
  last_http_failure_ = complete ? policy::classify_http(*status_code, *response_body)
                                : policy::HttpFailure::kTransport;
  if (response_token && complete) *response_token = std::move(headers.token);
  if (response_csrf && complete) *response_csrf = std::move(headers.csrf);
  const bool temporary = last_http_failure_ == policy::HttpFailure::kTransport ||
                         last_http_failure_ == policy::HttpFailure::kServer;
  if (last_http_failure_ == policy::HttpFailure::kRateLimited ||
      last_http_failure_ == policy::HttpFailure::kWaf) {
    const uint32_t delay = std::max<uint32_t>(headers.retry_after, 300);
    http_budget_.defer(esp_timer_get_time(), delay);
    auth_budget_.defer(esp_timer_get_time(), delay);
  } else if (temporary) {
    http_budget_.defer(esp_timer_get_time(), 30 + esp_random() % 16);
    auth_budget_.defer(esp_timer_get_time(), 60 + esp_random() % 16);
    password_attempt_allowed_ = true;
  }
  auto state = rest_runtime_copy();
  state.http_status = last_http_status_;
  state.http_failure = policy::failure_name(last_http_failure_);
  store_rest_runtime(std::move(state), false);
  if (last_http_failure_ != policy::HttpFailure::kNone) {
    ESP_LOGW(kTag, "Cloud HTTP=%d class=%s type=%s", last_http_status_,
             policy::failure_name(last_http_failure_), headers.content_type.c_str());
  }
  return complete;
}

void BambuCloudClient::set_snapshot(BambuCloudSnapshot snapshot) {
  if (!snapshot.capabilities.status && !snapshot.capabilities.metrics &&
      !snapshot.capabilities.temperatures && !snapshot.capabilities.preview &&
      !snapshot.capabilities.hms && !snapshot.capabilities.print_error) {
    snapshot.capabilities = default_cloud_capabilities();
  }
  std::lock_guard<std::mutex> lock(mutex_);
  snapshot_ = std::move(snapshot);
}

BambuCloudClient::AuthMode BambuCloudClient::auth_mode() const {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  return auth_mode_;
}

bool BambuCloudClient::waiting_for_user_code() const {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  return (auth_mode_ == AuthMode::kEmailCode || auth_mode_ == AuthMode::kTfaCode) &&
         pending_verification_code_.empty();
}

std::string BambuCloudClient::pending_verification_code() const {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  return pending_verification_code_;
}

void BambuCloudClient::set_auth_mode(AuthMode mode, std::string tfa_key) {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  auth_mode_ = mode;
  tfa_key_ = std::move(tfa_key);
  if (mode == AuthMode::kPassword) {
    pending_verification_code_.clear();
  }
}

void BambuCloudClient::clear_auth_state() {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  auth_mode_ = AuthMode::kPassword;
  tfa_key_.clear();
  pending_verification_code_.clear();
}

void BambuCloudClient::clear_pending_code() {
  std::lock_guard<std::mutex> lock(auth_mutex_);
  pending_verification_code_.clear();
}

bool BambuCloudClient::persist_access_token() const {
  if (config_store_ == nullptr || access_token_.empty()) {
    return false;
  }

  const esp_err_t err = config_store_->save_cloud_access_token(access_token_, token_expiry_utc_, &credentials_);
  if (err != ESP_OK) {
    ESP_LOGW(kTag, "Failed to persist cloud token: %s", esp_err_to_name(err));
    return false;
  }
  return true;
}

void BambuCloudClient::clear_persisted_access_token() {
  if (config_store_ == nullptr) {
    return;
  }

  const esp_err_t err = config_store_->clear_cloud_access_token(&credentials_);
  if (err != ESP_OK) {
    ESP_LOGW(kTag, "Failed to clear cloud token: %s", esp_err_to_name(err));
  }
}

std::string BambuCloudClient::json_string(const cJSON* object, const char* key,
                                          const std::string& fallback) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    return item->valuestring;
  }
  return fallback;
}

int BambuCloudClient::json_int(const cJSON* object, const char* key, int fallback) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  int value = fallback;
  return json_int_like(item, &value) ? value : fallback;
}

float BambuCloudClient::json_number(const cJSON* object, const char* key, float fallback) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  float value = fallback;
  return json_float_like(item, &value) ? value : fallback;
}

bool BambuCloudClient::json_bool(const cJSON* object, const char* key, bool fallback) {
  if (object == nullptr || key == nullptr) {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (cJSON_IsBool(item)) {
    return cJSON_IsTrue(item);
  }
  if (cJSON_IsNumber(item)) {
    return item->valueint != 0;
  }
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    const std::string_view value(item->valuestring);
    if (value == "true" || value == "TRUE" || value == "1" || value == "online") {
      return true;
    }
    if (value == "false" || value == "FALSE" || value == "0" || value == "offline") {
      return false;
    }
  }

  return fallback;
}

std::string BambuCloudClient::extract_cover_url(const cJSON* item) {
  if (item == nullptr) {
    return {};
  }

  std::string cover = json_string(item, "cover",
                                  json_string(item, "coverUrl", json_string(item, "cover_url", {})));
  if (!cover.empty()) {
    return cover;
  }

  const cJSON* print_history = child_object(item, "print_history_info");
  if (print_history == nullptr) {
    print_history = child_object(item, "printHistoryInfo");
  }
  if (print_history != nullptr) {
    cover = json_string(print_history, "cover",
                        json_string(print_history, "coverUrl",
                                    json_string(print_history, "cover_image_url", {})));
    if (!cover.empty()) {
      return cover;
    }

    const cJSON* subtask = child_object(print_history, "subtask");
    const cJSON* thumbnail = child_object(subtask, "thumbnail");
    cover = json_string(thumbnail, "url", {});
    if (!cover.empty()) {
      return cover;
    }
  }

  return {};
}

std::string BambuCloudClient::extract_title(const cJSON* item) {
  if (item == nullptr) {
    return {};
  }

  std::string title =
      json_string(item, "title", json_string(item, "designTitle", json_string(item, "name", {})));
  if (!title.empty()) {
    return title;
  }

  const cJSON* print_history = child_object(item, "print_history_info");
  if (print_history == nullptr) {
    print_history = child_object(item, "printHistoryInfo");
  }
  if (print_history != nullptr) {
    const cJSON* subtask = child_object(print_history, "subtask");
    title = json_string(subtask, "name", json_string(subtask, "title", {}));
  }

  return title;
}

std::string BambuCloudClient::extract_device_serial(const cJSON* item) {
  if (item == nullptr) {
    return {};
  }

  const cJSON* print_history = child_object(item, "print_history_info") != nullptr
                                   ? child_object(item, "print_history_info")
                                   : child_object(item, "printHistoryInfo");
  const cJSON* subtask = print_history != nullptr ? child_object(print_history, "subtask") : nullptr;

  for (const cJSON* source : {item, print_history, subtask}) {
    if (source == nullptr) {
      continue;
    }
    const std::string serial =
        json_string(source, "dev_id",
                    json_string(source, "deviceId",
                                json_string(source, "device_id",
                                            json_string(source, "devId",
                                                        json_string(source, "sn",
                                                                    json_string(source, "printerSn", {}))))));
    if (!serial.empty()) {
      return serial;
    }
  }

  return {};
}

float BambuCloudClient::extract_filament_weight_g(const cJSON* item) {
  if (item == nullptr) {
    return 0.0f;
  }

  const cJSON* print_history = child_object(item, "print_history_info") != nullptr
                                   ? child_object(item, "print_history_info")
                                   : child_object(item, "printHistoryInfo");
  const cJSON* subtask = print_history != nullptr ? child_object(print_history, "subtask") : nullptr;
  // Bambu Cloud /v1/user-service/my/tasks reports the slicer estimate as
  // `weight` (grams). Some payloads mirror it under `total_weight` /
  // `filament_weight` / camelCase variants.
  const char* keys[] = {"weight", "total_weight", "totalWeight", "filament_weight",
                        "filamentWeight"};
  for (const cJSON* source : {item, print_history, subtask}) {
    if (source == nullptr) {
      continue;
    }
    for (const char* key : keys) {
      const float value = json_number(source, key, -1.0f);
      if (value > 0.0f) {
        return value;
      }
    }
  }
  return 0.0f;
}

float BambuCloudClient::extract_filament_length_mm(const cJSON* item) {
  if (item == nullptr) {
    return 0.0f;
  }

  const cJSON* print_history = child_object(item, "print_history_info") != nullptr
                                   ? child_object(item, "print_history_info")
                                   : child_object(item, "printHistoryInfo");
  const cJSON* subtask = print_history != nullptr ? child_object(print_history, "subtask") : nullptr;
  // `length` is reported in mm by the cloud task endpoint. `filament_length`
  // covers older variants.
  const char* keys[] = {"length", "filament_length", "filamentLength", "total_length",
                        "totalLength"};
  for (const cJSON* source : {item, print_history, subtask}) {
    if (source == nullptr) {
      continue;
    }
    for (const char* key : keys) {
      const float value = json_number(source, key, -1.0f);
      if (value > 0.0f) {
        return value;
      }
    }
  }
  return 0.0f;
}

const cJSON* BambuCloudClient::child_object(const cJSON* object, const char* key) {
  if (object == nullptr || key == nullptr) {
    return nullptr;
  }
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsObject(item) ? item : nullptr;
}

const cJSON* BambuCloudClient::child_array(const cJSON* object, const char* key) {
  if (object == nullptr || key == nullptr) {
    return nullptr;
  }
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsArray(item) ? item : nullptr;
}

}  // namespace printsphere
