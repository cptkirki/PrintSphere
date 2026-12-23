#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "esp_err.h"

namespace printsphere {

enum class SourceMode : uint8_t {
  kCloudOnly,
  kLocalOnly,
  kHybrid,
};

enum class CloudRegion : uint8_t {
  kUS,
  kEU,
  kCN,
};

enum class DisplayRotation : uint8_t {
  k0,
  k90,
  k180,
  k270,
};

const char* to_string(SourceMode mode);
SourceMode parse_source_mode(const std::string& value);
const char* to_string(CloudRegion region);
CloudRegion parse_cloud_region(const std::string& value);
const char* to_string(DisplayRotation rotation);
DisplayRotation parse_display_rotation(const std::string& value);

struct WifiCredentials {
  std::string ssid;
  std::string password;

  bool is_configured() const { return !ssid.empty(); }
};

struct BambuCloudCredentials {
  std::string email;
  std::string password;
  CloudRegion region = CloudRegion::kEU;

  bool has_identity() const { return !email.empty(); }
  bool can_password_login() const { return has_identity() && !password.empty(); }
  bool is_configured() const { return can_password_login(); }
};

struct PrinterConnection {
  std::string host;
  std::string serial;
  std::string access_code;
  std::string mqtt_username = "bblp";
  uint16_t mqtt_port = 8883;

  bool is_ready() const {
    return !host.empty() && !serial.empty() && !access_code.empty();
  }
};

struct PrinterProfile {
  uint8_t index = 0;
  std::string serial;
  std::string host;
  std::string access_code;
  std::string display_name;
  std::string model;
  bool cloud_bound = false;
  // Automatically discovered values can follow DHCP/code changes. Explicit
  // local overrides remain authoritative, including after a reboot.
  bool host_from_cloud = false;
  bool access_code_from_cloud = false;
  bool lan_disabled = false;
  bool has_local_config() const { return !lan_disabled && !host.empty() && !access_code.empty(); }
  PrinterConnection to_connection() const {
    PrinterConnection c;
    c.serial = serial;
    if (!lan_disabled) {
      c.host = host;
      c.access_code = access_code;
    }
    return c;
  }
};

static constexpr uint8_t kMaxPrinterProfiles = 16;

struct BatteryDisplayPolicy {
  bool dim_enabled = true;
  int dim_brightness_percent = 0;
  bool screen_off_enabled = true;
  uint32_t dim_timeout_idle_s = 20;
  uint32_t dim_timeout_active_s = 30;
  uint32_t off_timeout_idle_s = 60;
  uint32_t off_timeout_active_s = 120;
  // Also apply dim/off timeouts when running on USB power without a battery.
  bool usb_power_save_enabled = false;
};

struct ArcColorScheme {
  uint32_t printing = 0x00FF00;
  uint32_t done = 0x00FFFF;
  uint32_t error = 0xFF3333;
  uint32_t idle = 0x666666;
  uint32_t preheat = 0xFFA500;
  uint32_t clean = 0xFFFFFF;
  uint32_t level = 0xFFA500;
  uint32_t cool = 0x3399FF;
  uint32_t idle_active = 0x00FF00;
  uint32_t filament = 0xFFD54F;
  uint32_t setup = 0xF0A64B;
  uint32_t offline = 0xFFFFFF;
  uint32_t unknown = 0x888888;
};

class ConfigStore {
 public:
  esp_err_t initialize();

  std::string load_device_name() const;
  WifiCredentials load_wifi_credentials() const;
  BambuCloudCredentials load_cloud_credentials() const;
  std::string load_cloud_access_token() const;
  SourceMode load_source_mode() const;
  DisplayRotation load_display_rotation() const;
  bool load_portal_lock_enabled() const;
  bool load_filament_wake_enabled() const;
  bool load_filament_anim_enabled() const;
  bool load_audio_enabled() const;
  int load_audio_volume_percent() const;
  ArcColorScheme load_arc_color_scheme() const;
  BatteryDisplayPolicy load_battery_display_policy() const;
  // IANA timezone name (e.g. "Europe/Berlin"). Empty when never configured;
  // callers should fall back to a sensible default (handled in time_sync).
  std::string load_timezone_iana() const;

  esp_err_t save_wifi_credentials(const WifiCredentials& credentials) const;
  esp_err_t save_cloud_credentials(const BambuCloudCredentials& credentials) const;
  esp_err_t save_cloud_access_token(const std::string& token, int64_t expires_at = 0,
                                   const BambuCloudCredentials* owner = nullptr) const;
  int64_t load_cloud_token_expiry() const;
  bool load_portal_provisioned() const;
  esp_err_t mark_portal_provisioned() const;
  esp_err_t clear_cloud_access_token(const BambuCloudCredentials* owner = nullptr) const;
  esp_err_t save_source_mode(SourceMode mode) const;
  esp_err_t save_display_rotation(DisplayRotation rotation) const;
  esp_err_t save_portal_lock_enabled(bool enabled) const;
  esp_err_t save_filament_wake_enabled(bool enabled) const;
  esp_err_t save_filament_anim_enabled(bool enabled) const;
  esp_err_t save_audio_enabled(bool enabled) const;
  esp_err_t save_audio_volume_percent(int volume) const;
  esp_err_t save_timezone_iana(const std::string& iana_name) const;
  std::vector<PrinterProfile> load_printer_profiles(uint8_t* active_index = nullptr) const;
  // A serial is stable across concurrent discovery and profile compaction.
  esp_err_t save_printer_profile(const PrinterProfile& edits, bool activate = false,
                                 uint8_t* result_index = nullptr) const;
  esp_err_t set_lan_discovery(uint8_t index, bool enabled) const;
  esp_err_t sync_cloud_printer_profiles(const std::vector<PrinterProfile>& discovered,
                                        const BambuCloudCredentials& owner) const;
  esp_err_t delete_printer_profile(uint8_t index) const;
  uint8_t load_active_printer_index() const;
  esp_err_t save_active_printer_index(uint8_t index) const;
  PrinterProfile load_active_printer_profile() const;
  uint8_t load_printer_profile_count() const;

  esp_err_t save_arc_color_scheme(const ArcColorScheme& colors) const;
  esp_err_t save_battery_display_policy(const BatteryDisplayPolicy& policy) const;

  // Per-event sound settings (event_index matches AudioNotifier::Event order).
  // Default enable: first 5 events on (Print Started/Finished/Error/HMS/Paused);
  // Filament Change (5) and Reconnect (6) default off, Click (7) on.
  bool load_audio_event_enabled(uint8_t event_index) const;
  esp_err_t save_audio_event_enabled(uint8_t event_index, bool enabled) const;
  // Raw PCM bytes (16 kHz 16-bit mono int16_t samples). Stored on LittleFS.
  bool has_audio_event_pcm(uint8_t event_index) const;
  std::vector<uint8_t> load_audio_event_pcm(uint8_t event_index) const;
  esp_err_t save_audio_event_pcm(uint8_t event_index, const uint8_t* data, size_t len) const;
  esp_err_t clear_audio_event_pcm(uint8_t event_index) const;
  // Short display name for the uploaded WAV (max 7 chars, no extension).
  std::string load_audio_event_filename(uint8_t event_index) const;
  esp_err_t save_audio_event_filename(uint8_t event_index, const std::string& name) const;

 private:
  mutable std::recursive_mutex configuration_mutex_{};
  mutable int cached_source_mode_=-1;
  esp_err_t save_string(const char* key, const std::string& value) const;
  std::string load_string(const char* key) const;
  esp_err_t read_string(const char* key, std::string& value) const;
  esp_err_t migrate_legacy_printer_profile();
  struct ProfileSet {
    std::vector<PrinterProfile> profiles;
    std::vector<std::string> excluded_serials;
    uint8_t active = 0;
  };
  esp_err_t load_profiles_record(ProfileSet& record) const;
  esp_err_t save_profiles_record(const ProfileSet& record) const;
};

}  // namespace printsphere
