// The NEON intrinsics cpu.hpp's ps::V uses on ARM64, written out lane by lane for an x86
// build (qilin_ps_test_neon_shim): the NEON implementation's own logic (lanes, masks,
// shuffles, its tests of "ordinary") run against the scalar helpers on a machine without
// NEON. Each one does what the Arm ACLE says of it; the arithmetic is the host's IEEE single
// arithmetic, as NEON's is with FPCR's defaults (round to nearest, no flush to zero).
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

struct float32x2_t {
    float v[2];
};
struct uint32x2_t {
    uint32_t v[2];
};
struct int32x2_t {
    int32_t v[2];
};
struct uint64x1_t {
    uint64_t v[1];
};
struct float64x2_t {
    double v[2];
};

inline float32x2_t vdup_n_f32(float a) { return {{a, a}}; }
inline uint32x2_t vdup_n_u32(uint32_t a) { return {{a, a}}; }
inline float vget_lane_f32(float32x2_t q, int n) { return q.v[n]; }
inline float32x2_t vset_lane_f32(float a, float32x2_t q, int n) {
    q.v[n] = a;
    return q;
}
inline uint64_t vget_lane_u64(uint64x1_t q, int n) { return q.v[n]; }
inline uint32x2_t vreinterpret_u32_f32(float32x2_t q) { return {{std::bit_cast<uint32_t>(q.v[0]), std::bit_cast<uint32_t>(q.v[1])}}; }
inline float32x2_t vreinterpret_f32_u32(uint32x2_t q) { return {{std::bit_cast<float>(q.v[0]), std::bit_cast<float>(q.v[1])}}; }
inline uint64x1_t vreinterpret_u64_u32(uint32x2_t q) { return {{uint64_t{q.v[1]} << 32 | q.v[0]}}; }
inline uint64x1_t vreinterpret_u64_f32(float32x2_t q) { return vreinterpret_u64_u32(vreinterpret_u32_f32(q)); }
inline uint64x1_t vcreate_u64(uint64_t a) { return {{a}}; }
inline float32x2_t vreinterpret_f32_u64(uint64x1_t q) {
    return vreinterpret_f32_u32({{static_cast<uint32_t>(q.v[0]), static_cast<uint32_t>(q.v[0] >> 32)}});
}
inline int32x2_t vreinterpret_s32_f32(float32x2_t q) { return {{std::bit_cast<int32_t>(q.v[0]), std::bit_cast<int32_t>(q.v[1])}}; }
inline float32x2_t vreinterpret_f32_s32(int32x2_t q) { return {{std::bit_cast<float>(q.v[0]), std::bit_cast<float>(q.v[1])}}; }
inline int32x2_t vmin_s32(int32x2_t a, int32x2_t b) { return {{std::min(a.v[0], b.v[0]), std::min(a.v[1], b.v[1])}}; }
// fmaxnm: where one operand is a quiet NaN, the other.
inline float32x2_t vmaxnm_f32(float32x2_t a, float32x2_t b) { return {{std::fmax(a.v[0], b.v[0]), std::fmax(a.v[1], b.v[1])}}; }
template <typename F>
inline uint32x2_t each_u32(uint32x2_t a, uint32x2_t b, F f) { return {{f(a.v[0], b.v[0]), f(a.v[1], b.v[1])}}; }
inline uint32x2_t vsub_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x - y; }); }
inline uint32x2_t vand_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x & y; }); }
inline uint32x2_t vorr_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x | y; }); }
inline uint32x2_t veor_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x ^ y; }); }
inline uint32x2_t vbic_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x & ~y; }); }
inline uint32x2_t vcle_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x <= y ? ~0u : 0u; }); }
inline uint32x2_t vceq_u32(uint32x2_t a, uint32x2_t b) { return each_u32(a, b, [](uint32_t x, uint32_t y) { return x == y ? ~0u : 0u; }); }
inline uint32x2_t vmvn_u32(uint32x2_t a) { return {{~a.v[0], ~a.v[1]}}; }
inline uint32x2_t vshl_n_u32(uint32x2_t a, int n) { return {{a.v[0] << n, a.v[1] << n}}; }
template <typename F>
inline float32x2_t each_f32(float32x2_t a, float32x2_t b, F f) { return {{f(a.v[0], b.v[0]), f(a.v[1], b.v[1])}}; }
inline float32x2_t vadd_f32(float32x2_t a, float32x2_t b) { return each_f32(a, b, [](float x, float y) { return x + y; }); }
inline float32x2_t vsub_f32(float32x2_t a, float32x2_t b) { return each_f32(a, b, [](float x, float y) { return x - y; }); }
inline float32x2_t vmul_f32(float32x2_t a, float32x2_t b) { return each_f32(a, b, [](float x, float y) { return x * y; }); }
inline float32x2_t vdiv_f32(float32x2_t a, float32x2_t b) { return each_f32(a, b, [](float x, float y) { return x / y; }); }
inline float32x2_t vfma_f32(float32x2_t a, float32x2_t b, float32x2_t c) {  // a + b * c, one rounding
    return {{std::fma(b.v[0], c.v[0], a.v[0]), std::fma(b.v[1], c.v[1], a.v[1])}};
}
inline uint32x2_t vceq_f32(float32x2_t a, float32x2_t b) { return {{a.v[0] == b.v[0] ? ~0u : 0u, a.v[1] == b.v[1] ? ~0u : 0u}}; }
inline uint32x2_t vcge_f32(float32x2_t a, float32x2_t b) { return {{a.v[0] >= b.v[0] ? ~0u : 0u, a.v[1] >= b.v[1] ? ~0u : 0u}}; }
inline float32x2_t vbsl_f32(uint32x2_t m, float32x2_t a, float32x2_t b) {
    const uint32x2_t x = vreinterpret_u32_f32(a), y = vreinterpret_u32_f32(b);
    return vreinterpret_f32_u32({{(m.v[0] & x.v[0]) | (~m.v[0] & y.v[0]), (m.v[1] & x.v[1]) | (~m.v[1] & y.v[1])}});
}
inline float32x2_t vzip1_f32(float32x2_t a, float32x2_t b) { return {{a.v[0], b.v[0]}}; }
inline float32x2_t vzip2_f32(float32x2_t a, float32x2_t b) { return {{a.v[1], b.v[1]}}; }
inline float32x2_t vext_f32(float32x2_t a, float32x2_t b, int n) { return n == 0 ? a : float32x2_t{{a.v[1], b.v[0]}}; }  // (n is 0 or 1)
inline float32x2_t vdup_lane_f32(float32x2_t q, int n) { return {{q.v[n], q.v[n]}}; }
inline uint32x2_t vcgt_f32(float32x2_t a, float32x2_t b) { return {{a.v[0] > b.v[0] ? ~0u : 0u, a.v[1] > b.v[1] ? ~0u : 0u}}; }
inline uint32x2_t vclt_f32(float32x2_t a, float32x2_t b) { return {{a.v[0] < b.v[0] ? ~0u : 0u, a.v[1] < b.v[1] ? ~0u : 0u}}; }
inline int32x2_t vreinterpret_s32_u64(uint64x1_t q) { return {{static_cast<int32_t>(q.v[0]), static_cast<int32_t>(q.v[0] >> 32)}}; }
inline uint64x1_t vreinterpret_u64_s32(int32x2_t q) { return {{uint64_t{static_cast<uint32_t>(q.v[1])} << 32 | static_cast<uint32_t>(q.v[0])}}; }
inline float32x2_t vcvt_f32_s32(int32x2_t q) { return {{static_cast<float>(q.v[0]), static_cast<float>(q.v[1])}}; }
inline int32_t fcvtzs(float f) {  // toward zero, saturating, a NaN to 0
    if (f != f) return 0;
    if (f >= 2147483648.0f) return INT32_MAX;
    if (f < -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(f);
}
inline int32x2_t vcvt_s32_f32(float32x2_t q) { return {{fcvtzs(q.v[0]), fcvtzs(q.v[1])}}; }
inline float64x2_t vcvt_f64_f32(float32x2_t q) { return {{static_cast<double>(q.v[0]), static_cast<double>(q.v[1])}}; }  // (exact)
inline double vgetq_lane_f64(float64x2_t q, int n) { return q.v[n]; }
