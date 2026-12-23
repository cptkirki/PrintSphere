#include "printsphere/ams_report.hpp"

#include <cstdlib>
#include <cstring>
#include <utility>

#include "printsphere/bambu_protocol.hpp"

namespace printsphere {
namespace {

// Lookup table: tray_info_idx → human-readable filament product name.
// Bambu-branded entries have the "Bambu " prefix stripped for compact display.
struct FilamentEntry { const char* idx; const char* name; };
static constexpr FilamentEntry kFilamentNames[] = {
    {"GFA00", "PLA Basic"},
    {"GFA01", "PLA Matte"},
    {"GFA02", "PLA Metal"},
    {"GFA05", "PLA Silk"},
    {"GFA06", "PLA Silk+"},
    {"GFA07", "PLA Marble"},
    {"GFA08", "PLA Sparkle"},
    {"GFA09", "PLA Tough"},
    {"GFA11", "PLA Aero"},
    {"GFA12", "PLA Glow"},
    {"GFA13", "PLA Dynamic"},
    {"GFA15", "PLA Galaxy"},
    {"GFA16", "PLA Wood"},
    {"GFA50", "PLA-CF"},
    {"GFB00", "ABS"},
    {"GFB01", "ASA"},
    {"GFB02", "ASA-Aero"},
    {"GFB50", "ABS-GF"},
    {"GFB51", "ASA-CF"},
    {"GFB60", "PolyLite ABS"},
    {"GFB61", "PolyLite ASA"},
    {"GFB98", "Generic ASA"},
    {"GFB99", "Generic ABS"},
    {"GFC00", "PC"},
    {"GFC01", "PC FR"},
    {"GFC99", "Generic PC"},
    {"GFG00", "PETG Basic"},
    {"GFG01", "PETG Translucent"},
    {"GFG02", "PETG HF"},
    {"GFG50", "PETG-CF"},
    {"GFG60", "PolyLite PETG"},
    {"GFG96", "Generic PETG HF"},
    {"GFG97", "Generic PCTG"},
    {"GFG98", "Generic PETG-CF"},
    {"GFG99", "Generic PETG"},
    {"GFL00", "PolyLite PLA"},
    {"GFL01", "PolyTerra PLA"},
    {"GFL03", "eSUN PLA+"},
    {"GFL04", "Overture PLA"},
    {"GFL05", "Overture Matte PLA"},
    {"GFL50", "Fiberon PA6-CF"},
    {"GFL51", "Fiberon PA6-GF"},
    {"GFL52", "Fiberon PA12-CF"},
    {"GFL53", "Fiberon PA612-CF"},
    {"GFL54", "Fiberon PET-CF"},
    {"GFL55", "Fiberon PETG-rCF"},
    {"GFL95", "Generic PLA HS"},
    {"GFL96", "Generic PLA Silk"},
    {"GFL98", "Generic PLA-CF"},
    {"GFL99", "Generic PLA"},
    {"GFN03", "PA-CF"},
    {"GFN04", "PAHT-CF"},
    {"GFN05", "PA6-CF"},
    {"GFN06", "PPA-CF"},
    {"GFN08", "PA6-GF"},
    {"GFN96", "Generic PPA-GF"},
    {"GFN97", "Generic PPA-CF"},
    {"GFN98", "Generic PA-CF"},
    {"GFN99", "Generic PA"},
    {"GFP95", "Generic PP-GF"},
    {"GFP96", "Generic PP-CF"},
    {"GFP97", "Generic PP"},
    {"GFP98", "Generic PE-CF"},
    {"GFP99", "Generic PE"},
    {"GFR98", "Generic PHA"},
    {"GFR99", "Generic EVA"},
    {"GFS00", "Support W"},
    {"GFS01", "Support G"},
    {"GFS02", "Support PLA"},
    {"GFS03", "Support PA/PET"},
    {"GFS04", "PVA"},
    {"GFS05", "Support PLA/PETG"},
    {"GFS06", "Support ABS"},
    {"GFS97", "Generic BVOH"},
    {"GFS98", "Generic HIPS"},
    {"GFS99", "Generic PVA"},
    {"GFT01", "PET-CF"},
    {"GFT02", "PPS-CF"},
    {"GFT97", "Generic PPS"},
    {"GFT98", "Generic PPS-CF"},
    {"GFU00", "TPU 95A HF"},
    {"GFU01", "TPU 95A"},
    {"GFU02", "TPU AMS"},
    {"GFU98", "Generic TPU AMS"},
    {"GFU99", "Generic TPU"},
};

const char* resolve_filament_name(const char* idx) {
  for (const auto& e : kFilamentNames) {
    if (std::strcmp(e.idx, idx) == 0) return e.name;
  }
  return nullptr;
}

const cJSON* external_tray(const cJSON* print, const cJSON* ams) {
  // P2S/H2 report separate main (255) and deputy (254) virtual slots.
  const cJSON* slots = cJSON_GetObjectItemCaseSensitive(print, "vir_slot");
  if (cJSON_IsArray(slots)) {
    const cJSON* slot = nullptr;
    cJSON_ArrayForEach(slot, slots) {
      if (ams_byte(slot, "id") == 255) return slot;
    }
  }
  // X1/P1/A1 put vt_tray either inside ams or directly under print.
  const cJSON* tray = cJSON_GetObjectItemCaseSensitive(ams, "vt_tray");
  if (!cJSON_IsObject(tray)) tray = cJSON_GetObjectItemCaseSensitive(print, "vt_tray");
  return cJSON_IsObject(tray) ? tray : nullptr;
}

void merge_filament(const cJSON* item, AmsTrayInfo& tray) {
  if (tray_is_explicitly_empty(item)) {
    tray = {};
    return;
  }

  const char* type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "tray_type"));
  const char* name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "tray_sub_brands"));
  const char* index = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "tray_info_idx"));
  if (type && *type) {
    tray.present = true;
    if (tray.material_type != type) {
      tray.material_type = type;
      tray.material_name.clear();
    }
  }
  if (name && *name) {
    tray.material_name = name;
    tray.present = true;
  } else if (index && *index && (name || tray.material_name.empty())) {
    const char* resolved = resolve_filament_name(index);
    if (resolved) {
      tray.material_name = resolved;
      tray.present = true;
    }
  }

  const char* color = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "tray_color"));
  if (color) {
    const size_t digits = std::strspn(color, "0123456789ABCDEFabcdef");
    if ((digits == 6 || digits == 8) && !color[digits]) {
      const auto rgba = static_cast<uint32_t>(std::strtoul(color, nullptr, 16));
      tray.color_rgba = digits == 6 ? (rgba << 8) | 0xffU : rgba;
      tray.present = true;
    }
  }
  const int remain = ams_byte(item, "remain");
  if (remain >= 0 && remain <= 100) tray.remain_pct = remain;
}

void merge_unit(const cJSON* item, AmsUnitInfo& unit) {
  const int humidity = ams_byte(item, "humidity_raw");
  if (humidity >= 0 && humidity <= 100) {
    unit.humidity_pct = humidity;
  } else {
    // Older units report a humidity level from 1 to 5.
    constexpr int kHumidityPct[] = {10, 30, 48, 63, 85};
    const int level = ams_byte(item, "humidity");
    if (level >= 1 && level <= 5) unit.humidity_pct = kHumidityPct[level - 1];
  }

  const cJSON* temp = cJSON_GetObjectItemCaseSensitive(item, "temp");
  if (temp) {
    double value = cJSON_GetNumberValue(temp);
    if (const char* text = cJSON_GetStringValue(temp)) {
      char* end = nullptr;
      value = std::strtod(text, &end);
      if (end == text || *end) value = -1;
    }
    if (value >= 0 && value <= 100) unit.temperature_c = static_cast<float>(value);
  }

  const cJSON* trays = cJSON_GetObjectItemCaseSensitive(item, "tray");
  if (!cJSON_IsArray(trays)) return;
  int position = 0;
  const cJSON* tray = nullptr;
  cJSON_ArrayForEach(tray, trays) {
    const int slot = ams_byte(tray, "id", position++);
    if (slot < 0 || slot >= kMaxAmsTrays) continue;
    merge_filament(tray, unit.trays[slot]);
  }
}

}  // namespace

void apply_ams_report(const cJSON* root, const cJSON* print, int active_nozzle,
                      ReportState& state, std::shared_ptr<AmsSnapshot>& snapshot) {
  const cJSON* ams = cJSON_GetObjectItemCaseSensitive(print, "ams");
  const int sensor = ams_byte(print, "hw_switch_state");
  if (sensor >= 0) state.hw_switch_state = sensor;
  const int target = ams_byte(ams, "tray_tar");
  if (target >= 0) state.tray_tar = target;

  // V2 reports may contain only snow, or both snow and a stale legacy tray.
  const int previous = state.tray_now;
  const int snow = protocol_snow_tray(print, active_nozzle);
  const int active = snow >= 0 ? snow : ams_byte(ams, "tray_now");
  if (active >= 0) state.tray_now = active;

  const cJSON* units = cJSON_GetObjectItemCaseSensitive(ams, "ams");
  const cJSON* external = external_tray(print, ams);
  const bool full = cJSON_IsArray(units) && is_full_report(root, print);
  const bool unit_patch = cJSON_IsArray(units) && units->child;
  const bool external_patch = external && external->child &&
      (external->child->next || !cJSON_GetObjectItemCaseSensitive(external, "id"));
  const bool mask = cJSON_GetObjectItemCaseSensitive(ams, "ams_exist_bits") != nullptr;
  const bool update_existing = snapshot && (mask || previous != state.tray_now);
  if (!full && !unit_patch && !external_patch && !update_existing) return;

  // Keep the published snapshot immutable. A pushall replaces the physical
  // units directly, without copying 32 trays only to discard them.
  if (full || !snapshot) {
    auto next = std::make_shared<AmsSnapshot>();
    if (snapshot) next->external_spool = snapshot->external_spool;
    snapshot = std::move(next);
  } else if (snapshot.use_count() > 1) {
    snapshot = detached_ams(snapshot);
  }

  if (unit_patch) {
    int position = 0;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, units) {
      const int id = ams_byte(item, "id", position++);
      const int index = policy::ams_index(id);
      if (!cJSON_IsObject(item) || index < 0) continue;
      auto& unit = snapshot->units[index];
      unit.protocol_id = id;
      unit.present = true;
      merge_unit(item, unit);
    }
  }
  if (unit_patch || mask) apply_ams_presence(ams, *snapshot);
  if (external_patch) merge_filament(external, snapshot->external_spool);

  snapshot->external_spool.active = state.tray_now == 254;
  for (auto& unit : snapshot->units) {
    if (!unit.present) continue;
    for (int slot = 0; slot < kMaxAmsTrays; ++slot) {
      auto& tray = unit.trays[slot];
      tray.active = tray.present && state.tray_now == policy::tray_id(unit.protocol_id, slot);
    }
  }
}

}  // namespace printsphere
