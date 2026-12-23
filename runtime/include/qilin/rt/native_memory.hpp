// Native versions of RVL SDK memory and string routines for cached guest RAM.
// The lifter selects these by the original function's instruction fingerprint.
#pragma once

#include <algorithm>

#include "qilin/rt/cpu.hpp"

namespace qilin::rt {

namespace native_memory_detail {

// Keep a native operation short so the lifted loop can deliver interrupts
// during larger transfers. Uncached aliases and devices use the lifted path.
constexpr uint32_t kMaxBytes = 256 * 1024;

inline bool cached_ram(uint32_t address, uint32_t size) {
    return address - 0x80000000u <= 0x01800000u - size;
}

inline bool can_access_pair(uint32_t a, uint32_t b, uint32_t size) {
    return size <= kMaxBytes && cached_ram(a, size) && cached_ram(b, size) && !poll_work_due();
}

inline uint32_t cached_remaining(uint32_t address) {
    const uint32_t mem1 = address - 0x80000000u;
    if (mem1 < 0x01800000u) return 0x01800000u - mem1;
    return 0;
}

}  // namespace native_memory_detail

inline bool try_native_memcpy_2007(Cpu& c) {
    const uint32_t dst = c.r[3], src = c.r[4], size = c.r[5];
    if (size < 16 || !native_memory_detail::can_access_pair(dst, src, size)) return false;

    // The original copies backwards whenever the source is below the destination.
    const uint32_t last = src < dst ? 0 : size - 1;
    c.r[0] = c.mem[src + last];
    c.r[4] = src + last;
    c.r[5] = 0;
    c.r[6] = dst + last;
    c.cr = (c.cr & 0x0FFFFFFFu) | (record(0, c.xer_so) << 28);
    c.xer_ca = 1;
    std::memmove(c.mem + dst, c.mem + src, size);
    return true;
}

inline bool try_native_fill_mem(Cpu& c) {
    const uint32_t dst = c.r[3], size = c.r[5];
    if (size < 32 || size > native_memory_detail::kMaxBytes ||
        !native_memory_detail::cached_ram(dst, size) || poll_work_due()) return false;

    const uint32_t value = c.r[4] & 0xFFu;
    const uint32_t end = dst + size;
    // The SDK's memset wrapper keeps its own return value. Reproduce the
    // fill helper's cursor, packed fill word, and condition state on exit.
    c.r[0] = value ? value * 0x01010100u : 0u - dst;
    c.r[3] = 0;
    c.r[4] = (end & ~3u) - 4;
    c.r[5] = 0;
    c.r[6] = end - 1;
    c.r[7] = value * 0x01010101u;
    c.cr = (c.cr & 0x0FFFFFFFu) | (record(0, c.xer_so) << 28);
    c.xer_ca = 1;
    std::memset(c.mem + dst, static_cast<int>(value), size);
    return true;
}

inline bool try_native_strlen(Cpu& c) {
    const uint32_t address = c.r[3];
    const uint32_t size = std::min(native_memory_detail::cached_remaining(address), native_memory_detail::kMaxBytes);
    if (size == 0 || poll_work_due()) return false;

    const uint8_t* const start = c.mem + address;
    const auto* end = static_cast<const uint8_t*>(std::memchr(start, 0, size));
    if (!end) return false;
    c.r[0] = 0;
    c.r[3] = static_cast<uint32_t>(end - start);
    c.r[4] = address + c.r[3];
    c.cr = (c.cr & 0x0FFFFFFFu) | (record(0, c.xer_so) << 28);
    return true;
}

inline bool try_native_strncmp(Cpu& c) {
    const uint32_t lhs = c.r[3], rhs = c.r[4], size = c.r[5];
    if (size == 0 || !native_memory_detail::can_access_pair(lhs, rhs, size)) return false;

    const uint8_t* const a = c.mem + lhs;
    const uint8_t* const b = c.mem + rhs;
    uint32_t offset = 0;
    // Skip whole words only when they match and contain no terminator.
    constexpr uint64_t low_bits = 0x0101010101010101ull, high_bits = 0x8080808080808080ull;
    if (*a != 0 && *a == *b) {
        for (; size - offset >= 8; offset += 8) {
            uint64_t aw, bw;
            std::memcpy(&aw, a + offset, sizeof aw);
            std::memcpy(&bw, b + offset, sizeof bw);
            if (aw != bw || ((aw - low_bits) & ~aw & high_bits)) break;
        }
        while (offset < size && a[offset] != 0 && a[offset] == b[offset]) ++offset;
    }
    const uint32_t last = offset == size ? size - 1 : offset;
    c.r[0] = a[last];
    c.r[3] = uint32_t{a[last]} - b[last];
    c.r[4] = rhs + last;
    c.r[5] = b[last];
    c.r[6] = size - offset;
    c.cr = (c.cr & 0x0FFFFFFFu) | (compare_unsigned(a[last], b[last], c.xer_so) << 28);
    c.xer_ca = 1;
    return true;
}

}  // namespace qilin::rt
