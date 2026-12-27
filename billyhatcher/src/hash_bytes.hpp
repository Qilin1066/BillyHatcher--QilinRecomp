// A hash of a block of memory, for telling whether it changed (textures, palettes, the memory under EFB
// copies). Never stored or named by: it may change.
//
// 64 bytes at a time in eight 64-bit lanes, each taking its neighbour's word as it is and the product of
// the two halves of its own word mixed with a number of the place: 32-bit products, which SSE2 and NEON
// make two at a time (a 64-bit one keeps a Cortex-A72's multiplier busy for four cycles). A change of one
// word changes the lane beside it by just as much, so no change of a single word goes unseen.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

namespace billy {

namespace hash_detail {
inline constexpr uint64_t kPlace[8] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0xD6E8FEB86659FD93ull,
                                       0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull};
inline constexpr uint64_t kStep = 0x9E3779B185EBCA87ull;  // what the places move by from one 64 bytes to the next
inline uint64_t mixed(uint64_t h) {
    h ^= h >> 33, h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33, h *= 0xC4CEB9FE1A85EC53ull;
    return h ^ h >> 33;
}
// The whole 64-byte pieces of p, `n` of them, into the lanes: as the vector forms below have it.
inline void stripes_plain(const uint8_t* p, size_t n, uint64_t (&lane)[8]) {
    uint64_t place[8];
    std::memcpy(place, kPlace, sizeof place);
    for (; n; --n, p += 64)
        for (unsigned i = 0; i < 8; ++i) {
            uint64_t own, beside;
            std::memcpy(&own, p + 8 * i, 8), std::memcpy(&beside, p + 8 * (i ^ 1u), 8);
            const uint64_t k = own ^ place[i];
            lane[i] += beside + (k & 0xFFFFFFFFu) * (k >> 32);
            place[i] += kStep;
        }
}
inline void stripes(const uint8_t* p, size_t n, uint64_t (&lane)[8]) {
#if defined(__x86_64__) || defined(_M_X64)
    __m128i acc[4], place[4];
    for (unsigned i = 0; i < 4; ++i) {
        acc[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(lane + 2 * i));
        place[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kPlace + 2 * i));
    }
    const __m128i step = _mm_set1_epi64x(static_cast<int64_t>(kStep));
    const auto one = [&](unsigned i) {
        const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16 * i));
        const __m128i k = _mm_xor_si128(d, place[i]);
        const __m128i product = _mm_mul_epu32(k, _mm_shuffle_epi32(k, _MM_SHUFFLE(2, 3, 0, 1)));
        acc[i] = _mm_add_epi64(acc[i], _mm_add_epi64(product, _mm_shuffle_epi32(d, _MM_SHUFFLE(1, 0, 3, 2))));
        place[i] = _mm_add_epi64(place[i], step);
    };
    for (; n; --n, p += 64) one(0), one(1), one(2), one(3);
    for (unsigned i = 0; i < 4; ++i) _mm_storeu_si128(reinterpret_cast<__m128i*>(lane + 2 * i), acc[i]);
#elif defined(__aarch64__) || defined(_M_ARM64)
    uint64x2_t acc[4], place[4];
    for (unsigned i = 0; i < 4; ++i) acc[i] = vld1q_u64(lane + 2 * i), place[i] = vld1q_u64(kPlace + 2 * i);
    const uint64x2_t step = vdupq_n_u64(kStep);
    const auto one = [&](unsigned i) {
        const uint64x2_t d = vreinterpretq_u64_u8(vld1q_u8(p + 16 * i));
        const uint64x2_t k = veorq_u64(d, place[i]);
        acc[i] = vaddq_u64(vmlal_u32(acc[i], vmovn_u64(k), vshrn_n_u64(k, 32)), vextq_u64(d, d, 1));
        place[i] = vaddq_u64(place[i], step);
    };
    for (; n; --n, p += 64) one(0), one(1), one(2), one(3);
    for (unsigned i = 0; i < 4; ++i) vst1q_u64(lane + 2 * i, acc[i]);
#else
    stripes_plain(p, n, lane);
#endif
}
}  // namespace hash_detail

inline uint64_t hash_bytes(const uint8_t* p, size_t n) {
    uint64_t lane[8] = {n, ~uint64_t{n}, 1, 2, 3, 4, 5, 6};
    hash_detail::stripes(p, n / 64, lane);
    if (n % 64) {
        uint8_t last[64] = {};
        std::memcpy(last, p + n / 64 * 64, n % 64);
        // (Mixed first: the last piece's places are the first one's again.)
        for (uint64_t& l : lane) l = hash_detail::mixed(l);
        hash_detail::stripes(last, 1, lane);
    }
    uint64_t h = n;
    for (const uint64_t l : lane) h = std::rotl(h, 23) * 0x9FB21C651E98DF25ull + hash_detail::mixed(l);
    return hash_detail::mixed(h);
}

}  // namespace billy
