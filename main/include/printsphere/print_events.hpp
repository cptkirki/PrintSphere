#pragma once

#include <optional>

#include "printsphere/audio_notifier.hpp"
#include "printsphere/printer_state.hpp"

namespace printsphere {

// Advance from the merged printer view in the application task. The LVGL
// timer consuming that view may already be paused when the print finishes.
class PrintEvents {
 public:
  using Event = AudioNotifier::Event;
  struct Changes {
    bool wake = false;
    std::optional<Event> sound;
  };

  Changes observe(const PrinterSnapshot& view, bool filament, bool wake_external) {
    using State = PrintLifecycleState;
    if (serial_ != view.resolved_serial) {
      *this = {};
      serial_ = view.resolved_serial;
    }
    const auto state = view.lifecycle;
    const bool online = view.local_connected || view.cloud_connected;
    const bool external = filament && view.tray_tar == 254;
    const bool changed_job = !id_.empty() && !view.job_id.empty()
        ? id_ != view.job_id
        : !name_.empty() && !view.job_name.empty() && name_ != view.job_name;
    if (changed_job) forget_job();

    Changes result;
    result.wake = (wake_external && external && !external_) ||
                  (primed_ && (active_ != view.print_active ||
                   (!view.ui_status.empty() && view.ui_status != status_)));
    if (primed_) {
      if ((state == State::kError && last_ != State::kError) ||
          (view.has_error && !error_) ||
          (view.print_error_code != 0 && code_ != view.print_error_code)) {
        result.sound = Event::kPrintError;
      } else if (state == State::kFinished && started_) {
        result.sound = Event::kPrintFinished;
      } else if (state == State::kPrinting && !started_) {
        result.sound = Event::kPrintStarted;
      } else if (state == State::kPaused && last_ == State::kPrinting) {
        result.sound = Event::kPrintPaused;
      } else if (filament && !filament_) {
        result.sound = Event::kFilamentChange;
      } else if (view.hms_codes.size() > hms_) {
        result.sound = Event::kHmsAlert;
      } else if (online && !online_ && seen_online_) {
        result.sound = Event::kReconnect;
      }
    }
    // A preparing stage, source handoff, or transport interruption is not
    // evidence of another job. Paused jobs have already started.
    if (state == State::kFinished || view.non_error_stop ||
        (online && state == State::kIdle && !view.print_active)) {
      forget_job();
    } else {
      if (state == State::kPrinting || state == State::kPaused) started_ = true;
      if (!view.job_id.empty()) id_ = view.job_id;
      if (!view.job_name.empty()) name_ = view.job_name;
    }
    if (state != State::kUnknown) last_ = state;
    if (!view.ui_status.empty()) status_ = view.ui_status;
    primed_ = true;
    active_ = view.print_active;
    online_ = online;
    seen_online_ |= online;
    error_ = view.has_error;
    code_ = view.print_error_code;
    hms_ = view.hms_codes.size();
    filament_ = filament;
    external_ = external;
    return result;
  }

 private:
  void forget_job() {
    started_ = false;
    id_.clear();
    name_.clear();
  }

  std::string serial_, id_, name_, status_;
  PrintLifecycleState last_ = PrintLifecycleState::kUnknown;
  bool primed_ = false, active_ = false, started_ = false, online_ = false, seen_online_ = false;
  bool error_ = false, filament_ = false, external_ = false;
  int code_ = 0;
  size_t hms_ = 0;
};

inline bool boot_display_healthy(int64_t now, int64_t frame, int64_t worker, bool standby) {
  return frame > 0 && worker > 0 && (standby || (worker <= now && now - worker <= 3000000));
}

}  // namespace printsphere
