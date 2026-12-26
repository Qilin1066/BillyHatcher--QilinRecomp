// The SDK's matrix routines, natively: four lanes at a time where the lifted original works on
// paired singles, and one test for the whole routine where the original's helpers test every result.
// The lifter selects these by the original function's instruction fingerprint.
//
// Each leaves the guest's memory and registers bit for bit as the original does, every FPR half it
// writes included. The lanes are the same operations on the same operands (IEEE single precision,
// one rounding each), and the console differs from the host only where a result isn't ordinary
// (fp::ordinary: a NaN, an infinity, or at or below the smallest normal single). `Ordinary` finds
// those over the whole routine; then nothing has been written yet, the routine says no, and the
// lifted original does it all. The same for what the native forms don't take on: a GQR0 that isn't
// floats, an address in the slow range, matrices that overlap where the order of the original's
// loads and stores would show, and a CPU without the fused multiply-add.
#pragma once

#include <algorithm>
#include <cstring>
#include <initializer_list>

#include "qilin/rt/cpu.hpp"

#if QILIN_PS_IMPL == 1 && (defined(QILIN_PS_FUSED) || defined(QILIN_PS_FUSED_AT_RUN_TIME))
#define QILIN_NATIVE_MATH 1
#elif QILIN_PS_IMPL == 2 && !defined(QILIN_PS_NEON_SHIM)
#define QILIN_NATIVE_MATH 1
#endif

namespace qilin::rt {

#if defined(QILIN_NATIVE_MATH)
namespace native {

QILIN_INLINE bool fused_here() {
#if QILIN_PS_IMPL == 1 && defined(QILIN_PS_FUSED_AT_RUN_TIME)
    return fp::g_fma;
#else
    return true;
#endif
}
// One float of the guest's, outside the slow range.
QILIN_INLINE float float_at(Mem m, uint32_t a) { return fp::ffrom(read32_stack(m, a)); }
QILIN_INLINE void put_word(Mem m, uint32_t a, float f) { write32_stack(m, a, fp::fbits(f)); }

#if QILIN_PS_IMPL == 1
using F4 = __m128;
QILIN_INLINE F4 add(F4 a, F4 b) { return _mm_add_ps(a, b); }
QILIN_INLINE F4 mul(F4 a, F4 b) { return _mm_mul_ps(a, b); }
QILIN_INLINE F4 fma(F4 a, F4 b, F4 c) { return ps::fma_fast(a, b, c); }  // a * b + c
QILIN_INLINE F4 set4(float a) { return _mm_set1_ps(a); }
QILIN_INLINE __m128i swap4(__m128i x) {
#if defined(__SSSE3__) || defined(__AVX__) || (defined(_MSC_VER) && !defined(__clang__))  // (a CPU with FMA has it)
    return _mm_shuffle_epi8(x, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
#else
    x = _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8));
    return _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, 0xB1), 0xB1);
#endif
}
QILIN_INLINE F4 row(Mem m, uint32_t a) { return _mm_castsi128_ps(swap4(_mm_loadu_si128(reinterpret_cast<const __m128i*>(m.base + a)))); }
QILIN_INLINE void put_row(Mem m, uint32_t a, F4 v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(m.base + a), swap4(_mm_castps_si128(v))); }
template <int N>
QILIN_INLINE F4 lane(F4 v) { return _mm_shuffle_ps(v, v, N * 0x55); }
QILIN_INLINE F4 low_high(F4 a, F4 b) { return _mm_castpd_ps(_mm_move_sd(_mm_castps_pd(b), _mm_castps_pd(a))); }
QILIN_INLINE F4 high_high(F4 a, F4 b) { return _mm_movehl_ps(b, a); }  // lanes 2 and 3 of a, then of b
QILIN_INLINE F4 low_low(F4 a, F4 b) { return _mm_movelh_ps(a, b); }
QILIN_INLINE F4 evens(F4 a, F4 b) { return _mm_shuffle_ps(a, b, 0x88); }     // a0 a2 b0 b2
QILIN_INLINE F4 odds(F4 a, F4 b) { return _mm_shuffle_ps(a, b, 0xDD); }      // a1 a3 b1 b3
QILIN_INLINE F4 make4(float a, float b, float c, float d) { return _mm_setr_ps(a, b, c, d); }
QILIN_INLINE float first(F4 v) { return _mm_cvtss_f32(v); }
QILIN_INLINE F4 pair(Mem m, uint32_t a) { return _mm_castsi128_ps(swap4(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(m.base + a)))); }
QILIN_INLINE F4 vec(Mem m, uint32_t a, float fourth) { return _mm_movelh_ps(pair(m, a), _mm_unpacklo_ps(_mm_set_ss(float_at(m, a + 8)), _mm_set_ss(fourth))); }
QILIN_INLINE void put_pair(Mem m, uint32_t a, F4 v) { _mm_storel_epi64(reinterpret_cast<__m128i*>(m.base + a), swap4(_mm_castps_si128(v))); }

// Whether every result noted is one the console gives too (fp::ordinary). Twice the bits drops the
// sign; less one makes a zero the largest number there is. An infinity or a NaN goes on into
// whatever it is added or multiplied to, so only the last results of a chain need `last`.
struct Ordinary {
#if defined(QILIN_PS_SSE41)
    __m128i low = _mm_set1_epi32(-1), high = _mm_setzero_si128();
    QILIN_INLINE void mid(F4 r) {
        const __m128i b = _mm_castps_si128(r);
        low = _mm_min_epu32(low, _mm_add_epi32(_mm_add_epi32(b, b), _mm_set1_epi32(-1)));
    }
    QILIN_INLINE void last(F4 r) {
        const __m128i b = _mm_castps_si128(r), u = _mm_add_epi32(b, b);
        low = _mm_min_epu32(low, _mm_add_epi32(u, _mm_set1_epi32(-1)));
        high = _mm_max_epu32(high, u);
    }
    QILIN_INLINE bool all() const {
        const __m128i few = _mm_cmpeq_epi32(_mm_max_epu32(low, _mm_set1_epi32(0x01000001)), low);           // low >= 0x01000001
        const __m128i many = _mm_cmpeq_epi32(_mm_min_epu32(high, _mm_set1_epi32(static_cast<int>(0xFEFFFFFFu))), high);
        return _mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(few, many))) == 15;
    }
#else
    __m128i bad = _mm_setzero_si128();
    QILIN_INLINE void mid(F4 r) { last(r); }
    QILIN_INLINE void last(F4 r) {
        const __m128i b = _mm_castps_si128(r), u = _mm_add_epi32(b, b);
        const __m128i odd = _mm_cmpgt_epi32(_mm_add_epi32(u, _mm_set1_epi32(0x7EFFFFFE)), _mm_set1_epi32(0x7DFFFFFC));
        bad = _mm_or_si128(bad, _mm_andnot_si128(_mm_cmpeq_epi32(u, _mm_setzero_si128()), odd));
    }
    QILIN_INLINE bool all() const { return _mm_movemask_ps(_mm_castsi128_ps(bad)) == 0; }
#endif
};
// FPRs n and n + 1 from a row (ps0, ps1, ps0, ps1), as the Cpu keeps them. No NaN: the host's
// conversion would quiet a signalling one.
QILIN_INLINE void put_two(Cpu& c, unsigned n, F4 v) {
    const F4 s = _mm_shuffle_ps(v, v, 0xD8);
    _mm_storeu_pd(&c.ps0[n], _mm_cvtps_pd(s));
    _mm_storeu_pd(&c.ps1[n], _mm_cvtps_pd(_mm_movehl_ps(s, s)));
}
#else
using F4 = float32x4_t;
QILIN_INLINE F4 add(F4 a, F4 b) { return vaddq_f32(a, b); }
QILIN_INLINE F4 mul(F4 a, F4 b) { return vmulq_f32(a, b); }
QILIN_INLINE F4 fma(F4 a, F4 b, F4 c) { return vfmaq_f32(c, a, b); }  // a * b + c
QILIN_INLINE F4 set4(float a) { return vdupq_n_f32(a); }
QILIN_INLINE F4 row(Mem m, uint32_t a) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(m.base + a))); }
QILIN_INLINE void put_row(Mem m, uint32_t a, F4 v) { vst1q_u8(m.base + a, vrev32q_u8(vreinterpretq_u8_f32(v))); }
template <int N>
QILIN_INLINE F4 lane(F4 v) { return vdupq_laneq_f32(v, N); }
QILIN_INLINE F4 low_high(F4 a, F4 b) { return vcombine_f32(vget_low_f32(a), vget_high_f32(b)); }
QILIN_INLINE F4 high_high(F4 a, F4 b) { return vcombine_f32(vget_high_f32(a), vget_high_f32(b)); }
QILIN_INLINE F4 low_low(F4 a, F4 b) { return vcombine_f32(vget_low_f32(a), vget_low_f32(b)); }
QILIN_INLINE F4 evens(F4 a, F4 b) { return vuzp1q_f32(a, b); }
QILIN_INLINE F4 odds(F4 a, F4 b) { return vuzp2q_f32(a, b); }
QILIN_INLINE F4 make4(float a, float b, float c, float d) { return vcombine_f32(ps::make(a, b), ps::make(c, d)); }
QILIN_INLINE float first(F4 v) { return vgetq_lane_f32(v, 0); }
QILIN_INLINE F4 pair(Mem m, uint32_t a) { return vcombine_f32(vreinterpret_f32_u8(vrev32_u8(vld1_u8(m.base + a))), vdup_n_f32(0.0f)); }
QILIN_INLINE F4 vec(Mem m, uint32_t a, float fourth) {
    // (The third by its own lane load, turned with the others.)
    float third;
    std::memcpy(&third, m.base + a + 8, 4);
    const F4 v = vcombine_f32(vreinterpret_f32_u8(vld1_u8(m.base + a)), vset_lane_f32(third, vdup_n_f32(0.0f), 0));
    return vsetq_lane_f32(fourth, vreinterpretq_f32_u8(vrev32q_u8(vreinterpretq_u8_f32(v))), 3);
}
QILIN_INLINE void put_pair(Mem m, uint32_t a, F4 v) { vst1_u8(m.base + a, vrev32_u8(vreinterpret_u8_f32(vget_low_f32(v)))); }
struct Ordinary {
    uint32x4_t low = vdupq_n_u32(0xFFFFFFFFu), high = vdupq_n_u32(0);
    QILIN_INLINE void mid(F4 r) { low = vminq_u32(low, vsubq_u32(vshlq_n_u32(vreinterpretq_u32_f32(r), 1), vdupq_n_u32(1))); }
    QILIN_INLINE void last(F4 r) {
        const uint32x4_t u = vshlq_n_u32(vreinterpretq_u32_f32(r), 1);
        low = vminq_u32(low, vsubq_u32(u, vdupq_n_u32(1)));
        high = vmaxq_u32(high, u);
    }
    // (`high` is even, twice a float's bits: below 0xFF000000 is its complement being 0x01000001 or more, so
    // one smallest lane answers for both.)
    QILIN_INLINE bool all() const { return vminvq_u32(vminq_u32(low, vmvnq_u32(high))) >= 0x01000001u; }
};
QILIN_INLINE void put_two(Cpu& c, unsigned n, F4 v) {
    vst1q_f64(&c.ps0[n], vcvt_f64_f32(vget_low_f32(vuzp1q_f32(v, v))));
    vst1q_f64(&c.ps1[n], vcvt_f64_f32(vget_low_f32(vuzp2q_f32(v, v))));
}
#endif
// One FPR of two different halves, or of the same.
QILIN_INLINE void put_one(Cpu& c, unsigned n, float ps0, float ps1) {
    c.ps0[n] = static_cast<double>(ps0);
    c.ps1[n] = static_cast<double>(ps1);
}
QILIN_INLINE void put_one(Cpu& c, unsigned n, F4 v) {  // (lanes 0 and 1)
#if QILIN_PS_IMPL == 1
    const __m128d d = _mm_cvtps_pd(v);
    _mm_storel_pd(&c.ps0[n], d);
    _mm_storeh_pd(&c.ps1[n], d);
#else
    const float64x2_t d = vcvt_f64_f32(vget_low_f32(v));
    vst1q_lane_f64(&c.ps0[n], d, 0);
    vst1q_lane_f64(&c.ps1[n], d, 1);
#endif
}
// An FPR a caller left, as the float the routine takes it for; false where that isn't exactly what it holds.
QILIN_INLINE bool argument(double d, float& f) {
    f = static_cast<float>(d);
    return static_cast<double>(f) == d;  // (false for a NaN)
}
// Whether a write of `size` bytes at `to` leaves alone what the original still has to read at `from`
// when it copies upwards piece by piece.
QILIN_INLINE bool apart(uint32_t to, uint32_t from, uint32_t size) { return to - from - 1u >= size - 1u; }
QILIN_INLINE bool gqr0_floats(const Cpu& c) { return (c.gqr[0] & 0x00070007u) == 0; }

struct Rows {
    F4 r[3];
};
QILIN_INLINE Rows rows(Mem m, uint32_t a) { return {{row(m, a), row(m, a + 16), row(m, a + 32)}}; }
// One row of a * b for 3x4 matrices: `unit` is (_, _, 0, 1), which takes the translation in.
QILIN_INLINE F4 product_row(F4 a, const Rows& b, F4 unit, Ordinary& ok) {
    const F4 p = mul(b.r[0], lane<0>(a));
    const F4 q = fma(b.r[1], lane<1>(a), p);
    const F4 s = fma(b.r[2], lane<2>(a), q);
    const F4 t = low_high(s, fma(unit, lane<3>(a), s));
    ok.mid(p), ok.mid(q), ok.mid(s), ok.last(t);
    return t;
}
// What PSMTXConcat's body leaves in f0 to f13, and in the second halves of the three registers it
// saves only the first of.
QILIN_INLINE void leave_concat(Cpu& c, const Rows& a, const Rows& b, const Rows& r, float unit1) {
    put_two(c, 0, high_high(r.r[2], a.r[0]));
    put_two(c, 2, low_high(r.r[2], a.r[1]));
    put_two(c, 4, a.r[2]);
    put_two(c, 6, b.r[0]), put_two(c, 8, b.r[1]), put_two(c, 10, b.r[2]);
    put_two(c, 12, r.r[0]);
    const F4 rest = odds(r.r[1], r.r[1]);
#if QILIN_PS_IMPL == 1
    _mm_storeu_pd(&c.ps1[14], _mm_cvtps_pd(rest));
#else
    vst1q_f64(&c.ps1[14], vcvt_f64_f32(vget_low_f32(rest)));
#endif
    c.ps1[31] = static_cast<double>(unit1);
}
// The frame PSMTXConcat's prologue writes: r1, and the three registers it saves.
QILIN_INLINE void concat_frame(Cpu& c, Mem m) {
    const uint32_t sp = c.r[1];
    put32(m, sp - 64, sp);
    write64_stack(m, sp - 56, fp::bits(c.ps0[14]));
    write64_stack(m, sp - 48, fp::bits(c.ps0[15]));
    write64_stack(m, sp - 24, fp::bits(c.ps0[31]));
}

// Six halves of 16 bits, a vertex's position and normal, as floats (times k): (x, y, z, nx) and (ny, nz, _, _),
// or split between the two.
struct Halves {
    F4 a, b;
};
#if QILIN_PS_IMPL == 1
QILIN_INLINE __m128i swap_halves(__m128i x) { return _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8)); }
template <bool split>
QILIN_INLINE Halves halves(Mem m, uint32_t at, F4 k) {
    int32_t last;
    std::memcpy(&last, m.base + at + 8, 4);
    const __m128i x = swap_halves(_mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(m.base + at)), _mm_cvtsi32_si128(last)));
    const __m128i y = split ? _mm_srli_si128(x, 6) : _mm_unpackhi_epi64(x, x);
    const auto floats = [&](__m128i h) { return mul(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(h, h), 16)), k); };
    return {floats(x), floats(y)};
}
// ... and back, as psq_st does (towards zero, and the nearest there is; ps::store_ints says how).
QILIN_INLINE void put_halves(Mem m, uint32_t at, F4 a, F4 b, F4 k) {
    const auto whole = [&](F4 v) {
        const F4 x = mul(v, k);
        return _mm_add_epi32(_mm_cvttps_epi32(x), _mm_cmpgt_epi32(_mm_castps_si128(x), _mm_set1_epi32(0x4EFFFFFF)));
    };
    const __m128i h = swap_halves(_mm_packs_epi32(whole(a), whole(b)));
    const uint64_t low = static_cast<uint64_t>(_mm_cvtsi128_si64(h)), high = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(h, h)));
#else
template <bool split>
QILIN_INLINE Halves halves(Mem m, uint32_t at, F4 k) {
    uint32_t last;
    std::memcpy(&last, m.base + at + 8, 4);
    const int16x8_t x = vreinterpretq_s16_u8(vrev16q_u8(vcombine_u8(vld1_u8(m.base + at), vcreate_u8(last))));
    const int16x4_t y = split ? vget_low_s16(vextq_s16(x, x, 3)) : vget_high_s16(x);
    const auto floats = [&](int16x4_t h) { return mul(vcvtq_f32_s32(vmovl_s16(h)), k); };
    return {floats(vget_low_s16(x)), floats(y)};
}
QILIN_INLINE void put_halves(Mem m, uint32_t at, F4 a, F4 b, F4 k) {
    const int16x8_t h = vcombine_s16(vqmovn_s32(vcvtq_s32_f32(mul(a, k))), vqmovn_s32(vcvtq_s32_f32(mul(b, k))));
    const uint64x2_t x = vreinterpretq_u64_u8(vrev16q_u8(vreinterpretq_u8_s16(h)));
    const uint64_t low = vgetq_lane_u64(x, 0), high = vgetq_lane_u64(x, 1);
#endif
    // (Three of the first four, three of the second.)
    const uint64_t six = (low & 0xFFFFFFFFFFFFu) | high << 48;
    const uint32_t rest = static_cast<uint32_t>(high >> 16);
    std::memcpy(m.base + at, &six, 8);
    std::memcpy(m.base + at + 8, &rest, 4);
}

// The game library's three loops that turn a model's vertices by a matrix (r3: twelve floats, its three columns and
// the translation). A vertex is six 16-bit numbers, position and normal (r5; quantized by GQR2). `plain`:
// the results one after another (r4). With the other two each vertex has an entry of two halves (r6: a
// place, and a weight quantized by GQR3): `weighted` multiplies by the weight, `added` adds that to the
// vertex at the place among the results.
//
// The loops load ahead and leave their registers full of it. So the last two vertices are given to the
// original, which leaves everything as it does after them all, and so is each vertex where a result isn't
// ordinary. (It asks here again, and hears no: too few.)
enum class Turn { plain, weighted, added };
constexpr uint32_t kFewestTurned = 6;
template <Turn how, void (*original)(Cpu&)>
QILIN_OUTLINE bool turn_vertices(Cpu& c) {
    constexpr unsigned count_in = how == Turn::plain ? 6 : 7;
    const uint32_t vertices = c.r[count_in], matrix = c.r[3], out = c.r[4], in = c.r[5], entries = c.r[6];
    const uint32_t g = c.gqr[2], w = c.gqr[3];
    if (vertices - kFewestTurned > 0x10000u - kFewestTurned || !gqr0_floats(c) || (g & 0x00070007u) != 0x00070007u || !fused_here()) return false;
    if constexpr (how != Turn::plain) {
        if (((w >> 16) & 7) != 7) return false;
    }
    struct Range {
        uint32_t at, size;
    };
    const auto slow = [](const Range& r) { return is_slow(r.at) || is_slow_n(r.at, r.size); };
    // What is read (one vertex and entry past the last too), and the frame.
    const Range read[] = {{matrix, 48}, {in, 12 * vertices + 12}, {how == Turn::plain ? matrix : entries, how == Turn::plain ? 48 : 4 * vertices + 4}, {c.r[1] - 128, 128}};
    for (const Range& r : read)
        if (slow(r)) return false;
    const Mem m{c.mem, c};
    Range written{out, 12 * vertices};
    if constexpr (how == Turn::added) {
        uint32_t least = 0xFFFF, most = 0;
        for (uint32_t v = 0; v < vertices; ++v) {
            const uint32_t place = read16(m, entries + 4 * v);
            least = std::min(least, place), most = std::max(most, place);
        }
        written = {out + 12 * least, 12 * (most - least) + 12};
    }
    if (slow(written)) return false;
    for (const Range& r : read)
        if (r.at - written.at < written.size || written.at - r.at < r.size) return false;

    const F4 x = vec(m, matrix, 0.0f), y = vec(m, matrix + 12, 0.0f), z = vec(m, matrix + 24, 0.0f), moved = vec(m, matrix + 36, 0.0f);
    const F4 from = set4(fp::pow2f(-fp::signed_scale((g >> 24) & 63))), to = set4(fp::pow2f(fp::signed_scale((g >> 8) & 63)));
    const float weight_from = fp::pow2f(-fp::signed_scale((w >> 24) & 63));
    const auto by_original = [&](uint32_t v, uint32_t many) {
        if constexpr (how != Turn::added) c.r[4] = out + 12 * v;
        c.r[5] = in + 12 * v;
        if constexpr (how != Turn::plain) c.r[6] = entries + 4 * v;
        c.r[count_in] = many;
        original(c);
    };
    for (uint32_t v = 0; v < vertices - 2; ++v) {
        const Halves s = halves<false>(m, in + 12 * v, from);
        Ordinary ok;
        const F4 p0 = fma(x, lane<0>(s.a), moved), p1 = fma(y, lane<1>(s.a), p0), p2 = fma(z, lane<2>(s.a), p1);
        const F4 n0 = mul(x, lane<3>(s.a)), n1 = fma(y, lane<0>(s.b), n0), n2 = fma(z, lane<1>(s.b), n1);
        ok.mid(p0), ok.mid(p1), ok.mid(n0), ok.mid(n1);
        F4 p = p2, n = n2;
        uint32_t at = out + 12 * v;
        if constexpr (how != Turn::plain) {
            const uint32_t entry = entries + 4 * v;
            const F4 weight = set4(static_cast<float>(static_cast<int16_t>(read16(m, entry + 2))) * weight_from);
            ok.mid(p), ok.mid(n);
            if constexpr (how == Turn::weighted) {
                p = mul(p, weight), n = mul(n, weight);
            } else {
                at = out + 12 * read16(m, entry);
                const Halves there = halves<true>(m, at, from);
                p = fma(p, weight, there.a), n = fma(n, weight, there.b);
            }
        }
        ok.last(p), ok.last(n);
        if (ok.all()) [[likely]] put_halves(m, at, p, n, to);
        else by_original(v, 1);
    }
    by_original(vertices - 2, 2);
    c.r[count_in] = vertices - 1;
    return true;
}

// The movie player's colours: a frame of luma (a byte a pixel) and two planes of chroma (a byte for 2x2 pixels)
// into a texture of 4x4 tiles, 32 bytes of (alpha, red) and 32 of (green, blue) each. The original looks up five
// tables of 256 floats, which the player fills with factor * (byte - 16) for luma and factor * (byte - 128) for
// chroma, one rounding each. So here they are multiplied out, sixteen pixels at once, after a look that each table
// holds just that.
//
// r3: luma, the plane for blue, the plane for red, width, the chroma's bytes a row; r4: the texture, -, height, the
// texture's width. The last row of tiles is given to the original, by copies of the two under its frame: it leaves
// the registers and the frame as it does after them all. (It asks here again, and hears no: one row.)
constexpr int kLumaZero = 16, kChromaZero = 128;
#if QILIN_PS_IMPL == 1
using Bytes16 = __m128i;
QILIN_INLINE Bytes16 bytes16(const uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
QILIN_INLINE Bytes16 bytes8(const uint8_t* p) { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)); }
// Eight bytes (the low half, or the high), less `zero`, times k.
template <bool high>
QILIN_INLINE void times(Bytes16 b, int zero, F4 k, F4* out) {
    const __m128i none = _mm_setzero_si128();
    const __m128i h = _mm_sub_epi16(high ? _mm_unpackhi_epi8(b, none) : _mm_unpacklo_epi8(b, none), _mm_set1_epi16(static_cast<short>(zero)));
    out[0] = mul(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(h, h), 16)), k);
    out[1] = mul(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpackhi_epi16(h, h), 16)), k);
}
QILIN_INLINE F4 low_twice(F4 v) { return _mm_unpacklo_ps(v, v); }
QILIN_INLINE F4 high_twice(F4 v) { return _mm_unpackhi_ps(v, v); }
// As psq_st to bytes does, for numbers an int holds: towards zero, and the nearest there is.
QILIN_INLINE Bytes16 to_bytes(const F4* v) {
    return _mm_packus_epi16(_mm_packs_epi32(_mm_cvttps_epi32(v[0]), _mm_cvttps_epi32(v[1])), _mm_packs_epi32(_mm_cvttps_epi32(v[2]), _mm_cvttps_epi32(v[3])));
}
// a0 b0 a1 b1 ..., eight bytes to each of four tiles.
QILIN_INLINE void put_tiles(uint8_t* out, Bytes16 a, Bytes16 b) {
    const __m128i low = _mm_unpacklo_epi8(a, b), high = _mm_unpackhi_epi8(a, b);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out), low);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 64), _mm_unpackhi_epi64(low, low));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 128), high);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 192), _mm_unpackhi_epi64(high, high));
}
QILIN_INLINE bool same_bits(F4 a, F4 b) { return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_castps_si128(a), _mm_castps_si128(b))) == 0xFFFF; }
#else
using Bytes16 = uint8x16_t;
QILIN_INLINE Bytes16 bytes16(const uint8_t* p) { return vld1q_u8(p); }
QILIN_INLINE Bytes16 bytes8(const uint8_t* p) { return vcombine_u8(vld1_u8(p), vdup_n_u8(0)); }
template <bool high>
QILIN_INLINE void times(Bytes16 b, int zero, F4 k, F4* out) {
    const int16x8_t h = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(high ? vget_high_u8(b) : vget_low_u8(b))), vdupq_n_s16(static_cast<int16_t>(zero)));
    out[0] = mul(vcvtq_f32_s32(vmovl_s16(vget_low_s16(h))), k);
    out[1] = mul(vcvtq_f32_s32(vmovl_s16(vget_high_s16(h))), k);
}
QILIN_INLINE F4 low_twice(F4 v) { return vzip1q_f32(v, v); }
QILIN_INLINE F4 high_twice(F4 v) { return vzip2q_f32(v, v); }
QILIN_INLINE Bytes16 to_bytes(const F4* v) {
    return vcombine_u8(vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtq_s32_f32(v[0])), vqmovn_s32(vcvtq_s32_f32(v[1])))),
                       vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtq_s32_f32(v[2])), vqmovn_s32(vcvtq_s32_f32(v[3])))));
}
QILIN_INLINE void put_tiles(uint8_t* out, Bytes16 a, Bytes16 b) {
    const uint8x16_t low = vzip1q_u8(a, b), high = vzip2q_u8(a, b);
    vst1_u8(out, vget_low_u8(low)), vst1_u8(out + 64, vget_high_u8(low));
    vst1_u8(out + 128, vget_low_u8(high)), vst1_u8(out + 192, vget_high_u8(high));
}
QILIN_INLINE bool same_bits(F4 a, F4 b) { return vminvq_u32(vceqq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b))) == 0xFFFFFFFFu; }
#endif

struct Colours {
    F4 luma, red, green_red, green_blue, blue;  // the factors
    Bytes16 alpha;
};
// Four tiles in a row: four rows of sixteen pixels, two of eight for the chroma.
QILIN_INLINE void four_tiles(const Colours& k, const uint8_t* y, uint32_t y_row, const uint8_t* blue, const uint8_t* red, uint32_t chroma_row, uint8_t* out) {
    for (uint32_t half = 0; half < 2; ++half, y += 2 * size_t{y_row}, blue += chroma_row, red += chroma_row, out += 16) {
        F4 r[2], b[2], from_red[2], from_blue[2];
        const Bytes16 u = bytes8(blue), v = bytes8(red);
        times<false>(v, kChromaZero, k.red, r), times<false>(u, kChromaZero, k.blue, b);
        times<false>(v, kChromaZero, k.green_red, from_red), times<false>(u, kChromaZero, k.green_blue, from_blue);
        const F4 g[2] = {add(from_red[0], from_blue[0]), add(from_red[1], from_blue[1])};
        for (uint32_t row = 0; row < 2; ++row) {
            const Bytes16 l = bytes16(y + size_t{row} * y_row);
            F4 luma[4];
            times<false>(l, kLumaZero, k.luma, luma), times<true>(l, kLumaZero, k.luma, luma + 2);
            const auto with = [&](const F4* c) {
                const F4 all[4] = {add(luma[0], low_twice(c[0])), add(luma[1], high_twice(c[0])), add(luma[2], low_twice(c[1])), add(luma[3], high_twice(c[1]))};
                return to_bytes(all);
            };
            put_tiles(out + 8 * row, k.alpha, with(r));
            put_tiles(out + 8 * row + 32, with(g), with(b));
        }
    }
}
// `tables`: red, green from red, blue, green from blue, luma, 1 KiB each; `alpha_at`: the float every alpha is. Both
// where the module holds them at the placement it was lifted for.
template <uint32_t tables, uint32_t alpha_at, void (*original)(Cpu&)>
QILIN_OUTLINE bool movie_colours(Cpu& c) {
    const Mem m{c.mem, c};
    const uint32_t from = c.r[3], to = c.r[4], sp = c.r[1], table = tables + g_rel_delta[1], alpha = alpha_at + g_rel_delta[0];
    constexpr uint32_t frame = 288, copies = 48, table_size = 5 * 1024;
    const auto slow = [](uint32_t at, uint32_t size) { return is_slow(at) || is_slow_n(at, size); };
    if (slow(from, 20) || slow(to, 16) || slow(sp - frame - copies, frame + copies) || slow(table, table_size) || slow(alpha, 4)) return false;
    const uint32_t luma_at = read32_stack(m, from), blue_at = read32_stack(m, from + 4), red_at = read32_stack(m, from + 8);
    const uint32_t width = read32_stack(m, from + 12), chroma = read32_stack(m, from + 16);
    const uint32_t out_at = read32_stack(m, to), height = read32_stack(m, to + 8), out_width = read32_stack(m, to + 12);
    if (width - 16 > 4096 - 16 || height - 8 > 4096 - 8 || chroma - 8 > 4096 - 8 || out_width - width > 4096 || out_at % 32) return false;
    const uint32_t across = width / 4, down = height / 4, y_row = 4 * across, chroma_row = chroma / 2 * 2;
    const uint32_t y_step = 4 * y_row, chroma_step = 2 * chroma_row, out_step = 64 * across + (((out_width - width) << 2) & 0xFFFFFFF0u) * 4;
    struct Range {
        uint32_t at, size;
    };
    const Range written{out_at, down * out_step};
    const uint32_t chroma_size = (2 * down - 1) * chroma_row + 2 * across;  // (to the last byte read: the texture may lie right behind)
    const Range read[] = {{luma_at, down * y_step}, {blue_at, chroma_size}, {red_at, chroma_size}, {from, 20}, {to, 16}, {table, table_size}, {alpha, 4}, {sp - frame - copies, frame + copies}};
    if (slow(written.at, written.size)) return false;
    for (const Range& r : read)
        if (slow(r.at, r.size) || r.at - written.at < written.size || written.at - r.at < r.size) return false;

    // The tables: each what its factor makes of every byte.
    float factor[5];
    for (uint32_t t = 0; t < 5; ++t) {
        const int zero = t == 4 ? kLumaZero : kChromaZero;
        const uint32_t at = table + 1024 * t;
        const float k = float_at(m, at + 4 * static_cast<uint32_t>(zero + 1));
        const float size = k < 0 ? -k : k;
        if (!(size > 1.0f / 1024 && size < 1024.0f)) return false;
        F4 number = make4(static_cast<float>(-zero), static_cast<float>(1 - zero), static_cast<float>(2 - zero), static_cast<float>(3 - zero));
        for (uint32_t i = 0; i < 256; i += 4, number = add(number, set4(4.0f)))
            if (!same_bits(mul(number, set4(k)), row(m, at + 4 * i))) return false;
        factor[t] = k;
    }
    const float a = float_at(m, alpha);
    if (!(a > -1024.0f && a < 1024.0f)) return false;
    const F4 all_alpha[4] = {set4(a), set4(a), set4(a), set4(a)};
    const Colours k{set4(factor[4]), set4(factor[0]), set4(factor[1]), set4(factor[3]), set4(factor[2]), to_bytes(all_alpha)};

    for (uint32_t t = 0; t < down - 1; ++t) {
        const uint8_t* const y = m.base + luma_at + size_t{t} * y_step;
        const uint8_t* const blue = m.base + blue_at + size_t{t} * chroma_step;
        const uint8_t* const red = m.base + red_at + size_t{t} * chroma_step;
        uint8_t* const out = m.base + out_at + size_t{t} * out_step;
        uint32_t x = 0;
        for (; x + 4 <= across; x += 4) four_tiles(k, y + 4 * x, y_row, blue + 2 * x, red + 2 * x, chroma_row, out + 64 * x);
        if (const uint32_t rest = across - x) {
            uint8_t luma[64] = {}, first[16] = {}, second[16] = {}, tiles[256];
            for (uint32_t r = 0; r < 4; ++r) std::memcpy(luma + 16 * r, y + 4 * x + size_t{r} * y_row, 4 * rest);
            for (uint32_t r = 0; r < 2; ++r) {
                std::memcpy(first + 8 * r, blue + 2 * x + size_t{r} * chroma_row, 2 * rest);
                std::memcpy(second + 8 * r, red + 2 * x + size_t{r} * chroma_row, 2 * rest);
            }
            four_tiles(k, luma, 16, first, second, 8, tiles);
            std::memcpy(out + 64 * x, tiles, 64 * rest);
        }
    }

    const uint32_t copy = sp - frame - copies;
    uint8_t before[copies];
    std::memcpy(before, m.base + copy, copies);
    std::memcpy(m.base + copy, m.base + from, 20);
    std::memcpy(m.base + copy + 32, m.base + to, 16);
    write32_stack(m, copy, luma_at + (down - 1) * y_step);
    write32_stack(m, copy + 4, blue_at + (down - 1) * chroma_step);
    write32_stack(m, copy + 8, red_at + (down - 1) * chroma_step);
    write32_stack(m, copy + 32, out_at + (down - 1) * out_step);
    write32_stack(m, copy + 40, 4);
    c.r[3] = copy, c.r[4] = copy + 32;
    original(c);
    std::memcpy(m.base + copy, before, copies);
    c.r[8] = down;  // (the count of rows, which it keeps in its frame too)
    write32_stack(m, sp - frame + 8, down);
    return true;
}

}  // namespace native

template <void (*original)(Cpu&), uint32_t tables, uint32_t alpha_at>
QILIN_INLINE bool try_native_movie_colours(Cpu& c) { return native::movie_colours<tables, alpha_at, original>(c); }

template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn(Cpu& c) { return native::turn_vertices<native::Turn::plain, original>(c); }
template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn_weighted(Cpu& c) { return native::turn_vertices<native::Turn::weighted, original>(c); }
template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn_added(Cpu& c) { return native::turn_vertices<native::Turn::added, original>(c); }

// PSMTXCopy(src, dst)
QILIN_INLINE bool try_native_mtx_copy(Cpu& c) {
    using namespace native;
    const uint32_t src = c.r[3], dst = c.r[4];
    if (!gqr0_floats(c) || is_slow_n(src, 48) || is_slow_n(dst, 48) || !apart(dst, src, 48)) return false;
    const Mem m{c.mem, c};
    const Rows a = rows(m, src);
    Ordinary ok;
    ok.last(a.r[0]), ok.last(a.r[1]), ok.last(a.r[2]);
    if (!ok.all()) [[unlikely]] return false;
    std::memmove(m.base + dst, m.base + src, 48);
    put_two(c, 0, a.r[0]), put_two(c, 2, a.r[1]), put_two(c, 4, a.r[2]);
    return true;
}

// PSMTXConcat(a, b, ab); `unit_at` is where this build has the routine's (0, 1).
template <uint32_t unit_at>
QILIN_INLINE bool try_native_mtx_concat(Cpu& c) {
    using namespace native;
    const uint32_t pa = c.r[3], pb = c.r[4], pr = c.r[5];
    if (!gqr0_floats(c) || is_slow_n(pa, 48) || is_slow_n(pb, 48) || is_slow_n(pr, 48) || !fused_here()) return false;
    const Mem m{c.mem, c};
    const Rows a = rows(m, pa), b = rows(m, pb);
    const F4 unit = row(m, unit_at - 8);
    Ordinary ok;
    const Rows r{{product_row(a.r[0], b, unit, ok), product_row(a.r[1], b, unit, ok), product_row(a.r[2], b, unit, ok)}};
    if (!ok.all()) [[unlikely]] return false;
    concat_frame(c, m);
    put_row(m, pr, r.r[0]), put_row(m, pr + 16, r.r[1]), put_row(m, pr + 32, r.r[2]);
    leave_concat(c, a, b, r, float_at(m, unit_at + 4));
    c.r[6] = unit_at;
    return true;
}

// PSMTXTransApply(src, dst, x, y, z): a translation in front of a matrix.
QILIN_INLINE bool try_native_mtx_trans_apply(Cpu& c) {
    using namespace native;
    const uint32_t src = c.r[3], dst = c.r[4];
    float x, y, z;
    if (!gqr0_floats(c) || is_slow_n(src, 48) || is_slow_n(dst, 48) || !apart(dst, src, 48)) return false;
    if (!argument(c.ps0[1], x) || !argument(c.ps0[2], y) || !argument(c.ps0[3], z)) return false;
    const Mem m{c.mem, c};
    const Rows a = rows(m, src);
    const F4 by = make4(x, y, z, 0.0f);
    const F4 moved = add(make4(float_at(m, src + 12), float_at(m, src + 28), float_at(m, src + 44), 0.0f), by);
    Ordinary ok;
    ok.last(a.r[0]), ok.last(a.r[1]), ok.last(a.r[2]), ok.last(moved), ok.last(by);
    if (!ok.all()) [[unlikely]] return false;
    std::memmove(m.base + dst, m.base + src, 48);
    const float mx = first(moved), my = first(lane<1>(moved)), mz = first(lane<2>(moved));
    put_word(m, dst + 12, mx), put_word(m, dst + 28, my), put_word(m, dst + 44, mz);
    put_one(c, 1, x, x), put_one(c, 2, y, y), put_one(c, 3, z, z);
    put_two(c, 4, a.r[0]), put_two(c, 6, a.r[1]);
    put_one(c, 9, a.r[2]), put_one(c, 8, high_high(a.r[2], a.r[2]));
    c.ps1[5] = static_cast<double>(mx), c.ps1[7] = static_cast<double>(my), c.ps1[8] = static_cast<double>(mz);
    return true;
}

// PSMTXMultVec(m, src, dst)
QILIN_INLINE bool try_native_mtx_mult_vec(Cpu& c) {
    using namespace native;
    const uint32_t pm = c.r[3], src = c.r[4], dst = c.r[5];
    if (!gqr0_floats(c) || is_slow_n(pm, 48) || is_slow_n(src, 12) || is_slow_n(dst, 12) || !fused_here()) return false;
    if (dst - pm - 29u < 19u) return false;  // (the first result is stored before the last row is read)
    // f6 and f12 keep a half the caller left, through a rounding to single that changes no single.
    float kept6, kept12;
    if (!argument(c.ps1[6], kept6) || !argument(c.ps1[12], kept12)) return false;
    const Mem m{c.mem, c};
    const Rows a = rows(m, pm);
    const F4 v = vec(m, src, 1.0f), xy = low_low(v, v), z1 = high_high(v, v);
    Ordinary ok;
    const F4 p0 = mul(low_low(a.r[0], a.r[1]), xy), q0 = fma(high_high(a.r[0], a.r[1]), z1, p0);
    const F4 p1 = mul(a.r[2], xy), q1 = fma(high_high(a.r[2], a.r[2]), z1, p1);
    const F4 even = evens(q0, q1), odd = odds(q0, q1), r = add(even, odd);  // (lanes 2 and 3: the third row's)
    ok.mid(p0), ok.last(q0), ok.last(low_low(p1, q1)), ok.last(r), ok.last(make4(kept6, kept12, 0.0f, 0.0f));
    if (!ok.all()) [[unlikely]] return false;
    put_pair(m, dst, r);
    const float last = first(high_high(r, r)), middle = first(lane<1>(r));
    put_word(m, dst + 8, last);
    put_two(c, 0, v), put_two(c, 2, a.r[2]), put_two(c, 4, low_low(p1, q1));
    c.ps0[6] = static_cast<double>(last), c.ps0[12] = static_cast<double>(middle);
    put_two(c, 8, a.r[1]), put_two(c, 10, high_high(p0, q0));
    return true;
}

#else  // (no vectors, or no fused multiply-add: the lifted code asks all the same, and hears no)
QILIN_INLINE bool try_native_mtx_copy(Cpu&) { return false; }
template <uint32_t unit_at>
QILIN_INLINE bool try_native_mtx_concat(Cpu&) { return false; }
QILIN_INLINE bool try_native_mtx_trans_apply(Cpu&) { return false; }
QILIN_INLINE bool try_native_mtx_mult_vec(Cpu&) { return false; }
template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn(Cpu&) { return false; }
template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn_weighted(Cpu&) { return false; }
template <void (*original)(Cpu&)>
QILIN_INLINE bool try_native_turn_added(Cpu&) { return false; }
template <void (*original)(Cpu&), uint32_t tables, uint32_t alpha_at>
QILIN_INLINE bool try_native_movie_colours(Cpu&) { return false; }
#endif

}  // namespace qilin::rt
