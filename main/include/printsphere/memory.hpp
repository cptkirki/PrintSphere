#pragma once

#include <cstdint>

namespace printsphere::memory {

// Call once before starting workers that use cJSON.
void initialize();
void log_heap(const char* tag, const char* phase);
void report_allocation_failure(uint64_t now_ms);

}  // namespace printsphere::memory
