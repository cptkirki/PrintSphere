#include "printsphere/config_store.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "esp_check.h"
#include "esp_log.h"
#include "cJSON.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace printsphere {

namespace {
constexpr char kTag[] = "printsphere.cfg";
constexpr char kNamespace[] = "printsphere";
constexpr char kDeviceName[] = "PrintSphere";

std::string record_string(const cJSON* root, const char* key) {
  const cJSON* value = cJSON_GetObjectItemCaseSensitive(root, key);
  return cJSON_IsString(value) && value->valuestring ? value->valuestring : "";
}
std::string serialize_record(cJSON* record) {
  if (!record) return {};
  char* text = cJSON_PrintUnformatted(record);
  std::string result = text ? text : "";
  cJSON_free(text);
  cJSON_Delete(record);
  return result;
}

std::string color_to_html_hex(uint32_t color) {
  char buffer[8] = {};
  std::snprintf(buffer, sizeof(buffer), "#%06X", static_cast<unsigned int>(color & 0xFFFFFFU));
  return buffer;
}

uint32_t parse_color_or_default(const std::string& value, uint32_t fallback) {
  if (value.empty()) {
    return fallback;
  }

  std::string normalized = value;
  if (!normalized.empty() && normalized.front() == '#') {
    normalized.erase(normalized.begin());
  } else if (normalized.size() > 2 && normalized[0] == '0' &&
             (normalized[1] == 'x' || normalized[1] == 'X')) {
    normalized.erase(0, 2);
  }

  if (normalized.size() != 6U) {
    return fallback;
  }

  char* end = nullptr;
  const unsigned long parsed = std::strtoul(normalized.c_str(), &end, 16);
  if (end == nullptr || *end != '\0' || parsed > 0xFFFFFFUL) {
    return fallback;
  }

  return static_cast<uint32_t>(parsed);
}

bool parse_bool_or_default(const std::string& value, bool fallback) {
  if (value.empty()) {
    return fallback;
  }

  std::string normalized = value;
  for (char& ch : normalized) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }

  if (normalized == "1" || normalized == "true" || normalized == "on" ||
      normalized == "enabled") {
    return true;
  }
  if (normalized == "0" || normalized == "false" || normalized == "off" ||
      normalized == "disabled") {
    return false;
  }
  return fallback;
}
}

const char* to_string(SourceMode mode) {
  switch (mode) {
    case SourceMode::kCloudOnly:
      return "cloud_only";
    case SourceMode::kLocalOnly:
      return "local_only";
    case SourceMode::kHybrid:
    default:
      return "hybrid";
  }
}

SourceMode parse_source_mode(const std::string& value) {
  if (value == "cloud_only") {
    return SourceMode::kCloudOnly;
  }

  if (value == "local_only") {
    return SourceMode::kLocalOnly;
  }

  return SourceMode::kHybrid;
}

const char* to_string(CloudRegion region) {
  switch (region) {
    case CloudRegion::kUS:
      return "us";
    case CloudRegion::kCN:
      return "cn";
    case CloudRegion::kEU:
    default:
      return "eu";
  }
}

CloudRegion parse_cloud_region(const std::string& value) {
  if (value == "us") {
    return CloudRegion::kUS;
  }
  if (value == "cn") {
    return CloudRegion::kCN;
  }
  return CloudRegion::kEU;
}

const char* to_string(DisplayRotation rotation) {
  switch (rotation) {
    case DisplayRotation::k90:
      return "90";
    case DisplayRotation::k180:
      return "180";
    case DisplayRotation::k270:
      return "270";
    case DisplayRotation::k0:
    default:
      return "0";
  }
}

DisplayRotation parse_display_rotation(const std::string& value) {
  if (value == "90") {
    return DisplayRotation::k90;
  }
  if (value == "180") {
    return DisplayRotation::k180;
  }
  if (value == "270") {
    return DisplayRotation::k270;
  }
  return DisplayRotation::k0;
}

esp_err_t ConfigStore::initialize() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }

  if (err == ESP_OK) {
    ESP_LOGI(kTag, "NVS ready");
    ESP_RETURN_ON_ERROR(migrate_legacy_printer_profile(), kTag, "profile migration failed");
    // Migrate existing devices even when the printer/cloud is currently offline.
    if (!load_portal_provisioned() &&
        (load_cloud_credentials().has_identity() || !load_cloud_access_token().empty() ||
         load_printer_profile_count() > 0)) {
      ESP_RETURN_ON_ERROR(mark_portal_provisioned(), kTag, "persist portal lock failed");
    }
  }

  return err;
}

// Migrate the original single-printer keys as one record, including the selection.
// A read, write or verification failure must leave the complete original intact.
esp_err_t ConfigStore::migrate_legacy_printer_profile() {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  PrinterProfile old;
  std::string port;
  ESP_RETURN_ON_ERROR(read_string("prn_serial", old.serial), kTag, "legacy serial");
  ESP_RETURN_ON_ERROR(read_string("prn_host", old.host), kTag, "legacy host");
  ESP_RETURN_ON_ERROR(read_string("prn_access", old.access_code), kTag, "legacy access code");
  ESP_RETURN_ON_ERROR(read_string("prn_port", port), kTag, "legacy port");
  if (old.serial.empty() && old.host.empty() && old.access_code.empty() && port.empty()) return ESP_OK;

  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read existing profiles");
  if (record.profiles.empty()) {
    if (old.serial.empty()) {
      ESP_LOGW(kTag, "Legacy printer has no serial, retaining original keys");
      return ESP_OK;
    }
    record.profiles.push_back(old);
    record.active = 0;
    ESP_RETURN_ON_ERROR(save_profiles_record(record), kTag, "migrate profile");
    ProfileSet verified;
    ESP_RETURN_ON_ERROR(load_profiles_record(verified), kTag, "verify profile");
    if (verified.active != 0 || verified.profiles.size() != 1 ||
        verified.profiles.front().serial != old.serial || verified.profiles.front().host != old.host ||
        verified.profiles.front().access_code != old.access_code) return ESP_FAIL;
  }

  // Also finish interrupted cleanup on the next boot.
  if (!old.host.empty()) ESP_RETURN_ON_ERROR(save_string("prn_host", ""), kTag, "clear old host");
  if (!old.access_code.empty()) ESP_RETURN_ON_ERROR(save_string("prn_access", ""), kTag, "clear old access");
  if (!old.serial.empty()) ESP_RETURN_ON_ERROR(save_string("prn_serial", ""), kTag, "clear old serial");
  if (!port.empty()) ESP_RETURN_ON_ERROR(save_string("prn_port", ""), kTag, "clear old port");
  return ESP_OK;
}

std::string ConfigStore::load_device_name() const { return kDeviceName; }

WifiCredentials ConfigStore::load_wifi_credentials() const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const std::string stored = load_string("wifi_cfg");
  if (!stored.empty()) {
    cJSON* record = cJSON_Parse(stored.c_str());
    WifiCredentials result{record_string(record, "ssid"), record_string(record, "password")};
    cJSON_Delete(record);
    return result;
  }
  return {load_string("wifi_ssid"), load_string("wifi_pass")};
}

BambuCloudCredentials ConfigStore::load_cloud_credentials() const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const std::string stored = load_string("cloud_cfg");
  if (!stored.empty()) {
    cJSON* record = cJSON_Parse(stored.c_str());
    BambuCloudCredentials result{record_string(record, "email"), record_string(record, "password"),
                                parse_cloud_region(record_string(record, "region"))};
    cJSON_Delete(record);
    return result;
  }
  return {load_string("cloud_email"), load_string("cloud_pass"), parse_cloud_region(load_string("cloud_region"))};
}

std::string ConfigStore::load_cloud_access_token() const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const std::string stored = load_string("cloud_sess");
  if (stored.empty()) return load_string("cloud_token");
  cJSON* record = cJSON_Parse(stored.c_str());
  const auto credentials = load_cloud_credentials();
  const bool matches = record_string(record, "email") == credentials.email &&
                       record_string(record, "region") == to_string(credentials.region);
  const std::string token = matches ? record_string(record, "token") : "";
  cJSON_Delete(record);
  return token;
}

int64_t ConfigStore::load_cloud_token_expiry() const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  cJSON* record = cJSON_Parse(load_string("cloud_sess").c_str());
  const cJSON* expiry = cJSON_GetObjectItemCaseSensitive(record, "expiry");
  const int64_t result = cJSON_IsNumber(expiry) ? static_cast<int64_t>(expiry->valuedouble) : 0;
  cJSON_Delete(record);
  return result;
}

bool ConfigStore::load_portal_provisioned() const { return load_string("portal_done") == "1"; }
esp_err_t ConfigStore::mark_portal_provisioned() const { return save_string("portal_done", "1"); }

SourceMode ConfigStore::load_source_mode() const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  if(cached_source_mode_>=0) return static_cast<SourceMode>(cached_source_mode_);
  std::string value = load_string("source_mode");
  if (value.empty()) {
    value = load_string("state_source");
  }
  const auto mode=parse_source_mode(value);
  cached_source_mode_=static_cast<int>(mode);
  return mode;
}

DisplayRotation ConfigStore::load_display_rotation() const {
  return parse_display_rotation(load_string("display_rot"));
}

bool ConfigStore::load_portal_lock_enabled() const {
  return parse_bool_or_default(load_string("portal_lock"), true);
}

bool ConfigStore::load_filament_wake_enabled() const {
  return parse_bool_or_default(load_string("fil_wake"), false);
}

bool ConfigStore::load_filament_anim_enabled() const {
  return parse_bool_or_default(load_string("fil_anim"), true);
}

bool ConfigStore::load_audio_enabled() const {
  return parse_bool_or_default(load_string("audio_en"), true);
}

int ConfigStore::load_audio_volume_percent() const {
  const std::string s = load_string("audio_vol");
  if (s.empty()) {
    return 60;
  }
  const long parsed = std::strtol(s.c_str(), nullptr, 10);
  if (parsed < 0) return 0;
  if (parsed > 100) return 100;
  return static_cast<int>(parsed);
}

ArcColorScheme ConfigStore::load_arc_color_scheme() const {
  ArcColorScheme colors;
  colors.printing = parse_color_or_default(load_string("arc_print"), colors.printing);
  colors.done = parse_color_or_default(load_string("arc_done"), colors.done);
  colors.error = parse_color_or_default(load_string("arc_error"), colors.error);
  colors.idle = parse_color_or_default(load_string("arc_idle"), colors.idle);
  colors.preheat = parse_color_or_default(load_string("arc_preheat"), colors.preheat);
  colors.clean = parse_color_or_default(load_string("arc_clean"), colors.clean);
  colors.level = parse_color_or_default(load_string("arc_level"), colors.level);
  colors.cool = parse_color_or_default(load_string("arc_cool"), colors.cool);
  colors.idle_active = parse_color_or_default(load_string("arc_idleact"), colors.idle_active);
  colors.filament = parse_color_or_default(load_string("arc_filament"), colors.filament);
  colors.setup = parse_color_or_default(load_string("arc_setup"), colors.setup);
  colors.offline = parse_color_or_default(load_string("arc_offline"), colors.offline);
  colors.unknown = parse_color_or_default(load_string("arc_unknown"), colors.unknown);
  return colors;
}

BatteryDisplayPolicy ConfigStore::load_battery_display_policy() const {
  BatteryDisplayPolicy policy;
  policy.dim_enabled = parse_bool_or_default(load_string("bat_dim"), true);
  policy.screen_off_enabled = parse_bool_or_default(load_string("bat_off"), true);

  const std::string pct_str = load_string("bat_dim_pct");
  if (!pct_str.empty()) {
    const long parsed = std::strtol(pct_str.c_str(), nullptr, 10);
    if (parsed >= 0 && parsed <= 100) {
      policy.dim_brightness_percent = static_cast<int>(parsed);
    }
  }

  const auto load_timeout = [&](const char* key, uint32_t default_s) -> uint32_t {
    const std::string s = load_string(key);
    if (!s.empty()) {
      const long v = std::strtol(s.c_str(), nullptr, 10);
      if (v > 0 && v <= 3600) return static_cast<uint32_t>(v);
    }
    return default_s;
  };
  policy.dim_timeout_idle_s   = load_timeout("bat_dim_idle", 20);
  policy.dim_timeout_active_s = load_timeout("bat_dim_act",  30);
  policy.off_timeout_idle_s   = load_timeout("bat_off_idle", 60);
  policy.off_timeout_active_s = load_timeout("bat_off_act",  120);
  policy.usb_power_save_enabled = parse_bool_or_default(load_string("bat_usb_ps"), false);

  return policy;
}

esp_err_t ConfigStore::save_wifi_credentials(const WifiCredentials& credentials) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  cJSON* record = cJSON_CreateObject();
  if (!record) return ESP_ERR_NO_MEM;
  if (!cJSON_AddStringToObject(record, "ssid", credentials.ssid.c_str()) ||
      !cJSON_AddStringToObject(record, "password", credentials.password.c_str())) {
    cJSON_Delete(record); return ESP_ERR_NO_MEM;
  }
  const std::string json = serialize_record(record);
  return json.empty() ? ESP_ERR_NO_MEM : save_string("wifi_cfg", json);
}

esp_err_t ConfigStore::save_cloud_credentials(const BambuCloudCredentials& credentials) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const auto previous = load_cloud_credentials();
  const bool identity_changed = previous.email != credentials.email || previous.region != credentials.region;
  const bool password_changed = !credentials.password.empty() && previous.password != credentials.password;
  // Invalidate before publishing another identity. Session records also bind the
  // token to its account/region, so interrupted writes cannot cross accounts.
  if (identity_changed || password_changed) {
    ESP_RETURN_ON_ERROR(clear_cloud_access_token(), kTag, "clear old session failed");
  }
  cJSON* record = cJSON_CreateObject();
  if (!record) return ESP_ERR_NO_MEM;
  if (!cJSON_AddStringToObject(record, "email", credentials.email.c_str()) ||
      !cJSON_AddStringToObject(record, "password", credentials.password.c_str()) ||
      !cJSON_AddStringToObject(record, "region", to_string(credentials.region))) {
    cJSON_Delete(record); return ESP_ERR_NO_MEM;
  }
  const std::string json = serialize_record(record);
  return json.empty() ? ESP_ERR_NO_MEM : save_string("cloud_cfg", json);
}

esp_err_t ConfigStore::save_cloud_access_token(const std::string& token, int64_t expires_at,
                                              const BambuCloudCredentials* owner) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const auto credentials = load_cloud_credentials();
  if (owner && (owner->email != credentials.email || owner->region != credentials.region))
    return ESP_ERR_INVALID_STATE;
  cJSON* record = cJSON_CreateObject();
  if (!record) return ESP_ERR_NO_MEM;
  if (!cJSON_AddStringToObject(record, "email", credentials.email.c_str()) ||
      !cJSON_AddStringToObject(record, "region", to_string(credentials.region)) ||
      !cJSON_AddStringToObject(record, "token", token.c_str()) ||
      !cJSON_AddNumberToObject(record, "expiry", static_cast<double>(expires_at))) {
    cJSON_Delete(record); return ESP_ERR_NO_MEM;
  }
  const std::string json = serialize_record(record);
  return json.empty() ? ESP_ERR_NO_MEM : save_string("cloud_sess", json);
}

esp_err_t ConfigStore::clear_cloud_access_token(const BambuCloudCredentials* owner) const {
  std::lock_guard<std::recursive_mutex> identity_lock(configuration_mutex_);
  const auto current = load_cloud_credentials();
  if (owner && (owner->email != current.email || owner->region != current.region))
    return ESP_ERR_INVALID_STATE;
  // A valid empty session record prevents fallback to legacy tokens.
  ESP_RETURN_ON_ERROR(save_cloud_access_token(""), kTag, "clear session failed");
  return save_string("cloud_token", "");
}

esp_err_t ConfigStore::save_source_mode(SourceMode mode) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  ESP_RETURN_ON_ERROR(save_string("source_mode", to_string(mode)), kTag, "save source mode failed");
  const auto err=save_string("state_source", "");
  cached_source_mode_=err==ESP_OK ? static_cast<int>(mode) : -1;
  return err;
}

esp_err_t ConfigStore::save_display_rotation(DisplayRotation rotation) const {
  return save_string("display_rot", to_string(rotation));
}

esp_err_t ConfigStore::save_portal_lock_enabled(bool enabled) const {
  return save_string("portal_lock", enabled ? "1" : "0");
}

esp_err_t ConfigStore::save_filament_wake_enabled(bool enabled) const {
  return save_string("fil_wake", enabled ? "1" : "0");
}

esp_err_t ConfigStore::save_filament_anim_enabled(bool enabled) const {
  return save_string("fil_anim", enabled ? "1" : "0");
}

esp_err_t ConfigStore::save_audio_enabled(bool enabled) const {
  return save_string("audio_en", enabled ? "1" : "0");
}

esp_err_t ConfigStore::save_audio_volume_percent(int volume) const {
  if (volume < 0) volume = 0;
  if (volume > 100) volume = 100;
  return save_string("audio_vol", std::to_string(volume));
}

std::string ConfigStore::load_timezone_iana() const {
  return load_string("tz_iana");
}

esp_err_t ConfigStore::save_timezone_iana(const std::string& iana_name) const {
  return save_string("tz_iana", iana_name);
}

esp_err_t ConfigStore::save_arc_color_scheme(const ArcColorScheme& colors) const {
  ESP_RETURN_ON_ERROR(save_string("arc_print", color_to_html_hex(colors.printing)), kTag,
                      "save printing color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_done", color_to_html_hex(colors.done)), kTag,
                      "save done color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_error", color_to_html_hex(colors.error)), kTag,
                      "save error color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_idle", color_to_html_hex(colors.idle)), kTag,
                      "save idle color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_preheat", color_to_html_hex(colors.preheat)), kTag,
                      "save preheat color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_clean", color_to_html_hex(colors.clean)), kTag,
                      "save clean color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_level", color_to_html_hex(colors.level)), kTag,
                      "save level color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_cool", color_to_html_hex(colors.cool)), kTag,
                      "save cool color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_idleact", color_to_html_hex(colors.idle_active)), kTag,
                      "save idle active color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_filament", color_to_html_hex(colors.filament)), kTag,
                      "save filament color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_setup", color_to_html_hex(colors.setup)), kTag,
                      "save setup color failed");
  ESP_RETURN_ON_ERROR(save_string("arc_offline", color_to_html_hex(colors.offline)), kTag,
                      "save offline color failed");
  return save_string("arc_unknown", color_to_html_hex(colors.unknown));
}

esp_err_t ConfigStore::save_battery_display_policy(const BatteryDisplayPolicy& policy) const {
  ESP_RETURN_ON_ERROR(save_string("bat_dim", policy.dim_enabled ? "1" : "0"), kTag,
                      "save bat_dim failed");
  ESP_RETURN_ON_ERROR(save_string("bat_dim_pct", std::to_string(policy.dim_brightness_percent)),
                      kTag, "save bat_dim_pct failed");
  ESP_RETURN_ON_ERROR(save_string("bat_off", policy.screen_off_enabled ? "1" : "0"), kTag,
                      "save bat_off failed");
  ESP_RETURN_ON_ERROR(save_string("bat_dim_idle", std::to_string(policy.dim_timeout_idle_s)),
                      kTag, "save bat_dim_idle failed");
  ESP_RETURN_ON_ERROR(save_string("bat_dim_act",  std::to_string(policy.dim_timeout_active_s)),
                      kTag, "save bat_dim_act failed");
  ESP_RETURN_ON_ERROR(save_string("bat_off_idle", std::to_string(policy.off_timeout_idle_s)),
                      kTag, "save bat_off_idle failed");
  ESP_RETURN_ON_ERROR(save_string("bat_off_act", std::to_string(policy.off_timeout_active_s)),
                      kTag, "save bat_off_act failed");
  return save_string("bat_usb_ps", policy.usb_power_save_enabled ? "1" : "0");
}

esp_err_t ConfigStore::save_string(const char* key, const std::string& value) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  nvs_handle_t handle = 0;
  ESP_RETURN_ON_ERROR(nvs_open(kNamespace, NVS_READWRITE, &handle), kTag, "nvs_open failed");

  const esp_err_t set_err = nvs_set_blob(handle, key, value.c_str(), value.size() + 1);
  if (set_err != ESP_OK) {
    nvs_close(handle);
    return set_err;
  }

  const esp_err_t commit_err = nvs_commit(handle);
  nvs_close(handle);
  return commit_err;
}

std::string ConfigStore::load_string(const char* key) const {
  std::string value;
  read_string(key, value);
  return value;
}

// An absent key has the default empty value. A failed read must never be
// interpreted as an empty profile list by a read-modify-write operation.
esp_err_t ConfigStore::read_string(const char* key, std::string& value) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  value.clear();
  nvs_handle_t handle = 0;
  esp_err_t err = nvs_open(kNamespace, NVS_READONLY, &handle);
  if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
  if (err != ESP_OK) return err;
  size_t required = 0;
  err = nvs_get_blob(handle, key, nullptr, &required);
  // IDF 5.5 can report NOT_FOUND when the same key exists as an NVS string.
  const bool legacy = err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_TYPE_MISMATCH;
  if (legacy) err = nvs_get_str(handle, key, nullptr, &required);
  if (err != ESP_OK || required == 0 || required > 128 * 1024) {
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    return err == ESP_OK ? ESP_FAIL : err;
  }
  std::string buffer(required, '\0');
  err = legacy ? nvs_get_str(handle, key, buffer.data(), &required)
               : nvs_get_blob(handle, key, buffer.data(), &required);
  nvs_close(handle);
  if (err != ESP_OK) return err;
  if (required != buffer.size() || buffer.back() != 0) return ESP_FAIL;
  buffer.pop_back();
  value = std::move(buffer);
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Multi-printer profile support
// ---------------------------------------------------------------------------

namespace {
std::string profile_key(uint8_t index, const char* suffix) {
  char key[16] = {};
  std::snprintf(key, sizeof(key), "prn_%u_%s", static_cast<unsigned>(index), suffix);
  return key;
}
}  // namespace

uint8_t ConfigStore::load_printer_profile_count() const {
  return static_cast<uint8_t>(load_printer_profiles().size());
}

uint8_t ConfigStore::load_active_printer_index() const {
  ProfileSet record;
  return load_profiles_record(record) == ESP_OK ? record.active : 0;
}

esp_err_t ConfigStore::save_profiles_record(const ProfileSet& record) const {
  const auto& profiles = record.profiles;
  const auto active = record.active;
  cJSON* root = cJSON_CreateObject();
  if (!root) return ESP_ERR_NO_MEM;
  cJSON* list = cJSON_AddArrayToObject(root, "profiles");
  bool ok = list && cJSON_AddNumberToObject(root, "active", active);
  if (!record.excluded_serials.empty()) {
    auto* excluded = cJSON_AddArrayToObject(root, "excluded");
    ok = ok && excluded;
    for (const auto& serial : record.excluded_serials) {
      auto* item = cJSON_CreateString(serial.c_str());
      if (!item || !cJSON_AddItemToArray(excluded, item)) {
        cJSON_Delete(item);
        ok = false;
        break;
      }
    }
  }
  for (const auto& profile : profiles) {
    if (!ok) break;
    cJSON* item = cJSON_CreateObject();
    if (!item) { ok = false; break; }
    if (!cJSON_AddItemToArray(list, item)) { cJSON_Delete(item); ok = false; break; }
    ok = ok && cJSON_AddStringToObject(item, "serial", profile.serial.c_str()) &&
        cJSON_AddStringToObject(item, "host", profile.host.c_str()) &&
        cJSON_AddStringToObject(item, "access", profile.access_code.c_str()) &&
        cJSON_AddStringToObject(item, "name", profile.display_name.c_str()) &&
        cJSON_AddStringToObject(item, "model", profile.model.c_str()) &&
        cJSON_AddBoolToObject(item, "cloud", profile.cloud_bound) &&
        cJSON_AddBoolToObject(item, "lan_disabled", profile.lan_disabled) &&
        cJSON_AddBoolToObject(item, "auto_host", profile.host_from_cloud) &&
        cJSON_AddBoolToObject(item, "auto_access", profile.access_code_from_cloud);
  }
  if (!ok) { cJSON_Delete(root); return ESP_ERR_NO_MEM; }
  const std::string json = serialize_record(root);
  return json.empty() ? ESP_ERR_NO_MEM : save_string("prn_cfg", json);
}

esp_err_t ConfigStore::save_active_printer_index(uint8_t index) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read profiles");
  if (index >= record.profiles.size() && !(index == 0 && record.profiles.empty()))
    return ESP_ERR_INVALID_ARG;
  record.active = index;
  return save_profiles_record(record);
}

std::vector<PrinterProfile> ConfigStore::load_printer_profiles(uint8_t* active_index) const {
  ProfileSet record;
  if (active_index) *active_index = 0;
  if (load_profiles_record(record) != ESP_OK) return {};
  if (active_index) *active_index = record.active;
  return std::move(record.profiles);
}

esp_err_t ConfigStore::load_profiles_record(ProfileSet& record) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  auto& profiles = record.profiles;
  std::string stored;
  ESP_RETURN_ON_ERROR(read_string("prn_cfg", stored), kTag, "read prn_cfg");
  if (!stored.empty()) {
    cJSON* root = cJSON_Parse(stored.c_str());
    const cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    const cJSON* active = cJSON_GetObjectItemCaseSensitive(root, "active");
    const cJSON* excluded = cJSON_GetObjectItemCaseSensitive(root, "excluded");
    if (!cJSON_IsArray(list) || !cJSON_IsNumber(active) ||
        cJSON_GetArraySize(list) > kMaxPrinterProfiles || (excluded && !cJSON_IsArray(excluded))) {
      cJSON_Delete(root);
      return ESP_FAIL;
    }
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, excluded) {
      if (!cJSON_IsString(item)) { cJSON_Delete(root); return ESP_FAIL; }
      record.excluded_serials.emplace_back(item->valuestring);
    }
    cJSON_ArrayForEach(item, list) {
      if (!cJSON_IsObject(item)) { cJSON_Delete(root); return ESP_FAIL; }
      PrinterProfile profile;
      profile.index = static_cast<uint8_t>(profiles.size());
      profile.serial = record_string(item, "serial");
      profile.host = record_string(item, "host");
      profile.access_code = record_string(item, "access");
      profile.display_name = record_string(item, "name");
      profile.model = record_string(item, "model");
      profile.cloud_bound = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "cloud"));
      profile.lan_disabled = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "lan_disabled"));
      profile.host_from_cloud = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "auto_host"));
      profile.access_code_from_cloud = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "auto_access"));
      profiles.push_back(std::move(profile));
    }
    if (active->valueint >= 0 && static_cast<size_t>(active->valueint) < profiles.size())
      record.active = active->valueint;
    cJSON_Delete(root);
    return ESP_OK;
  }
  ESP_RETURN_ON_ERROR(read_string("prn_count", stored), kTag, "read old count");
  const long count = std::strtol(stored.c_str(), nullptr, 10);
  if (count < 0 || count > kMaxPrinterProfiles) return ESP_FAIL;
  for (uint8_t i = 0; i < count; ++i) {
    PrinterProfile profile;
    profile.index = i;
    const auto get = [&](const char* suffix, std::string& dest) {
      return read_string(profile_key(i, suffix).c_str(), dest);
    };
    if (get("ser", profile.serial) || get("host", profile.host) || get("acc", profile.access_code) ||
        get("name", profile.display_name) || get("mdl", profile.model) || get("cld", stored))
      return ESP_FAIL;
    profile.cloud_bound = stored == "1";
    profiles.push_back(std::move(profile));
  }
  ESP_RETURN_ON_ERROR(read_string("prn_active", stored), kTag, "read old selection");
  const long index = std::strtol(stored.c_str(), nullptr, 10);
  if (index >= 0 && index < count) record.active = index;
  return ESP_OK;
}

esp_err_t ConfigStore::save_printer_profile(const PrinterProfile& edits, bool activate,
                                            uint8_t* result_index) const {
  if (edits.serial.empty()) return ESP_ERR_INVALID_ARG;
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read profiles");
  auto& profiles = record.profiles;
  auto it = std::find_if(profiles.begin(), profiles.end(), [&](const auto& profile) {
    return profile.serial == edits.serial;
  });
  if (it == profiles.end()) {
    if (profiles.size() >= kMaxPrinterProfiles) return ESP_ERR_NO_MEM;
    profiles.emplace_back();
    it = profiles.end() - 1;
    it->index = static_cast<uint8_t>(profiles.size() - 1);
    it->serial = edits.serial;
    auto& excluded = record.excluded_serials;
    excluded.erase(std::remove(excluded.begin(), excluded.end(), edits.serial), excluded.end());
  }
  if (!edits.display_name.empty()) it->display_name = edits.display_name;
  if (!edits.model.empty()) it->model = edits.model;
  if (edits.cloud_bound) it->cloud_bound = true;
  if (!edits.host.empty() && edits.host != it->host) {
    it->host = edits.host;
    it->host_from_cloud = false;
    it->lan_disabled = false;
  }
  if (!edits.access_code.empty() && edits.access_code != it->access_code) {
    it->access_code = edits.access_code;
    it->access_code_from_cloud = false;
    it->lan_disabled = false;
  }
  if (activate) record.active = it->index;
  ESP_RETURN_ON_ERROR(save_profiles_record(record), kTag, "save profile and selection");
  if (result_index) *result_index = it->index;
  return ESP_OK;
}

esp_err_t ConfigStore::set_lan_discovery(uint8_t index, bool enabled) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read profiles");
  if (index >= record.profiles.size()) return ESP_ERR_NOT_FOUND;
  auto& profile = record.profiles[index];
  profile.lan_disabled = !enabled;
  if (!enabled) {
    profile.host.clear();
    profile.access_code.clear();
  }
  profile.host_from_cloud = enabled && !profile.host.empty();
  profile.access_code_from_cloud = enabled && !profile.access_code.empty();
  return save_profiles_record(record);
}

esp_err_t ConfigStore::sync_cloud_printer_profiles(
    const std::vector<PrinterProfile>& discovered, const BambuCloudCredentials& owner) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  const auto current = load_cloud_credentials();
  if (!owner.has_identity() || owner.email != current.email || owner.region != current.region)
    return ESP_ERR_INVALID_STATE;

  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read profiles");
  auto& profiles = record.profiles;
  bool changed = false;
  for (const auto& device : discovered) {
    const auto& excluded = record.excluded_serials;
    if (device.serial.empty() ||
        std::find(excluded.begin(), excluded.end(), device.serial) != excluded.end()) continue;
    auto found = std::find_if(profiles.begin(), profiles.end(), [&](const auto& profile) {
      return profile.serial == device.serial;
    });
    if (found == profiles.end()) {
      // Keep the complete merge atomic, including the capacity failure case.
      if (profiles.size() >= kMaxPrinterProfiles) return ESP_ERR_NO_MEM;
      PrinterProfile profile;
      profile.index = static_cast<uint8_t>(profiles.size());
      profile.serial = device.serial;
      profile.display_name = device.display_name;
      profile.model = device.model;
      profile.host = device.host;
      profile.access_code = device.access_code;
      profile.host_from_cloud = !device.host.empty();
      profile.access_code_from_cloud = !device.access_code.empty();
      profile.cloud_bound = true;
      profiles.push_back(std::move(profile));
      changed = true;
      continue;
    }
    // Refresh discovered values, while preserving explicit local overrides.
    if (!found->lan_disabled && (found->host.empty() || found->host_from_cloud) && !device.host.empty() &&
        found->host != device.host) {
      found->host = device.host;
      found->host_from_cloud = true;
      changed = true;
    }
    if (!found->lan_disabled && (found->access_code.empty() || found->access_code_from_cloud) &&
        !device.access_code.empty() && found->access_code != device.access_code) {
      found->access_code = device.access_code;
      found->access_code_from_cloud = true;
      changed = true;
    }
    if (!found->cloud_bound) { found->cloud_bound = true; changed = true; }
    if (found->display_name.empty() && !device.display_name.empty()) {
      found->display_name = device.display_name;
      changed = true;
    }
    if (found->model.empty() && !device.model.empty()) {
      found->model = device.model;
      changed = true;
    }
  }
  return changed ? save_profiles_record(record) : ESP_OK;
}

esp_err_t ConfigStore::delete_printer_profile(uint8_t index) const {
  std::lock_guard<std::recursive_mutex> lock(configuration_mutex_);
  ProfileSet record;
  ESP_RETURN_ON_ERROR(load_profiles_record(record), kTag, "read profiles");
  auto& profiles = record.profiles;
  if (index >= profiles.size()) return ESP_ERR_NOT_FOUND;
  const uint8_t active = record.active;
  if (profiles[index].cloud_bound) record.excluded_serials.push_back(profiles[index].serial);
  profiles.erase(profiles.begin() + index);
  for (uint8_t i = 0; i < profiles.size(); ++i) profiles[i].index = i;
  record.active = active == index ? 0 : (active > index ? active - 1 : active);
  return save_profiles_record(record);
}

PrinterProfile ConfigStore::load_active_printer_profile() const {
  ProfileSet record;
  if (load_profiles_record(record) != ESP_OK || record.profiles.empty()) return {};
  return std::move(record.profiles[record.active]);
}

// ---------------------------------------------------------------------------
// Per-event audio settings
// ---------------------------------------------------------------------------

namespace {
void event_enable_key(uint8_t idx, char* buf, size_t buf_size) {
  std::snprintf(buf, buf_size, "snd_en_%u", static_cast<unsigned>(idx));
}
// SPIFFS path for raw PCM data (base path mounted at "/sounds").
void event_pcm_path(uint8_t idx, char* buf, size_t buf_size) {
  std::snprintf(buf, buf_size, "/sounds/snd_%u.pcm", static_cast<unsigned>(idx));
}
void event_filename_key(uint8_t idx, char* buf, size_t buf_size) {
  std::snprintf(buf, buf_size, "snd_fn_%u", static_cast<unsigned>(idx));
}
// Core print/HMS events and Click default on; less common optional events off.
bool default_event_enabled(uint8_t idx) { return idx < 5U || idx == 7U; }
}  // namespace

bool ConfigStore::load_audio_event_enabled(uint8_t event_index) const {
  if (event_index >= 8) return true;
  char key[16] = {};
  event_enable_key(event_index, key, sizeof(key));
  const std::string s = load_string(key);
  if (s.empty()) {
    return default_event_enabled(event_index);
  }
  return parse_bool_or_default(s, default_event_enabled(event_index));
}

esp_err_t ConfigStore::save_audio_event_enabled(uint8_t event_index, bool enabled) const {
  if (event_index >= 8) return ESP_ERR_INVALID_ARG;
  char key[16] = {};
  event_enable_key(event_index, key, sizeof(key));
  return save_string(key, enabled ? "1" : "0");
}

bool ConfigStore::has_audio_event_pcm(uint8_t event_index) const {
  if (event_index >= 8) return false;
  char path[32] = {};
  event_pcm_path(event_index, path, sizeof(path));
  struct stat st;
  return (stat(path, &st) == 0 && st.st_size > 0);
}

std::vector<uint8_t> ConfigStore::load_audio_event_pcm(uint8_t event_index) const {
  if (event_index >= 8) return {};
  char path[32] = {};
  event_pcm_path(event_index, path, sizeof(path));

  FILE* f = fopen(path, "rb");
  if (!f) return {};

  fseek(f, 0, SEEK_END);
  const long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0) { fclose(f); return {}; }

  std::vector<uint8_t> data(static_cast<size_t>(size));
  const size_t got = fread(data.data(), 1, data.size(), f);
  fclose(f);
  if (got != data.size()) return {};
  return data;
}

esp_err_t ConfigStore::save_audio_event_pcm(uint8_t event_index, const uint8_t* data,
                                             size_t len) const {
  if (event_index >= 8 || data == nullptr || len == 0) return ESP_ERR_INVALID_ARG;
  char path[32] = {};
  event_pcm_path(event_index, path, sizeof(path));

  FILE* f = fopen(path, "wb");
  if (!f) {
    ESP_LOGE(kTag, "Cannot open %s for writing (errno %d)", path, errno);
    return ESP_FAIL;
  }
  const size_t written = fwrite(data, 1, len, f);
  fclose(f);
  if (written != len) {
    ESP_LOGE(kTag, "Short write to %s (%zu/%zu bytes)", path, written, len);
    return ESP_FAIL;
  }
  return ESP_OK;
}

esp_err_t ConfigStore::clear_audio_event_pcm(uint8_t event_index) const {
  if (event_index >= 8) return ESP_ERR_INVALID_ARG;
  char path[32] = {};
  event_pcm_path(event_index, path, sizeof(path));
  const int ret = remove(path);
  return (ret == 0 || errno == ENOENT) ? ESP_OK : ESP_FAIL;
}

std::string ConfigStore::load_audio_event_filename(uint8_t event_index) const {
  if (event_index >= 8) return {};
  char key[16] = {};
  event_filename_key(event_index, key, sizeof(key));
  return load_string(key);  // empty string when not stored
}

esp_err_t ConfigStore::save_audio_event_filename(uint8_t event_index,
                                                  const std::string& name) const {
  if (event_index >= 8) return ESP_ERR_INVALID_ARG;
  char key[16] = {};
  event_filename_key(event_index, key, sizeof(key));
  return save_string(key, name);
}

}  // namespace printsphere
