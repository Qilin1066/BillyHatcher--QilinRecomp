// A processor's rest inside a short spin, for the last microseconds before a time or an answer that is all
// but there. Not std::this_thread::yield: that offers the core to any thread that is ready, one of lower
// priority too, and on a computer busy with other programs it comes back a few milliseconds later
// (measured on Windows with every core taken: half a millisecond yielded away before a deadline made 2 to
// 7% of the deadlines more than a millisecond late, resting so 0.1%).
#pragma once

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif

namespace qilin::rt {

inline void cpu_pause() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(_M_ARM64)
    __yield();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

}  // namespace qilin::rt
