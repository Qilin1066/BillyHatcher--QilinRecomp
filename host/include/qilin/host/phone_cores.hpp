// Which cores of a phone the background work keeps to (pipeline compiles, the pipeline cache's saves): pure arithmetic,
// checked in host/tests/frame_times_test.cpp, and Android's part of it. Elsewhere every thread runs where the system puts it.
//
// A thread's niceness only shares out a core that two threads both want; which core a busy one gets the scheduler decides
// by its load, so a worker compiling flat out is put on a fast one. The frame's threads, idle for part of each frame, find
// it taken, and a phone whose fast cores all work is a hot one.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#if defined(__ANDROID__)
#include <sched.h>
#include <unistd.h>
#include <cstdio>
#include <vector>
#endif

namespace qilin::host {

// The cores for background work, a bit each, by the cores' speeds (any unit; 0: not known): the fastest kinds are left to
// the game's thread, the GPU thread and the main one, kind by kind until those three have a core each, as long as two
// cores stay for the rest. 0: no such split (all the same, too few, or a speed not known), and nothing is kept from any.
inline uint64_t background_cpus(std::span<const uint32_t> speeds) {
    if (speeds.size() > 64 || std::any_of(speeds.begin(), speeds.end(), [](uint32_t s) { return s == 0; })) return 0;
    constexpr size_t kFrames = 3, kLeast = 2;  // (the frame's threads; the cores left to the rest)
    uint64_t rest = 0;
    for (size_t i = 0; i < speeds.size(); ++i) rest |= uint64_t{1} << i;
    size_t kept = 0;
    while (kept < kFrames) {
        uint32_t fastest = 0;
        for (size_t i = 0; i < speeds.size(); ++i)
            if (rest >> i & 1) fastest = std::max(fastest, speeds[i]);
        uint64_t kind = 0;
        for (size_t i = 0; i < speeds.size(); ++i)
            if ((rest >> i & 1) && speeds[i] == fastest) kind |= uint64_t{1} << i;
        if (size_t(std::popcount(rest & ~kind)) < kLeast) break;
        rest &= ~kind, kept += size_t(std::popcount(kind));
    }
    return kept ? rest : 0;
}

#if defined(__ANDROID__)
// This phone's, looked at once: each core's speed as the kernel says it, its capacity (1024 for the fastest) or else its
// highest clock; one of the two for all of them, or none.
inline uint64_t slower_cpus() {
    static const uint64_t cpus = [] {
        const long n = sysconf(_SC_NPROCESSORS_CONF);
        if (n < 1 || n > 64) return uint64_t{0};
        for (const bool capacity : {true, false}) {
            std::vector<uint32_t> speeds;
            for (int i = 0; i < int(n); ++i) {
                char path[96];
                if (capacity) std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
                else std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
                unsigned v = 0;
                if (std::FILE* f = std::fopen(path, "re")) {
                    if (std::fscanf(f, "%u", &v) != 1) v = 0;
                    std::fclose(f);
                }
                speeds.push_back(v);
            }
            if (std::find(speeds.begin(), speeds.end(), 0u) == speeds.end()) return background_cpus(speeds);
        }
        return uint64_t{0};
    }();
    return cpus;
}
// The calling thread, to those. (Refused where the system allows this app none of them just now: it stays as it was.)
inline void keep_to_slower_cpus() {
    const uint64_t cpus = slower_cpus();
    if (!cpus) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (unsigned i = 0; i < 64; ++i)
        if (cpus >> i & 1) CPU_SET(i, &set);
    (void)sched_setaffinity(0, sizeof set, &set);
}
// How many cores the background threads are kept to, or 0: all.
inline unsigned background_cpu_count() { return unsigned(std::popcount(slower_cpus())); }
#else
inline void keep_to_slower_cpus() {}
inline unsigned background_cpu_count() { return 0; }
#endif

}  // namespace qilin::host
