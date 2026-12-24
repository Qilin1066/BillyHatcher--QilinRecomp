// A sampling profiler for development (profile.cpp).
#pragma once

#include <cstdint>

namespace billy {

// With BILLY_PROFILE=<file> set, sample the instruction address every
// millisecond of CPU time and write the counts to <file> every five seconds.
// Without it, nothing.
void start_profiler();

// The CPU time this thread has had so far, in the finest unit the system counts: CPU cycles on
// Windows (QueryThreadCycleTime), nanoseconds elsewhere (thread_cpu_unit says which). For timings
// that time taken by other programs on a busy machine doesn't move, as a clock's does.
uint64_t thread_cpu_ticks();
const char* thread_cpu_unit();

}  // namespace billy
