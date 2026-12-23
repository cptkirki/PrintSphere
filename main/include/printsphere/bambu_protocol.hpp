#pragma once
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "cJSON.h"
#include "printsphere/printer_state.hpp"

namespace printsphere {
inline std::shared_ptr<AmsSnapshot> detached_ams(const std::shared_ptr<AmsSnapshot>& current) {
  return current ? std::make_shared<AmsSnapshot>(*current) : nullptr;
}
inline bool tray_is_explicitly_empty(const cJSON* tray) {
  const cJSON* type = cJSON_GetObjectItemCaseSensitive(tray, "tray_type");
  return cJSON_IsNull(type) || (cJSON_IsString(type) && type->valuestring[0] == 0);
}

// AMS byte fields occur as numbers or decimal strings. Positional IDs are
// allowed only when the ID is absent, never when an explicit ID is invalid.
inline int ams_byte(const cJSON* object, const char* key, int missing = -1) {
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!item) return missing;
  if (cJSON_IsNumber(item)) {
    return item->valueint >= 0 && item->valueint <= 255 && item->valueint == item->valuedouble
        ? item->valueint : -1;
  }
  if (!cJSON_IsString(item) || !item->valuestring || !*item->valuestring) return -1;
  int value = 0;
  for (const char* digit = item->valuestring; *digit; ++digit) {
    if (*digit < '0' || *digit > '9') return -1;
    value = value * 10 + (*digit - '0');
    if (value > 255) return -1;
  }
  return value;
}

// P2S/H2 encode the slot in bits 0..7 and the AMS ID in bits 8..15.
// Unit 255 is the main external spool (legacy tray_now 254).
inline int protocol_snow_tray(const cJSON* print, int active_nozzle) {
  const cJSON* device = cJSON_GetObjectItemCaseSensitive(print, "device");
  const cJSON* extruder = cJSON_GetObjectItemCaseSensitive(device, "extruder");
  const cJSON* info = cJSON_GetObjectItemCaseSensitive(extruder, "info");
  const cJSON* item = nullptr;
  cJSON_ArrayForEach(item, info) {
    if (ams_byte(item, "id") != (active_nozzle >= 0 ? active_nozzle : 0)) continue;
    const cJSON* snow = cJSON_GetObjectItemCaseSensitive(item, "snow");
    if (!cJSON_IsNumber(snow) || snow->valuedouble < 0 || snow->valuedouble > UINT32_MAX ||
        std::floor(snow->valuedouble) != snow->valuedouble) return -1;
    const uint32_t packed = static_cast<uint32_t>(snow->valuedouble);
    const int ams = (packed >> 8) & 255;
    const int slot = packed & 255;
    if (ams == 255) return 254;
    if (ams == 0 && slot >= 254) return slot;
    if (policy::ams_index(ams) < 0 || (ams < 128 && slot >= kMaxAmsTrays)) return -1;
    return policy::tray_id(ams, slot);
  }
  return -1;
}

inline void merge_nozzle_temperature_patch(const cJSON* array, int active_nozzle,
    float* active, bool* active_present, float* secondary, bool* secondary_present) {
  const cJSON* item = nullptr;
  int index = 0;
  bool inferred_active=false;
  const int count=cJSON_GetArraySize(array);
  cJSON_ArrayForEach(item, array) {
    const cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "id");
    int nozzle=count==1 && active_nozzle>=0 ? active_nozzle : index;
    if(id) {
      if(cJSON_IsNumber(id)) {
        if(!std::isfinite(id->valuedouble) || id->valuedouble<0 || id->valuedouble>255 ||
           std::floor(id->valuedouble)!=id->valuedouble) { ++index; continue; }
        nozzle=id->valueint;
      } else if(cJSON_IsString(id)) {
        char* end=nullptr;
        const long parsed=std::strtol(id->valuestring,&end,10);
        if(end==id->valuestring || *end || parsed<0 || parsed>255) { ++index; continue; }
        nozzle=static_cast<int>(parsed);
      } else { ++index; continue; }
    }
    ++index;
    const cJSON* field = cJSON_GetObjectItemCaseSensitive(item, "temp");
    if (!cJSON_IsNumber(field) && !cJSON_IsString(field)) continue;
    char* end = nullptr;
    double value = cJSON_IsNumber(field) ? field->valuedouble : std::strtod(field->valuestring, &end);
    if ((end && (*end || end == field->valuestring)) || !std::isfinite(value) ||
        value < 0 || value > UINT32_MAX) continue;
    if (value > 65535) value = static_cast<uint32_t>(value) & 0xffff;
    if (nozzle == active_nozzle || (active_nozzle<0 && !inferred_active)) {
      *active = value; *active_present = true; inferred_active=true;
    }
    else if (nozzle >= 0) { *secondary = value; *secondary_present = true; }
  }
}

inline bool json_mask(const cJSON* object, const char* key, uint32_t* mask) {
  const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
  if (cJSON_IsNumber(value)) {
    if (value->valuedouble < 0 || value->valuedouble > UINT32_MAX ||
        std::floor(value->valuedouble) != value->valuedouble) return false;
    *mask = static_cast<uint32_t>(value->valuedouble);
    return true;
  }
  if (!cJSON_IsString(value) || !value->valuestring || !*value->valuestring) return false;
  const char* hex = value->valuestring;
  if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
  const size_t digits = std::strspn(hex, "0123456789ABCDEFabcdef");
  if (!digits || digits > 8 || hex[digits]) return false;
  *mask = static_cast<uint32_t>(std::strtoul(hex, nullptr, 16));
  return true;
}

inline bool is_full_report(const cJSON* root, const cJSON* print) {
  const cJSON* marker = cJSON_GetObjectItemCaseSensitive(root, "pushall");
  const cJSON* command = cJSON_GetObjectItemCaseSensitive(print, "command");
  return (marker && !cJSON_IsFalse(marker) && !cJSON_IsNull(marker)) ||
      (cJSON_IsString(command) && std::strcmp(command->valuestring, "pushall") == 0);
}

// Absence in an ordinary patch preserves a value. Only an explicit presence
// mask or an explicitly identified full report removes an AMS/slot.
inline void apply_ams_presence(const cJSON* ams, AmsSnapshot& state) {
  uint32_t units = 0;
  const cJSON* array = cJSON_GetObjectItemCaseSensitive(ams, "ams");
  if (!cJSON_IsArray(array)) array = nullptr;
  const cJSON* item = nullptr;
  int position = 0;
  cJSON_ArrayForEach(item, array) {
    const int protocol_id = ams_byte(item, "id", position++);
    const int index = policy::ams_index(protocol_id);
    uint32_t trays = 0;
    if (index < 0 || !json_mask(item, "tray_exist_bits", &trays)) continue;
    auto& unit = state.units[index];
    unit.protocol_id = protocol_id;
    unit.present = true;
    for (int slot = 0; slot < kMaxAmsTrays; ++slot) {
      if (!(trays & (1U << slot))) unit.trays[slot] = {};
      else unit.trays[slot].present = true;
    }
  }
  // An absent regular unit overrides any stale tray mask for that unit.
  // The HT units use sparse IDs and are outside the four-bit unit mask.
  if (json_mask(ams, "ams_exist_bits", &units)) {
    for (int i = 0; i < 4; ++i) {
      if (!(units & (1U << i))) state.units[i] = {};
    }
  }
  state.count = 0;
  for (int i = 0; i < kMaxAmsUnits; ++i) {
    if (state.units[i].present) state.count = i + 1;
  }
}

}  // namespace printsphere
