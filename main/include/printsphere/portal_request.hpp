#pragma once

#include <cctype>
#include <cstdlib>
#include <string>

#include "cJSON.h"
#include "printsphere/config_store.hpp"

namespace printsphere::portal {

inline std::string trim_copy(const std::string& input) {
  size_t start = 0;
  while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start])) != 0) {
    ++start;
  }

  size_t end = input.size();
  while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
    --end;
  }

  return input.substr(start, end - start);
}

inline std::string read_string_field(const cJSON* object, const char* key) {
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!cJSON_IsString(item) || item->valuestring == nullptr) {
    return {};
  }
  return item->valuestring;
}

inline bool read_bool_field(const cJSON* object, const char* key, bool fallback) {
  if (object == nullptr || key == nullptr || key[0] == '\0') {
    return fallback;
  }

  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (cJSON_IsBool(item)) {
    return cJSON_IsTrue(item);
  }
  if (!cJSON_IsString(item) || item->valuestring == nullptr) {
    return fallback;
  }

  auto value = trim_copy(item->valuestring);
  for (char& ch : value) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }

  if (value == "1" || value == "true" || value == "on" || value == "enabled") {
    return true;
  }
  if (value == "0" || value == "false" || value == "off" || value == "disabled") {
    return false;
  }
  return fallback;
}

inline bool read_profile_index(const cJSON* root, uint8_t& index) {
  const auto* item = cJSON_GetObjectItemCaseSensitive(root, "index");
  if (!cJSON_IsNumber(item) || item->valueint != item->valuedouble ||
      item->valueint < 0 || item->valueint >= kMaxPrinterProfiles) return false;
  index = static_cast<uint8_t>(item->valueint);
  return true;
}

inline PrinterConnection read_printer_connection(const cJSON* root, const PrinterConnection& stored) {
  PrinterConnection printer;
  printer.host = trim_copy(read_string_field(root, "printer_host"));
  printer.serial = trim_copy(read_string_field(root, "printer_serial"));
  printer.access_code = trim_copy(read_string_field(root, "printer_access_code"));
  if (printer.access_code.empty() && !printer.serial.empty() && printer.serial == stored.serial)
    printer.access_code = stored.access_code;
  return printer;
}

// Discovery may have obtained only a code or only a host. Do not validate
// that intermediate state as a manual LAN edit when saving unrelated fields.
inline bool has_local_edit(const PrinterConnection& printer, const PrinterConnection& stored) {
  if (printer.serial.empty() && printer.host.empty() && printer.access_code.empty()) return false;
  return printer.serial != stored.serial || printer.host != stored.host ||
         printer.access_code != stored.access_code;
}

inline BatteryDisplayPolicy battery_policy(const cJSON* root, BatteryDisplayPolicy policy) {
  policy.dim_enabled = read_bool_field(root, "bat_dim_enabled", policy.dim_enabled);
  policy.screen_off_enabled = read_bool_field(root, "bat_off_enabled", policy.screen_off_enabled);
  policy.usb_power_save_enabled = read_bool_field(root, "bat_usb_ps", policy.usb_power_save_enabled);
  const auto* brightness = cJSON_GetObjectItemCaseSensitive(root, "bat_dim_brightness");
  if (cJSON_IsNumber(brightness) && brightness->valueint == brightness->valuedouble &&
      brightness->valueint >= 0 && brightness->valueint <= 100) {
    policy.dim_brightness_percent = brightness->valueint;
  } else if (cJSON_IsString(brightness)) {
    const auto text = trim_copy(brightness->valuestring);
    char* end = nullptr;
    const auto value = std::strtol(text.c_str(), &end, 10);
    if (!text.empty() && *end == '\0' && value >= 0 && value <= 100)
      policy.dim_brightness_percent = static_cast<int>(value);
  }
  const auto timeout = [&](const char* key, uint32_t fallback) -> uint32_t {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(item) && item->valueint == item->valuedouble &&
        item->valueint >= 1 && item->valueint <= 3600) return item->valueint;
    return fallback;
  };
  policy.dim_timeout_idle_s = timeout("bat_dim_timeout_idle", policy.dim_timeout_idle_s);
  policy.dim_timeout_active_s = timeout("bat_dim_timeout_active", policy.dim_timeout_active_s);
  policy.off_timeout_idle_s = timeout("bat_off_timeout_idle", policy.off_timeout_idle_s);
  policy.off_timeout_active_s = timeout("bat_off_timeout_active", policy.off_timeout_active_s);
  return policy;
}

}  // namespace printsphere::portal
