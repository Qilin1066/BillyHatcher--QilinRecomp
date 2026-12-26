// Whether two blocks of memory hold the same bytes, for the recorder's checks that a display list is still
// what it was: hundreds of kilobytes a frame that nearly always are the same. memcmp has to find the first
// difference and its order, and the C library's on Windows reads eight bytes at a time; this looks at 64 at a
// time. (Mario Kart: Double Dash QilinRecomp's.)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

namespace billy {

inline bool same_bytes(const void* a, const void* b, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(a);
    const uint8_t* q = static_cast<const uint8_t*>(b);
#if defined(__x86_64__) || defined(_M_X64)
    const auto differ = [](const uint8_t* x, const uint8_t* y) {
        return _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(x)), _mm_loadu_si128(reinterpret_cast<const __m128i*>(y)));
    };
    const auto none = [](__m128i d) { return _mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) == 0xFFFF; };
    for (; n >= 64; p += 64, q += 64, n -= 64)
        if (!none(_mm_or_si128(_mm_or_si128(differ(p, q), differ(p + 16, q + 16)), _mm_or_si128(differ(p + 32, q + 32), differ(p + 48, q + 48)))))
            return false;
    for (; n >= 16; p += 16, q += 16, n -= 16)
        if (!none(differ(p, q))) return false;
#elif defined(__aarch64__) || defined(_M_ARM64)
    const auto differ = [](const uint8_t* x, const uint8_t* y) { return veorq_u8(vld1q_u8(x), vld1q_u8(y)); };
    const auto none = [](uint8x16_t d) {
        // (One number out of the vector registers, not two: each takes a Cortex-A72's load unit five cycles.)
        return vget_lane_u64(vreinterpret_u64_u32(vqmovn_u64(vreinterpretq_u64_u8(d))), 0) == 0;
    };
    for (; n >= 64; p += 64, q += 64, n -= 64)
        if (!none(vorrq_u8(vorrq_u8(differ(p, q), differ(p + 16, q + 16)), vorrq_u8(differ(p + 32, q + 32), differ(p + 48, q + 48))))) return false;
    for (; n >= 16; p += 16, q += 16, n -= 16)
        if (!none(differ(p, q))) return false;
#endif
    for (; n >= 8; p += 8, q += 8, n -= 8) {
        uint64_t x, y;
        std::memcpy(&x, p, 8), std::memcpy(&y, q, 8);
        if (x != y) return false;
    }
    for (; n; ++p, ++q, --n)
        if (*p != *q) return false;
    return true;
}

}  // namespace billy
