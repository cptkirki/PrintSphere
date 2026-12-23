#include "printsphere/error_lookup.hpp"

#include <cstdio>
#include <mutex>
#include <string_view>

#include "esp_log.h"

extern const char error_lookup_tsv_start[] asm("_binary_error_lookup_tsv_start");
extern const char error_lookup_tsv_end[] asm("_binary_error_lookup_tsv_end");

namespace printsphere {

namespace {

constexpr char kTag[] = "printsphere.lookup";

struct LookupCacheEntry {
  bool valid = false;
  ErrorLookupDomain domain = ErrorLookupDomain::kPrintError;
  uint64_t code = 0;
  PrinterModel model = PrinterModel::kUnknown;
  std::string text;
};

struct ParsedLookupLine {
  bool valid = false;
  char domain = '\0';
  std::string_view code;
  std::string_view models;
  std::string_view message;
};

std::mutex g_lookup_mutex;
LookupCacheEntry g_cache{};

char lookup_domain_marker(ErrorLookupDomain domain) {
  switch (domain) {
    case ErrorLookupDomain::kDeviceHms:
      return 'H';
    case ErrorLookupDomain::kPrintError:
    default:
      return 'E';
  }
}

std::string format_lookup_code(ErrorLookupDomain domain, uint64_t code) {
  char buffer[24] = {};
  switch (domain) {
    case ErrorLookupDomain::kDeviceHms:
      std::snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(code));
      break;
    case ErrorLookupDomain::kPrintError:
    default:
      std::snprintf(buffer, sizeof(buffer), "%08X", static_cast<unsigned int>(code));
      break;
  }
  return buffer;
}

std::string format_generic_print_error_detail(int print_error_code) {
  if (print_error_code != 0) {
    char error_buffer[32] = {};
    std::snprintf(error_buffer, sizeof(error_buffer), "%08X",
                  static_cast<unsigned int>(print_error_code));
    std::string detail = "Print error ";
    detail += std::string(error_buffer, 4);
    detail += "_";
    detail += std::string(error_buffer + 4, 4);
    return detail;
  }

  return {};
}

std::string format_generic_hms_detail(uint64_t hms_code) {
  if (hms_code == 0) {
    return {};
  }

  char error_buffer[32] = {};
  std::snprintf(error_buffer, sizeof(error_buffer), "%016llX",
                static_cast<unsigned long long>(hms_code));
  std::string detail = "HMS ";
  detail += std::string(error_buffer, 8);
  detail += "_";
  detail += std::string(error_buffer + 8, 8);
  return detail;
}

std::string format_generic_hms_count_detail(int hms_count) {
  if (hms_count <= 0) {
    return {};
  }
  return "HMS alerts: " + std::to_string(hms_count);
}

std::string resolve_primary_hms_detail(const std::vector<uint64_t>& hms_codes, int hms_count,
                                       PrinterModel model) {
  uint64_t first_displayable = 0;
  for (const uint64_t hms_code : hms_codes) {
    if (hms_code == 0 || is_hms_suppressed(hms_code)) {
      continue;
    }

    if (first_displayable == 0) {
      first_displayable = hms_code;
    }

    std::string detail = lookup_error_text(ErrorLookupDomain::kDeviceHms, hms_code, model);
    if (!detail.empty()) {
      return detail;
    }
  }

  if (first_displayable != 0) {
    return format_generic_hms_detail(first_displayable);
  }

  return format_generic_hms_count_detail(hms_count);
}

std::string_view lookup_data() {
  std::string_view data(error_lookup_tsv_start, error_lookup_tsv_end - error_lookup_tsv_start);
  // EMBED_TXTFILES appends a NUL. Some earlier exports also have a UTF-8 BOM.
  constexpr std::string_view bom = "\xEF\xBB\xBF";
  if (data.substr(0, bom.size()) == bom) data.remove_prefix(bom.size());
  if (!data.empty() && data.back() == '\0') data.remove_suffix(1);
  return data;
}

ParsedLookupLine parse_lookup_line(std::string_view line) {
  ParsedLookupLine parsed{};
  if (line.empty() || line[0] == '#') {
    return parsed;
  }

  if (line[0] != 'E' && line[0] != 'H') return parsed;
  const size_t code_size = line[0] == 'E' ? 8 : 16;
  const size_t tab2 = 2 + code_size;
  if (line.size() <= tab2 || line[1] != '\t' || line[tab2] != '\t') return parsed;
  const auto tab3 = line.find('\t', tab2 + 1);
  if (tab3 == std::string_view::npos || tab3 + 1 == line.size()) return parsed;

  parsed.valid = true;
  parsed.domain = line[0];
  parsed.code = line.substr(2, code_size);
  parsed.models = line.substr(tab2 + 1, tab3 - tab2 - 1);
  parsed.message = line.substr(tab3 + 1);
  return parsed;
}

ParsedLookupLine next_lookup_entry(std::string_view& data) {
  while (!data.empty()) {
    const auto newline = data.find('\n');
    auto line = data.substr(0, newline);
    data.remove_prefix(line.size() + (newline != std::string_view::npos));
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    auto entry = parse_lookup_line(line);
    if (entry.valid) return entry;
  }
  return {};
}

bool model_list_matches(std::string_view models, std::string_view model_token) {
  if (models.empty() || models == "-" || model_token.empty() || model_token == "UNKNOWN") {
    return false;
  }

  size_t cursor = 0;
  while (cursor < models.size()) {
    const size_t comma = models.find(',', cursor);
    const size_t end = (comma == std::string_view::npos) ? models.size() : comma;
    const std::string_view token = models.substr(cursor, end - cursor);
    if (token == model_token) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    cursor = comma + 1;
  }
  return false;
}

std::string lookup_error_text_uncached(ErrorLookupDomain domain, uint64_t code, PrinterModel model) {
  const char target_domain = lookup_domain_marker(domain);
  const std::string target_code = format_lookup_code(domain, code);
  const std::string_view model_token = to_string(model);

  std::string_view default_message;
  std::string_view fallback_message;
  auto data = lookup_data();
  while (!data.empty()) {
    const auto entry = next_lookup_entry(data);
    if (!entry.valid) break;
    if (entry.domain < target_domain) {
      continue;
    }
    if (entry.domain > target_domain) {
      break;
    }

    const int cmp = entry.code.compare(target_code);
    if (cmp < 0) {
      continue;
    }
    if (cmp > 0) {
      break;
    }

    if (fallback_message.empty()) {
      fallback_message = entry.message;
    }
    if (entry.models.empty() || entry.models == "-") {
      if (default_message.empty()) {
        default_message = entry.message;
      }
      continue;
    }
    if (model_list_matches(entry.models, model_token)) {
      return std::string(entry.message);
    }
  }

  return std::string(default_message.empty() ? fallback_message : default_message);
}

}  // namespace

bool initialize_error_lookup_storage() {
  std::lock_guard<std::mutex> lock(g_lookup_mutex);
  auto data = lookup_data();
  const bool ready = next_lookup_entry(data).valid;
  if (ready) {
    ESP_LOGI(kTag, "Embedded error lookup ready (%u bytes)",
             static_cast<unsigned int>(error_lookup_tsv_end - error_lookup_tsv_start));
  }
  return ready;
}

std::string lookup_error_text(ErrorLookupDomain domain, uint64_t code, PrinterModel model) {
  if (code == 0 || (domain != ErrorLookupDomain::kDeviceHms &&
      (domain != ErrorLookupDomain::kPrintError || code > UINT32_MAX))) {
    return {};
  }

  std::lock_guard<std::mutex> lock(g_lookup_mutex);
  if (g_cache.valid && g_cache.domain == domain && g_cache.code == code && g_cache.model == model) {
    return g_cache.text;
  }

  std::string result = lookup_error_text_uncached(domain, code, model);
  g_cache.valid = true;
  g_cache.domain = domain;
  g_cache.code = code;
  g_cache.model = model;
  g_cache.text = result;
  return result;
}

std::string format_resolved_error_detail(int print_error_code,
                                         const std::vector<uint64_t>& hms_codes, int hms_count,
                                         PrinterModel model) {
  if (print_error_code != 0) {
    std::string detail = lookup_error_text(ErrorLookupDomain::kPrintError,
                                           static_cast<uint32_t>(print_error_code), model);
    if (!detail.empty()) {
      return detail;
    }
    return format_generic_print_error_detail(print_error_code);
  }

  return resolve_primary_hms_detail(hms_codes, hms_count, model);
}

}  // namespace printsphere
