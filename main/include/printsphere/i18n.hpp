#pragma once

#include <string>

namespace printsphere {

// Display-time translation of user-facing strings.
//
// Internal state tokens (ui_status, lifecycle labels, stage names) stay in
// English everywhere in the firmware logic; translation only happens right
// before text is written to an LVGL label. Lookup is an exact match on the
// English source string. Unknown strings (job names, HMS descriptions,
// printer names, ...) are returned unchanged.
//
// The active language is selected at build time via Kconfig
// (PrintSphere > UI language). English builds compile the lookup to a no-op.
const char* tr(const char* english);
std::string tr(const std::string& english);

// Returns true when a non-English UI language is compiled in.
bool i18n_active();

}  // namespace printsphere
