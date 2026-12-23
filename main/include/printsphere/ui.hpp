#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "lvgl.h"
#include "esp_err.h"
#include "printsphere/config_store.hpp"
#include "printsphere/command_tracker.hpp"
#include "printsphere/display_power.hpp"
#include "printsphere/latest_mailbox.hpp"
#include "printsphere/pager_motion.hpp"
#include "printsphere/ui_performance.hpp"
#include "printsphere/printer_state.hpp"

namespace printsphere {

class Ui {
 public:
  // Page layout (left → right):
  //   0:                            printer-selector
  //   1 .. kMaxAmsUnits:            AMS unit pages (only present units enabled)
  //   kPageIdxMain:                 main dashboard
  //   kPageIdxPreview:              print preview
  //   kPageIdxCamera:               camera feed
  static constexpr int kPageIdxPrinterSelect = 0;
  static constexpr int kPageIdxAmsFirst = 1;
  static constexpr int kPageIdxAmsLast = kPageIdxAmsFirst + kMaxAmsUnits - 1;
  static constexpr int kPageIdxMain = kPageIdxAmsLast + 1;
  static constexpr int kPageIdxPreview = kPageIdxMain + 1;
  static constexpr int kPageIdxCamera = kPageIdxMain + 2;
  static constexpr int kPageIdxLast = kPageIdxCamera;

  void set_display_rotation(DisplayRotation rotation);
  esp_err_t initialize();
  void set_arc_color_scheme(const ArcColorScheme& colors);
  void apply_snapshot(PrinterSnapshot snapshot);
  int visible_page() const { return active_page_snapshot_.load(); }
  static constexpr int kTransitionSample = kPageIdxLast + 1;
  // Single writer (Application). Keep one sampled low-water mark per page,
  // with transitions separate so a swipe is not attributed to either page.
  void record_internal_free(uint32_t bytes) {
    const int page = is_page_transition_active() ? kTransitionSample : visible_page();
    if (page < 0 || page > kTransitionSample) return;
    auto& low = free_by_page_[page];
    const uint32_t previous = low.load(std::memory_order_relaxed);
    if (!previous || bytes + 1 < previous) low.store(bytes + 1, std::memory_order_relaxed);
  }
  int32_t sampled_free_min(int page) const {
    return static_cast<int32_t>(free_by_page_[page].load(std::memory_order_relaxed)) - 1;
  }
  // keep_awake: hard wake-lock (provisioning / camera page / page transition) —
  //             blocks both dimming and screen-off.
  // print_active: selects the "during print" timeouts instead of the idle
  //               timeouts; dimming/screen-off stay allowed per policy.
  void update_power_save(bool on_battery, bool keep_awake, bool print_active);
  void set_battery_display_policy(const BatteryDisplayPolicy& policy);
  bool is_low_power_mode_active() const;
  ScreenPowerMode screen_power_mode() const { return screen_power_mode_; }
  bool is_config_page_active() const {
    return !page_scrolling_snapshot_.load(std::memory_order_relaxed) &&
           active_page_snapshot_.load(std::memory_order_relaxed) == kPageIdxPrinterSelect;
  }
  bool is_page2_active() const {
    return !page_scrolling_snapshot_.load(std::memory_order_relaxed) &&
           active_page_snapshot_.load(std::memory_order_relaxed) == kPageIdxPreview;
  }
  bool is_camera_page_active() const {
    return !page_scrolling_snapshot_.load(std::memory_order_relaxed) &&
           active_page_snapshot_.load(std::memory_order_relaxed) == kPageIdxCamera;
  }
  bool is_camera_page_visible() const {
    return active_page_snapshot_.load(std::memory_order_relaxed) == kPageIdxCamera;
  }
  bool is_page_transition_active() const {
    return page_scrolling_snapshot_.load(std::memory_order_relaxed);
  }
  void set_portal_access_state(bool lock_enabled, bool request_authorized, bool session_active,
                               bool pin_active, const std::string& pin_code,
                               uint32_t pin_remaining_s, uint32_t session_remaining_s);
  bool consume_camera_refresh_request();
  std::optional<PrinterCommand> consume_command();
  bool has_command() const { return command_waiting_.load(); }
  bool consume_click() { return click_.exchange(false); }
  bool has_click() const { return click_.load(); }
  bool consume_portal_unlock_request();

  struct PrinterCardInfo {
    uint8_t index = 0;
    std::string serial;
    std::string name;
    std::string model;
    std::string host;
    bool active = false;
    bool connected = false;
  };
  void update_printer_cards(const std::vector<PrinterCardInfo>& cards);
  int consume_printer_switch_request();
  bool has_printer_switch_request() const { return pending_printer_switch_.load() >= 0; }
  void request_wake_display();
  bool has_wake_display_request() const { return wake_display_requested_.load(); }
  bool has_snapshot_refresh_request() const { return snapshot_refresh_requested_.load(); }
  void acknowledge_snapshot_refresh() { snapshot_refresh_requested_.store(false); }
  bool has_pending_snapshot() const { return static_cast<bool>(snapshot_mailbox_.peek()); }
  std::shared_ptr<const UiPerformanceSnapshot> performance_snapshot() const { return performance_mailbox_.peek(); }
  UiWorkPhase work_phase() const { return work_phase_.load(); }
  int64_t work_phase_since_us() const { return work_phase_since_us_.load(); }
  int64_t power_io_since_us() const { return power_io_since_us_.load(); }
  int64_t last_worker_us() const { return last_worker_us_.load(); }
  bool standby_confirmed() const {
    return screen_power_mode_ == ScreenPowerMode::kOff && display_worker_paused_;
  }
  int64_t last_frame_us() const;
  const char* display_output_phase() const;
  int64_t display_output_since_us() const;

 private:
  esp_err_t build_dashboard();
  void process_updates_locked();
  void apply_printer_cards_locked(const std::vector<PrinterCardInfo>& cards);
  static void update_timer_cb(lv_timer_t* timer);
  static void performance_event_cb(lv_event_t* event);
  void set_work_phase(UiWorkPhase phase);
  void publish_performance_locked(int64_t now_us);
  void apply_ring_visual_locked(const PrinterSnapshot& snapshot);
  void apply_snapshot_locked(const PrinterSnapshot& snapshot,
                             std::shared_ptr<std::vector<uint8_t>> pre_decoded_raw = nullptr,
                             const lv_image_dsc_t* pre_decoded_dsc = nullptr);
  bool ensure_preview_image_loaded_locked(
      bool force_reload,
      std::shared_ptr<std::vector<uint8_t>> pre_decoded_raw = nullptr,
      const lv_image_dsc_t* pre_decoded_dsc = nullptr);
  void release_preview_image_locked();
  void set_camera_frame_locked(const CameraFramePtr& frame);
  void apply_page_visibility();
  void update_page_availability_locked(const PrinterSnapshot& snapshot);
  void note_activity(bool wake_display);
  bool apply_brightness_policy(ScreenPowerMode mode);
  void set_pager_scroll_locked(bool locked);
  void set_active_page(int page);
  void settle_pager(int page);
  void publish_page_state_snapshot();
  int clamp_enabled_page(int page) const;
  int next_enabled_page(int page, int direction) const;
  int nearest_enabled_page_for_scroll() const;
  bool page_enabled(int page) const;
  lv_obj_t* page_object(int page) const;
  void handle_pager_event(lv_event_t* event);
  void handle_screen_event(lv_event_t* event);
  void handle_logo_event(lv_event_t* event);
  void update_portal_access_visuals_locked();
  void compute_portal_texts_locked();
  void set_brightness_percent(int brightness_percent);
  void stop_ring_animations_locked();
  // Build a single AMS-unit page (widgets attached to ams_pages_[unit_idx]).
  // unit_idx 0 also receives the external-spool widgets.
  void build_ams_page(int unit_idx);
  // Apply AMS rendering for a single unit. Called once per visible unit.
  void render_ams_unit(int unit_idx, const PrinterSnapshot& snapshot,
                      bool show_unit_label);
  // Compute per-tray HMS error flags from snapshot.hms_codes.
  // Sets ams_tray_error_[unit][slot] for AMS-class HMS codes.
  void compute_ams_tray_errors(const PrinterSnapshot& snapshot);
  static void ams_error_pulse_timer_cb(lv_timer_t* timer);
  void apply_ams_error_pulse_locked();
  static void pulse_anim_exec_cb(void* var, int32_t scale);
  static void pager_event_cb(lv_event_t* event);
  static void screen_event_cb(lv_event_t* event);
  static void logo_event_cb(lv_event_t* event);
  static void pause_button_event_cb(lv_event_t* event);
  static void stop_button_event_cb(lv_event_t* event);
  void handle_pause_button_event(lv_event_t* event);
  void handle_stop_button_event(lv_event_t* event);
  void update_print_buttons_locked(const PrinterSnapshot& snapshot);
  static void remaining_row_event_cb(lv_event_t* event);
  void handle_remaining_row_click();

  std::atomic<bool> initialized_{false};
  lv_display_t* display_ = nullptr;
  lv_obj_t* screen_ = nullptr;
  lv_obj_t* pager_ = nullptr;
  lv_obj_t* fixed_overlay_ = nullptr;
  lv_obj_t* page0_ = nullptr;
  lv_obj_t* page0_title_ = nullptr;
  lv_obj_t* page0_card_list_ = nullptr;
  lv_obj_t* page0_empty_note_ = nullptr;

  struct PrinterCardWidgets {
    lv_obj_t* card = nullptr;
    lv_obj_t* name_label = nullptr;
    lv_obj_t* model_label = nullptr;
    lv_obj_t* host_label = nullptr;
    lv_obj_t* status_dot = nullptr;
    uint8_t profile_index = 0;
    std::string serial;
  };
  std::vector<PrinterCardWidgets> page0_cards_;
  std::vector<PrinterCardInfo>    last_printer_cards_;  // change-detection cache
  std::atomic<int> pending_printer_switch_{-1};

  void rebuild_printer_cards_locked(const std::vector<PrinterCardInfo>& cards);
  void update_pager_overlay();
  static void printer_card_click_cb(lv_event_t* event);

  // --- AMS pages (page indices 1..kMaxAmsUnits) ---
  // One page per AMS unit. ams_pages_[0] additionally hosts the external-spool
  // widgets (which dynamically shrink the AMS visualization). Pages 1..3 do not
  // host the external spool.
  lv_obj_t* ams_pages_[kMaxAmsUnits] = {};
  lv_obj_t* ams_unit_label_[kMaxAmsUnits] = {};   // "AMS 1/2/3/4" header (only when count>1)
  lv_obj_t* ams_tray_row_[kMaxAmsUnits] = {};
  lv_obj_t* ams_tray_col_[kMaxAmsUnits][kMaxAmsTrays] = {};
  lv_obj_t* ams_tray_rect_[kMaxAmsUnits][kMaxAmsTrays] = {};
  lv_obj_t* ams_tray_fill_[kMaxAmsUnits][kMaxAmsTrays] = {};   // dark overlay for empty portion
  lv_obj_t* ams_tray_pct_[kMaxAmsUnits][kMaxAmsTrays] = {};    // percentage label inside rect
  lv_obj_t* ams_tray_type_[kMaxAmsUnits][kMaxAmsTrays] = {};
  lv_obj_t* ams_tray_arrow_[kMaxAmsUnits][kMaxAmsTrays] = {};  // triangle indicator below pill
  lv_obj_t* ams_shelf_[kMaxAmsUnits] = {};                     // gray shelf behind upper pills
  lv_obj_t* ams_base_[kMaxAmsUnits] = {};                      // dark base behind lower pills
  lv_obj_t* ams_humidity_drop_[kMaxAmsUnits] = {};
  lv_obj_t* ams_humidity_label_[kMaxAmsUnits] = {};
  lv_obj_t* ams_temp_label_[kMaxAmsUnits] = {};
  lv_obj_t* ams_note_[kMaxAmsUnits] = {};
  // Per-tray HMS/Error indicator state (true → pill gets diamond overlay,
  // arrow shows pulsating red triangle).
  bool ams_tray_error_[kMaxAmsUnits][kMaxAmsTrays] = {};
  // External spool widgets (only on ams_pages_[0]).
  lv_obj_t* ams_ext_col_ = nullptr;
  lv_obj_t* ams_ext_rect_ = nullptr;
  lv_obj_t* ams_ext_type_ = nullptr;
  lv_obj_t* ams_ext_mat_ = nullptr;
  lv_obj_t* ams_ext_arrow_ = nullptr;
  bool ams_ext_spool_shown_ = false;
  // Per-page availability (true if this AMS unit is present on the printer).
  bool ams_unit_present_[kMaxAmsUnits] = {};
  // Pulse animation state for error indicators (single shared timer).
  lv_timer_t* ams_error_pulse_timer_ = nullptr;
  uint32_t ams_error_pulse_phase_ = 0;

  lv_obj_t* page1_ = nullptr;
  lv_obj_t* page2_ = nullptr;
  lv_obj_t* page3_ = nullptr;
  lv_obj_t* status_arc_ = nullptr;
  lv_obj_t* progress_label_ = nullptr;
  lv_obj_t* battery_icon_label_ = nullptr;
  lv_obj_t* battery_pct_label_ = nullptr;
  lv_obj_t* badge_slot_ = nullptr;
  lv_obj_t* logo_badge_ = nullptr;
  lv_obj_t* logo_image_ = nullptr;
  lv_obj_t* status_label_ = nullptr;
  lv_obj_t* detail_label_ = nullptr;
  lv_obj_t* layer_label_ = nullptr;
  lv_obj_t* layer_row_ = nullptr;
  lv_obj_t* filament_icon_label_ = nullptr;
  lv_obj_t* filament_value_label_ = nullptr;
  lv_obj_t* nozzle_prefix_label_ = nullptr;
  lv_obj_t* nozzle_value_label_ = nullptr;
  lv_obj_t* nozzle_aux_label_ = nullptr;
  lv_obj_t* bed_prefix_label_ = nullptr;
  lv_obj_t* bed_value_label_ = nullptr;
  lv_obj_t* bed_aux_label_ = nullptr;
  lv_obj_t* remaining_prefix_label_ = nullptr;
  lv_obj_t* remaining_label_ = nullptr;
  lv_obj_t* remaining_row_ = nullptr;
  lv_obj_t* brightness_overlay_ = nullptr;
  lv_obj_t* page2_shell_ = nullptr;
  lv_obj_t* page2_image_ = nullptr;
  lv_obj_t* page2_note_ = nullptr;
  lv_obj_t* page2_subnote_ = nullptr;
  // Print-control buttons on the preview page. Visible while a job is in
  // Printing/Paused/Preparing state. The pause button toggles between
  // pause/resume based on lifecycle. The stop button requires LV_EVENT_LONG_PRESSED
  // (~1.5s hold) so a stray tap can't kill a print.
  lv_obj_t* page2_pause_button_ = nullptr;
  lv_obj_t* page2_pause_button_label_ = nullptr;
  lv_obj_t* page2_stop_button_ = nullptr;
  lv_obj_t* page2_stop_button_label_ = nullptr;
  int last_buttons_pending_ = -1;
  lv_obj_t* page3_image_ = nullptr;
  lv_obj_t* page3_note_ = nullptr;
  lv_obj_t* page3_subnote_ = nullptr;
  lv_obj_t* portal_hint_label_ = nullptr;
  lv_obj_t* portal_overlay_card_ = nullptr;
  lv_obj_t* portal_overlay_title_ = nullptr;
  lv_obj_t* portal_overlay_value_ = nullptr;
  lv_obj_t* portal_overlay_detail_ = nullptr;
  lv_timer_t* ring_anim_timer_ = nullptr;  // unused, ambient sweep timer removed
  std::atomic<int> user_brightness_percent_{80};
  int applied_brightness_percent_ = -1;
  bool gesture_active_ = false;
  bool overlay_visible_ = false;
  bool scrolling_ = false;
  bool detail_visible_ = true;
  bool show_logo_ = false;
  bool accent_initialized_ = false;
  bool preview_page_available_ = true;
  bool preview_image_visible_ = false;
  bool preview_text_image_mode_ = false;
  bool camera_page_available_ = true;
  bool nozzle_aux_visible_ = false;
  bool bed_aux_visible_ = false;
  bool ring_animation_active_ = false;
  bool swipe_switched_ = false;
  bool pager_scroll_locked_ = false;
  // Toggled by tapping the remaining-time row on page1: when true the row
  // shows the predicted finish wall-clock time instead of the remaining
  // duration. The clock-icon prefix is hidden in ETA mode to make room.
  bool show_eta_ = false;
  uint8_t active_ring_anim_kind_ = 0;
  uint32_t pulse_base_hex_ = 0;
  lv_coord_t gesture_start_x_ = 0;
  lv_coord_t gesture_start_y_ = 0;
  int gesture_start_brightness_ = 80;
  int active_page_ = 0;
  PagerMotion pager_motion_{};
  bool dragging_pager_ = false;
  int scroll_origin_page_ = 0;
  std::atomic<int> active_page_snapshot_{0};
  std::atomic<bool> page_scrolling_snapshot_{false};
  int last_overlay_opacity_ = -1;
  ArcColorScheme arc_colors_{};
  uint32_t last_accent_hex_ = 0;
  uint32_t last_ring_main_hex_ = UINT32_MAX;
  uint32_t last_ring_indicator_hex_ = UINT32_MAX;
  uint32_t last_ring_text_hex_ = UINT32_MAX;
  uint32_t last_rendered_ams_signature_ = UINT32_MAX;
  std::atomic<uint32_t> last_activity_tick_ms_{0};
  std::atomic<ScreenPowerMode> screen_power_mode_{ScreenPowerMode::kAwake};
  std::atomic<bool> wake_display_requested_{false};
  bool display_worker_paused_ = false; // application task owns transitions
  std::string last_diag_status_;
  std::string last_diag_detail_;
  std::string last_diag_stage_;
  lv_image_dsc_t preview_image_dsc_{};
  std::shared_ptr<std::vector<uint8_t>> last_preview_blob_{};
  std::shared_ptr<std::vector<uint8_t>> last_preview_raw_{};
  struct CameraSlot {
    CameraFramePtr frame;
    lv_image_dsc_t image{};
  };
  CameraSlot camera_slots_[2]{};
  uint8_t active_camera_slot_ = 0;
  bool logo_clickable_ = false;
  bool logo_recolor_enabled_ = false;
  uint32_t logo_recolor_hex_ = 0;
  bool portal_lock_enabled_ = true;
  bool portal_request_authorized_ = false;
  bool portal_session_active_ = false;
  bool portal_pin_active_ = false;
  uint64_t portal_hint_boot_ms_ = 0;
  uint32_t portal_pin_remaining_s_ = 0;
  uint32_t portal_session_remaining_s_ = 0;
  std::string portal_pin_code_;
  std::string portal_hint_text_;
  std::string portal_overlay_title_text_;
  std::string portal_overlay_value_text_;
  std::string portal_overlay_detail_text_;
  mutable std::mutex camera_refresh_mutex_{};
  bool camera_refresh_requested_ = false;
  void submit_command(PrintCommand action, std::optional<bool> light = {});
  std::mutex command_mutex_;
  PrinterCommand pressed_{};
  std::optional<PrinterCommand> command_;
  std::atomic<bool> command_waiting_{false}, click_{false};
  std::atomic<int64_t> last_worker_us_{0};
  std::array<std::atomic<uint32_t>, kTransitionSample + 1> free_by_page_{};
  std::atomic<bool> portal_unlock_requested_{false};
  struct PreparedSnapshot {
    PrinterSnapshot snapshot;
    std::shared_ptr<std::vector<uint8_t>> preview_raw;
    lv_image_dsc_t preview_dsc{};
  };
  struct PortalInput {
    bool lock_enabled, authorized, session_active, pin_active;
    std::string pin;
    uint32_t pin_remaining_s, session_remaining_s;
  };
  LatestMailbox<PreparedSnapshot> snapshot_mailbox_;
  LatestMailbox<PortalInput> portal_mailbox_;
  LatestMailbox<std::vector<PrinterCardInfo>> cards_mailbox_;
  LatestMailbox<ArcColorScheme> colors_mailbox_;
  // Only apply_snapshot(), on the application task, touches this decode cache.
  std::shared_ptr<std::vector<uint8_t>> prepared_preview_source_, prepared_preview_raw_;
  lv_image_dsc_t prepared_preview_dsc_{};
  int64_t preview_decode_retry_us_ = 0;
  bool render_refresh_pending_ = false; // LVGL task only
  std::atomic<bool> snapshot_refresh_requested_{false};
  lv_timer_t* update_timer_ = nullptr;
  LatestMailbox<UiPerformanceSnapshot> performance_mailbox_;
  UiTimingAccumulator render_timing_, flush_timing_, flush_wait_timing_, update_timing_, scroll_timing_;
  UiTimingAccumulator drag_interval_, snap_interval_;
  int64_t last_scroll_frame_us_ = 0;
  bool scroll_frame_pending_ = false;
  int64_t performance_window_us_ = 0, render_started_us_ = 0, flush_started_us_ = 0, flush_wait_started_us_ = 0;
  bool render_was_scrolling_ = false;
  std::atomic<UiWorkPhase> work_phase_{UiWorkPhase::kIdle};
  std::atomic<int64_t> work_phase_since_us_{0}, last_frame_us_{0};
  std::atomic<int64_t> power_io_since_us_{0};
  // LVGL keeps the immutable message until the next handoff. No second
  // copy of the snapshot's strings or HMS list is needed on the worker.
  std::shared_ptr<const PreparedSnapshot> displayed_ = std::make_shared<PreparedSnapshot>();
  const PrinterSnapshot& displayed() const { return displayed_->snapshot; }
  DisplayRotation display_rotation_ = DisplayRotation::k0;
  BatteryDisplayPolicy battery_display_policy_{};
};

}  // namespace printsphere
