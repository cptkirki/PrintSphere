#pragma once

#include <mutex>
#include <optional>
#include <string_view>

#include "printsphere/printer_state.hpp"

namespace printsphere {

// Captured on press, before the next snapshot can change printer or job.
struct PrinterCommand {
  std::string serial, job_id, job_name;
  PrintCommand action = PrintCommand::kNone;
  std::optional<bool> light;

  static PrinterCommand capture(const PrinterSnapshot& view) {
    return {view.resolved_serial, view.job_id, view.job_name, PrintCommand::kNone, {}};
  }
  bool matches(std::string_view printer, std::string_view id, std::string_view name,
               PrintLifecycleState lifecycle) const {
    if (!policy::same_printer(serial, printer)) return false;
    if (light) return action == PrintCommand::kNone;
    if (!job_id.empty() && !id.empty()) {
      if (job_id != id) return false;
    } else if (job_name.empty() || name != job_name) {
      return false;
    }
    const bool running = lifecycle == PrintLifecycleState::kPrinting ||
                         lifecycle == PrintLifecycleState::kPreparing;
    const bool paused = lifecycle == PrintLifecycleState::kPaused;
    return (action == PrintCommand::kPause && running) ||
           (action == PrintCommand::kResume && paused) ||
           (action == PrintCommand::kStop && (running || paused));
  }
  // A new subscription alone does not confirm the prior job still exists.
  bool can_send(bool job_seen, bool core_received, uint64_t core_time, uint64_t now) const {
    return light.has_value() || (job_seen && core_received && core_time && now >= core_time &&
                                 now - core_time <= 90000);
  }
  bool matches(const PrinterSnapshot& view) const {
    return matches(view.resolved_serial, view.job_id, view.job_name, view.lifecycle);
  }
};

// One lock covers the queued payload, claim and acknowledgement. The worker
// reserves the sequence before publish, since a reply may arrive immediately.
class CommandTracker {
 public:
  struct Snapshot { bool busy; std::string detail; };

  bool queue(const PrinterCommand& request, uint64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire(now);
    if (busy() || request.serial.empty() ||
        (!request.light && request.action == PrintCommand::kNone)) return false;
    pending_ = request;
    started_ = now;
    detail_ = "Command queued";
    return true;
  }
  bool queued() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.has_value();
  }
  template<class Validate>
  std::optional<PrinterCommand> take(uint32_t sequence, uint64_t now, Validate valid) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire(now);
    if (!pending_ || !sequence) return {};
    if (!valid(*pending_)) {
      finish("Printer or job changed");
      return {};
    }
    auto result = std::move(pending_);
    pending_.reset();
    sequence_ = sequence;
    started_ = now;
    detail_ = "Waiting for printer acknowledgement";
    return result;
  }
  void result(uint32_t sequence, bool accepted) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sequence && sequence == sequence_)
      finish(accepted ? "Printer accepted command" : "Printer rejected command");
  }
  void published(uint32_t sequence, bool ok, bool needs_ack) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sequence_ != sequence) return;
    if (!ok) finish("Command could not be delivered");
    else if (!needs_ack) finish("");
  }
  void reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (busy()) finish("Connection changed, check printer");
  }
  Snapshot snapshot(uint64_t now) const {
    std::lock_guard<std::mutex> lock(mutex_);
    expire(now);
    return {busy(), now >= started_ && now - started_ >= 30000 ? "" : detail_};
  }
 private:
  bool busy() const { return pending_.has_value() || sequence_ != 0; }
  void finish(const char* detail) const {
    pending_.reset();
    sequence_ = 0;
    detail_ = detail;
  }
  void expire(uint64_t now) const {
    if (busy() && now >= started_ && now - started_ >= 15000)
      finish(pending_ ? "Command expired" : "No printer acknowledgement, check printer");
  }
  mutable std::mutex mutex_;
  mutable std::optional<PrinterCommand> pending_;
  mutable uint32_t sequence_ = 0;
  uint64_t started_ = 0;
  mutable const char* detail_ = "";
};

}  // namespace printsphere
