// What the fuzz tests share: made-up files altered a few thousand times from a fixed seed, so every run
// tries the same ones, and the most memory the program may have taken. A reader that never ends is the
// test's TIMEOUT's to stop; one that reads or writes out of place, the sanitizers' (CI's jobs).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace fuzz {

using Bytes = std::vector<uint8_t>;

class Random {
public:
    explicit Random(uint64_t seed) : state_(seed) {}
    uint64_t next() {  // (SplitMix64)
        uint64_t z = state_ += 0x9E3779B97F4A7C15u;
        z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9u;
        z = (z ^ z >> 27) * 0x94D049BB133111EBu;
        return z ^ z >> 31;
    }
    size_t below(size_t n) { return n ? static_cast<size_t>(next() % n) : 0; }

private:
    uint64_t state_;
};

// A copy of `good` with one to four changes: a bit, a byte, a number at the edge of something (in either
// byte order), a stretch copied over another, the file cut short or made longer. Three in four of the
// changes fall within the first `head` bytes, where a format keeps its sizes and offsets.
inline Bytes altered(const Bytes& good, size_t head, Random& random) {
    static constexpr uint32_t kNumbers[] = {0, 1, 2, 4, 0x7F, 0xFF, 0x7FFF, 0xFFFF, 0x10000, 0x00FFFFFF, 0x01000000, 0x01800000,
                                            0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFF0, 0xFFFFFFFC, 0xFFFFFFFF};
    Bytes out = good;
    head = std::min(head, good.size());
    for (size_t changes = 1 + random.below(4); changes; --changes) {
        if (out.empty()) return out;
        const size_t within = random.below(4) ? std::min(head, out.size()) : out.size(), at = random.below(within);
        switch (random.below(8)) {
        case 0: case 1: out[at] = static_cast<uint8_t>(out[at] ^ 1u << random.below(8)); break;
        case 2: out[at] = static_cast<uint8_t>(random.next()); break;
        case 3: case 4: case 5: {  // on a word, as most formats' numbers are, or anywhere
            const size_t place = random.below(4) ? at & ~size_t{3} : at;
            uint32_t value = kNumbers[random.below(std::size(kNumbers))];
            if (random.below(4) == 0) value = static_cast<uint32_t>(random.below(out.size() + 16));
            const bool little = random.below(2) != 0;
            for (size_t i = 0; i < 4 && place + i < out.size(); ++i)
                out[place + i] = static_cast<uint8_t>(value >> 8 * (little ? i : 3 - i));
            break;
        }
        case 6: {
            const size_t from = random.below(out.size()), n = random.below(std::min<size_t>(64, out.size() - std::max(from, at)) + 1);
            const Bytes piece(out.begin() + static_cast<std::ptrdiff_t>(from), out.begin() + static_cast<std::ptrdiff_t>(from + n));
            std::copy(piece.begin(), piece.end(), out.begin() + static_cast<std::ptrdiff_t>(at));
            break;
        }
        default:
            if (random.below(4)) out.resize(random.below(2) ? at : out.size() - std::min<size_t>(out.size(), random.below(64)));
            else out.resize(out.size() + random.below(256), static_cast<uint8_t>(random.next()));
            break;
        }
    }
    return out;
}

// The most memory this program has held at once, in MB; 0 if the system doesn't say.
inline size_t most_memory_mb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters) ? counters.PeakWorkingSetSize >> 20 : 0;
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 0;
#if defined(__APPLE__)
    return static_cast<size_t>(usage.ru_maxrss) >> 20;  // (in bytes there)
#else
    return static_cast<size_t>(usage.ru_maxrss) >> 10;
#endif
#endif
}

// Whether it stayed under `megabytes`, said if not. The sanitizers' own (AddressSanitizer keeps what was
// freed for a while, 256 MB of it, and marks each eighth byte) come on top.
inline bool memory_stayed_under(size_t megabytes) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    megabytes = megabytes * 3 + 1024;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    megabytes = megabytes * 3 + 1024;
#endif
#endif
    const size_t most = most_memory_mb();
    if (most <= megabytes) return true;
    std::fprintf(stderr, "the test took %zu MB at once, more than %zu\n", most, megabytes);
    return false;
}

}  // namespace fuzz
