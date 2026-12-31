// Single mode's paired singles as vectors (cpu.hpp, ps::V) against the scalar single-mode
// helpers they stand for, lane by lane, bit for bit: every operation lifted code uses, on both
// lanes chosen independently (random bit patterns, NaN payloads, infinities, denormals, the
// bottom of the single range, sums built to sit halfway between two singles), so one lane can
// take the fast way while the other takes the rare one; and psq_l/psq_st of vectors against
// psq_load_s/psq_store_s for every GQR type and scale, both widths, plain and mirrored memory.
//
// Built three times: the implementation the build would use (SSE or NEON), the plain pairs
// (QILIN_PS_SCALAR), and on x86 the NEON implementation over x86 stand-ins for its
// intrinsics (QILIN_PS_NEON_SHIM, neon_shim.hpp).
#if defined(QILIN_PS_NEON_SHIM)
#include "neon_shim.hpp"
#endif
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <print>
#include <vector>

#include "qilin/rt/cpu.hpp"
#if !defined(_MSC_VER) && defined(__cpuid)
#error "cpu.hpp brings <cpuid.h>: its macro __cpuid breaks MinGW's <intrin.h> in the files that include SDL.h after it"
#endif
#include "qilin/rt/memory.hpp"

namespace {

namespace fp = qilin::rt::fp;
namespace ps = qilin::rt::ps;
using ps::V;

int failures = 0;
#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

uint64_t g_state = 0x9E3779B97F4A7C15ull;
uint32_t rnd() {  // xorshift64*
    g_state ^= g_state >> 12, g_state ^= g_state << 25, g_state ^= g_state >> 27;
    return static_cast<uint32_t>((g_state * 0x2545F4914F6CDD1Dull) >> 32);
}

const uint32_t kSpecial[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u,
                             0x7F800001u, 0xFFBFFFFFu, 1, 0x807FFFFFu, 0x00800000u, 0x80800000u, 0x00800001u, 0x7F7FFFFFu,
                             0xFF7FFFFFu, 0x00FFFFFFu, 0x3F7FFFFFu, 0x3F800001u, 0x33800000u, 0x4B800000u, 0x7FFFFFFFu,
                             0xFFFFFFFFu, 0x7FA00005u, 0x00000002u, 0x80000001u, 0x01000000u};

float operand() {  // (tests.cpp's single-mode operands)
    const uint32_t r = rnd();
    switch (r % 8) {
    case 0: return fp::ffrom(kSpecial[rnd() % std::size(kSpecial)]);
    case 1: return fp::ffrom(rnd());                                                            // any bits
    case 2: return fp::ffrom((rnd() & 0x807FFFFFu) | ((rnd() % 4) << 23));                       // the bottom: denormals to 2^-124
    case 3: return fp::ffrom((rnd() & 0x807FFFFFu) | ((60 + rnd() % 10) << 23));                 // squares land at the bottom
    case 4: return fp::ffrom((rnd() & 0x80000000u) | ((120 + rnd() % 16) << 23) | (rnd() & 0x7FF000u));  // short mantissas: exact sums and ties
    default: return fp::ffrom((rnd() & 0x807FFFFFu) | ((117 + rnd() % 20) << 23));               // ordinary: 2^-10 to 2^9
    }
}

bool same(V v, float l0, float l1) { return fp::fbits(ps::lo(v)) == fp::fbits(l0) && fp::fbits(ps::hi(v)) == fp::fbits(l1); }

unsigned g_bad = 0;
// Every operation on one set of lanes: a = (a0, a1) and so on.
void check_all(float a0, float a1, float b0, float b1, float c0, float c1) {
    const V a = ps::make(a0, a1), b = ps::make(b0, b1), c = ps::make(c0, c1);
    unsigned bad = 0;
    bad += !same(a, a0, a1);
    bad += !same(ps::add(a, b), fp::add_s(a0, b0), fp::add_s(a1, b1));
    bad += !same(ps::sub(a, b), fp::sub_s(a0, b0), fp::sub_s(a1, b1));
    bad += !same(ps::mul(a, c), fp::mul_s(a0, c0), fp::mul_s(a1, c1));
    bad += !same(ps::div(a, b), fp::div_s(a0, b0), fp::div_s(a1, b1));
    bad += !same(ps::mul(a, ps::dup_lo(c)), fp::mul_s(a0, c0), fp::mul_s(a1, c0));  // ps_muls0
    bad += !same(ps::mul(a, ps::dup_hi(c)), fp::mul_s(a0, c1), fp::mul_s(a1, c1));  // ps_muls1
    for (const bool sub : {false, true}) {
        const float m0 = fp::madd_s(a0, c0, b0, sub), m1 = fp::madd_s(a1, c1, b1, sub);
        bad += !same(ps::madd(a, c, b, sub), m0, m1);
        bad += !same(ps::neg_unless_nan(ps::madd(a, c, b, sub)), fp::neg_unless_nan_s(m0), fp::neg_unless_nan_s(m1));
        bad += !same(ps::madd(a, ps::dup_lo(c), b, sub), fp::madd_s(a0, c0, b0, sub), fp::madd_s(a1, c0, b1, sub));  // ps_madds0
        bad += !same(ps::madd(a, ps::dup_hi(c), b, sub), fp::madd_s(a0, c1, b0, sub), fp::madd_s(a1, c1, b1, sub));  // ps_madds1
    }
    bad += !same(ps::sel(a, c, b), a0 >= -0.0f ? c0 : b0, a1 >= -0.0f ? c1 : b1);
    bad += !same(ps::neg(a), fp::neg_s(a0), fp::neg_s(a1));
    bad += !same(ps::abs(a), fp::abs_s(a0), fp::abs_s(a1));
    bad += !same(ps::nabs(a), fp::nabs_s(a0), fp::nabs_s(a1));
    bad += !same(ps::merge00(a, b), a0, b0) || !same(ps::merge01(a, b), a0, b1);
    bad += !same(ps::merge10(a, b), a1, b0) || !same(ps::merge11(a, b), a1, b1);
    bad += !same(ps::merge10(a, a), a1, a0);  // (the swap of one register's halves)
    bad += !same(ps::sum0(a, b, c), fp::add_s(a0, b1), fp::single_s(c1));
    bad += !same(ps::sum1(a, b, c), fp::single_s(c0), fp::add_s(a0, b1));
    bad += !same(ps::res(a), fp::res_s(a0), fp::res_s(a1));
    bad += !same(ps::rsqrte(a), fp::rsqrte_s(a0), fp::rsqrte_s(a1));
    bad += !same(ps::splat(a0), a0, a0) || !same(ps::set_lo(a, b0), b0, a1) || !same(ps::set_hi(a, b1), a0, b1);
    const uint64_t pair = uint64_t{fp::fbits(a0)} << 32 | fp::fbits(a1);
    bad += ps::to_pair(a) != pair || !same(ps::from_pair(pair), a0, a1);
    bad += ps::to_pair(ps::flush_subnormal(a)) != (uint64_t{qilin::rt::psq_bits_s(a0)} << 32 | qilin::rt::psq_bits_s(a1));
    {   // A register's write-back: both halves at once, as fp::to_d gives each (NaN payloads kept).
        double d0 = -7.0, d1 = -7.0;
        ps::put(d0, d1, a);
        bad += fp::bits(d0) != fp::bits(fp::to_d(a0)) || fp::bits(d1) != fp::bits(fp::to_d(a1));
    }
    if (bad) {
        if (g_bad < 8)
            std::println(stderr, "ps: lanes a {:08X} {:08X} b {:08X} {:08X} c {:08X} {:08X}: {} wrong", fp::fbits(a0), fp::fbits(a1), fp::fbits(b0),
                         fp::fbits(b1), fp::fbits(c0), fp::fbits(c1), bad);
        g_bad += bad;
    }
}

// b such that a*c + b is halfway between two singles, or a hair off it (tests.cpp's ties).
float tie_addend(float a, float c, bool sub) {
    const double prod = static_cast<double>(a) * static_cast<double>(c);
    const float near = static_cast<float>(prod);
    if (!std::isfinite(near) || near == 0.0f || !fp::ordinary(near)) return operand();
    const float b = fp::ffrom(fp::fbits(near) ^ 0x80000000u ^ (rnd() % 3));
    return sub ? -b : b;
}

void test_operations() {
    g_bad = 0;
    unsigned mixed = 0;
    for (unsigned n = 0; n < 1500000; ++n) {
        const float a0 = operand(), a1 = operand(), c0 = operand(), c1 = operand();
        float b0 = operand(), b1 = operand();
        if (n % 4 == 0) b0 = tie_addend(a0, c0, false), b1 = tie_addend(a1, c1, n % 8 == 0);
        // One lane ordinary, the other not: the rare way must redo the ordinary one too.
        mixed += fp::ordinary(a0 + b0) != fp::ordinary(a1 + b1);
        check_all(a0, a1, b0, b1, c0, c1);
    }
    CHECK(g_bad == 0 && mixed > 200000);
    // Every pair of the special values in each lane, against an ordinary or special other lane.
    g_bad = 0;
    for (const uint32_t x : kSpecial)
        for (const uint32_t y : kSpecial) {
            const float ord = fp::ffrom(0x3FC00000u), sp = fp::ffrom(kSpecial[rnd() % std::size(kSpecial)]);
            check_all(fp::ffrom(x), ord, fp::ffrom(y), ord, fp::ffrom(y), sp);
            check_all(ord, fp::ffrom(x), sp, fp::ffrom(y), ord, fp::ffrom(x));
            check_all(fp::ffrom(x), fp::ffrom(y), fp::ffrom(y), fp::ffrom(x), sp, ord);
        }
    CHECK(g_bad == 0);
}

// A register's double into a lane (entry, and after a call): fp::to_f_exact's float and answer.
void test_fetch() {
    unsigned bad = 0, inexact = 0;
    for (unsigned n = 0; n < 400000; ++n) {
        uint64_t x;
        switch (n % 4) {
        case 0: x = fp::bits(fp::load_single(rnd())); break;  // a single
        case 1: x = uint64_t{rnd()} << 32 | rnd(); break;     // any bits
        case 2: x = fp::bits(fp::load_single(kSpecial[rnd() % std::size(kSpecial)])) | (rnd() % 4 == 0 ? rnd() % 8 : 0); break;
        default: x = fp::bits(static_cast<double>(operand()) * (1.0 + 0x1p-40 * (rnd() % 3))); break;  // just off a single
        }
        float f;
        const bool exact = fp::to_f_exact(fp::from_bits(x), f);
        inexact += !exact;
        const float other = operand();
        V q = ps::make(other, other);
        bad += ps::fetch_lo(fp::from_bits(x), q) != exact || !same(q, f, other);
        q = ps::make(other, other);
        bad += ps::fetch_hi(fp::from_bits(x), q) != exact || !same(q, other, f);
    }
    CHECK(bad == 0 && inexact > 50000);
}

// psq_l and psq_st of a vector against psq_load_s and psq_store_s: GQR0 and GQR3 (the inline
// integer forms are for GQRs other than 0), each type (float, u8, u16, s8, s16) and scale, w,
// plain memory, the uncached mirror (the slow way), and the stack's forms.
void test_psq() {
    qilin::rt::GuestMemory memory;
    if (!memory.reserve() || !memory.commit(0x80000000u, 0x01800000u)) {
        CHECK(!"guest memory for the psq test");
        return;
    }
    qilin::rt::Cpu c;
    c.mem = memory.base();
    const qilin::rt::Mem m{c.mem, c};
    unsigned bad = 0, runs = 0;
    for (const unsigned i : {0u, 3u})
        for (const unsigned type : {0u, 4u, 5u, 6u, 7u})
            for (unsigned scale = 0; scale < 64; ++scale) {
                const uint32_t g = type << 16 | scale << 24 | type | scale << 8;
                c.gqr[i] = g;
                for (unsigned n = 0; n < 120; ++n, ++runs) {
                    const bool w = n % 4 == 3, mirror = n % 8 == 5, stack = n % 8 == 2;
                    const uint32_t at = 0x80100000u + rnd() % 4096, ea = mirror ? at + 0x40000000u : at;
                    uint8_t bytes[8];
                    for (uint8_t& k : bytes) k = static_cast<uint8_t>(rnd() >> 13);
                    if (n % 3 == 0) {  // float pairs of every kind
                        const uint32_t f0 = fp::fbits(operand()), f1 = fp::fbits(operand());
                        for (int k = 0; k < 4; ++k) bytes[k] = static_cast<uint8_t>(f0 >> (24 - 8 * k)), bytes[4 + k] = static_cast<uint8_t>(f1 >> (24 - 8 * k));
                    }
                    std::memcpy(c.mem + at, bytes, 8);
                    float s0 = -7.0f, s1 = -7.0f;
                    qilin::rt::psq_load_s(m, ea, i, g, w, s0, s1);
                    V q = ps::make(-9.0f, -9.0f);
                    if (stack) qilin::rt::psq_load_v_stack(m, at, i, g, w, q);
                    else qilin::rt::psq_load_v(m, ea, i, g, w, q);
                    bad += !same(q, s0, s1);
                    // Stores: any floats, values in and around the integer types' ranges, NaNs,
                    // infinities, zeros, denormals.
                    const float sv[] = {operand(), static_cast<float>(static_cast<int32_t>(rnd()) >> (rnd() % 31)) / 4.0f,
                                        std::numeric_limits<float>::quiet_NaN(), -std::numeric_limits<float>::infinity(), -0.0f, fp::ffrom(rnd() & 0x807FFFFFu)};
                    const float v0 = sv[rnd() % std::size(sv)], v1 = sv[rnd() % std::size(sv)];
                    std::memcpy(c.mem + at, bytes, 8);
                    qilin::rt::psq_store_s(m, ea, i, g, w, v0, w ? 0.0f : v1);
                    uint8_t want[8];
                    std::memcpy(want, c.mem + at, 8);
                    std::memcpy(c.mem + at, bytes, 8);
                    if (stack) qilin::rt::psq_store_v_stack(m, at, i, g, w, ps::make(v0, v1));
                    else qilin::rt::psq_store_v(m, ea, i, g, w, ps::make(v0, v1));
                    bad += std::memcmp(want, c.mem + at, 8) != 0;
                }
            }
    CHECK(bad == 0 && runs == 2 * 5 * 64 * 120);
}

// psq_l and psq_st with GQR0 known to be the SDK's float pair (psq_load0 and the rest, for a
// program that never writes GQR0) against the general forms with g = 0: doubles, floats and
// vectors, both widths, plain memory, the mirror and the stack's forms.
void test_psq0() {
    qilin::rt::GuestMemory memory;
    if (!memory.reserve() || !memory.commit(0x80000000u, 0x01800000u)) {
        CHECK(!"guest memory for the psq test");
        return;
    }
    qilin::rt::Cpu c;
    c.mem = memory.base();
    const qilin::rt::Mem m{c.mem, c};
    namespace rt = qilin::rt;
    unsigned bad = 0;
    for (unsigned n = 0; n < 200000; ++n) {
        const bool w = n % 4 == 3, mirror = n % 8 == 5, stack = n % 8 == 2;
        const uint32_t at = 0x80100000u + rnd() % 4096, ea = mirror ? at + 0x40000000u : at;
        uint8_t bytes[8];
        const uint32_t f0 = fp::fbits(operand()), f1 = fp::fbits(operand());
        for (int k = 0; k < 4; ++k) bytes[k] = static_cast<uint8_t>(f0 >> (24 - 8 * k)), bytes[4 + k] = static_cast<uint8_t>(f1 >> (24 - 8 * k));
        std::memcpy(c.mem + at, bytes, 8);
        double d0 = -7.0, d1 = -7.0, e0 = -9.0, e1 = -9.0;
        rt::psq_load(m, ea, 0, 0u, w, d0, d1);
        if (stack) rt::psq_load0_stack(m, at, w, e0, e1);
        else rt::psq_load0(m, ea, w, e0, e1);
        bad += fp::bits(d0) != fp::bits(e0) || fp::bits(d1) != fp::bits(e1);
        float s0 = -7.0f, s1 = -7.0f, t0 = -9.0f, t1 = -9.0f;
        rt::psq_load_s(m, ea, 0, 0u, w, s0, s1);
        if (stack) rt::psq_load_s0_stack(m, at, w, t0, t1);
        else rt::psq_load_s0(m, ea, w, t0, t1);
        bad += fp::fbits(s0) != fp::fbits(t0) || fp::fbits(s1) != fp::fbits(t1);
        V q = ps::make(-9.0f, -9.0f), r = q;
        rt::psq_load_v(m, ea, 0, 0u, w, q);
        if (stack) rt::psq_load_v0_stack(m, at, w, r);
        else rt::psq_load_v0(m, ea, w, r);
        bad += !same(r, ps::lo(q), ps::hi(q));
        // Stores: doubles of any kind (a double in the Cpu stored as a single), floats.
        const float v0 = operand(), v1 = operand();
        const double x0 = n % 3 ? fp::to_d(v0) : fp::from_bits(uint64_t{rnd()} << 32 | rnd()), x1 = n % 5 ? fp::to_d(v1) : fp::from_bits(uint64_t{rnd()} << 32 | rnd());
        uint8_t want[8];
        const auto stored = [&](auto general, auto fixed) {
            std::memcpy(c.mem + at, bytes, 8);
            general();
            std::memcpy(want, c.mem + at, 8);
            std::memcpy(c.mem + at, bytes, 8);
            fixed();
            bad += std::memcmp(want, c.mem + at, 8) != 0;
        };
        stored([&] { rt::psq_store(m, ea, 0, 0u, w, x0, x1); },
               [&] { stack ? rt::psq_store0_stack(m, at, w, x0, x1) : rt::psq_store0(m, ea, w, x0, x1); });
        stored([&] { rt::psq_store_s(m, ea, 0, 0u, w, v0, v1); },
               [&] { stack ? rt::psq_store_s0_stack(m, at, w, v0, v1) : rt::psq_store_s0(m, ea, w, v0, v1); });
        stored([&] { rt::psq_store_v(m, ea, 0, 0u, w, ps::make(v0, v1)); },
               [&] { stack ? rt::psq_store_v0_stack(m, at, w, ps::make(v0, v1)) : rt::psq_store_v0(m, ea, w, ps::make(v0, v1)); });
    }
    CHECK(bad == 0);
}

// The integer types' vector forms (ps::load_ints / ps::store_ints through psq_load_v and
// psq_store_v) against psq_load_s and psq_store_s and against the double helpers (the hardware
// model, fp::dequantize and fp::quantize): every type, every one of the 64 scales, both widths.
// Loads: every value in each lane (u8/s8: every pair). Stores: per lane, the special values,
// every clamping edge and the values either side of it, halves and the floats either side of
// them, -0, denormals, NaNs, infinities, each as the stored product (divided by the scale) and
// as itself; one lane chosen independently of the other. Then the memory paths: unaligned,
// across a page, the uncached mirror (the slow way: nothing inline) and both ends of the slow
// range's check.
float next_up(float f) { return std::nextafter(f, std::numeric_limits<float>::infinity()); }
float next_down(float f) { return std::nextafter(f, -std::numeric_limits<float>::infinity()); }

void test_psq_ints() {
    qilin::rt::GuestMemory memory;
    if (!memory.reserve() || !memory.commit(0x80000000u, 0x01800000u)) {
        CHECK(!"guest memory for the psq test");
        return;
    }
    qilin::rt::Cpu c;
    c.mem = memory.base();
    const qilin::rt::Mem m{c.mem, c};
    const uint32_t at = 0x80200003u;  // (odd: unaligned for every size)
    unsigned bad_load = 0, bad_model = 0, loads = 0, bad_store = 0, stores = 0;
    for (const unsigned type : {4u, 5u, 6u, 7u}) {
        const unsigned n = fp::quant_size(type);
        const float lo = type == 4 || type == 5 ? 0.0f : type == 6 ? -128.0f : -32768.0f;
        const float hi = type == 4 ? 255.0f : type == 5 ? 65535.0f : type == 6 ? 127.0f : 32767.0f;
        for (unsigned scale = 0; scale < 64; ++scale) {
            const uint32_t g = type << 16 | scale << 24 | type | scale << 8;
            c.gqr[5] = g;
            // Loads.
            auto load = [&](uint32_t r0, uint32_t r1, bool w) {
                uint8_t* p = c.mem + at;
                if (n == 1) p[0] = static_cast<uint8_t>(r0), p[1] = static_cast<uint8_t>(r1);
                else p[0] = static_cast<uint8_t>(r0 >> 8), p[1] = static_cast<uint8_t>(r0), p[2] = static_cast<uint8_t>(r1 >> 8), p[3] = static_cast<uint8_t>(r1);
                float s0 = -7.0f, s1 = -7.0f;
                qilin::rt::psq_load_s(m, at, 5, g, w, s0, s1);
                V q = ps::make(-9.0f, -9.0f);
                qilin::rt::psq_load_v(m, at, 5, g, w, q);
                bad_load += !same(q, s0, s1);
                bad_model += fp::bits(fp::to_d(ps::lo(q))) != fp::bits(fp::dequantize(type, scale, r0)) ||
                             fp::bits(fp::to_d(ps::hi(q))) != fp::bits(w ? 1.0 : fp::dequantize(type, scale, r1));
                ++loads;
            };
            const uint32_t span = n == 1 ? 256 : 65536;
            for (uint32_t r = 0; r < span; ++r) {
                if (n == 1)
                    for (uint32_t r1 = 0; r1 < 256; ++r1) load(r, r1, false);
                else load(r, rnd() & 0xFFFF, false), load(rnd() & 0xFFFF, r, false);
                load(r, rnd(), true);
            }
            // Stores.
            const float k = fp::pow2f(-fp::signed_scale(scale));  // a stored value is multiplied by 1/k
            std::vector<float> vals;
            for (const uint32_t x : kSpecial) vals.push_back(fp::ffrom(x));
            for (const float e : {lo, hi, lo - 1.0f, hi + 1.0f, 0.0f, -1.0f, 1.0f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, hi - 0.5f, hi + 0.5f, lo + 0.5f,
                                  lo - 0.5f, 100.5f, -100.5f, 65536.0f, -65536.0f, 2147483648.0f, -2147483648.0f, 4294967296.0f})
                for (const float v : {e, next_up(e), next_down(e)}) vals.push_back(v * k), vals.push_back(v);
            vals.push_back(-0.0f), vals.push_back(std::numeric_limits<float>::denorm_min()), vals.push_back(-std::numeric_limits<float>::denorm_min());
            vals.push_back(std::numeric_limits<float>::max()), vals.push_back(-std::numeric_limits<float>::max());
            for (int r = 0; r < 64; ++r) vals.push_back(operand()), vals.push_back(static_cast<float>(static_cast<int32_t>(rnd()) >> (rnd() % 31)) * k * 0.25f);
            auto store = [&](float v0, float v1, bool w) {
                uint8_t bytes[8];
                for (uint8_t& b : bytes) b = static_cast<uint8_t>(rnd());
                std::memcpy(c.mem + at, bytes, 8);
                qilin::rt::psq_store_s(m, at, 5, g, w, v0, w ? 0.0f : v1);
                uint8_t want[8];
                std::memcpy(want, c.mem + at, 8);
                std::memcpy(c.mem + at, bytes, 8);
                qilin::rt::psq_store_v(m, at, 5, g, w, ps::make(v0, v1));
                bad_store += std::memcmp(want, c.mem + at, 8) != 0;
                // The double helper, element by element.
                uint8_t model[8];
                std::memcpy(model, bytes, 8);
                const uint32_t e0 = fp::quantize(type, scale, fp::to_d(v0)), e1 = fp::quantize(type, scale, fp::to_d(v1));
                if (n == 1) model[0] = static_cast<uint8_t>(e0), model[1] = w ? model[1] : static_cast<uint8_t>(e1);
                else {
                    model[0] = static_cast<uint8_t>(e0 >> 8), model[1] = static_cast<uint8_t>(e0);
                    if (!w) model[2] = static_cast<uint8_t>(e1 >> 8), model[3] = static_cast<uint8_t>(e1);
                }
                bad_model += std::memcmp(model, c.mem + at, 8) != 0;
                ++stores;
            };
            for (const float a : vals)
                for (const float b : vals) store(a, b, false);
            for (const float a : vals) store(a, vals[rnd() % vals.size()], true);
        }
    }
    CHECK(bad_load == 0 && bad_store == 0 && bad_model == 0);
    std::println("psq integers: {} loads, {} stores", loads, stores);
    // The memory paths, each type and width at a few scales: unaligned, across a page (4 KB and
    // 64 KB), the uncached mirror, and the two ends of the slow range's check (the last bytes
    // below it are plain memory here only if committed: 0x817FFFFx is MEM1's end, plain).
    unsigned bad_path = 0;
    for (const unsigned type : {4u, 5u, 6u, 7u})
        for (const unsigned scale : {0u, 3u, 31u, 32u, 60u})
            for (const uint32_t base : {0x80100FFFu, 0x8010FFFDu, 0x80100FFEu, 0x817FFFFCu, 0xC0100FFFu, 0xC1000003u})
                for (const bool w : {false, true}) {
                    const uint32_t g = type << 16 | scale << 24 | type | scale << 8;
                    c.gqr[2] = g;
                    const uint32_t plain = (base & 0x3FFFFFFFu) | 0x80000000u;
                    for (int r = 0; r < 64; ++r) {
                        uint8_t bytes[4];
                        for (uint8_t& b : bytes) b = static_cast<uint8_t>(rnd());
                        std::memcpy(c.mem + plain, bytes, 4);
                        float s0 = -7.0f, s1 = -7.0f;
                        qilin::rt::psq_load_s(m, base, 2, g, w, s0, s1);
                        V q = ps::make(-9.0f, -9.0f);
                        qilin::rt::psq_load_v(m, base, 2, g, w, q);
                        bad_path += !same(q, s0, s1);
                        const float v0 = r % 2 ? operand() : static_cast<float>(static_cast<int32_t>(rnd()) >> (rnd() % 31)),
                                    v1 = r % 3 ? operand() : static_cast<float>(static_cast<int32_t>(rnd()) >> (rnd() % 31));
                        qilin::rt::psq_store_s(m, base, 2, g, w, v0, w ? 0.0f : v1);
                        uint8_t want[4];
                        std::memcpy(want, c.mem + plain, 4);
                        std::memcpy(c.mem + plain, bytes, 4);
                        qilin::rt::psq_store_v(m, base, 2, g, w, ps::make(v0, v1));
                        bad_path += std::memcmp(want, c.mem + plain, 4) != 0;
                    }
                }
    CHECK(bad_path == 0);
}

}  // namespace

int main() {
    test_operations();
    test_fetch();
    test_psq();
    test_psq0();
    test_psq_ints();
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("ps: all tests passed ({})", QILIN_PS_IMPL == 1 ? "SSE" : QILIN_PS_IMPL == 2 ? "NEON" : "pairs");
    return 0;
}
