// Self-contained tests: SHA-256, a synthetic DOL built in memory, the
// Broadway decoder, and function discovery on a synthetic program. No game files required (runs in CI).
#include <initializer_list>
#include <limits>
#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "cfg.hpp"
#include "decoder.hpp"
#include "dol.hpp"
#include "lift.hpp"
#include "rel.hpp"
#include "idle.hpp"
#include "qilin/rt/cpu.hpp"
#include "qilin/rt/memory.hpp"
#include "qilin/rt/native_math.hpp"
#include "qilin/rt/native_memory.hpp"
#include "sha256.hpp"

using namespace qilin;

namespace {

int failures = 0;
#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

void put_be32(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 24);
    d[o + 1] = static_cast<uint8_t>(v >> 16);
    d[o + 2] = static_cast<uint8_t>(v >> 8);
    d[o + 3] = static_cast<uint8_t>(v);
}

// ---------------------------------------------------------------- SHA-256

std::vector<uint8_t> pattern(size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(i * 7 + 3);
    return v;
}

void test_native_memory() {
    constexpr uint32_t base = 0x80010000u;
    rt::GuestMemory mem;
    const bool mapped = mem.reserve() && mem.commit(base, 4096);
    CHECK(mapped);
    if (!mapped) return;
    rt::Cpu c{};
    c.mem = mem.base();
    auto* bytes = c.mem + base;
    c.r[3] = base + 3;
    c.r[4] = 0xFFBC;
    c.r[5] = 65;
    CHECK(rt::try_native_fill_mem(c));
    CHECK(c.r[6] == base + 67 && c.r[7] == 0xBCBCBCBCu);
    CHECK(c.r[0] == 0xBCBCBC00u && c.r[3] == 0 && c.r[4] == base + 64);
    CHECK(std::all_of(bytes + 3, bytes + 68, [](uint8_t v) { return v == 0xBC; }));
    CHECK(bytes[2] == 0 && bytes[68] == 0);
    for (unsigned i = 0; i < 64; ++i) bytes[i] = static_cast<uint8_t>(i);
    c.r[3] = base + 8;
    c.r[4] = base;
    c.r[5] = 48;
    CHECK(rt::try_native_memcpy_2007(c));
    CHECK(c.r[3] == base + 8 && bytes[8] == 0 && bytes[55] == 47 && bytes[56] == 56);
    c.r[3] = 0x90010000u;
    c.r[4] = base;
    c.r[5] = 64;
    CHECK(!rt::try_native_memcpy_2007(c));  // GameCube has no MEM2.
}

void test_sha256() {
    CHECK(sha256_hex({}) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string_view abc = "abc";
    CHECK(sha256_hex({reinterpret_cast<const uint8_t*>(abc.data()), abc.size()}) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // Padding edges: the length fits in the last block, just doesn't, and exact blocks.
    CHECK(sha256_hex(pattern(55)) == "e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b");
    CHECK(sha256_hex(pattern(56)) == "4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27");
    CHECK(sha256_hex(pattern(63)) == "81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055");
    CHECK(sha256_hex(pattern(64)) == "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241");
    CHECK(sha256_hex(pattern(119)) == "9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e");
    CHECK(sha256_hex(pattern(1000)) == "1e9bc38cbf860b9ec31918b065f9b52476c549a782e0e7990bed8ce3868d2371");
    const std::vector<uint8_t> million(1000000, 'a');
    CHECK(sha256_hex(million) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

// The SDK routines the native paths replace, step by step as their instructions run
// (each loop, register and CR field as the PowerPC code leaves it), against the native
// paths from random states: registers, CR, XER, CTR, FPRs and memory must agree, and a
// call the native path declines must leave everything as it was (the lifted body then
// runs from the start).
namespace sdk_model {

uint32_t rotl(uint32_t v, unsigned n) { return n ? (v << n) | (v >> (32 - n)) : v; }
void set_field(rt::Cpu& c, unsigned f, uint32_t v) {
    const unsigned shift = 28 - 4 * f;
    c.cr = (c.cr & ~(0xFu << shift)) | (v << shift);
}
void cr0_record(rt::Cpu& c, uint32_t v) { set_field(c, 0, rt::record(v, c.xer_so)); }
// addic. rX,rX,-1
void decrement(rt::Cpu& c, uint32_t& r) {
    c.xer_ca = r != 0;
    --r;
    cr0_record(c, r);
}
void store32(rt::Cpu& c, uint32_t a, uint32_t v) {
    v = std::byteswap(v);
    std::memcpy(c.mem + a, &v, 4);
}

// The 2007 SDK's memcpy: a byte loop, backwards when the source is below the destination.
void memcpy_2007(rt::Cpu& c) {
    auto& r = c.r;
    set_field(c, 0, rt::compare_unsigned(r[4], r[3], c.xer_so));
    const bool back = r[4] < r[3];
    if (back) {
        r[4] += r[5];
        r[6] = r[3] + r[5];
    } else {
        r[4] -= 1;
        r[6] = r[3] - 1;
    }
    r[5] += 1;
    for (;;) {
        decrement(c, r[5]);
        if (r[5] == 0) return;
        if (back) {
            r[0] = c.mem[--r[4]];
            c.mem[--r[6]] = static_cast<uint8_t>(r[0]);
        } else {
            r[0] = c.mem[++r[4]];
            c.mem[++r[6]] = static_cast<uint8_t>(r[0]);
        }
    }
}

void strlen(rt::Cpu& c) {
    auto& r = c.r;
    r[4] = r[3] - 1;
    r[3] = UINT32_MAX;
    do {
        r[0] = c.mem[++r[4]];
        r[3] += 1;
        set_field(c, 0, rt::compare_signed(static_cast<int32_t>(r[0]), 0, c.xer_so));
    } while (r[0] != 0);
}

void strncmp(rt::Cpu& c) {
    auto& r = c.r;
    r[3] -= 1;
    r[4] -= 1;
    r[6] = r[5] + 1;
    for (;;) {
        decrement(c, r[6]);
        if (r[6] == 0) break;
        r[0] = c.mem[++r[3]];
        r[5] = c.mem[++r[4]];
        set_field(c, 0, rt::compare_unsigned(r[0], r[5], c.xer_so));
        if (r[0] != r[5]) {
            r[3] = r[0] - r[5];
            return;
        }
        set_field(c, 0, rt::compare_signed(static_cast<int32_t>(r[0]), 0, c.xer_so));
        if (r[0] == 0) break;
    }
    r[3] = 0;
}

// The GameCube SDK's __fill_mem: as the RVL one, with its registers placed differently.
void fill_mem_gc(rt::Cpu& c) {
    auto& r = c.r;
    set_field(c, 0, rt::compare_unsigned(r[5], 32, c.xer_so));
    r[4] &= 0xFF;
    r[6] = r[3] - 1;
    r[7] = r[4];
    if (r[5] >= 32) {
        r[0] = ~r[6];
        r[3] = r[0] & 3;
        cr0_record(c, r[3]);
        if (r[3] != 0) {
            r[5] -= r[3];
            do {
                decrement(c, r[3]);
                c.mem[++r[6]] = static_cast<uint8_t>(r[7]);
            } while (r[3] != 0);
        }
        set_field(c, 0, rt::compare_unsigned(r[7], 0, c.xer_so));
        if (r[7] != 0) {
            r[3] = rotl(r[7], 24) & 0xFF000000u;
            r[0] = rotl(r[7], 16) & 0xFFFF0000u;
            r[4] = rotl(r[7], 8) & 0xFFFFFF00u;
            r[0] = r[3] | r[0];
            r[0] = r[4] | r[0];
            r[7] = r[7] | r[0];
        }
        r[3] = r[5] >> 5;
        cr0_record(c, r[3]);
        r[4] = r[6] - 3;
        if (r[3] != 0) {
            do {
                store32(c, r[4] + 4, r[7]);
                decrement(c, r[3]);
                for (uint32_t k = 8; k < 32; k += 4) store32(c, r[4] + k, r[7]);
                r[4] += 32;
                store32(c, r[4], r[7]);
            } while (r[3] != 0);
        }
        r[3] = (r[5] >> 2) & 7;
        cr0_record(c, r[3]);
        if (r[3] != 0) {
            do {
                decrement(c, r[3]);
                r[4] += 4;
                store32(c, r[4], r[7]);
            } while (r[3] != 0);
        }
        r[6] = r[4] + 3;
        r[5] &= 3;
    }
    set_field(c, 0, rt::compare_unsigned(r[5], 0, c.xer_so));
    if (r[5] == 0) return;
    do {
        decrement(c, r[5]);
        c.mem[++r[6]] = static_cast<uint8_t>(r[7]);
    } while (r[5] != 0);
}

}  // namespace sdk_model

std::string cpu_difference(const rt::Cpu& a, const rt::Cpu& b) {
    for (unsigned n = 0; n < 32; ++n)
        if (a.r[n] != b.r[n]) return std::format("r{} {:08X} vs {:08X}", n, a.r[n], b.r[n]);
    if (a.cr != b.cr) return std::format("cr {:08X} vs {:08X}", a.cr, b.cr);
    if (a.xer() != b.xer()) return std::format("xer {:08X} vs {:08X}", a.xer(), b.xer());
    if (a.ctr != b.ctr) return std::format("ctr {:08X} vs {:08X}", a.ctr, b.ctr);
    if (a.lr != b.lr) return "lr";
    for (unsigned n = 0; n < 32; ++n) {
        if (std::bit_cast<uint64_t>(a.ps0[n]) != std::bit_cast<uint64_t>(b.ps0[n])) return std::format("f{}", n);
        if (std::bit_cast<uint64_t>(a.ps1[n]) != std::bit_cast<uint64_t>(b.ps1[n])) return std::format("f{} ps1", n);
    }
    return {};
}

// The matrix natives (native_math.hpp): each answer is the one the console's arithmetic gives
// (fp::madd_s and the like, an operation at a time in the original's order), and numbers that aren't
// ordinary, slow addresses and overlaps are left to the lifted original with nothing written.
void test_native_math() {
    constexpr uint32_t base = 0x80010000u, unit = base + 0x800u, a = base + 0x100u, b = base + 0x140u, out = base + 0x180u;
    rt::GuestMemory mem;
    const bool mapped = mem.reserve() && mem.commit(base, 4096);
    CHECK(mapped);
    if (!mapped) return;
    rt::Cpu cpu{};
    cpu.mem = mem.base();
    const rt::Mem m{cpu.mem, cpu};
    const auto put = [&](uint32_t at, float f) { rt::write32_stack(m, at, rt::fp::fbits(f)); };
    const auto get = [&](uint32_t at) { return rt::fp::ffrom(rt::read32_stack(m, at)); };
    const auto same = [&](uint32_t at, float f) { return rt::read32_stack(m, at) == rt::fp::fbits(f); };
    put(unit, 0.0f), put(unit + 4, 1.0f);
    for (uint32_t i = 0; i < 12; ++i) put(a + 4 * i, float(int(i * 7 % 11) - 5) / 3.0f), put(b + 4 * i, float(int(i * 5 % 13) - 6) / 7.0f);
    const auto args = [&](uint32_t r3, uint32_t r4, uint32_t r5) { cpu.r[1] = base + 0xF00u, cpu.r[3] = r3, cpu.r[4] = r4, cpu.r[5] = r5; };

    args(a, b, out);
    const bool native = rt::try_native_mtx_concat<unit>(cpu);  // (not without the fused instruction)
    if (native) {
        bool right = true;
        for (uint32_t row = 0; row < 3; ++row)
            for (uint32_t col = 0; col < 4; ++col) {
                const auto x = [&](uint32_t k) { return get(a + 16 * row + 4 * k); };
                float r = rt::fp::mul_s(get(b + 4 * col), x(0));
                r = rt::fp::madd_s(get(b + 16 + 4 * col), x(1), r, false);
                r = rt::fp::madd_s(get(b + 32 + 4 * col), x(2), r, false);
                if (col >= 2) r = rt::fp::madd_s(col == 3 ? 1.0f : 0.0f, x(3), r, false);
                right &= same(out + 16 * row + 4 * col, r);
            }
        CHECK(right);
        CHECK(cpu.r[6] == unit && cpu.ps0[12] == double(get(out)) && cpu.ps1[31] == 1.0);

        for (uint32_t i = 0; i < 3; ++i) put(b + 4 * i, float(i) + 0.3f);
        args(a, b, out);
        CHECK(rt::try_native_mtx_mult_vec(cpu));
        for (uint32_t row = 0; row < 3; ++row) {
            const auto x = [&](uint32_t k) { return get(a + 16 * row + 4 * k); };
            const float even = rt::fp::madd_s(x(2), get(b + 8), rt::fp::mul_s(x(0), get(b)), false);
            const float odd = rt::fp::madd_s(x(3), 1.0f, rt::fp::mul_s(x(1), get(b + 4)), false);
            CHECK(same(out + 4 * row, rt::fp::add_s(even, odd)));
        }

        args(a, out, 0);
        CHECK(rt::try_native_mtx_copy(cpu) && std::memcmp(cpu.mem + a, cpu.mem + out, 48) == 0);
        args(a, out, 0);
        cpu.ps0[1] = 2.5, cpu.ps0[2] = -0.75, cpu.ps0[3] = 8.0;
        CHECK(rt::try_native_mtx_trans_apply(cpu));
        CHECK(same(out + 12, get(a + 12) + 2.5f) && same(out + 28, get(a + 28) - 0.75f) && same(out + 44, get(a + 44) + 8.0f) && same(out, get(a)));
    }
    // What they leave alone.
    const auto refused = [&](uint32_t r3, uint32_t r4, uint32_t r5) {
        const std::vector<uint8_t> before(cpu.mem + base, cpu.mem + base + 4096);
        const auto all = [&](auto routine) {
            args(r3, r4, r5);
            cpu.ps0[1] = cpu.ps0[2] = cpu.ps0[3] = 1.0;
            return !routine(cpu) && cpu.r[1] == base + 0xF00u && cpu.r[3] == r3 && std::equal(before.begin(), before.end(), cpu.mem + base);
        };
        return all([](rt::Cpu& c) { return rt::try_native_mtx_concat<unit>(c); }) && all([](rt::Cpu& c) { return rt::try_native_mtx_copy(c); }) &&
               all([](rt::Cpu& c) { return rt::try_native_mtx_trans_apply(c); }) &&
               all([](rt::Cpu& c) { return rt::try_native_mtx_mult_vec(c); });
    };
    CHECK(refused(0xC0010100u, b, out));
    cpu.gqr[0] = 0x00040004u;
    CHECK(refused(a, b, out));
    cpu.gqr[0] = 0;
    for (const uint32_t odd : {0x7FC00000u, 0x7FA00001u, 0xFF800000u, 0x00000001u, 0x00800000u}) {
        rt::write32_stack(m, a, odd);
        put(b, 1.0f);
        CHECK(refused(a, b, out));
    }
}

#if defined(QILIN_NATIVE_MATH)
// The loops that turn a model's vertices (native_math.hpp) against the console's arithmetic, a number at a
// time in the original's order. The routines give the last vertices, and those with numbers that aren't
// ordinary, to the original: `turn_model`, here.
template <rt::native::Turn how>
void turn_model(rt::Cpu& c) {
    using rt::native::Turn;
    const rt::Mem m{c.mem, c};
    const auto get = [&](uint32_t at) { return rt::fp::ffrom(rt::read32(m, at)); };
    uint32_t& count = c.r[how == Turn::plain ? 6 : 7];
    const float from = rt::fp::pow2f(-rt::fp::signed_scale((c.gqr[2] >> 24) & 63)), to = rt::fp::pow2f(rt::fp::signed_scale((c.gqr[2] >> 8) & 63));
    const float weight_from = rt::fp::pow2f(-rt::fp::signed_scale((c.gqr[3] >> 24) & 63));
    const auto half = [&](uint32_t at, float k) { return float(int16_t(rt::read16(m, at))) * k; };
    for (; count; --count, c.r[5] += 12) {
        uint32_t out = c.r[4];
        float weight = 1.0f, v[6], r[6];
        if constexpr (how != Turn::plain) weight = half(c.r[6] + 2, weight_from);
        if constexpr (how == Turn::added) out += 12 * rt::read16(m, c.r[6]);
        else c.r[4] += 12;
        for (uint32_t i = 0; i < 6; ++i) v[i] = half(c.r[5] + 2 * i, from);
        for (uint32_t i = 0; i < 6; ++i) {
            const uint32_t row = i % 3;
            const float* const a = v + i - row;
            float s = i < 3 ? rt::fp::madd_s(get(c.r[3] + 4 * row), a[0], get(c.r[3] + 36 + 4 * row), false) : rt::fp::mul_s(get(c.r[3] + 4 * row), a[0]);
            s = rt::fp::madd_s(get(c.r[3] + 12 + 4 * row), a[1], s, false);
            s = rt::fp::madd_s(get(c.r[3] + 24 + 4 * row), a[2], s, false);
            if constexpr (how == Turn::weighted) s = rt::fp::mul_s(s, weight);
            if constexpr (how == Turn::added) s = rt::fp::madd_s(s, weight, half(out + 2 * i, from), false);
            r[i] = s;
        }
        for (uint32_t i = 0; i < 6; ++i) rt::write16(m, out + 2 * i, uint32_t(rt::fp::scale_and_clamp(r[i], to, -32768.0f, 32767.0f)));
        if constexpr (how != Turn::plain) c.r[6] += 4;
    }
    c.ctr = 0;
}
void test_native_turn() {
    using rt::native::Turn;
    constexpr uint32_t base = 0x80020000u, matrix = base, in = base + 0x100u, entries = base + 0x1000u, out = base + 0x2000u, stack = base + 0x7F00u;
    constexpr uint32_t vertices = 200, places = 300;
    rt::GuestMemory mem;
    const bool mapped = mem.reserve() && mem.commit(base, 0x8000);
    CHECK(mapped);
    if (!mapped) return;
    rt::Cpu cpu{};
    cpu.mem = mem.base();
    const rt::Mem m{cpu.mem, cpu};
    uint32_t seed = 4711;
    const auto random = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    const auto start = [&](Turn how, uint32_t many) {
        cpu = rt::Cpu{};
        cpu.mem = mem.base();
        cpu.gqr[2] = 0x08070807u, cpu.gqr[3] = 0x0E070E07u;
        cpu.r[1] = stack, cpu.r[3] = matrix, cpu.r[4] = out, cpu.r[5] = in;
        cpu.r[how == Turn::plain ? 7 : 6] = entries, cpu.r[how == Turn::plain ? 6 : 7] = many;
    };
    constexpr uint32_t kOdd[] = {0x7FC00000u, 0xFFC00000u, 0x7F800000u, 0xFF800000u, 0x00000001u, 0x00800000u, 0x7F7FFFFFu, 0x80000000u};
    constexpr std::integral_constant<Turn, Turn::plain> plain;
    constexpr std::integral_constant<Turn, Turn::weighted> weighted;
    constexpr std::integral_constant<Turn, Turn::added> added;
    for (uint32_t round = 0; round < 60; ++round) {
        for (uint32_t i = 0; i < 12; ++i) rt::write32(m, matrix + 4 * i, rt::fp::fbits((float(random() % 2001) - 1000.0f) * (i < 9 ? 1e-3f : round % 5 ? 0.05f : 5.0f)));  // (past 16 bits too)
        if (round % 6 == 5) rt::write32(m, matrix + random() % 12 * 4, kOdd[random() % std::size(kOdd)]);
        for (uint32_t at = in; at < out + 12 * places; at += 2) rt::write16(m, at, random() % 7 ? random() : 0);
        for (uint32_t v = 0; v <= vertices; ++v) rt::write16(m, entries + 4 * v, random() % places), rt::write16(m, entries + 4 * v + 2, random() % 0x4001u);
        const std::vector<uint8_t> before(cpu.mem + base, cpu.mem + base + 0x8000);
        const auto both = [&](auto kind, bool (*native)(rt::Cpu&)) -> bool {
            constexpr Turn how = decltype(kind)::value;
            std::copy(before.begin(), before.end(), cpu.mem + base);
            const uint32_t many = rt::native::kFewestTurned + random() % (vertices - rt::native::kFewestTurned);
            start(how, many);
            if (!native(cpu)) return false;  // (no fused instruction here)
            const std::vector<uint8_t> written(cpu.mem + base, cpu.mem + base + 0x8000);
            const rt::Cpu after = cpu;
            std::copy(before.begin(), before.end(), cpu.mem + base);
            start(how, many);
            turn_model<how>(cpu);
            CHECK(std::equal(written.begin(), written.end(), cpu.mem + base));
            CHECK(after.r[4] == cpu.r[4] && after.r[5] == cpu.r[5] && after.r[how == Turn::plain ? 6 : 7] == many - 1);
            return true;
        };
        if (!both(plain, rt::try_native_turn<turn_model<Turn::plain>>)) return;
        both(weighted, rt::try_native_turn_weighted<turn_model<Turn::weighted>>);
        both(added, rt::try_native_turn_added<turn_model<Turn::added>>);
    }
    // What they leave alone.
    const std::vector<uint8_t> before(cpu.mem + base, cpu.mem + base + 0x8000);
    const auto refused = [&](auto change) -> bool {
        const auto one = [&](auto kind, bool (*native)(rt::Cpu&)) -> bool {
            constexpr Turn how = decltype(kind)::value;
            start(how, 50);
            change(cpu);
            return !native(cpu) && std::equal(before.begin(), before.end(), cpu.mem + base);
        };
        return one(plain, rt::try_native_turn<turn_model<Turn::plain>>) &&
               one(weighted, rt::try_native_turn_weighted<turn_model<Turn::weighted>>) &&
               one(added, rt::try_native_turn_added<turn_model<Turn::added>>);
    };
    CHECK(refused([](rt::Cpu& c) { c.gqr[2] = 0x08060807u; }));
    CHECK(refused([](rt::Cpu& c) { c.gqr[2] = 0; }));
    CHECK(refused([](rt::Cpu& c) { c.r[4] = 0xC0000000u; }));
    CHECK(refused([](rt::Cpu& c) { c.r[4] = matrix; c.r[3] = c.r[4] + 12 * 40; c.r[6] = c.r[6] == 50 ? 50 : matrix + 12 * 40; }));
    CHECK(refused([](rt::Cpu& c) { (c.r[6] == 50 ? c.r[6] : c.r[7]) = 5; }));
}
// The movie player's colours (native_math.hpp) against its loop a pixel at a time, table by table. The routine gives
// the last row of tiles to the original: `colours_model`, here.
constexpr uint32_t kColourTables = 0x80030000u, kColourAlpha = kColourTables + 0x1400u;
uint32_t g_colour_rows = 0;  // the rows of tiles the model was asked for
void colours_model(rt::Cpu& c) {
    const rt::Mem m{c.mem, c};
    const auto word = [&](uint32_t at) { return rt::read32(m, at); };
    const auto entry = [&](uint32_t table, uint8_t i) { return rt::fp::ffrom(word(kColourTables + 1024 * table + 4 * i)); };
    const auto byte = [](float f) { return static_cast<uint8_t>(rt::fp::scale_and_clamp(f, 1.0f, 0.0f, 255.0f)); };
    const uint32_t luma = word(c.r[3]), blue = word(c.r[3] + 4), red = word(c.r[3] + 8), width = word(c.r[3] + 12) / 4 * 4, chroma = word(c.r[3] + 16) / 2 * 2;
    const uint32_t out = word(c.r[4]), rows = word(c.r[4] + 8) / 4, gap = (word(c.r[4] + 12) - word(c.r[3] + 12)) * 4 / 16 * 16 * 4;
    for (uint32_t y = 0; y < rows * 4; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t u = c.mem[blue + y / 2 * chroma + x / 2], v = c.mem[red + y / 2 * chroma + x / 2];
            const float l = entry(4, c.mem[luma + y * width + x]);
            uint8_t* const at = c.mem + out + y / 4 * (16 * width + gap) + x / 4 * 64 + y % 4 * 8 + x % 4 * 2;
            at[0] = byte(rt::fp::ffrom(word(kColourAlpha))), at[1] = byte(l + entry(0, v));
            at[32] = byte(l + (entry(1, v) + entry(3, u))), at[33] = byte(l + entry(2, u));
        }
    g_colour_rows = rows;
    c.r[8] = rows;
}
void test_native_colours() {
    constexpr uint32_t base = kColourTables, size = 0x40000u, from = base + 0x1800u, to = from + 32, stack = base + 0x2800u, planes = base + 0x3000u, texture = base + 0x20000u;
    rt::GuestMemory mem;
    const bool mapped = mem.reserve() && mem.commit(base, size);
    CHECK(mapped);
    if (!mapped) return;
    rt::Cpu cpu{};
    cpu.mem = mem.base();
    const rt::Mem m{cpu.mem, cpu};
    uint32_t seed = 815;
    const auto random = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    constexpr float factors[5] = {1.596f, -0.813f, 2.017f, -0.392f, 1.164f};  // (video's usual ones)
    for (uint32_t t = 0; t < 5; ++t)
        for (int i = 0; i < 256; ++i) rt::write32(m, base + 1024 * t + 4 * uint32_t(i), rt::fp::fbits(rt::fp::mul_s(factors[t], float(i - (t == 4 ? 16 : 128)))));
    rt::write32(m, kColourAlpha, rt::fp::fbits(255.0f));
    for (uint32_t at = planes; at < base + size; ++at) cpu.mem[at] = uint8_t(random());
    const auto start = [&](uint32_t width, uint32_t height, uint32_t chroma, uint32_t out_width) {
        cpu.r[1] = stack, cpu.r[3] = from, cpu.r[4] = to;
        const uint32_t frame[] = {planes, planes + 0x10000u, planes + 0x16000u, width, chroma}, picture[] = {texture, 0, height, out_width};
        for (uint32_t i = 0; i < std::size(frame); ++i) rt::write32(m, from + 4 * i, frame[i]);
        for (uint32_t i = 0; i < std::size(picture); ++i) rt::write32(m, to + 4 * i, picture[i]);
    };
    static constexpr auto native = rt::try_native_movie_colours<colours_model, kColourTables, kColourAlpha>;
    const auto now = [&] { return std::vector<uint8_t>(cpu.mem + base, cpu.mem + base + size); };
    for (uint32_t round = 0; round < 40; ++round) {
        const uint32_t width = 16 + random() % 180, height = 8 + random() % 120, chroma = round % 3 ? width / 2 + 2 : width + random() % 9, wider = round % 4 ? 0 : random() % 24;
        start(width, height, chroma, width + wider);
        const std::vector<uint8_t> before = now();
        if (!native(cpu)) return;  // (no vectors here)
        CHECK(g_colour_rows == 1 && cpu.r[8] == height / 4);
        rt::write32_stack(m, stack - 288 + 8, 0);  // (the frame's count, which the model doesn't write)
        const std::vector<uint8_t> written = now();
        std::copy(before.begin(), before.end(), cpu.mem + base);
        start(width, height, chroma, width + wider);
        colours_model(cpu);
        rt::write32_stack(m, stack - 288 + 8, 0);
        CHECK(written == now());
    }
    // The texture right behind the last plane.
    start(64, 64, 32, 64);
    rt::write32(m, from + 8, texture - 32 * 32);
    CHECK(native(cpu));
    // What it leaves alone.
    const auto refused = [&](uint32_t at, uint32_t value) {
        start(64, 64, 32, 64);
        const uint32_t was = rt::read32(m, at);
        rt::write32(m, at, value);
        const std::vector<uint8_t> before = now();
        const bool no = !native(cpu) && before == now() && cpu.r[3] == from && cpu.r[4] == to;
        rt::write32(m, at, was);
        return no;
    };
    CHECK(refused(to + 8, 4));                                      // one row of tiles: the original's
    CHECK(refused(to, texture + 4));                                // the original clears whole blocks of 32 bytes
    CHECK(refused(to, planes + 64));                                // over what it reads
    CHECK(refused(to, 0xC0000000u));                                // uncached
    CHECK(refused(from + 12, 0xFFFFFFF0u));                         // a width below 0
    CHECK(refused(base + 4 * 77, 0x3F800000u));                     // a table that isn't a line
    CHECK(refused(base + 4096 + 4 * 17, 0x7F800000u));              // ... or has no factor
}
#else
void test_native_turn() {}
void test_native_colours() {}
#endif

void test_native_memory_model() {
    // Windows of MEM1, one ending where it does (an access past it faults).
    struct Window {
        uint32_t lo, hi, bank_end;
    };
    static constexpr Window windows[] = {{0x80100000u, 0x80110000u, 0x81800000u}, {0x817F0000u, 0x81800000u, 0x81800000u}};
    rt::GuestMemory mem;
    bool mapped = mem.reserve();
    for (const Window& w : windows) mapped = mapped && mem.commit(w.lo, w.hi - w.lo);
    CHECK(mapped);
    if (!mapped) return;

    enum Kind { kCopy, kFill, kString, kCompare, kStringCompare };
    struct Routine {
        const char* name;
        bool (*native)(rt::Cpu&);
        void (*model)(rt::Cpu&);
        Kind kind;
        uint32_t min_size;
    };
    static constexpr Routine routines[] = {
        {"memcpy_2007", rt::try_native_memcpy_2007, sdk_model::memcpy_2007, kCopy, 16},
        {"fill_mem", rt::try_native_fill_mem, sdk_model::fill_mem_gc, kFill, 32},
        {"strlen", rt::try_native_strlen, sdk_model::strlen, kString, 0},
        {"strncmp", rt::try_native_strncmp, sdk_model::strncmp, kStringCompare, 1},
    };
    std::mt19937 rng(20261209);
    auto below = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    std::vector<uint8_t> before, after;
    for (const Routine& routine : routines) {
        unsigned failed = 0, accepted = 0;
        for (unsigned trial = 0; trial < 3000 && failed < 3; ++trial) {
            const Window& w = windows[below(std::size(windows))];
            const uint32_t room = w.hi - w.lo;
            // The size: often just above the native path's minimum, sometimes below it.
            uint32_t size = below(4) == 0 ? routine.min_size + below(80) : below(8) == 0 ? below(routine.min_size + 1) : below(6000);
            if (routine.kind == kString) size = below(3) == 0 ? below(40) : below(3000);
            // The first range; the second near it (overlapping, for copies) or anywhere in the
            // window; or one ending at the bank's end, or just past it.
            uint32_t a = w.lo + 64 + below(room - size - 128);
            uint32_t b = below(2) ? a + below(96) - 48 : w.lo + 64 + below(room - size - 128);
            if (b < w.lo || b > w.hi - size) b = a;
            if (w.hi == w.bank_end && below(3) == 0)
                a = w.hi - size - below(3) + (routine.kind != kString && below(4) == 0 ? 3 : 0);
            if (below(2)) std::swap(a, b);
            const bool two = routine.kind == kCopy || routine.kind == kCompare || routine.kind == kStringCompare;
            const bool past_end = (two ? std::max(a, b) : a) > w.hi - size;
            const bool uncached = below(40) == 0;

            rt::Cpu c0{};
            for (uint32_t& r : c0.r) r = static_cast<uint32_t>(rng());
            c0.cr = static_cast<uint32_t>(rng());
            c0.set_xer(static_cast<uint32_t>(rng()));
            c0.ctr = static_cast<uint32_t>(rng());
            c0.lr = static_cast<uint32_t>(rng());
            for (unsigned n = 0; n < 32; ++n) {
                c0.ps0[n] = std::bit_cast<double>((uint64_t{rng()} << 32) | rng());
                c0.ps1[n] = std::bit_cast<double>((uint64_t{rng()} << 32) | rng());
            }
            c0.mem = mem.base();
            uint8_t* const m = mem.base();
            // The bytes the routine may see, with the ranges' surroundings, in the window.
            const uint32_t low = two ? std::min(a, b) : a;
            const uint32_t span_lo = low - std::min(low - w.lo, 32u);
            const uint32_t span_hi = std::min(w.hi, std::max(a, two ? b : a) + size + 32);
            for (uint32_t x = span_lo; x < span_hi; ++x) m[x] = static_cast<uint8_t>(rng());
            bool expect = size >= routine.min_size && !past_end;
            switch (routine.kind) {
            case kCopy:
                break;
            case kFill:
                c0.r[3] = a, c0.r[5] = size;
                if (below(4) == 0) c0.r[4] &= ~0xFFu;
                break;
            case kString:
                // A terminator at `size`, or none before the bank's end.
                for (uint32_t x = a; x < a + size; ++x) m[x] |= m[x] ? 0 : 0x20;
                if (a + size < w.hi) m[a + size] = 0;
                else expect = false;
                if (w.hi == w.bank_end && below(4) == 0) {
                    for (uint32_t x = a; x < w.hi; ++x) m[x] |= m[x] ? 0 : 1;
                    expect = false;
                }
                c0.r[3] = a;
                break;
            case kCompare:
            case kStringCompare:
                if (past_end) break;
                std::memmove(m + b, m + a, size);
                if (routine.kind == kStringCompare)
                    for (uint32_t x = 0; x < size; ++x) m[a + x] = m[b + x] = std::max<uint8_t>(m[a + x], 1);
                if (size && below(3)) m[b + below(size)] ^= static_cast<uint8_t>(1 + below(255));  // a difference
                if (size && routine.kind == kStringCompare && below(2)) m[a + below(size)] = 0;   // a terminator
                if (size && routine.kind == kStringCompare && below(3) == 0) m[b + below(size)] = 0;
                break;
            }
            if (two) c0.r[3] = routine.kind == kCopy ? b : a, c0.r[4] = routine.kind == kCopy ? a : b, c0.r[5] = size;
            if (uncached) {
                c0.r[3] += 0x40000000u;
                expect = false;
            }

            before.assign(m + span_lo, m + span_hi);
            rt::Cpu native = c0;
            const bool took = routine.native(native);
            after.assign(m + span_lo, m + span_hi);
            std::memcpy(m + span_lo, before.data(), before.size());
            rt::Cpu model = c0;
            std::string why;
            if (took != expect) {
                why = std::format("native path {} (expected {})", took ? "taken" : "declined", expect ? "taken" : "declined");
            } else if (!took) {
                why = cpu_difference(native, c0);
                if (why.empty() && after != before) why = "memory changed";
            } else {
                ++accepted;
                routine.model(model);
                why = cpu_difference(native, model);
                if (why.empty() && !std::equal(after.begin(), after.end(), m + span_lo)) why = "memory differs";
            }
            if (!why.empty()) {
                ++failed;
                std::println(stderr, "native {}: trial {}: {:08X} {:08X} {}: {}", routine.name, trial, c0.r[3], c0.r[4], c0.r[5], why);
                ++failures;
            }
        }
        CHECK(accepted > 500);  // (the cases above reach the native paths)
    }
}

// ---------------------------------------------------------------- DOL

// A synthetic DOL: code at 0x80003100, data at 0x80005000, a small-data
// section inside the BSS range (as Wii linkers lay them out), BSS 0x80006000-0x80007000.
struct SyntheticDol {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x400, 0);

    SyntheticDol() {
        section(0, 0x100, 0x80003100, 0x100);   // text0
        section(7, 0x200, 0x80005000, 0x100);   // data0
        section(8, 0x300, 0x80006800, 0x40);    // data1, inside BSS
        put_be32(bytes, 0xD8, 0x80006000);      // BSS
        put_be32(bytes, 0xDC, 0x1000);
        put_be32(bytes, 0xE0, 0x80003100);      // entry
        for (size_t i = 0x100; i < 0x200; i += 4) put_be32(bytes, i, 0x60000000);  // ori r0,r0,0
        put_be32(bytes, 0x100, 0x38600001);     // addi r3,0,1
        for (size_t i = 0x200; i < 0x340; ++i) bytes[i] = static_cast<uint8_t>(i);  // data0, data1
    }
    void section(unsigned slot, uint32_t offset, uint32_t address, uint32_t size) {
        put_be32(bytes, 4 * slot, offset);
        put_be32(bytes, 0x48 + 4 * slot, address);
        put_be32(bytes, 0x90 + 4 * slot, size);
    }
};

void test_rel() {
    constexpr uint32_t base = 0x80008000u, bss = 0x80018000u, external = 0x80003104u;
    std::vector<uint8_t> bytes(0xD0);
    put_be32(bytes, 0x00, 1);
    put_be32(bytes, 0x0C, 3);
    put_be32(bytes, 0x10, 0x4C);
    put_be32(bytes, 0x1C, 3);
    put_be32(bytes, 0x20, 0x20);
    put_be32(bytes, 0x28, 0x80);
    put_be32(bytes, 0x2C, 16);
    bytes[0x30] = 1; // prolog at section 1, offset 0
    put_be32(bytes, 0x40, 8);
    put_be32(bytes, 0x44, 32);
    put_be32(bytes, 0x54, 0x71); // executable section at file offset 0x70
    put_be32(bytes, 0x58, 16);
    put_be32(bytes, 0x60, 32);   // BSS section size, with no file offset
    put_be32(bytes, 0x70, 0x3C600000); // lis r3,0
    put_be32(bytes, 0x74, 0x38630000); // addi r3,r3,0
    put_be32(bytes, 0x7C, 0x48000001); // bl with a relocation
    put_be32(bytes, 0x80, 1);
    put_be32(bytes, 0x84, 0x90);
    put_be32(bytes, 0x8C, 0xB8);
    const auto record = [&](std::size_t at, uint16_t delta, uint8_t type, uint8_t section, uint32_t addend = 0) {
        put_be32(bytes, at, (uint32_t{delta} << 16) | (uint32_t{type} << 8) | section);
        put_be32(bytes, at + 4, addend);
    };
    record(0x90, 0, 202, 1);
    record(0x98, 2, 6, 2, 8); // signed low-half carry
    record(0xA0, 4, 4, 2, 8);
    record(0xA8, 2, 1, 2, 8);
    record(0xB0, 0, 203, 0);
    record(0xB8, 0, 202, 1);
    record(0xC0, 12, 10, 0, external);
    record(0xC8, 0, 203, 0);

    const auto linked = RelImage::link(bytes, base, bss);
    CHECK(linked && linked->entries[0] == base + 0x70 && linked->sections[2].address == bss);
    if (linked) {
        CHECK(read_be32(linked->file.data() + 0x70) == 0x3C608002);
        CHECK(read_be32(linked->file.data() + 0x74) == 0x38638008);
        CHECK(read_be32(linked->file.data() + 0x78) == bss + 8);
        CHECK(read_be32(linked->file.data() + 0x7C) == (0x48000001u | ((external - base - 0x7Cu) & 0x03FFFFFCu)));
        auto dol = Dol::parse(SyntheticDol{}.bytes);
        CHECK(dol && dol->add_analysis_sections(linked->sections, linked->file));
        CHECK(dol->u32(base + 0x78) == bss + 8 && dol->u32(bss) == 0);
        CHECK(!dol->add_analysis_sections(linked->sections, linked->file));
    }
    CHECK(!RelImage::link(std::span{bytes}.first(0xC8), base, bss)); // missing end marker
    CHECK(!RelImage::link(bytes, base, base + 0x80)); // BSS overlaps module file
    record(0xC0, 16, 10, 0, external);
    CHECK(!RelImage::link(bytes, base, bss)); // patch beyond the last instruction
    record(0xC0, 12, 10, 0, 0x90000000u);
    CHECK(!RelImage::link(bytes, base, bss)); // branch destination out of reach
}

void test_dol() {
    SyntheticDol s;
    auto dol = Dol::parse(s.bytes);
    CHECK(dol.has_value());
    if (!dol) {
        std::println(stderr, "  {}", dol.error());
        return;
    }
    CHECK(dol->sections.size() == 3);
    CHECK(dol->sections[0].text && dol->sections[0].index == 0 && dol->sections[0].name() == "text0");
    CHECK(!dol->sections[1].text && dol->sections[1].name() == "data0");
    CHECK(dol->sections[2].name() == "data1" && dol->sections[2].address == 0x80006800);
    CHECK(dol->entry == 0x80003100);
    CHECK(dol->bss_address == 0x80006000 && dol->bss_size == 0x1000);
    CHECK(dol->base() == 0x80003100 && dol->image_end() == 0x80007000);
    CHECK(dol->u32(0x80003100) == 0x38600001);
    CHECK(dol->u32(0x80003104) == 0x60000000);
    CHECK(dol->u8(0x80005001) == 0x01);       // data0's second byte, file offset 0x201
    CHECK(dol->u8(0x80006000) == 0);           // BSS
    CHECK(dol->u8(0x80006801) == 0x01);       // data1 inside BSS keeps its bytes (offset 0x301)
    CHECK(dol->u8(0x80006840) == 0);           // BSS after data1
    CHECK(dol->u8(0x80004000) == 0);           // gap between sections
    CHECK(dol->mapped(0x80006FFC, 4) && !dol->mapped(0x80006FFD, 4) && !dol->mapped(0x800030FF));
    CHECK(dol->section_at(0x800031FC) == &dol->sections[0]);
    CHECK(dol->section_at(0x80003200) == nullptr);
    CHECK(dol->section_at(0x80005050) == &dol->sections[1]);
    CHECK(dol->text_section_at(0x80005050) == nullptr);
    CHECK(dol->text_section_at(0x80003100) != nullptr);
    CHECK(dol->file_size == 0x400);
    CHECK(dol->sha256 == sha256_hex(s.bytes));
    CHECK(known_build(dol->sha256) == nullptr);
    const auto* usa = known_build("15bc2615652c19624cf9c4ec9ddf97288f1bb335ed5bcf388cc647db13b7992f");
    CHECK(usa && usa->disc_id == "GEZE8P" && usa->revision == 0);
    bool threw = false;
    try {
        (void)dol->u32(0x80007000);
    } catch (const DolError&) {
        threw = true;
    }
    CHECK(threw);
    const std::string json = to_json(*dol);
    CHECK(json.contains("\"entry\": \"0x80003100\""));
    CHECK(json.contains("\"name\": \"data1\""));
    CHECK(json.contains("\"build\": null"));

    // Malformed files are error messages, not crashes.
    auto expect_error = [](std::vector<uint8_t> bytes, std::string_view what) {
        auto r = Dol::parse(bytes);
        CHECK(!r.has_value());
        if (!r) {
            if (!r.error().contains(what)) std::println(stderr, "  unexpected error: {}", r.error());
            CHECK(r.error().contains(what));
        }
    };
    expect_error(std::vector<uint8_t>(0x80, 0), "shorter than");
    expect_error(std::vector<uint8_t>(0x100, 0), "no sections");
    {
        SyntheticDol b;
        put_be32(b.bytes, 0x90, 0x400);  // text0 runs past the end of the file
        expect_error(b.bytes, "outside the file");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0x48, 0x7FFFFF00);  // text0 below MEM1
        expect_error(b.bytes, "outside MEM1");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0x48, 0x817FFFC0);  // text0 runs past the end of MEM1
        expect_error(b.bytes, "outside MEM1");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0x48 + 4 * 7, 0x80003180);  // data0 overlaps text0
        expect_error(b.bytes, "overlap");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0x48, 0x80003102);  // misaligned code
        expect_error(b.bytes, "word-aligned");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0xE0, 0x80005000);  // entry in data
        expect_error(b.bytes, "entry point");
    }
    {
        SyntheticDol b;
        put_be32(b.bytes, 0xD8, 0x81800000);  // BSS past MEM1
        expect_error(b.bytes, "BSS");
    }
}

// ---------------------------------------------------------------- decoder

struct Case {
    uint32_t pc, word;
    std::string_view text;
};

// Expected text from GNU objdump 2.42 `-M broadway,raw` (mftb excepted: see
// tools/check/verify_decoder.py). The sweep in CI checks millions more.
constexpr Case kCases[] = {
    {0x80003100, 0x38610008, "addi r3,r1,8"},
    {0x80003104, 0x38600000, "addi r3,0,0"},
    {0x80003108, 0x3C608000, "addis r3,0,-32768"},
    {0x8000310C, 0x3863FFFC, "addi r3,r3,-4"},
    {0x80003110, 0x80010014, "lwz r0,20(r1)"},
    {0x80003114, 0x8061FFF8, "lwz r3,-8(r1)"},
    {0x80003118, 0x9421FFE0, "stwu r1,-32(r1)"},
    {0x8000311C, 0x7C0802A6, "mfspr r0,8"},
    {0x80003120, 0x7C0803A6, "mtspr 8,r0"},
    {0x80003124, 0x7C6C42E6, "mftb r3,268"},
    {0x80003128, 0x4E800020, "bclr 20,lt,0"},
    {0x8000312C, 0x4E800421, "bcctrl 20,lt,0"},
    {0x80003130, 0x48000010, "b 0x80003140"},
    {0x80003134, 0x4BFFFFF1, "bl 0x80003124"},
    {0x80003138, 0x48000102, "ba 0x100"},
    {0x8000313C, 0x4182FFF0, "bc 12,eq,0x8000312c"},
    {0x80003140, 0x409E000C, "bc 4,4*cr7+eq,0x8000314c"},
    {0x80003144, 0x5483103A, "rlwinm r3,r4,2,0,29"},
    {0x80003148, 0x7C632214, "add r3,r3,r4"},
    {0x8000314C, 0x7C632615, "addo. r3,r3,r4"},
    {0x80003150, 0x7C032000, "cmp cr0,0,r3,r4"},
    {0x80003154, 0x2C030000, "cmpi cr0,0,r3,0"},
    {0x80003158, 0x2807FFFF, "cmpli cr0,0,r7,65535"},
    {0x8000315C, 0x4C063342, "crorc lt,4*cr1+eq,4*cr1+eq"},
    {0x80003160, 0x4C840000, "mcrf cr1,cr1"},
    {0x80003164, 0xFC20101E, "fctiwz f1,f2"},
    {0x80003168, 0xEC22182A, "fadds f1,f2,f3"},
    {0x8000316C, 0xFC2208FA, "fmadd f1,f2,f3,f1"},
    {0x80003170, 0xEC201830, "fres f1,f3,0"},
    {0x80003174, 0xFF80210C, "mtfsfi 7,2"},
    {0x80003178, 0xFDFE0D8E, "mtfsf 255,f1"},
    {0x8000317C, 0xFC20048F, "mffs. f1"},
    {0x80003180, 0xE0210008, "psq_l f1,8(r1),0,0"},
    {0x80003184, 0xF0A3FFF8, "psq_st f5,-8(r3),1,7"},
    {0x80003188, 0xE4C1C014, "psq_lu f6,20(r1),1,4"},
    {0x8000318C, 0x1062000C, "psq_lx f3,r2,r0,0,0"},
    {0x80003190, 0x1040208E, "psq_stx f2,r0,r4,0,1"},
    {0x80003194, 0x10821814, "ps_sum0 f4,f2,f0,f3"},
    {0x80003198, 0x102310FA, "ps_madd f1,f3,f3,f2"},
    {0x8000319C, 0x10642420, "ps_merge00 f3,f4,f4"},
    {0x800031A0, 0x10011040, "ps_cmpo0 cr0,f1,f2"},
    {0x800031A4, 0x100307EC, "dcbz_l r3,r0"},
    {0x800031A8, 0x7C6004AA, "lswi r3,0,32"},
    {0x800031AC, 0x44000002, "sc 0"},
    {0x800031B0, 0x7C0004AC, "sync 0"},
    {0x800031B4, 0x4C00012C, "isync"},
    {0x800031B8, 0x7C0006AC, "eieio"},
    {0x800031BC, 0x4C000064, "rfi"},
    {0x800031C0, 0x7C6FF120, "mtcrf 255,r3"},
    {0x800031C4, 0x7C64292D, "stwcx. r3,r4,r5"},
    {0x800031C8, 0x7C642828, "lwarx r3,r4,r5,0"},
    {0x800031CC, 0x7C002264, "tlbie r4,0"},
    {0x800031D0, 0x7C0018AC, "dcbf 0,r3,0"},
    {0x800031D4, 0x0C9F0000, "twi 4,r31,0"},
    {0x800031D8, 0x7FE00008, "tw 31,r0,r0"},
    {0x800031DC, 0x7C631670, "srawi r3,r3,2"},
    {0x800031E0, 0x7C640734, "extsh r4,r3"},
    {0x800031E4, 0x7C6003A6, "mtspr 0,r3"},
    {0x800031E8, 0xBBC1FFF8, "lmw r30,-8(r1)"},
    {0x800031EC, 0x7C8004A6, "mfsr r4,0"},
    {0x800031F0, 0x7C8401A4, "mtsr 4,r4"},
    {0x800031F4, 0x57E3063E, "rlwinm r3,r31,0,24,31"},
    {0x800031F8, 0x7D435378, "or r3,r10,r10"},
};

// Words that must not decode, and why.
struct Bad {
    uint32_t word;
    std::string_view why;
};
constexpr Bad kInvalid[] = {
    {0x00000000, "primary opcode 0"},
    {0x84630000, "lwzu r3,0(r3): base is the target"},
    {0x84600000, "lwzu r3,0(0): no base"},
    {0x94600000, "stwu r3,0(0): update with rA=0"},
    {0x40E00000, "bc with BO 0b00111: a z bit set"},
    {0x4E000420, "bcctr with BO 0b10000: decrements CTR"},
    {0x2C230000, "cmpi with L=1"},
    {0xFC20102C, "fsqrt: not on the 750CL"},
    {0xE4600000, "psq_lu with rA=0"},
    {0x7C641C2A, "lswx r3,r4,r3: rD = rB"},
    {0x7C83202F, "lwzx with the record bit set"},
    {0x7C632416, "mulhwu with bit 21 (OE) set"},
    {0x7C6304AA, "lswi r3,r3,32: rA among the registers it loads"},
    {0x44000003, "sc with bit 31 set"},
    {0x7C000265, "tlbie with the record bit set"},
    {0x7C4004AC, "sync with bit 9 set"},
    {0x7C0002E4, "tlbia: not on the 750CL"},
};

// One valid word per instruction: the opcode bits plus operand fields taken
// from a template chosen to satisfy every operand constraint (rD/BO/TO = 20,
// rA = 4, rB/NB = 5, frC = 6).
uint32_t canonical(const ppc::Spec& s) {
    constexpr uint32_t kTemplate = (20u << 21) | (4u << 16) | (5u << 11) | (6u << 6) | (7u << 1);
    uint32_t fields = 0;
    for (ppc::Opnd o : s.operands) fields |= ppc::field_mask(o);
    return s.match | (kTemplate & fields & ~s.mask);
}

void test_decoder() {
    for (const Case& c : kCases) {
        const ppc::Insn in = ppc::decode(c.word);
        const std::string text = ppc::disasm(in, c.pc);
        if (text != c.text) std::println(stderr, "  {:08x}: got '{}', want '{}'", c.word, text, c.text);
        CHECK(text == c.text);
    }
    for (const Bad& b : kInvalid) {
        const bool invalid = !ppc::decode(b.word).valid();
        if (!invalid) std::println(stderr, "  {:08x} decoded as {} ({})", b.word, ppc::disasm(ppc::decode(b.word), 0), b.why);
        CHECK(invalid);
    }

    // Every instruction decodes from its canonical word, and setting any one
    // bit it doesn't define (a reserved bit) makes the word invalid.
    CHECK(ppc::specs().size() == static_cast<size_t>(ppc::Op::count_) - 1);
    size_t checked = 0;
    for (const ppc::Spec& s : ppc::specs()) {
        const uint32_t word = canonical(s);
        const ppc::Insn in = ppc::decode(word);
        if (in.op != s.op) std::println(stderr, "  {}: canonical word {:08x} decodes as {}", s.name, word, ppc::spec(in.op).name);
        CHECK(in.op == s.op);
        CHECK(ppc::spec(s.op).name == s.name);
        uint32_t defined = s.mask;
        for (ppc::Opnd o : s.operands) defined |= ppc::field_mask(o);
        if (s.flags & (ppc::kRc | ppc::kLk)) defined |= 1;
        if (s.flags & ppc::kOe) defined |= 0x400;
        if (s.flags & ppc::kAa) defined |= 2;
        for (unsigned bit = 0; bit < 32; ++bit) {
            if (defined & (1u << bit)) continue;
            const ppc::Insn flipped = ppc::decode(word ^ (1u << bit));
            if (flipped.valid())
                std::println(stderr, "  {}: reserved bit {} set still decodes ({:08x} -> {})", s.name, bit,
                             word ^ (1u << bit), ppc::disasm(flipped, 0));
            CHECK(!flipped.valid());
        }
        ++checked;
    }
    CHECK(checked == 222);  // the 750CL's instructions, paired singles included

    // lmw with its base among the loaded registers decodes (hand-written code uses it), flagged.
    CHECK(ppc::decode(0xBB9E0000).op == ppc::Op::lmw && ppc::lmw_loads_base(ppc::decode(0xBB9E0000)));
    CHECK(ppc::decode(0xB8030000).op == ppc::Op::lmw && ppc::lmw_loads_base(ppc::decode(0xB8030000)));
    CHECK(!ppc::lmw_loads_base(ppc::decode(0xBBC1FFF8)));
    CHECK(!in_slice(ppc::decode(0xB8030000)) && in_slice(ppc::decode(0xBBC1FFF8)));

    // Fields and suffixes.
    CHECK(ppc::decode(0x3863FFFC).simm() == -4);
    CHECK(ppc::decode(0x4BFFFFF1).branch_target(0x80003134) == 0x80003124);
    CHECK(ppc::decode(0x4BFFFFF3).branch_target(0x80003134) == 0xFFFFFFF0);  // bla -16
    CHECK(ppc::decode(0x4182FFF0).branch_target(0x8000313C) == 0x8000312C);
    CHECK(ppc::decode(0xF0A3FFF8).psq_d() == -8);
    CHECK(ppc::decode(0xF0A3FFF8).psq_w() == 1 && ppc::decode(0xF0A3FFF8).psq_i() == 7);
    CHECK(ppc::decode(0x1040208E).psqx_w() == 0 && ppc::decode(0x1040208E).psqx_i() == 1);
    CHECK(ppc::decode(0x7C6C42E6).spr() == 268);
    CHECK(ppc::mnemonic(ppc::decode(0x4BFFFFF3)) == "bla");
    CHECK(ppc::mnemonic(ppc::decode(0x7C632615)) == "addo.");
    CHECK(ppc::mnemonic(ppc::decode(0x4E800421)) == "bcctrl");
    CHECK(ppc::spec(ppc::Op::psq_l).flags & ppc::kPaired);
    CHECK(ppc::spec(ppc::Op::mtmsr).flags & ppc::kPrivileged);
    CHECK(ppc::spec(ppc::Op::bc).flags & ppc::kBranch);
    CHECK(ppc::disasm(ppc::decode(0), 0) == ".long 0x0");
}

// ---------------------------------------------------------------- CFG

// A synthetic program with one function for each way a function is found,
// a CodeWarrior switch, a register-save chain, the get-PC idiom, an indirect
// tail call, padding and dead code. text0 0x80003100-0x80003300, data0 0x80005000.
struct Program {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x400, 0);
    static constexpr uint32_t kText = 0x80003100, kData = 0x80005000;

    void word(uint32_t a, uint32_t w) {
        put_be32(bytes, a >= kData ? 0x300 + (a - kData) : 0x100 + (a - kText), w);
    }
    static uint32_t b(uint32_t pc, uint32_t to, bool link = false) {
        return 0x48000000u | ((to - pc) & 0x03FFFFFCu) | (link ? 1u : 0u);
    }
    static uint32_t bc(uint32_t pc, unsigned bo, unsigned bi, uint32_t to) {
        return (16u << 26) | (bo << 21) | (bi << 16) | ((to - pc) & 0xFFFCu);
    }
    static uint32_t li(unsigned rd, int16_t v) { return (14u << 26) | (rd << 21) | static_cast<uint16_t>(v); }

    Program() {
        put_be32(bytes, 0x00, 0x100);  // text0
        put_be32(bytes, 0x48, kText);
        put_be32(bytes, 0x90, 0x200);
        put_be32(bytes, 0x1C, 0x300);  // data0
        put_be32(bytes, 0x64, kData);
        put_be32(bytes, 0xAC, 0x100);
        put_be32(bytes, 0xE0, kText);  // entry

        // 80003100 entry: calls, a lis/addi pointer, then a tail call.
        word(0x80003100, 0x9421FFF0);                     // stwu r1,-16(r1)
        word(0x80003104, b(0x80003104, 0x80003140, true)); // bl switch
        word(0x80003108, b(0x80003108, 0x80003180, true)); // bl save chain, first entry
        word(0x8000310C, b(0x8000310C, 0x80003184, true)); // bl save chain, second entry
        word(0x80003110, b(0x80003110, 0x800031A0, true)); // bl get-PC user
        word(0x80003114, 0x3C608000);                     // lis r3,0x8000
        word(0x80003118, 0x386331D0);                     // addi r3,r3,0x31D0: thread entry
        word(0x8000311C, 0x38210010);                     // addi r1,r1,16
        word(0x80003120, b(0x80003120, 0x800031C0));      // b: tail call
        // 80003140 switch (r3) with cases 0, 1, 2 and a default.
        word(0x80003140, 0x28030002);                     // cmplwi r3,2
        word(0x80003144, bc(0x80003144, 12, 1, 0x80003170)); // bgt default
        word(0x80003148, 0x3C808000);                     // lis r4,0x8000
        word(0x8000314C, 0x5460103A);                     // slwi r0,r3,2
        word(0x80003150, 0x38845000);                     // addi r4,r4,0x5000
        word(0x80003154, 0x7C04002E);                     // lwzx r0,r4,r0
        word(0x80003158, 0x7C0903A6);                     // mtctr r0
        word(0x8000315C, 0x4E800420);                     // bctr
        word(0x80003160, li(3, 0));
        word(0x80003164, 0x4E800020);
        word(0x80003168, li(3, 1));
        word(0x8000316C, 0x4E800020);
        word(0x80003170, li(3, -1));                      // default
        word(0x80003174, 0x4E800020);
        word(0x80003178, li(3, 2));                       // case 2, after the default
        word(0x8000317C, 0x4E800020);
        // 80003180 register-save chain: two entry points, the first falls into the second.
        word(0x80003180, 0x91CBFFF8);                     // stw r14,-8(r11)
        word(0x80003184, 0x91EBFFFC);                     // stw r15,-4(r11)
        word(0x80003188, 0x4E800020);
        // 800031A0 reads the PC: bl to the next instruction is not a call.
        word(0x800031A0, b(0x800031A0, 0x800031A4, true));
        word(0x800031A4, 0x7C6802A6);                     // mflr r3
        word(0x800031A8, 0x4E800020);
        word(0x800031C0, li(3, 5));                       // reached only by the tail call
        word(0x800031C4, 0x4E800020);
        word(0x800031D0, li(3, 6));                       // reached only through lis/addi
        word(0x800031D4, 0x4E800020);
        word(0x800031E0, li(3, 7));                       // reached only through a vtable in data
        word(0x800031E4, b(0x800031E4, 0x800031EC));
        word(0x800031E8, li(3, 9));                       // dead: nothing reaches it
        word(0x800031EC, 0x4E800020);
        word(0x80003200, li(3, 8));                       // referenced by nothing: a gap
        word(0x80003204, 0x4E800020);
        word(0x80003210, 0x81830000);                     // lwz r12,0(r3)
        word(0x80003214, 0x7D8903A6);                     // mtctr r12
        word(0x80003218, 0x4E800420);                     // bctr: an indirect tail call
        // 80003220 tail-calls a function that sets up a frame inside its own
        // bound, leaving its blr unreachable after the tail call.
        word(0x80003220, li(3, 1));
        word(0x80003224, b(0x80003224, 0x8000322C));
        word(0x80003228, 0x4E800020);                     // leftover blr: dead
        word(0x8000322C, 0x9421FFF0);                     // stwu r1,-16(r1): a function
        word(0x80003230, 0x38210010);
        word(0x80003234, 0x4E800020);
        // 80003240 ends with a call through bctr; its epilogue stays behind.
        word(0x80003240, 0x9421FFF0);
        word(0x80003244, 0x7C6903A6);                     // mtctr r3
        word(0x80003248, 0x4E800420);                     // bctr
        word(0x8000324C, 0x38210010);                     // leftover epilogue: dead
        word(0x80003250, 0x4E800020);

        word(0x80005000, 0x80003160);                     // the switch's table
        word(0x80005004, 0x80003168);
        word(0x80005008, 0x80003178);
        word(0x8000500C, 0x800031E0);                     // a vtable
        word(0x80005010, 0x80003210);
        word(0x80005014, 0x80003220);
        word(0x80005018, 0x80003240);
    }
};

void test_cfg_ori_table_address() {
    Program p;
    for (uint32_t a = 0x80003100; a < 0x80003260; a += 4)
        p.word(a, 0x60000000);  // space the pool setup far enough to use constant-register analysis
    p.word(0x80003100, 0x3FE08000);  // lis r31,0x8000
    p.word(0x80003104, 0x63FF5040);  // ori r31,r31,0x5040
    p.word(0x80003260, 0x28030001);  // cmplwi r3,1
    p.word(0x80003264, Program::bc(0x80003264, 12, 1, 0x80003284));  // bgt default
    p.word(0x80003268, 0x5460103A);  // slwi r0,r3,2
    p.word(0x8000326C, 0x63E40040);  // ori r4,r31,0x0040, a bit already set in the base
    p.word(0x80003270, 0x7C04002E);  // lwzx r0,r4,r0
    p.word(0x80003274, 0x7C0903A6);  // mtctr r0
    p.word(0x80003278, 0x4E800420);  // bctr
    p.word(0x8000327C, Program::li(3, 0));
    p.word(0x80003280, 0x4E800020);
    p.word(0x80003284, 0x4E800020);
    p.word(0x80003288, Program::li(3, 1));
    p.word(0x8000328C, 0x4E800020);
    p.word(0x80005040, 0x8000327C);
    p.word(0x80005044, 0x80003288);
    const auto dol = Dol::parse(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& fs = cfg.functions();
    const auto f = fs.find(0x80003100);
    CHECK(f != fs.end() && f->second.jtabs.size() == 1 && f->second.jtabs[0].proven &&
          f->second.jtabs[0].table == 0x80005040);
}

void test_cfg() {
    const Program p;
    auto dol = Dol::parse(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& fs = cfg.functions();
    const std::vector<std::pair<uint32_t, Origin>> expected = {
        {0x80003100, Origin::Entry},   {0x80003140, Origin::Call},    {0x80003180, Origin::Call},
        {0x80003184, Origin::Call},    {0x800031A0, Origin::Call},    {0x800031C0, Origin::TailCall},
        {0x800031D0, Origin::ImmPtr},  {0x800031E0, Origin::DataPtr}, {0x80003200, Origin::Gap},
        {0x80003210, Origin::DataPtr}, {0x80003220, Origin::DataPtr}, {0x8000322C, Origin::TailCall},
        {0x80003240, Origin::DataPtr},
    };
    CHECK(fs.size() == expected.size());
    for (const auto& [start, origin] : expected) {
        auto it = fs.find(start);
        if (it == fs.end() || it->second.origin != origin)
            std::println(stderr, "  function {:08x}: {}", start, it == fs.end() ? "missing" : origin_name(it->second.origin));
        CHECK(it != fs.end() && it->second.origin == origin);
    }
    if (fs.size() != expected.size()) return;

    const Function& entry = fs.at(0x80003100);
    CHECK(entry.calls == (std::set<uint32_t>{0x80003140, 0x80003180, 0x80003184, 0x800031A0}));
    CHECK(entry.tails == (std::set<uint32_t>{0x800031C0}));
    CHECK(entry.insns.size() == 9);
    const Function& sw = fs.at(0x80003140);
    CHECK(sw.jtabs.size() == 1);
    if (sw.jtabs.size() == 1) {
        CHECK(sw.jtabs[0].proven);
        CHECK(sw.jtabs[0].table == 0x80005000);
        CHECK(sw.jtabs[0].entries == (std::vector<uint32_t>{0x80003160, 0x80003168, 0x80003178}));
    }
    CHECK(sw.insns.size() == 16);
    CHECK(sw.leaders.contains(0x80003178) && sw.leaders.contains(0x80003170));
    CHECK(fs.at(0x80003180).falls_into == 0x80003184 && fs.at(0x80003180).insns.size() == 1);
    CHECK(fs.at(0x800031A0).calls.empty() && fs.at(0x800031A0).insns.size() == 3);
    CHECK(fs.at(0x800031E0).insns.size() == 3);
    CHECK(fs.at(0x80003210).itails == (std::vector<uint32_t>{0x80003218}));
    CHECK(fs.at(0x80003220).tails == (std::set<uint32_t>{0x8000322C}) && fs.at(0x80003220).insns.size() == 2);
    CHECK(fs.at(0x80003240).itails == (std::vector<uint32_t>{0x80003248}));
    CHECK(cfg.suspects().empty());
    CHECK(cfg.rejected().empty());

    const auto cov = cfg.coverage();
    CHECK(cov.size() == 1);
    if (cov.size() == 1) {
        CHECK(cov[0].code == 51);
        CHECK(cov[0].dead == 4);  // 800031E8, the leftover blr at 80003228, the epilogue at 8000324C
        CHECK(cov[0].unknown == 0);
        CHECK(cov[0].padding == 128 - 55);
    }
    CHECK(cfg.to_json().contains("\"falls_into\": \"0x80003184\""));
    CHECK(percent(1, 3, 2) == "33.33%" && percent(2, 3, 0) == "67%" && percent(0, 0, 1) == "n/a");

    // Weak evidence that reaches an invalid word is rejected: a data pointer
    // to a clean boundary whose code runs into a reserved encoding.
    Program q;
    q.word(0x80003260, Program::li(3, 1));
    q.word(0x80003264, 0x7C83202F);  // lwzx with the record bit: invalid
    q.word(0x80005020, 0x80003260);
    auto dol2 = Dol::parse(q.bytes);
    CHECK(dol2.has_value());
    if (!dol2) return;
    Cfg cfg2(*dol2);
    cfg2.run();
    CHECK(!cfg2.functions().contains(0x80003260));
    CHECK(cfg2.rejected() == (std::vector<uint32_t>{0x80003260}));
    CHECK(cfg2.coverage()[0].unknown == 2);

    // Two direct-call entries compute independent values before sharing a return block.
    Program shared;
    shared.word(0x80003100, Program::b(0x80003100, 0x80003260, true));
    shared.word(0x80003104, Program::b(0x80003104, 0x8000326C, true));
    shared.word(0x80003260, Program::li(3, 7));
    shared.word(0x80003264, 0x38630001);  // addi r3,r3,1
    shared.word(0x80003268, 0x4E800020);  // blr
    shared.word(0x8000326C, Program::li(3, 13));
    shared.word(0x80003270, Program::b(0x80003270, 0x80003264));
    auto shared_dol = Dol::parse(shared.bytes);
    CHECK(shared_dol.has_value());
    if (!shared_dol) return;
    Cfg shared_cfg(*shared_dol);
    shared_cfg.run();
    const auto& second = shared_cfg.functions().at(0x8000326C);
    CHECK(second.escapes.empty());
    CHECK(second.insns == (std::vector<uint32_t>{0x8000326C, 0x80003270, 0x80003264, 0x80003268}));
    CHECK(!shared_cfg.functions().contains(0x80003264));
    const auto compiled = lift(lift_input(shared_cfg, second));
    CHECK(compiled.ok && compiled.code.contains("goto L_80003264;") &&
          compiled.code.contains("r3 = r3 + 1u;") && !compiled.code.contains("hooks->poll"));
}

// Switches found in Mario Kart: Double Dash!!: each case adds one function at 0x80003260,
// reached through a pointer in data (0x80005048), with its table at
// 0x80005040 (two entries). `run` returns that function's tables.
struct SwitchCase {
    std::vector<std::pair<uint32_t, uint32_t>> code;
    std::vector<uint32_t> table;
    std::vector<std::pair<uint32_t, uint32_t>> extra_data = {};
};

// Whether the search found no table in `f`. (The net under it, catch_unread_switches, may still have guessed one.)
bool none_found(const Function& f) { return std::ranges::all_of(f.jtabs, &JumpTable::guessed); }

std::optional<Function> run_switch(const SwitchCase& c, std::vector<uint32_t>* starts = nullptr) {
    Program p;
    for (const auto& [a, w] : c.code) p.word(a, w);
    for (size_t k = 0; k < c.table.size(); ++k) p.word(0x80005040 + 4 * static_cast<uint32_t>(k), c.table[k]);
    p.word(0x80005048, 0x80003260);
    for (const auto& [a, w] : c.extra_data) p.word(a, w);
    auto dol = Dol::parse(p.bytes);
    if (!dol) return std::nullopt;
    Cfg cfg(*dol);
    cfg.run();
    if (starts)
        for (const auto& [s, f] : cfg.functions()) starts->push_back(s);
    auto it = cfg.functions().find(0x80003260);
    if (it == cfg.functions().end()) return std::nullopt;
    return it->second;
}

bool proven_two(const std::optional<Function>& f, uint32_t c0, uint32_t c1) {
    return f && f->jtabs.size() == 1 && f->jtabs[0].proven && f->jtabs[0].table == 0x80005040 &&
           f->jtabs[0].entries == std::vector<uint32_t>{c0, c1};
}

// The lifter on the synthetic program: control flow (its semantics are the
// differential test's job, qilin_difftest).
void test_lift() {
    const Program p;
    auto dol = Dol::parse(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& fs = cfg.functions();
    auto lifted = [&](uint32_t a) { return lift(lift_input(cfg, fs.at(a))); };
    const Lifted entry = lifted(0x80003100);
    CHECK(entry.ok);
    CHECK(entry.code.contains("void fn_80003100(Cpu& c)"));
    CHECK(entry.code.contains("fn_80003140(c);"));          // a call
    CHECK(entry.code.contains("fn_800031C0(c); return;"));  // the tail call
    const Lifted sw = lifted(0x80003140);
    CHECK(sw.ok);
    // (Dense cases: the target's word from the lowest target, CTR's low two bits clear as bcctr has them.)
    CHECK(sw.code.contains("switch (((ctr & ~3u) - 0x80003160u) >> 2) { case 0u: goto L_80003160; case 2u: goto L_80003168; case 6u: goto L_80003178;"));
    // A loop's back edge is a safe point when one is due: addi r3,r3,1; cmpwi r3,9; blt -8; stwu r1,-16(r1); blr.
    // Only the stack pointer is written back for it (the function has r1), and a forward branch has none.
    LiftInput loop;
    loop.start = 0x80003000;
    loop.insns = {{0x80003000, ppc::decode(0x38630001u)}, {0x80003004, ppc::decode(0x2C030009u)}, {0x80003008, ppc::decode(0x4180FFF8u)},
                  {0x8000300C, ppc::decode(0x41820008u)}, {0x80003010, ppc::decode(0x9421FFF0u)}, {0x80003014, ppc::decode(0x4E800020u)}};
    const Lifted looped = lift(loop);
    CHECK(looped.ok && looped.code.contains("if ((cr0 & 8u)) { if (poll_due()) [[unlikely]] goto P_80003008; goto L_80003000; }"));
    CHECK(looped.code.contains("return;\nP_80003008: c.r[1] = r1; c.hooks->poll(c); goto L_80003000;\n}"));
    CHECK(looped.code.contains("if ((cr0 & 2u)) goto L_80003014;"));
    loop.name = "fn_80003000_wrapped";  // (a wrapped function's body: lifted under another name)
    CHECK(lift(loop).code.contains("void fn_80003000_wrapped(Cpu& c) {") && !lift(loop).code.contains("static void"));
    const Lifted pc = lifted(0x800031A0);  // the get-PC idiom: LR gets the next address, no call
    CHECK(pc.ok && pc.code.contains("lr = 0x800031A4u;") && !pc.code.contains("fn_800031A4"));
    const Lifted itail = lifted(0x80003210);
    CHECK(itail.ok && itail.code.contains("c.hooks->call(c, ctr & ~3u); return;"));
    const Lifted chain = lifted(0x80003180);  // falls into the next entry point
    CHECK(chain.ok && chain.code.contains("fn_80003184(c); return;"));
    // Floating point: ps0 locals, single-precision results in both halves.
    LiftInput fp;
    fp.start = 0x80003000;
    fp.insns = {{0x80003000, ppc::decode(0xFC21102Au)},   // fadd f1,f1,f2
                {0x80003004, ppc::decode(0xEC6400B2u)},   // fmuls f3,f4,f2
                {0x80003008, ppc::decode(0x4E800020u)}};  // blr
    const Lifted fl = lift(fp);
    CHECK(fl.ok && fl.code.contains("f1 = fp::flush(fp::add(f1, f2));"));
    CHECK(fl.code.contains("fp::single(fp::mul(f4, fp::round25(f2)))") && fl.code.contains("p3 = t;"));
    // A locked-cache line clear uses the same backing memory as dcbz.
    LiftInput ps;
    ps.start = 0x80003000;
    ps.insns = {{0x80003000, ppc::decode(0x100327ECu)}, {0x80003004, ppc::decode(0x4E800020u)}};  // dcbz_l r3,r4; blr
    const Lifted zero_locked = lift(ps);
    CHECK(zero_locked.ok && zero_locked.code.contains("zero_block(m, "));
    CHECK(zero_locked.code.contains("c.hid2 & 0x10000000u") && zero_locked.code.contains("c.hid0 & 0x4000u") &&
          zero_locked.code.contains("locked-cache zero requires enabled locked and data caches"));
    // Paired singles: both halves from the old values, then written.
    LiftInput pa;
    pa.start = 0x80003000;
    pa.insns = {{0x80003000, ppc::decode(0x1021102Au)}, {0x80003004, ppc::decode(0x4E800020u)}};  // ps_add f1,f1,f2; blr
    const Lifted pl = lift(pa);
    CHECK(pl.ok && pl.code.contains("const double t0 = fp::single(fp::add(f1, f2)); const double t1 = fp::single(fp::add(p1, p2)); f1 = t0; p1 = t1;"));
    // The overflow-enable forms: the operands kept before rD changes, then OV and the sticky SO,
    // then the record form's CR0 (with the new SO).
    const auto one = [](uint32_t w) {
        LiftInput li;
        li.start = 0x80003000;
        li.insns = {{0x80003000, ppc::decode(w)}, {0x80003004, ppc::decode(0x4E800020u)}};
        return lift(li);
    };
    CHECK(in_slice(ppc::decode(0x7C632614u)));  // addo r3,r3,r4
    const Lifted addo = one(0x7C632615u);        // addo. r3,r3,r4
    CHECK(addo.ok && addo.code.contains("{ const uint32_t x = r3, y = r4; r3 = x + y; ov = add_overflow(x, y, r3); so |= ov; cr0 = record(r3, so); }"));
    const Lifted subfo = one(0x7C632450u);  // subfo r3,r3,r4
    CHECK(subfo.ok && subfo.code.contains("x = ~r3, y = r4; r3 = x + y + 1u; ov = add_overflow(x, y, r3);"));
    const Lifted divwo = one(0x7C6327D6u);  // divwo r3,r3,r4
    CHECK(divwo.ok && divwo.code.contains("r3 = divw(x, y); ov = divw_overflow(x, y);"));
    // The string forms: lswi r5,r3,6 is a word to r5 and two bytes to r6; lswx goes by XER[BC].
    const Lifted lswi = one(0x7CA334AAu);
    CHECK(lswi.ok && lswi.code.contains("r5 = read32(m, ea); r6 = string_word(m, ea + 4u, 2u);"));
    const Lifted stswi = one(0x7CA335AAu);  // stswi r5,r3,6
    CHECK(stswi.ok && stswi.code.contains("write32(m, ea, r5); string_put(m, ea + 4u, r6, 2u);"));
    const Lifted lswx = one(0x7CA3242Au);  // lswx r5,r3,r4
    CHECK(lswx.ok && lswx.code.contains("c.xer_bc & 0x7Fu") && lswx.code.contains("if (n > 4u) r6 = string_word(m, ea + 4u, n - 4u);") &&
          lswx.code.contains("if (n > 124u) r4 = string_word("));  // (round past r31: rD + 31)
    // mcrfs cr2,cr0, behind the FP-available check like mffs.
    const Lifted mcrfs = one(0xFD000080u);
    CHECK(mcrfs.ok && mcrfs.code.contains("cr2 = fp::move_fpscr_field(c, 0u);") && mcrfs.code.contains("kFloatingPointAvailable"));
    // The processor version (supervisor only), and the locked cache's DMA started by DMA_L.
    const Lifted pvr = one(0x7C7F42A6u);  // mfspr r3,PVR
    CHECK(pvr.ok && pvr.code.contains("r3 = 0x00083214u;"));
    const Lifted dmal = one(0x7C7BE3A6u);  // mtspr DMA_L,r3
    CHECK(dmal.ok && dmal.code.contains("lock_dma(c, 0x80003000u, r3);") && dmal.code.contains("Cpu::kProblemState"));
    // An update-form store goes through the function's Mem, not the Cpu's pointer again.
    const Lifted stwu = one(0x94640008u);  // stwu r3,8(r4)
    CHECK(stwu.ok && stwu.code.contains("write32(m, ea, r3); r4 = ea;") && !stwu.code.contains("(c, ea,"));
    // Single mode with fmr to itself (a no-op, naming no register): it isn't a read of the
    // register, which would check a float the function never declares (qilin_seqtest found it).
    LiftInput self;
    self.start = 0x80003000;
    self.insns = {{0x80003000, ppc::decode(0xFCA02890u)},   // fmr f5,f5
                  {0x80003004, ppc::decode(0xEC22182Au)},   // fadds f1,f2,f3
                  {0x80003008, ppc::decode(0x4E800020u)}};  // blr
    const Lifted sl = lift(self);
    CHECK(sl.ok && sl.code.contains("fp::add_s(f2, f3)") && !sl.code.contains("c.ps0[5]"));

    // A program where nothing sets XER[SO] or XER[OV] (LiftInput::xer_sticky_zero): compares and
    // record forms take a constant 0 for SO, and mcrxr moves only CA. cmpwi r3,0; andi. r4,r3,1;
    // mcrxr cr2; blr. Without the flag the same code keeps SO and OV.
    auto words = [](std::initializer_list<uint32_t> ws) {
        LiftInput in;
        in.start = 0x80003000;
        uint32_t a = in.start;
        for (uint32_t w : ws) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
        in.is_function = [](uint32_t) { return true; };
        return in;
    };
    LiftInput xer = words({0x2C030000u, 0x70640001u, 0x7D000400u, 0x4E800020u});
    CHECK(lift(xer).code.contains("compare_signed(static_cast<int32_t>(r3), 0, so);") && lift(xer).code.contains("c.xer_so = so;"));
    xer.xer_sticky_zero = true;
    const Lifted zero = lift(xer);
    CHECK(zero.ok && zero.code.contains("cr0 = compare_signed(static_cast<int32_t>(r3), 0, 0u);"));
    CHECK(zero.code.contains("r4 = r3 & 1u; cr0 = record(r4, 0u);") && zero.code.contains("cr2 = ca << 1; ca = 0u;"));
    CHECK(!zero.code.contains("so") && !zero.code.contains("xer_ov"));
    // An overflow form or mtxer under the flag is the program-wide scan's mistake: refused, not lifted wrong.
    LiftInput add_ov = words({0x7C632614u, 0x4E800020u});  // addo r3,r3,r4
    CHECK(lift(add_ov).ok);
    add_ov.xer_sticky_zero = true;
    CHECK(!lift(add_ov).ok);
    LiftInput mtxer = words({0x7C6103A6u, 0x4E800020u});
    mtxer.xer_sticky_zero = true;
    CHECK(!lift(mtxer).ok);

    // A program that never writes r2 or r13 (LiftInput::small_data_fixed): accesses off them are
    // to known addresses, and neither register is read from the Cpu or written back.
    // lwz r3,-6800(r2); stw r3,8(r13); addi r3,r2,16; blr.
    LiftInput sda = words({0x8062E570u, 0x906D0008u, 0x38620010u, 0x4E800020u});
    CHECK(lift(sda).code.contains("c.r[2]"));
    sda.small_data_fixed = true;
    sda.r2_value = 0x802CE2E0u, sda.r13_value = 0x802CB900u;
    const Lifted fixed = lift(sda);
    CHECK(fixed.ok && fixed.code.contains("r3 = read32(m, 0x802CE2E0u - 6800u);") && fixed.code.contains("write32(m, 0x802CB900u + 8u, r3);"));
    CHECK(fixed.code.contains("r3 = 0x802CE2E0u + 16u;") && !fixed.code.contains("c.r[2]") && !fixed.code.contains("c.r[13]"));
    // What tells the lifter it may: each function's summary has the registers it writes.
    CHECK(summarize(sda).assigned == 1u << 3);
    CHECK(summarize(words({0x3862FFF0u, 0x39A00000u, 0x4E800020u})).assigned == (1u << 3 | 1u << 13));  // addi r3,r2,-16; li r13,0
}

// The floating-point primitives lifted code and the differential test's
// reference both use (rt::fp), against known answers.
void test_fp() {
    namespace fp = ::qilin::rt::fp;
    auto b = [](double d) { return fp::bits(d); };
    auto d = [](uint64_t x) { return fp::from_bits(x); };
    // GQR quantisation (psq_l / psq_st): types 4 u8, 5 u16, 6 s8, 7 s16, 0 float;
    // the 6-bit scale is signed (63 means -1), loads multiply by 2^-s, stores by 2^s.
    CHECK(fp::dequantize(4, 0, 0xFF) == 255.0 && fp::dequantize(6, 0, 0x80) == -128.0);
    CHECK(fp::dequantize(5, 4, 4096) == 256.0 && fp::dequantize(7, 63, 0xFFFF) == -2.0);
    CHECK(fp::dequantize(7, 8, 0x0180) == 1.5 && fp::dequantize(0, 17, 0x3F800000u) == 1.0);  // float ignores the scale
    CHECK(fp::quantize(7, 0, 1e6) == 0x7FFF && fp::quantize(7, 0, -1e6) == 0x8000);              // clamped
    CHECK(fp::quantize(6, 0, -200.0) == 0x80 && fp::quantize(4, 0, -3.0) == 0 && fp::quantize(5, 0, 70000.0) == 0xFFFF);
    CHECK(fp::quantize(6, 0, 2.9) == 2 && fp::quantize(6, 0, -2.9) == 0xFE);                     // toward zero
    CHECK(fp::quantize(4, 1, 3.0) == 6 && fp::quantize(7, 63, 9.0) == 4);                         // 2^1, 2^-1 (4.5 → 4)
    // A NaN counts as an infinity of its sign (750CL User's Manual, paired-single stores).
    CHECK(fp::quantize(7, 0, d(0x7FF8000000000000ull)) == 0x7FFF && fp::quantize(7, 0, d(0xFFF8000000000000ull)) == 0x8000);
    CHECK(fp::quantize(4, 0, d(0x7FF8000000000000ull)) == 0xFF && fp::quantize(4, 0, d(0xFFF8000000000000ull)) == 0);
    CHECK(fp::quantize(0, 0, 1.0) == 0x3F800000u && fp::quantize(0, 0, -0.0) == 0x80000000u);
    CHECK(fp::quantize(0, 0, d(0x3800000000000000ull)) == 0 && fp::quantize(0, 0, -d(0x3800000000000000ull)) == 0x80000000u);  // 2^-127: single subnormal → signed zero
    CHECK(fp::quantize(0, 0, d(0x3810000000000000ull)) == 0x00800000u);                          // 2^-126: smallest normal kept
    // fres and frsqrte. The lines (each segment's start and step) and single results are from Andrew
    // Church's PowerPC 750CL tests (https://achurch.org/cpu-tests/ppc750cl.s, "No copyright is claimed
    // on this file"), whose author ran them on a real Espresso; the special operands' results are the
    // 750CL User's Manual's.
    static constexpr uint16_t kRes[32][2] = {
        {0x3FFC, 0x3E1}, {0x3C1C, 0x3A7}, {0x3875, 0x371}, {0x3504, 0x340}, {0x31C4, 0x313}, {0x2EB1, 0x2EA}, {0x2BC8, 0x2C4}, {0x2904, 0x2A0},
        {0x2664, 0x27F}, {0x23E5, 0x261}, {0x2184, 0x245}, {0x1F40, 0x22A}, {0x1D16, 0x212}, {0x1B04, 0x1FB}, {0x190A, 0x1E5}, {0x1725, 0x1D1},
        {0x1554, 0x1BE}, {0x1396, 0x1AC}, {0x11EB, 0x19B}, {0x104F, 0x18B}, {0x0EC4, 0x17C}, {0x0D48, 0x16E}, {0x0BD7, 0x15B}, {0x0A7C, 0x15B},
        {0x0922, 0x143}, {0x07DF, 0x143}, {0x069C, 0x12D}, {0x056F, 0x12D}, {0x0442, 0x11A}, {0x0328, 0x11A}, {0x020E, 0x108}, {0x0106, 0x106}};
    static constexpr uint16_t kRsqrt[32][2] = {  // x in [1, 2), then [2, 4)
        {0x7FF4, 0x7A4}, {0x7852, 0x700}, {0x7154, 0x670}, {0x6AE4, 0x5F2}, {0x64F2, 0x584}, {0x5F6E, 0x524}, {0x5A4C, 0x4CC}, {0x5580, 0x47E},
        {0x5102, 0x43A}, {0x4CCA, 0x3FA}, {0x48D0, 0x3C2}, {0x450E, 0x38E}, {0x4182, 0x35E}, {0x3E24, 0x332}, {0x3AF2, 0x30A}, {0x37E8, 0x2E6},
        {0x34FD, 0x568}, {0x2F97, 0x4F3}, {0x2AA5, 0x48D}, {0x2618, 0x435}, {0x21E4, 0x3E7}, {0x1DFE, 0x3A2}, {0x1A5C, 0x365}, {0x16F8, 0x32E},
        {0x13CA, 0x2FC}, {0x10CE, 0x2D0}, {0x0DFE, 0x2A8}, {0x0B57, 0x283}, {0x08D4, 0x261}, {0x0673, 0x243}, {0x0431, 0x226}, {0x020B, 0x20B}};
    for (uint64_t k = 0; k < 32; ++k) {  // every step of every segment: 32 of 1024, and 16 of 2048 an octave
        int wrong = 0;
        for (uint64_t n = 0; n < 1024; ++n)
            wrong += b(fp::estimate_reciprocal(d(0x3FF0000000000000ull | k << 47 | n << 37))) !=
                     (0x3FE0000000000000ull | (((uint64_t{kRes[k][0]} << 10) - kRes[k][1] * n) >> 1) << 29);
        for (uint64_t n = 0; n < 2048; ++n)
            wrong += b(fp::estimate_rsqrt(d((k < 16 ? 0x3FF0000000000000ull : 0x4000000000000000ull) | (k & 15) << 48 | n << 37))) !=
                     (0x3FE0000000000000ull | ((uint64_t{kRsqrt[k][0]} << 11) - kRsqrt[k][1] * n) << 26);
        CHECK(wrong == 0);
    }
    static constexpr std::pair<uint32_t, uint32_t> kResults[] = {  // fres, as singles
        {0x40000000u, 0x3EFFF800u}, {0xC0000000u, 0xBEFFF800u}, {0x00000001u, 0x7F7FFFFFu}, {0x80000001u, 0xFF7FFFFFu},
        {0x001FFFFFu, 0x7F7FFFFFu}, {0x801FFFFFu, 0xFF7FFFFFu}, {0x00200000u, 0x7F7FF800u}, {0x80200000u, 0xFF7FF800u},
        // The same tests, run with FPSCR[NI] clear, have the subnormal 00200020 for these: a zero with NI set.
        {0x7F7FFFFFu, 0x00000000u}, {0xFF7FFFFFu, 0x80000000u},
        {0x00000000u, 0x7F800000u}, {0x80000000u, 0xFF800000u}, {0x7F800000u, 0x00000000u}, {0xFF800000u, 0x80000000u}};
    for (const auto& [in, want] : kResults) CHECK(fp::store_single(fp::estimate_reciprocal(fp::load_single(in))) == want);
    static constexpr std::pair<uint64_t, uint64_t> kRoots[] = {  // frsqrte
        {0x4000000000000000ull, 0x3FE69FA000000000ull}, {0x4010000000000000ull, 0x3FDFFE8000000000ull},
        {0x7FEFFFFFFFFFFFFFull, 0x1FF000082C000000ull}, {0x0000000000000001ull, 0x617FFE8000000000ull},
        {0x0000000000000000ull, 0x7FF0000000000000ull}, {0x8000000000000000ull, 0xFFF0000000000000ull},
        {0x7FF0000000000000ull, 0x0000000000000000ull}, {0xFFF0000000000000ull, fp::kDefaultNan},
        {0xBFF0000000000000ull, fp::kDefaultNan}, {0x8000000000000001ull, fp::kDefaultNan}};
    for (const auto& [in, want] : kRoots) CHECK(b(fp::estimate_rsqrt(d(in))) == want);
    // fmadds rounds once: the case found in Mario Strikers Charged, where a double fma
    // rounded again to single gives 0xBF55BF18 instead of hardware's 0xBF55BF17.
    const double ma = fp::load_single(0x42480000u), mc = fp::load_single(0xBC88CC38u), mb = fp::load_single(0x1B1C72A0u);
    CHECK(fp::store_single(fp::single(fp::madd_single(ma, mc, mb, false))) == 0xBF55BF17u);
    CHECK(fp::store_single(static_cast<double>(static_cast<float>(std::fma(ma, mc, mb)))) == 0xBF55BF18u);
    // lfs / stfs: the manual's bitwise conversions.
    CHECK(fp::load_single(0x3F800000u) == 1.0);
    CHECK(b(fp::load_single(0x7F800001u)) == 0x7FF0000020000000ull);  // a signalling NaN stays signalling
    CHECK(b(fp::load_single(0x00000001u)) == 0x36A0000000000000ull);  // the smallest subnormal single, normalised
    CHECK(b(fp::load_single(0x807FFFFFu)) == 0xB80FFFFFC0000000ull);  // the largest, negative
    CHECK(b(fp::load_single(0xFFC00001u)) == 0xFFF8000020000000ull && b(fp::load_single(0xFF800000u)) == 0xFFF0000000000000ull);
    CHECK(b(fp::to_d(fp::ffrom(0xFF800001u))) == 0xFFF0000020000000ull);  // single mode's widening keeps a signalling NaN too
    // Single mode's "ordinary" result: zero, or a normal above the smallest normal single.
    for (const uint32_t x : {0x00000000u, 0x80000000u, 0x00800001u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F800000u})
        CHECK(fp::ordinary(fp::ffrom(x)));
    for (const uint32_t x : {0x00000001u, 0x00800000u, 0x80800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x807FFFFFu})
        CHECK(!fp::ordinary(fp::ffrom(x)));
    CHECK(fp::store_single(1.0) == 0x3F800000u);
    CHECK(fp::store_single(d(0x36A0000000000000ull)) == 0x00000001u);  // 2^-149
    CHECK(fp::store_single(d(0x36B0000000000000ull)) == 0x00000002u);  // 2^-148
    CHECK(fp::store_single(d(0x3FF0000010000001ull)) == 0x3F800000u);  // truncates, doesn't round
    // frC's 25-bit rounding.
    CHECK(b(fp::round25(d(0x3FF0000004000000ull))) == 0x3FF0000000000000ull);
    CHECK(b(fp::round25(d(0x3FF0000008000000ull))) == 0x3FF0000010000000ull);
    CHECK(b(fp::round25(d(0xFFFFFFFFFFFFFFFFull))) == 0xFFFFFFFFFFFFFFFFull);  // a NaN's fraction doesn't carry into its exponent
    CHECK(b(fp::round25(d(0x7FF7FFFFFFFFFFFFull))) == 0x7FF7FFFFFFFFFFFFull);
    CHECK(b(fp::round25(std::numeric_limits<double>::infinity())) == 0x7FF0000000000000ull);
    CHECK(b(fp::single(fp::mul(2.0, fp::round25(d(0xFFFFFFFFFFFFFFFFull))))) == 0xFFFFFFFFE0000000ull);  // fmuls keeps frC's NaN
    CHECK(b(fp::madd_single(2.0, d(0xFFFFFFFFFFFFFFFFull), 1.0, false)) == 0xFFFFFFFFFFFFFFFFull);  // and fmadds
    CHECK(b(fp::round25(d(0x0000000003FFFFFFull))) == 0x0000000004000000ull);  // a subnormal's 25 bits count from its first
    CHECK(b(fp::round25(d(0x0000000001FFFFFFull))) == 0x0000000001FFFFFFull);
    CHECK(b(fp::round25(d(0x000FFFFFFFFFFFFFull))) == 0x0010000000000000ull);  // the carry makes a normal number
    CHECK(b(fp::round25(d(0x7FF0000000000000ull))) == 0x7FF0000000000000ull && b(fp::round25(0.0)) == 0 && b(fp::round25(-0.0)) == fp::kSign);
    CHECK(b(fp::round25(d(0x3FFFFFFFFFFFFFFFull))) == 0x4000000000000000ull);  // the carry reaches the exponent
    {
        // Any operand: as it is made to be (once is enough, the sign apart, 25 bits at most and near).
        uint64_t x = 0x9E3779B97F4A7C15ull;
        int again = 0, sign = 0, wide = 0, far = 0;
        for (int n = 0; n < 200000; ++n) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            const uint64_t i = n % 4 == 0 ? (x & 0x800FFFFFFFFFFFFFull) >> (n / 4 % 40) : x;  // (a quarter subnormal, some of few bits)
            if ((i & fp::kExp) == fp::kExp) continue;
            const uint64_t r = b(fp::round25(d(i))), m = r & ~fp::kSign;
            again += b(fp::round25(d(r))) != r;
            sign += b(fp::round25(d(i ^ fp::kSign))) != (r ^ fp::kSign);
            const uint64_t digits = (m & fp::kFrac) | (m >> 52 ? 1ull << 52 : 0);
            if (digits) wide += std::bit_width(digits) - std::countr_zero(digits) > 25;
            const uint64_t from = i & ~fp::kSign, off = m > from ? m - from : from - m;
            const uint64_t from_digits = (from & fp::kFrac) | (from >> 52 ? 1ull << 52 : 0);
            const int spare = static_cast<int>(std::bit_width(from_digits)) - 25;
            far += spare > 0 ? off > 1ull << (spare - 1) : off != 0;
        }
        CHECK(again == 0 && sign == 0 && wide == 0 && far == 0);
    }
    // stfs: the rows of Andrew Church's ppc750cl.s, and every exponent around the subnormal singles'.
    CHECK(fp::store_single(d(0x3FF5555555555555ull)) == 0x3FAAAAAAu && fp::store_single(d(0x380FFFFFFFFFFFFFull)) == 0x007FFFFFu);
    CHECK(fp::store_single(d(0x50123456789ABCDEull)) == 0x4091A2B3u);  // too large: not an infinity
    CHECK(fp::store_single(-0.0) == 0x80000000u && fp::store_single(d(0xFFF0000000000000ull)) == 0xFF800000u);
    CHECK(fp::store_single(d(0x7FF0000020000000ull)) == 0x7F800001u);  // signalling still
    for (uint64_t e = 872; e <= 898; ++e)
        for (const uint64_t f : {uint64_t{0}, fp::kFrac})
            for (const uint64_t s : {uint64_t{0}, fp::kSign}) {
                const uint64_t i = s | e << 52 | f;
                const uint32_t top = s ? 0x80000000u : 0u;
                const uint32_t want = e >= 874 && e <= 896 ? top | static_cast<uint32_t>(std::floor(std::ldexp(std::fabs(d(i)), 149)))
                                                           : static_cast<uint32_t>(i >> 62) << 30 | static_cast<uint32_t>(i >> 29 & 0x3FFFFFFFu);
                CHECK(fp::store_single(d(i)) == want);
                CHECK(fp::store_single_ftz(d(i)) == (e > 896 ? want : top));
            }
    {
        int changed = 0, rounded = 0;  // lfs then stfs gives back every word; and frC's rounding leaves every single alone
        for (uint64_t w = 0; w < 1ull << 32; w += 257) {
            const double v = fp::load_single(static_cast<uint32_t>(w));
            changed += fp::store_single(v) != static_cast<uint32_t>(w);
            rounded += b(fp::round25(v)) != b(v);
        }
        CHECK(changed == 0 && rounded == 0);
    }
    // fmadds around the midpoints between singles, where rounding twice goes wrong: a, c, b, whether b is
    // taken off, and the single, by exact fractions (Python's): ties to even both ways, just above and just
    // below, products too small for a double, and what random products leave of a midpoint.
    struct Madd { uint64_t a, c, b; bool subtract; uint32_t want; };
    static constexpr Madd kMadds[] = {
        {0x4170000010000000ull, 0x3E70000000000000ull, 0x0000000000000000ull, false, 0x3F800000u}, {0xC170000010000000ull, 0x3E70000000000000ull, 0x0000000000000000ull, false, 0xBF800000u},
        {0x3FF0000000000000ull, 0x3FF0000000000000ull, 0x3E70000000000000ull, false, 0x3F800000u}, {0x4170000030000000ull, 0x3E70000000000000ull, 0x0000000000000000ull, false, 0x3F800002u},
        {0xC170000030000000ull, 0x3E70000000000000ull, 0x0000000000000000ull, false, 0xBF800002u}, {0x3FF0000000000000ull, 0x3FF0000000000000ull, 0x3E88000000000000ull, false, 0x3F800002u},
        {0x4173CEB3F0000000ull, 0x3E70000000000000ull, 0x3C30000000000000ull, false, 0x3F9E75A0u}, {0xC1797B7510000000ull, 0x3E70000000000000ull, 0x3C30000000000000ull, false, 0xBFCBDBA8u},
        {0x4178B529B0000000ull, 0x3E70000000000000ull, 0xBC30000000000000ull, false, 0x3FC5A94Du}, {0xC172163630000000ull, 0x3E70000000000000ull, 0xBC30000000000000ull, false, 0xBF90B1B2u},
        {0x4175EB5610000000ull, 0x3E70000000000000ull, 0x0000000000000010ull, false, 0x3FAF5AB1u}, {0xC17EA7B5B0000000ull, 0x3E70000000000000ull, 0x0000000000000010ull, false, 0xBFF53DADu},
        {0x4179A9A810000000ull, 0x3E70000000000000ull, 0x8000000000000010ull, false, 0x3FCD4D40u}, {0xC17795B930000000ull, 0x3E70000000000000ull, 0x8000000000000010ull, false, 0xBFBCADCAu},
        {0x3370000000000000ull, 0x4008000000000000ull, 0x3FFA02F350000000ull, false, 0x3FD0179Bu}, {0x16687E92154EF7ACull, 0x16687E92154EF7ACull, 0x3FF94B2B90000000ull, false, 0x3FCA595Du},
        {0x0000000000000001ull, 0x07B0000000000000ull, 0x3FF10C67F0000000ull, false, 0x3F886340u}, {0xB370000000000000ull, 0x4008000000000000ull, 0x3FF9B08930000000ull, true, 0xBFCD844Au},
        {0x96687E92154EF7ACull, 0x16687E92154EF7ACull, 0x3FF035EFB0000000ull, true, 0xBF81AF7Eu}, {0x8000000000000001ull, 0x07B0000000000000ull, 0x3FFE8A8530000000ull, true, 0xBFF4542Au},
        {0x3FDE07E7ACC8BF52ull, 0x401FDC5231162427ull, 0x40151D2B00B9F1E0ull, true, 0xBFC53EA1u}, {0xBFD450C73B5F3D87ull, 0x3FBF056F70ABA640ull, 0x402119F7845FF35Aull, false, 0x4108322Fu},
        {0x3FA5E8797524D6B0ull, 0x3FEBB266D2D58443ull, 0xBFFA1BCA600EE767ull, false, 0xBFCC20C0u}, {0xBFF5815CF729B4C9ull, 0x3FF03B556BD0638Bull, 0xBFF5698BCC3F759Dull, false, 0xC02CEAA3u},
        {0x400CF3448AB12C33ull, 0x3FD4F9F2B6BCB64Full, 0x40210667725EC803ull, true, 0xC0EA7221u}, {0x3FCBEDB56A4A5ED7ull, 0x3FC3AA409AE085BFull, 0xBFFC0809478F8198ull, false, 0xBFDBF5DBu},
        {0x3FEF615EEC007B1Bull, 0x3FA2704FF9E48410ull, 0x3FB96C170DCC3588ull, false, 0x3E09DA2Du}, {0xBFDEAD565C35D7EDull, 0x3FFD7758C0E5891Eull, 0x4004368F245D4DEAull, false, 0x3FD26AF3u},
        {0xBFC7B62574B0A4E4ull, 0x3FE30F54D805F5D3ull, 0x3FE910E94F42C4B3ull, true, 0xBF64C650u}, {0x4014C9056F6B8421ull, 0x3FE339211A124C15ull, 0x400245CD73D9DC9Aull, true, 0x3F566406u},
        {0x3FB477795AB1B1E8ull, 0x3FF23058E288B165ull, 0xBFE0B12EBBC87DA0ull, true, 0x3F1CCDB7u}, {0x3FC86C43D4901F34ull, 0x3FD1D475BA3A812Eull, 0x402D240D79AEA339ull, false, 0x4169FA27u},
        {0x3FFD75A809196DA5ull, 0x3F8318198B8B6C80ull, 0xC02E1D2E15C5F554ull, false, 0xC170A321u}, {0x401DAD12FC5AB8F3ull, 0x3FF7DB5308460087ull, 0xC03916D1EB8804EDull, false, 0xC1606EC6u},
        {0xBFD16CE6E46A6E88ull, 0x3FD9ED171EB81433ull, 0x3FCEAE233831B5AEull, false, 0x3E047F9Eu}, {0x3FA94238E21A3A6Cull, 0x3FCEA680AF69DC4Cull, 0xC022083A2F6448B0ull, true, 0x41107235u},
        {0x3F3DA3A398EAB600ull, 0x3F9FE7805E962A88ull, 0x3FC7B923DC355DAEull, false, 0x3E3DCCD1u}, {0xC0007E31160C7C39ull, 0x3FC419F1437A4E64ull, 0x3FC3D2149DFC5E7Bull, false, 0xBE2CF70Fu},
        {0xBFD376AD2C588E0Eull, 0x3FEF9DE130EABFEDull, 0x3FF6C9A64F0EBFEAull, false, 0x3F8FD735u}, {0xBFBB9F3BC5E82D4Eull, 0x400FC0F34140609Aull, 0x3FD20C0A593744A6ull, true, 0xBF35D367u},
        {0xBFEBFCB0FAF71DECull, 0x3FC2E07AB1F69AF3ull, 0xC0270E61CEC56133ull, true, 0x413662BFu}, {0xC01A05E9F0665D75ull, 0x3FEBCF25572A86A8ull, 0x4019BE222206BBD7ull, false, 0x3F482C0Au},
        {0x3FCB460BD76EE017ull, 0x3FED76FEC0655268ull, 0xC000424E8A689290ull, false, 0xBFEB0803u}, {0x400FE13E0948F14Bull, 0x4011BE271B538E13ull, 0xC0316F31604ABAA3ull, false, 0x3E779FBDu},
    };
    for (const Madd& m : kMadds) CHECK(fp::store_single(fp::single(fp::madd_single(d(m.a), d(m.c), d(m.b), m.subtract))) == m.want);
    // fctiw / fctiwz.
    CHECK(b(fp::to_int(3.7, true)) == 0xFFF8000000000003ull);
    CHECK(b(fp::to_int(2.5, false)) == 0xFFF8000000000002ull);  // ties to even
    CHECK(b(fp::to_int(-0.5, true)) == 0xFFF8000100000000ull);  // negative, converts to zero
    CHECK(b(fp::to_int(1e10, true)) == 0xFFF800007FFFFFFFull);
    CHECK(b(fp::to_int(-1e10, true)) == 0xFFF8000080000000ull);
    CHECK(b(fp::to_int(d(fp::kDefaultNan), true)) == 0xFFF8000080000000ull);
    // NaNs: the first NaN operand made quiet, else the default NaN (positive, unlike x86's).
    CHECK(b(fp::add(d(0x7FF0000000000001ull), 1.0)) == 0x7FF8000000000001ull);
    CHECK(b(fp::add(1.0, d(0xFFF8000000000005ull))) == 0xFFF8000000000005ull);
    CHECK(b(fp::sub(std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity())) == fp::kDefaultNan);
    CHECK(b(fp::madd(1.0, d(0x7FF8000000000003ull), d(0x7FF8000000000002ull), true)) == 0x7FF8000000000002ull);  // b before c, unnegated
    // A NaN's payload: fres and ps_res
    // give the operand made quiet, the double's whole fraction, in both halves (no rounding to
    // single); frsqrte the same in ps0. Everything rounded to single (the "s" arithmetic, frsp,
    // ps_rsqrte, stfs) keeps the fraction's top 23 bits: the payload below them is lost. The
    // NaN fctiwz leaves is the case (lifted single mode once lost the low word through fres).
    for (const uint64_t x : {0xFFF800007FFFFFFFull, 0xFFF8000080000000ull, 0x7FF0000000000001ull, 0x7FF7FFFFFFFFFFFFull, 0xFFF8000100000000ull}) {
        const uint64_t q = x | fp::kQuiet, top = q & 0xFFFFFFFFE0000000ull;
        CHECK(b(fp::estimate_reciprocal(d(x))) == q && b(fp::estimate_rsqrt(d(x))) == q);
        CHECK(b(fp::single(d(q))) == top && b(fp::single(fp::estimate_rsqrt(d(x)))) == top);
        CHECK(b(fp::single(fp::add(d(x), 1.0))) == top && b(fp::single(fp::madd_single(1.0, 2.0, d(x), true))) == top);
        CHECK(fp::store_single(d(q)) == static_cast<uint32_t>(((q >> 32) & 0xC0000000u) | ((q >> 29) & 0x3FFFFFFFu)));
        CHECK(b(fp::load_single(fp::store_single(d(q)))) == top);  // a single holds exactly the rounded ones
    }
    CHECK(b(fp::estimate_reciprocal(fp::to_int(d(fp::kDefaultNan), true))) == 0xFFF8000080000000ull);
    // FPSCR[NI]: subnormal results become signed zeros.
    CHECK(b(fp::flush(d(0x8000000000000001ull))) == 0x8000000000000000ull);
    CHECK(b(fp::single(d(0xB800000000000000ull))) == 0x8000000000000000ull);  // -2^-127: a subnormal single
    CHECK(fp::single(d(0x3810000000000000ull)) == d(0x3810000000000000ull));   // 2^-126: the smallest normal single
    CHECK(fp::compare(1.0, d(fp::kDefaultNan)) == 1 && fp::compare(1.0, 2.0) == 8 && fp::compare(-0.0, 0.0) == 2);
    // single_to_f: to_f(single(v)) bit for bit, on edges and on doubles of every exponent and
    // around the single range's ends (where the host's rounding reaches the smallest normal or
    // infinity), random mantissas.
    unsigned bad = 0;
    auto check_single_to_f = [&](double v) { bad += fp::fbits(fp::single_to_f(v)) != fp::fbits(fp::to_f(fp::single(v))); };
    for (const uint64_t x : std::initializer_list<uint64_t>{0x0ull, fp::kSign, 0x3810000000000000ull, 0x380FFFFFFFFFFFFFull, 0x380FFFFFF0000000ull, 0x380FFFFFE0000000ull,
                             0x47EFFFFFE0000000ull, 0x47EFFFFFF0000000ull, 0x47EFFFFFEFFFFFFFull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
                             0x7FF0000000000001ull, 0x7FF8000000000000ull, 0xFFF4000000000000ull, 0x0000000000000001ull, 0x36A0000000000000ull})
        check_single_to_f(d(x)), check_single_to_f(d(x ^ fp::kSign));
    uint64_t state = 0xD1B54A32D192ED03ull;
    for (unsigned n = 0; n < 2000000; ++n) {
        state ^= state >> 12, state ^= state << 25, state ^= state >> 27;
        const uint64_t r = state * 0x2545F4914F6CDD1Dull;
        uint64_t e;
        switch (n % 4) {
        case 0: e = (r >> 52) & 0x7FF; break;                          // any exponent
        case 1: e = 0x380 - 2 + (r >> 60) % 5; break;                  // around the smallest normal single
        case 2: e = 0x47F - 2 + (r >> 60) % 5; break;                  // around the largest
        default: e = 0x3F0 + (r >> 59) % 32; break;                    // ordinary
        }
        check_single_to_f(d((r & (fp::kSign | fp::kFrac)) | e << 52));
    }
    CHECK(bad == 0);
    // to_int's inline fctiwz against the whole rule, around the ends of the range and zero.
    bad = 0;
    for (const double v : {2147483647.999, 2147483648.0, -2147483648.0, -2147483648.999, -2147483649.0, -0.0, -0.75, 0.75,
                           std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), d(fp::kDefaultNan)})
        bad += fp::bits(fp::to_int(v, true)) != fp::bits(fp::to_int_any(v, true));
    for (unsigned n = 0; n < 1000000; ++n) {
        state ^= state >> 12, state ^= state << 25, state ^= state >> 27;
        const uint64_t r = state * 0x2545F4914F6CDD1Dull;
        const double v = d((r & (fp::kSign | fp::kFrac)) | uint64_t{n % 2 ? 0x3F0 + (r >> 59) % 48 : (r >> 52) & 0x7FF} << 52);
        bad += fp::bits(fp::to_int(v, true)) != fp::bits(fp::to_int_any(v, true));
    }
    CHECK(bad == 0);
}

// Single mode (cpu.hpp): each float operation against the double helpers it
// stands for, on operands chosen to reach every way through: random bit
// patterns (NaNs, infinities, denormals), ordinary numbers of like size (the
// host's arithmetic, with every rounding case), numbers at the bottom of the
// single range (NI mode's zeros) and sums built to sit exactly halfway
// between two singles (where rounding twice would go wrong).
void test_fp_single_mode() {
    namespace fp = ::qilin::rt::fp;
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto rnd = [&]() {  // xorshift64*
        state ^= state >> 12, state ^= state << 25, state ^= state >> 27;
        return static_cast<uint32_t>((state * 0x2545F4914F6CDD1Dull) >> 32);
    };
    auto operand = [&]() -> float {
        static const uint32_t special[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u,
                                           0x7F800001u, 0xFFBFFFFFu, 1, 0x807FFFFFu, 0x00800000u, 0x80800000u, 0x00800001u, 0x7F7FFFFFu,
                                           0xFF7FFFFFu, 0x00FFFFFFu, 0x3F7FFFFFu, 0x3F800001u, 0x33800000u, 0x4B800000u};
        const uint32_t r = rnd();
        switch (r % 8) {
        case 0: return fp::ffrom(special[rnd() % std::size(special)]);
        case 1: return fp::ffrom(rnd());                                                            // any bits
        case 2: return fp::ffrom((rnd() & 0x807FFFFFu) | ((rnd() % 4) << 23));                       // the bottom: denormals to 2^-124
        case 3: return fp::ffrom((rnd() & 0x807FFFFFu) | ((60 + rnd() % 10) << 23));                 // squares land at the bottom
        case 4: return fp::ffrom((rnd() & 0x80000000u) | ((120 + rnd() % 16) << 23) | (rnd() & 0x7FF000u));  // short mantissas: exact sums and ties
        default: return fp::ffrom((rnd() & 0x807FFFFFu) | ((117 + rnd() % 20) << 23));               // ordinary: 2^-10 to 2^9
        }
    };
    auto same = [](float got, double want) { return fp::fbits(got) == fp::store_single(want) && fp::bits(fp::to_d(got)) == fp::bits(want); };
    unsigned bad = 0, fast_double = 0, ties = 0, exact_ties = 0, rounded_ties = 0, hair_decided = 0;
    [[maybe_unused]] unsigned fast_fused = 0;
    for (unsigned n = 0; n < 3000000; ++n) {
        float a = operand(), b = operand();
        const float c = operand();
        const bool sub = rnd() & 1;
        if (n % 5 == 0) {
            // b such that a*c + b is exactly halfway between two singles, or a hair off it: the
            // product's low part, cancelled or not, around a single plus half its last place.
            const double prod = static_cast<double>(a) * static_cast<double>(c);
            const float near = static_cast<float>(prod);
            if (std::isfinite(near) && near != 0.0f && fp::ordinary(near)) {
                b = fp::ffrom(fp::fbits(near) ^ 0x80000000u ^ (rnd() % 3));  // close to -prod: the sum is the product's own low bits
                if (sub) b = -b;
                ++ties;
            }
        }
        if (n % 5 == 1) {
            // b plus half of its last place, exactly (a true tie: a weight of 1) or less a hair
            // too small for a double to keep: then the sum rounds to the same double, and only
            // the lost hair says the single below is the nearer.
            const uint32_t e = 100 + rnd() % 40, j = rnd() % 4;  // j = 0: exact
            const float one = fp::ffrom(0x3F800000u + j);          // 1 + j last places
            const float half = fp::ffrom((rnd() & 0x80000000u) | (j ? ((e - 25) << 23) | (0x800000u - 2 * j) : (e - 24) << 23));
            const float base = fp::ffrom((rnd() & 0x80000000u) | (e << 23) | (rnd() & 0x7FFFFFu));
            const double want = fp::single(fp::madd_single(fp::to_d(one), fp::to_d(half), fp::to_d(base), sub));
            bad += !same(fp::madd_s(one, half, base, sub), want);
            bool f2;
            const float by2 = fp::madd_by_double(one, half, base, sub, f2);
            const double sum = static_cast<double>(one) * static_cast<double>(half) + static_cast<double>(sub ? -base : base);
            if ((fp::bits(sum) & 0x1FFFFFFFull) == 0x10000000ull) {
                if (f2) bad += !same(by2, want) || j != 0, ++exact_ties;
                else bad += j == 0, ++rounded_ties;
                // The hair matters: the plain rounding of the double is wrong for about half of them.
                if (!f2 && !same(by2, want)) ++hair_decided;
            }
        }
        const double da = fp::to_d(a), db = fp::to_d(b), dc = fp::to_d(c);
        // Every float is the single-precision image of its double, both ways.
        float back;
        bad += !(fp::to_f_exact(da, back) && fp::fbits(back) == fp::fbits(a));
        bad += !same(fp::add_s(a, b), fp::single(fp::add(da, db)));
        bad += !same(fp::sub_s(a, b), fp::single(fp::sub(da, db)));
        bad += !same(fp::mul_s(a, c), fp::single(fp::mul(da, fp::round25(dc))));
        bad += !same(fp::div_s(a, b), fp::single(fp::div(da, db)));
        const double madd = fp::single(fp::madd_single(da, dc, db, sub));
        bad += !same(fp::madd_s(a, c, b, sub), madd);
        bad += !same(fp::neg_unless_nan_s(fp::madd_s(a, c, b, sub)), fp::neg_unless_nan(madd));
        bool fast;
        const float by_double = fp::madd_by_double(a, c, b, sub, fast);
        if (fast) bad += !same(by_double, madd), ++fast_double;
#if defined(QILIN_FUSED_FLOAT)
        const float fused = fp::madd_fused(a, c, b, sub);
        if (fp::ordinary(fused)) bad += !same(fused, madd), ++fast_fused;
#endif
        bad += !same(fp::single_s(a), fp::single(da));
        bad += !same(fp::res_s(a), fp::estimate_reciprocal(da));
        bad += !same(fp::rsqrte_s(a), fp::single(fp::estimate_rsqrt(da)));
        bad += !same(fp::neg_s(a), fp::from_bits(fp::bits(da) ^ fp::kSign));
        bad += !same(fp::abs_s(a), fp::from_bits(fp::bits(da) & ~fp::kSign));
        bad += !same(fp::nabs_s(a), fp::from_bits(fp::bits(da) | fp::kSign));
        bad += fp::compare_s(a, b) != fp::compare(da, db);
        bad += (a >= -0.0f) != (da >= -0.0);
        bad += qilin::rt::psq_bits_s(a) != fp::store_single_ftz(da);
        bad += fp::fbits(a) != fp::store_single(da);
    }
    CHECK(bad == 0);
    CHECK(fast_double > 1500000 && ties > 300000);  // the fast way is the usual one, and the halfway cases were made
    // Sums that are halfway and exact go the fast way; the ones a rounding put there don't, and
    // of those the lost hair changed the answer for many.
    CHECK(exact_ties > 50000 && rounded_ties > 100000 && hair_decided > 20000);
#if defined(QILIN_FUSED_FLOAT)
    CHECK(fast_fused > 1500000);
#endif
    // A double that isn't a single-precision value isn't taken for one.
    float f;
    volatile double huge = 1e300;  // (not a constant: MSVC warns of the overflow its constant folding finds in the dead branch)
    CHECK(!fp::to_f_exact(0.1, f) && !fp::to_f_exact(fp::from_bits(1), f) && !fp::to_f_exact(huge, f));
    CHECK(fp::to_f_exact(0.5, f) && f == 0.5f && fp::to_f_exact(-0.0, f) && fp::fbits(f) == 0x80000000u);
    CHECK(fp::to_f_exact(fp::from_bits(0x7FF0000020000000ull), f) && fp::fbits(f) == 0x7F800001u);  // a signalling NaN a single can hold
    CHECK(!fp::to_f_exact(fp::from_bits(0xFFF800007FFFFFFFull), f));  // a NaN whose payload a single can't hold
    // NaN payloads through every single-mode operation: each float NaN (quiet and signalling,
    // both signs, payloads at the top, the bottom and all of the fraction) as each operand, against
    // the double helpers; and the rounding of a double NaN with payload below a single's
    // (single_to_f, the mixed path's) keeps the top 23 bits.
    bad = 0;
    unsigned nans = 0;
    for (const uint32_t frac : {0x400000u, 0x000001u, 0x7FFFFFu, 0x3FFFFFu, 0x400001u, 0x155555u, 0x600000u}) {
        for (const uint32_t sign : {0u, 0x80000000u}) {
            const float x = fp::ffrom(sign | 0x7F800000u | frac);
            const double dx = fp::to_d(x);
            for (const float y : {1.5f, -0.0f, fp::ffrom(0x7FC00123u), fp::ffrom(0xFF800001u), std::numeric_limits<float>::infinity()}) {
                const double dy = fp::to_d(y);
                for (int order = 0; order < 2; ++order) {
                    const float a = order ? y : x, o = order ? x : y;
                    const double da = order ? dy : dx, dob = order ? dx : dy;
                    bad += !same(fp::add_s(a, o), fp::single(fp::add(da, dob)));
                    bad += !same(fp::sub_s(a, o), fp::single(fp::sub(da, dob)));
                    bad += !same(fp::mul_s(a, o), fp::single(fp::mul(da, fp::round25(dob))));
                    bad += !same(fp::div_s(a, o), fp::single(fp::div(da, dob)));
                    for (const bool sub : {false, true}) {
                        bad += !same(fp::madd_s(a, o, y, sub), fp::single(fp::madd_single(da, dob, dy, sub)));
                        bad += !same(fp::madd_s(y, a, o, sub), fp::single(fp::madd_single(dy, da, dob, sub)));
                        bad += !same(fp::neg_unless_nan_s(fp::madd_s(a, o, y, sub)), fp::neg_unless_nan(fp::single(fp::madd_single(da, dob, dy, sub))));
                    }
                    bad += fp::compare_s(a, o) != fp::compare(da, dob);
                }
                ++nans;
            }
            bad += !same(fp::single_s(x), fp::single(dx));
            bad += !same(fp::res_s(x), fp::estimate_reciprocal(dx));
            bad += !same(fp::rsqrte_s(x), fp::single(fp::estimate_rsqrt(dx)));
            bad += !same(fp::neg_s(x), fp::from_bits(fp::bits(dx) ^ fp::kSign)) || !same(fp::abs_s(x), fp::from_bits(fp::bits(dx) & ~fp::kSign));
            bad += qilin::rt::psq_bits_s(x) != fp::store_single_ftz(dx);
            // A double NaN with payload below the float's: rounded, the top 23 bits, quiet.
            for (const uint64_t low : {0x1ull, 0x1FFFFFFFull, 0x10000000ull}) {
                const double wide = fp::from_bits(fp::bits(dx) | low);
                bad += fp::fbits(fp::single_to_f(wide)) != (fp::fbits(x) | 0x400000u);
                bad += fp::fbits(fp::single_to_f(wide)) != fp::fbits(fp::to_f(fp::single(wide)));
            }
        }
    }
    CHECK(bad == 0 && nans == 70);

    // The lifter: single mode where a function's floating point is all single precision.
    auto fn = [](std::initializer_list<uint32_t> words) {
        LiftInput in;
        in.start = 0x80003000;
        uint32_t a = in.start;
        for (uint32_t w : words) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
        return lift(in);
    };
    // lfs f1,0(r3); lfs f2,4(r3); fmuls f1,f1,f2; stfs f1,8(r3); blr: nothing read first, one version, floats.
    const Lifted leaf = fn({0xC0230000u, 0xC0430004u, 0xEC2100B2u, 0xD0230008u, 0x4E800020u});
    CHECK(leaf.ok && leaf.code.contains("float f1 = 0.0f;") && leaf.code.contains("fp::mul_s(f1, f2)") && !leaf.code.contains("_d(c)"));
    CHECK(leaf.code.contains("c.ps0[1] = fp::to_d(f1); c.ps0[2] = fp::to_d(f2);") && leaf.code.contains("c.ps1[2] = fp::to_d(p2);"));
    // mtspr GQR3,r4; psq_l f1,0(r3),0,3; psq_st f1,8(r3),0,3; blr: the GQR in a local, read on
    // entry, written through to the Cpu and the local, and passed to both.
    const Lifted gqr = fn({0x7C93E3A6u, 0xE0233000u, 0xF0233008u, 0x4E800020u});
    CHECK(gqr.ok && gqr.code.contains("uint32_t gqr3 = c.gqr[3];") && gqr.code.contains("c.gqr[3] = r4; gqr3 = r4;"));
    CHECK(gqr.code.contains("psq_load_v(m, ea, 3, gqr3, false, q1);") && gqr.code.contains("psq_store_v(m, ea, 3, gqr3, false, q1);"));
    // Paired-single work keeps each FPR as one vector (cpu.hpp, ps::V): psq_l f1,0(r3),0,3;
    // psq_l f2,8(r3),0,3; ps_madd f3,f1,f2,f1; ps_merge10 f4,f3,f1; ps_nmsub f5,f1,f2,f3;
    // ps_muls1 f6,f1,f2; fadds f7,f1,f2; fneg f4,f4; psq_st f3,0(r4),0,3; blr.
    const std::initializer_list<uint32_t> paired_words = {0xE0233000u, 0xE0433008u, 0x106108BAu, 0x10830CA0u, 0x10A118BCu,
                                                          0x10C1009Au, 0xECE1102Au, 0xFC802050u, 0xF0643000u, 0x4E800020u};
    const Lifted paired = fn(paired_words);
    CHECK(paired.ok && paired.code.contains("ps::V q1 = ps::zero();") && !paired.code.contains("float f1"));
    CHECK(paired.code.contains("psq_load_v(m, ea, 3, gqr3, false, q1);") && paired.code.contains("q3 = ps::madd(q1, q2, q1, false);"));
    CHECK(paired.code.contains("q4 = ps::merge10(q3, q1);") && paired.code.contains("q5 = ps::neg_unless_nan(ps::madd(q1, q2, q3, true));"));
    CHECK(paired.code.contains("q6 = ps::mul(q1, ps::dup_hi(q2));") && paired.code.contains("q7 = ps::splat(fp::add_s(ps::lo(q1), ps::lo(q2)));"));
    CHECK(paired.code.contains("q4 = ps::set_lo(q4, fp::neg_s(ps::lo(q4)));") && paired.code.contains("psq_store_v(m, ea, 3, gqr3, false, q3);"));
    // Both halves of a register written on every path go back as one conversion of the pair.
    CHECK(paired.code.contains("ps::put(c.ps0[3], c.ps1[3], q3); ") && paired.code.contains("ps::put(c.ps0[7], c.ps1[7], q7); ") &&
          !paired.code.contains("fp::to_d(ps::lo(q3))"));
    // With GQR0 never written in the program (LiftInput::gqr0_float): psq_l f1,0(r3),0,0;
    // ps_add f1,f1,f1; psq_st f1,8(r3),1,0; psq_st f1,16(r1),0,0; blr: its float form, no GQR local,
    // and through the stack pointer the stack's.
    LiftInput g0;
    g0.start = 0x80003000;
    for (uint32_t a = g0.start; uint32_t w : {0xE0230000u, 0x1021082Au, 0xF0238008u, 0xF0210010u, 0x4E800020u}) g0.insns.emplace_back(a, ppc::decode(w)), a += 4;
    g0.gqr0_float = true;
    const Lifted fixed = lift(g0);
    CHECK(fixed.ok && fixed.code.contains("psq_load_v0(m, ea, false, q1);") && fixed.code.contains("psq_store_v0(m, ea, true, q1);") &&
          fixed.code.contains("psq_store_v0_stack(m, ea, false, q1);") && !fixed.code.contains("gqr0"));
    g0.paired_vectors = false;
    const Lifted fixed_s = lift(g0);
    CHECK(fixed_s.ok && fixed_s.code.contains("psq_load_s0(m, ea, false, f1, p1);") && fixed_s.code.contains("psq_store_s0(m, ea, true, f1, 0.0f);"));
    CHECK(fixed_s.code.contains("fn_80003000_d(Cpu& c)") == false && !fixed_s.code.contains("gqr0"));
    g0.gqr0_float = false;  // (else as before)
    CHECK(lift(g0).code.contains("psq_load_s(m, ea, 0, gqr0, false, f1, p1);"));
    // As two floats each where asked (qilin lift --no-ps-vectors, to measure against).
    LiftInput two;
    two.start = 0x80003000;
    for (uint32_t a = two.start; uint32_t w : paired_words) two.insns.emplace_back(a, ppc::decode(w)), a += 4;
    two.paired_vectors = false;
    const Lifted floats = lift(two);
    CHECK(floats.ok && floats.code.contains("float f1 = 0.0f;") && floats.code.contains("psq_load_s(m, ea, 3, gqr3, false, f1, p1);"));
    CHECK(floats.code.contains("const float t0 = fp::madd_s(f1, f2, f1, false); const float t1 = fp::madd_s(p1, p2, p1, false);"));
    // Halves read first are fetched into the vector's lanes: ps_add f1,f1,f2; blr.
    const Lifted fetched = fn({0x1021102Au, 0x4E800020u});
    CHECK(fetched.ok && fetched.code.contains("int(ps::fetch_lo(c.ps0[1], q1)) & int(ps::fetch_lo(c.ps0[2], q2)) & int(ps::fetch_hi(c.ps1[1], q1))"));
    CHECK(fetched.code.contains("q1 = ps::add(q1, q2);") && fetched.code.contains("static void fn_80003000_d(Cpu& c)"));
    // mtspr GQR3,r4; blr (a setter): written to the Cpu, and no local that nothing reads.
    const Lifted setter = fn({0x7C93E3A6u, 0x4E800020u});
    CHECK(setter.ok && setter.code.contains("c.gqr[3] = r4;") && !setter.code.contains("gqr3"));
    // Stores to the write-gather pipe, known by their address: lis r4,0xCC01; stb r0,-0x8000(r4); lwz r5,0(r3);
    // stw r5,-0x8000(r4); blr: one run, and the pipe goes on, if it must, before the load.
    const std::initializer_list<uint32_t> pipe_words = {0x3C80CC01u, 0x98048000u, 0x80A30000u, 0x90A48000u, 0x4E800020u};
    const Lifted piped = fn(pipe_words);
    CHECK(piped.ok && piped.code.contains("    pipe = pipe_at();\n    pipe_put8(pipe, r0);\n    pipe_before(c, pipe, r3 + 0u);\n    r5 = read32(m, r3 + 0u);\n"
                                          "    pipe_put32(pipe, r5);\n    pipe_end(c, pipe);\n"));
    // Without the lis nothing says where r4 points: the ordinary store. So too where a path comes in without it
    // (beq over the lis), and everywhere when asked (qilin lift --no-pipe-runs).
    CHECK(!fn({0x98048000u, 0x90A48000u, 0x4E800020u}).code.contains("pipe"));
    CHECK(!fn({0x41820008u, 0x3C80CC01u, 0x98048000u, 0x4E800020u}).code.contains("pipe"));
    LiftInput apart;
    apart.start = 0x80003000;
    for (uint32_t a = apart.start; uint32_t w : pipe_words) apart.insns.emplace_back(a, ppc::decode(w)), a += 4;
    apart.pipe_runs = false;
    CHECK(lift(apart).ok && !lift(apart).code.contains("pipe"));
    // stwu r5,-0x8000(r4); stw r0,0(r4): the base moved to the pipe's address itself, still known.
    CHECK(fn({0x3C80CC01u, 0x94A48000u, 0x90040000u, 0x4E800020u}).code.contains("pipe_put32(pipe, r5); r4 = ea; }\n    pipe_put32(pipe, r0);\n    pipe_end(c, pipe);"));
    // lwz r3,8(r1); stw r3,12(r1); lwz r5,-16(r1); lwz r4,0(r3); lwzx r6,r1,r4; blr: the stack's
    // accesses go without the slow range's test; through any other register, or indexed, with it.
    const Lifted stack = fn({0x80610008u, 0x9061000Cu, 0x80A1FFF0u, 0x80830000u, 0x7CC1202Eu, 0x4E800020u});
    CHECK(stack.ok && stack.code.contains("r3 = read32_stack(m, r1 + 8u);") && stack.code.contains("write32_stack(m, r1 + 12u, r3);"));
    CHECK(stack.code.contains("r5 = read32_stack(m, r1 - 16u);") && stack.code.contains("r4 = read32(m, r3") &&
          stack.code.contains("r6 = read32(m, r1 + r4);"));
    // lwz r3,-100(r13); stw r3,4(r13); lwz r4,8(r2); lwz r5,8(r20); blr: the small data bases' too,
    // and not a register whose name starts the same.
    const Lifted sda = fn({0x806DFF9Cu, 0x906D0004u, 0x80820008u, 0x80B40008u, 0x4E800020u});
    CHECK(sda.ok && sda.code.contains("r3 = read32_stack(m, r13 - 100u);") && sda.code.contains("write32_stack(m, r13 + 4u, r3);"));
    CHECK(sda.code.contains("r4 = read32_stack(m, r2 + 8u);") && sda.code.contains("r5 = read32(m, r20 + 8u);"));
    // stwu r1,-288(r1); stfd f31,272(r1); psq_st f31,280(r1),0,0; stmw r29,20(r1); lfd f31,272(r1); blr:
    // a prologue's saves, the address named first, go the stack's way too.
    const Lifted saves = fn({0x9421FEE0u, 0xDBE10110u, 0xF3E10118u, 0xBFA10014u, 0xCBE10110u, 0x4E800020u});
    CHECK(saves.ok && saves.code.contains("ea = r1 - 288u; write32_stack(m, ea, r1);") && saves.code.contains("ea = r1 + 272u; write64_stack(m, ea,"));
    CHECK(saves.code.contains("ea = r1 + 280u; psq_store_stack(m, ea,") || saves.code.contains("ea = r1 + 280u; psq_store_s_stack(m, ea,"));
    CHECK(saves.code.contains("if (is_slow_stack(ea, 12u))") && saves.code.contains("read64_stack(m, ea)") && !saves.code.contains("write32(c, ea"));
    // fadds f1,f1,f2; blr: f1 and f2 are read first, so the double version stays behind a check.
    const Lifted args = fn({0xEC21102Au, 0x4E800020u});
    CHECK(args.ok && args.code.contains("static void fn_80003000_d(Cpu& c)") && args.code.contains("fp::single(fp::add(f1, f2))"));
    CHECK(args.code.contains("if (!(int(fp::to_f_exact(c.ps0[1], f1)) & int(fp::to_f_exact(c.ps0[2], f2)))) [[unlikely]] { fn_80003000_d(c); return; }"));
    CHECK(args.code.contains("fp::add_s(f1, f2)") && !args.code.contains("c.ps0[2] = fp::to_d(f2)"));  // f2 is only read: left alone
    // cmpwi r3,0; beqlr; lfs f1,0(r4); blr: the early way out writes nothing back, the other f1.
    const Lifted early = fn({0x2C030000u, 0x4D820020u, 0xC0240000u, 0x4E800020u});
    CHECK(early.ok && !early.code.contains("written") && early.code.contains("c.ps0[1] = fp::to_d(f1); c.ps1[1] = fp::to_d(p1);"));
    // cmpwi r3,0; beq +8; lfs f1,0(r4); blr: one way out, f1 written on one path to it: a flag says which.
    const Lifted maybe = fn({0x2C030000u, 0x41820008u, 0xC0240000u, 0x4E800020u});
    CHECK(maybe.ok && maybe.code.contains("uint64_t written = 0;") && maybe.code.contains("written |= 0x200000002ull;"));
    CHECK(maybe.code.contains("if (written & 0x2ull) c.ps0[1] = fp::to_d(f1); if (written & 0x200000000ull) c.ps1[1] = fp::to_d(p1);"));
    // fadd f1,f1,f2 (double arithmetic); blr: no single mode.
    const Lifted dbl = fn({0xFC21102Au, 0x4E800020u});
    CHECK(dbl.ok && dbl.code.contains("double f1 = c.ps0[1];") && !dbl.code.contains("float"));
    // The output compiles without a warning: a lone blr leaves its parameter unnamed, and a
    // "written" flag exists only where some way out reads it.
    CHECK(fn({0x4E800020u}).code.contains("void fn_80003000(Cpu&) {"));
    CHECK(!fn({0xFC200890u, 0x4E800020u}).code.contains("f1 = f1"));  // fmr f1,f1: no self-assignment
    // cmpwi r3,0; beq +8; lfs f1,0(r4); lfs f1,4(r4); blr: f1 is written on every path to the one way out.
    const Lifted every = fn({0x2C030000u, 0x41820008u, 0xC0240000u, 0xC0240004u, 0x4E800020u});
    CHECK(every.ok && every.code.contains("float f1") && !every.code.contains("written"));
    // lfs f1,0(r3); bl elsewhere; blr: the call gets f1 written back, and nothing after it reads
    // a register as a single, so there is no double version to fall back on.
    auto with_calls = [](std::initializer_list<uint32_t> words) {
        LiftInput in;
        in.start = 0x80003000;
        uint32_t a = in.start;
        for (uint32_t w : words) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
        in.is_function = [](uint32_t) { return true; };
        return lift(in);
    };
    const Lifted with_call = with_calls({0xC0230000u, 0x48000101u, 0x4E800020u});
    CHECK(with_call.ok && with_call.code.contains("float f1") && with_call.code.contains("c.ps0[1] = fp::to_d(f1); c.ps1[1] = fp::to_d(p1);  fn_80003104(c);"));
    CHECK(!with_call.code.contains("fn_80003000_d") && !with_call.code.contains("return; }"));  // (and the return writes nothing back)
    // stfd f31,8(r1); lfs f31,0(r3); bl; fadds f1,f31,f31; lfd f31,8(r1); blr: a compiler's
    // save and restore of an FPR around paired-single work. The save stores the Cpu's f31, single
    // or not; after the call f31 is fetched again, and the double version takes over there if it
    // isn't a single; the restore goes straight to the Cpu, and the return writes back f1 only.
    const Lifted saved = with_calls({0xDBE10008u, 0xC3E30000u, 0x48000101u, 0xEC3FF82Au, 0xCBE10008u, 0x4E800020u});
    CHECK(saved.ok && saved.code.contains("static void fn_80003000_d(Cpu& c, unsigned resume)"));
    CHECK(saved.code.contains("switch (resume) { case 1: goto R_1; default: break; }") && saved.code.contains("R_1:\n"));
    CHECK(saved.code.contains("write64_stack(m, ea, fp::bits(c.ps0[31]));"));
    CHECK(saved.code.contains("if (!(int(fp::to_f_exact(c.ps0[31], f31)))) [[unlikely]] { ") && saved.code.contains("fn_80003000_d(c, 1); return; }"));
    CHECK(saved.code.contains("c.ps0[31] = fp::from_bits(read64_stack(m, ea));"));
    CHECK(saved.code.contains("c.ps0[1] = fp::to_d(f1); c.ps1[1] = fp::to_d(p1);  return;") && !saved.code.contains("written"));
    // stfs f1,0(r3); lfs f2,4(r3); fadds f2,f2,f2; stfs f2,8(r3); blr: f1 is stored as the register
    // stands (the Cpu's: a prologue's save is the same), so nothing checks it on entry.
    const Lifted stored = fn({0xD0230000u, 0xC0430004u, 0xEC42102Au, 0xD0430008u, 0x4E800020u});
    CHECK(stored.ok && stored.code.contains("write32(m, ea, fp::store_single(c.ps0[1]));") && !stored.code.contains("_d(c)"));
    CHECK(stored.code.contains("write32(m, r3 + 8u, fp::fbits(f2));"));
    // Doubles in the Cpu. lfs f1,0(r3); frsqrte f0,f1; fmuls f2,f0,f0; stfs f2,4(r3); blr (an inlined
    // square root's estimate): the estimate goes to the Cpu's f0 and is read from there by the double
    // helpers, the rest is floats, and the way out doesn't write f0 back over it.
    const Lifted rsqrt = fn({0xC0230000u, 0xFC000834u, 0xEC400032u, 0xD0430004u, 0x4E800020u});
    CHECK(rsqrt.ok && rsqrt.code.contains("float f1") && rsqrt.code.contains("c.ps0[0] = fp::estimate_rsqrt(fp::to_d(f1));"));
    CHECK(rsqrt.code.contains("const float t = fp::single_to_f(fp::mul(c.ps0[0], fp::round25(c.ps0[0]))); f2 = t; p2 = t;"));
    CHECK(!rsqrt.code.contains("c.ps0[0] = fp::to_d(f0)") && !rsqrt.code.contains("_d(c)"));
    // lfs f1,0(r3); fctiwz f2,f1; fres f4,f2; stfs f4,4(r3); blr: fres of a double in the Cpu (here
    // always a NaN). Its estimate goes to floats where a float holds it; where it doesn't (a NaN
    // with payload below a single's, which fres keeps whole) the halves go back, the estimate to
    // both of f4's, and the double version takes over after the fres.
    const Lifted res = fn({0xC0230000u, 0xFC40081Eu, 0xEC801030u, 0xD0830004u, 0x4E800020u});
    CHECK(res.ok && res.code.contains("static void fn_80003000_d(Cpu& c, unsigned resume)") && res.code.contains("case 1: goto R_1;"));
    CHECK(res.code.contains("{ const double r = fp::estimate_reciprocal(c.ps0[2]); float t; if (!fp::to_f_exact(r, t)) [[unlikely]] { "));
    CHECK(res.code.contains("c.ps0[1] = fp::to_d(f1); c.ps1[1] = fp::to_d(p1); c.ps0[4] = r; c.ps1[4] = r; fn_80003000_d(c, 1); return; } f4 = t; p4 = t; }"));
    // lfs f1,0(r3); lfd f0,8(r3); fmuls f1,f1,f0; stfs f1,0(r3); blr: a double constant, read from the Cpu.
    const Lifted constant = fn({0xC0230000u, 0xC8030008u, 0xEC210032u, 0xD0230000u, 0x4E800020u});
    CHECK(constant.ok && constant.code.contains("c.ps0[0] = fp::from_bits(read64(m, ea));"));
    CHECK(constant.code.contains("fp::single_to_f(fp::mul(fp::to_d(f1), fp::round25(c.ps0[0])))"));
    // cmpwi r3,0; beq +8; lfd f1,0(r4); fadds f2,f1,f1; blr: f1 a double on one path and the
    // caller's (a float) on the other: no single mode.
    CHECK(!fn({0x2C030000u, 0x41820008u, 0xC8240000u, 0xEC41082Au, 0x4E800020u}).code.contains("float"));
    // lfd f1,0(r3); fadds f1,f1,f1; blr, and bl; frsp f1,f1; blr: a double used as a single
    // (a conversion's constant, a double a call returned): no single mode, it would never stay in it.
    CHECK(!with_calls({0xC8230000u, 0xEC21082Au, 0x4E800020u}).code.contains("float"));
    CHECK(!with_calls({0x48000101u, 0xFC200818u, 0x4E800020u}).code.contains("float"));
    // Around a call, only what the callee (with all it calls) may touch goes back and is read
    // again, and the stack pointer; of that, only what this function has changed since it last
    // had it from the Cpu (r3 isn't written before the call, r4 never: neither goes back). The leaf: addi r3,r3,1; blr. Its caller: stwu r1,-16(r1);
    // addi r31,r4,0; bl leaf; add r3,r3,r31; addi r1,r1,16; blr.
    {
        auto input = [](uint32_t start, std::initializer_list<uint32_t> words) {
            LiftInput in;
            in.start = start;
            uint32_t a = start;
            for (uint32_t w : words) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
            in.is_function = [](uint32_t) { return true; };
            return in;
        };
        const LiftInput callee = input(0x80003108, {0x38630001u, 0x4E800020u});
        LiftInput caller = input(0x80003000, {0x9421FFF0u, 0x3BE40000u, 0x48000101u, 0x7C63FA14u, 0x38210010u, 0x4E800020u});
        const LiftInput through_pointer = input(0x80003200, {0x4E800421u, 0x4E800020u});  // bctrl; blr
        std::map<uint32_t, CallSummary> summaries{{callee.start, summarize(callee)}, {caller.start, summarize(caller)}, {through_pointer.start, summarize(through_pointer)}};
        CHECK(summaries.at(callee.start).own.gpr == 8u && !summaries.at(callee.start).own.all);
        CHECK(summaries.at(caller.start).callees == (std::set<uint32_t>{callee.start}) && summaries.at(through_pointer.start).own.all);
        const std::map<uint32_t, RegSet> sets = close_over_calls(summaries);
        CHECK(sets.at(caller.start).gpr == (1u << 1 | 1u << 3 | 1u << 4 | 1u << 31) && (sets.at(caller.start).other & 0x100u));
        caller.callee_regs = [&sets](uint32_t a) { return sets.contains(a) ? &sets.at(a) : nullptr; };
        const Lifted l = lift(caller);
        CHECK(l.ok && l.code.contains("lr = 0x8000300Cu; c.r[1] = r1;  fn_80003108(c); r3 = c.r[3]; "));
        CHECK(l.code.contains("c.r[1] = r1; c.r[3] = r3; c.r[31] = r31; c.lr = lr;  return;"));
        // A callee with no summary (replaced code), or one that calls through a pointer: everything.
        caller.callee_regs = [&sets](uint32_t) { return &sets.at(0x80003200u); };
        CHECK(lift(caller).code.contains("c.r[1] = r1; c.r[31] = r31; c.lr = lr;  fn_80003108(c); r1 = c.r[1]; r3 = c.r[3]; r4 = c.r[4]; r31 = c.r[31]; lr = c.lr; "));
    }
    // lfs f1,0(r3); bcl 4,eq,elsewhere; blr: a conditional call: no single mode.
    CHECK(!with_calls({0xC0230000u, 0x40820101u, 0x4E800020u}).code.contains("float"));
}

// A pointer to a function made from a register set before a loop (CodeWarrior hoists the lis
// out of the loop that uses it): the function is still found (from Wii Sports QilinRecomp).
void test_cfg_loop_callback() {
    Program p;
    put_be32(p.bytes, 0xE0, 0x80003260);                      // entry
    p.word(0x80003260, 0x3FC08000);                           // lis r30,0x8000
    p.word(0x80003264, Program::b(0x80003264, 0x80003180, true));  // bl preserves r30
    p.word(0x80003268, Program::b(0x80003268, 0x80003270));    // b to loop
    p.word(0x8000326C, 0x60000000);                           // nop
    p.word(0x80003270, 0x389E327C);                           // addi r4,r30,0x327C
    p.word(0x80003274, Program::bc(0x80003274, 4, 2, 0x80003270));  // bne loop
    p.word(0x80003278, 0x4E800020);                           // blr
    p.word(0x8000327C, 0x4E800020);                           // empty callback

    auto dol = Dol::parse(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& functions = cfg.functions();
    const auto callback = functions.find(0x8000327C);
    CHECK(callback != functions.end() && callback->second.origin == Origin::ImmPtr);
}

void test_cfg_switches() {
    using P = Program;
    const uint32_t blr = 0x4E800020, mtctr_r0 = 0x7C0903A6, bctr = 0x4E800420;

    // A word in data that happens to equal a case label must not make the
    // label a function: that would cut the switch's function short.
    {
        const SwitchCase c{{{0x80003260, 0x28030001},                            // cmplwi r3,1
                            {0x80003264, P::bc(0x80003264, 12, 1, 0x80003284)},  // bgt default
                            {0x80003268, 0x3C808000},                            // lis r4,0x8000
                            {0x8000326C, 0x5460103A},                            // slwi r0,r3,2
                            {0x80003270, 0x38845040},                            // addi r4,r4,0x5040
                            {0x80003274, 0x7C04002E},                            // lwzx r0,r4,r0
                            {0x80003278, mtctr_r0},
                            {0x8000327C, bctr},
                            {0x80003280, P::li(3, 0)},
                            {0x80003284, blr},
                            {0x80003288, P::li(3, 1)},
                            {0x8000328C, P::b(0x8000328C, 0x80003284)}},
                           {0x80003280, 0x80003288},
                           {{0x80005050, 0x80003288}}};  // the stray "pointer"
        std::vector<uint32_t> starts;
        const auto f = run_switch(c, &starts);
        CHECK(proven_two(f, 0x80003280, 0x80003288));
        CHECK(std::ranges::find(starts, 0x80003288u) == starts.end());
    }
    // The table base in rB and the scaled index in rA (lwzx adds the two).
    {
        const SwitchCase c{{{0x80003260, 0x28030001},                            // cmplwi r3,1
                            {0x80003264, P::bc(0x80003264, 12, 1, 0x80003284)},  // bgt default
                            {0x80003268, 0x3C808000},                            // lis r4,0x8000
                            {0x8000326C, 0x5465103A},                            // slwi r5,r3,2
                            {0x80003270, 0x38845040},                            // addi r4,r4,0x5040
                            {0x80003274, 0x7C05202E},                            // lwzx r0,r5,r4
                            {0x80003278, mtctr_r0},
                            {0x8000327C, bctr},
                            {0x80003280, P::li(3, 0)},
                            {0x80003284, blr},
                            {0x80003288, P::li(3, 1)},
                            {0x8000328C, P::b(0x8000328C, 0x80003284)}},
                           {0x80003280, 0x80003288}};
        CHECK(proven_two(run_switch(c), 0x80003280, 0x80003288));
    }
    // A nibble's switch with no compare (clrlslwi r0,r3,28,2: rlwinm r0,r3,2,26,29): 16 entries.
    {
        SwitchCase c{{{0x80003260, 0x3C808000},  // lis r4,0x8000
                      {0x80003264, 0x546016BA},  // rlwinm r0,r3,2,26,29
                      {0x80003268, 0x38845040},  // addi r4,r4,0x5040
                      {0x8000326C, 0x7C04002E},  // lwzx r0,r4,r0
                      {0x80003270, mtctr_r0},
                      {0x80003274, bctr},
                      {0x80003278, P::li(3, 0)},
                      {0x8000327C, blr},
                      {0x80003280, P::li(3, 1)},
                      {0x80003284, blr}},
                     {}};
        for (uint32_t k = 0; k < 17; ++k) c.table.push_back(k % 2 ? 0x80003280 : 0x80003278);
        const auto f = run_switch(c);
        CHECK(f && f->jtabs.size() == 1 && f->jtabs[0].proven && f->jtabs[0].entries.size() == 16);
    }
    // A bgt that only skips an instruction on the way to the same bctr bounds nothing.
    {
        const SwitchCase c{{{0x80003260, 0x28030001},                            // cmplwi r3,1
                            {0x80003264, P::bc(0x80003264, 12, 1, 0x8000326C)},  // bgt over the next
                            {0x80003268, P::li(6, 0)},
                            {0x8000326C, 0x3C808000},                            // lis r4,0x8000
                            {0x80003270, 0x5465103A},                            // slwi r5,r3,2
                            {0x80003274, 0x38845040},                            // addi r4,r4,0x5040
                            {0x80003278, 0x7C04282E},                            // lwzx r0,r4,r5
                            {0x8000327C, mtctr_r0},
                            {0x80003280, bctr},
                            {0x80003284, P::li(3, 0)},
                            {0x80003288, blr}},
                           {0x80003284, 0x80003288}};
        const auto f = run_switch(c);
        CHECK(f && (f->jtabs.empty() || !f->jtabs[0].proven));
    }
    // The bound check after the shift, and the index register reused for the
    // table's address after the check.
    {
        const SwitchCase c{{{0x80003260, 0x5469103A},                            // slwi r9,r3,2
                            {0x80003264, 0x28030001},                            // cmplwi r3,1
                            {0x80003268, P::bc(0x80003268, 12, 1, 0x80003288)},  // bgt default
                            {0x8000326C, 0x3C608000},                            // lis r3,0x8000
                            {0x80003270, 0x38635040},                            // addi r3,r3,0x5040
                            {0x80003274, 0x7C63482E},                            // lwzx r3,r3,r9
                            {0x80003278, 0x7C6903A6},                            // mtctr r3
                            {0x8000327C, bctr},
                            {0x80003280, P::li(3, 0)},
                            {0x80003284, blr},
                            {0x80003288, P::li(3, 1)},
                            {0x8000328C, blr}},
                           {0x80003280, 0x80003288}};
        CHECK(proven_two(run_switch(c), 0x80003280, 0x80003288));
        // ... but not if the index changes between the shift and the check.
        SwitchCase d = c;
        d.code.insert(d.code.begin() + 1, {0x80003264, 0x38630001});  // addi r3,r3,1 (overrides the cmplwi)
        d.code.erase(d.code.begin() + 2);
        d.code.push_back({0x80003290, 0x28030001});  // keep a check, but out of line
        const auto g = run_switch(d);
        CHECK(g && (g->jtabs.empty() || !g->jtabs[0].proven));
    }
    // The bound check scheduled far above the bctr (35 instructions, as in Wii
    // Sports' 802FD318, among floating-point stores).
    {
        SwitchCase c{{{0x80003260, 0x28030001}}, {0x800032F0, 0x800032F8}};  // cmplwi r3,1
        for (uint32_t a = 0x80003264; a < 0x800032D4; a += 4) c.code.push_back({a, 0x90810008});  // stw r4,8(r1)
        for (const auto& w : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x800032D4, P::bc(0x800032D4, 12, 1, 0x800032F4)},  // bgt default
                 {0x800032D8, 0x3C808000},                            // lis r4,0x8000
                 {0x800032DC, 0x5460103A},                            // slwi r0,r3,2
                 {0x800032E0, 0x38845040},                            // addi r4,r4,0x5040
                 {0x800032E4, 0x7C04002E},                            // lwzx r0,r4,r0
                 {0x800032E8, mtctr_r0},
                 {0x800032EC, bctr},
                 {0x800032F0, P::li(3, 0)},
                 {0x800032F4, blr},
                 {0x800032F8, P::li(3, 1)},
                 {0x800032FC, blr}})
            c.code.push_back(w);
        CHECK(proven_two(run_switch(c), 0x800032F0, 0x800032F8));
        // A compare into another CR field in between leaves the proof as it was (cmpwi cr1,r4,0) ...
        SwitchCase other = c;
        other.code[5].second = 0x2C840000;
        CHECK(proven_two(run_switch(other), 0x800032F0, 0x800032F8));
        // ... but one into cr0 means the bgt no longer tests the bound (cmpwi r4,0).
        SwitchCase clobbered = c;
        clobbered.code[5].second = 0x2C040000;
        const auto f = run_switch(clobbered);
        CHECK(f && (f->jtabs.empty() || !f->jtabs[0].proven));
    }
    // A loop whose table base is set (lis r31) after an earlier, unrelated use
    // of r31: constant from the loop's head on.
    const std::vector<std::pair<uint32_t, uint32_t>> loop_base = {
        {0x80003260, P::li(31, 0)},                         // li r31,0
        {0x80003264, 0x7FE3FB78},                           // mr r3,r31
        {0x80003268, 0x3FE08000},                           // lis r31,0x8000 (the region's head)
        {0x8000326C, 0x28040001},                           // cmplwi r4,1 (loop top)
        {0x80003270, P::bc(0x80003270, 12, 1, 0x80003294)}, // bgt latch
        {0x80003274, 0x5480103A},                           // slwi r0,r4,2
        {0x80003278, 0x38BF5040},                           // addi r5,r31,0x5040
        {0x8000327C, 0x7CA5002E},                           // lwzx r5,r5,r0
        {0x80003280, 0x7CA903A6},                           // mtctr r5
        {0x80003284, bctr},
        {0x80003288, P::li(3, 0)},
        {0x8000328C, P::b(0x8000328C, 0x80003294)},
        {0x80003290, P::li(3, 1)},
        {0x80003294, 0x38840001},                           // addi r4,r4,1 (latch)
        {0x80003298, 0x2C040004},                           // cmpwi r4,4
        {0x8000329C, P::bc(0x8000329C, 12, 0, 0x8000326C)}, // blt loop top
        {0x800032A0, blr}};
    CHECK(proven_two(run_switch({loop_base, {0x80003288, 0x80003290}}), 0x80003288, 0x80003290));
    {
        SwitchCase c{loop_base, {0x80003288, 0x80003290}};
        c.code.push_back({0x80003290, 0x3BE00000});  // case 1 rewrites r31 inside the loop
        const auto f = run_switch(c);
        CHECK(f && (f->jtabs.empty() || !f->jtabs[0].proven));
    }
    // Two switches in one loop, both table bases set before it (lis r31, lis
    // r30): each table points into the other's region, from inside it, which
    // must not count against either proof (nw4r::ef::ParticleManager::Calc).
    {
        const SwitchCase c{{{0x80003260, 0x9421FFF0},                            // stwu r1,-16(r1)
                            {0x80003264, P::li(31, 0)},                          // an earlier use of r31
                            {0x80003268, 0x3FE08000},                            // lis r31,0x8000 (the region's head)
                            {0x8000326C, 0x3FC08000},                            // lis r30,0x8000
                            {0x80003270, P::b(0x80003270, 0x800032BC)},          // b latch: the loop is entered at its test
                            {0x80003274, 0x28040001},                            // cmplwi r4,1 (loop top)
                            {0x80003278, P::bc(0x80003278, 12, 1, 0x800032BC)},  // bgt latch
                            {0x8000327C, 0x5480103A},                            // slwi r0,r4,2
                            {0x80003280, 0x38BF5040},                            // addi r5,r31,0x5040
                            {0x80003284, 0x7CA5002E},                            // lwzx r5,r5,r0
                            {0x80003288, 0x7CA903A6},                            // mtctr r5
                            {0x8000328C, bctr},
                            {0x80003290, P::li(3, 0)},
                            {0x80003294, P::b(0x80003294, 0x8000329C)},
                            {0x80003298, P::li(3, 1)},
                            {0x8000329C, 0x28030001},                            // cmplwi r3,1 (the second switch)
                            {0x800032A0, P::bc(0x800032A0, 12, 1, 0x800032BC)},  // bgt latch
                            {0x800032A4, 0x5460103A},                            // slwi r0,r3,2
                            {0x800032A8, 0x38DE5050},                            // addi r6,r30,0x5050
                            {0x800032AC, 0x7CC6002E},                            // lwzx r6,r6,r0
                            {0x800032B0, 0x7CC903A6},                            // mtctr r6
                            {0x800032B4, bctr},
                            {0x800032B8, P::li(7, 0)},
                            {0x800032BC, 0x38840001},                            // addi r4,r4,1 (latch)
                            {0x800032C0, 0x2C040004},                            // cmpwi r4,4
                            {0x800032C4, P::bc(0x800032C4, 12, 0, 0x80003274)},  // blt loop top
                            {0x800032C8, blr},
                            {0x800032CC, P::li(7, 1)},
                            {0x800032D0, P::b(0x800032D0, 0x800032BC)}},
                           {0x80003290, 0x80003298},
                           {{0x80005050, 0x800032B8}, {0x80005054, 0x800032CC}}};  // the second switch's table
        const auto f = run_switch(c);
        CHECK(f && f->jtabs.size() == 2 && std::ranges::all_of(f->jtabs, [](const JumpTable& t) { return t.proven; }));
        // ... but a pointer into the first switch's region from anywhere else
        // still fails its proof (the second's base needs no region).
        SwitchCase d = c;
        d.extra_data.push_back({0x80005060, 0x80003298});
        const auto g = run_switch(d);
        CHECK(g && std::ranges::none_of(g->jtabs, [](const JumpTable& t) { return t.at == 0x8000328C && t.proven; }));
    }
    // A loop with a strength-reduced index: the table is indexed by r19 (+4 a
    // turn) and bounds-checked on r24 (+1 a turn).
    const std::vector<std::pair<uint32_t, uint32_t>> loop_scaled = {
        {0x80003260, P::li(24, 0)},
        {0x80003264, P::li(19, 0)},
        {0x80003268, 0x28180001},                           // cmplwi r24,1 (loop top)
        {0x8000326C, P::bc(0x8000326C, 12, 1, 0x80003290)}, // bgt latch
        {0x80003270, 0x3C608000},                           // lis r3,0x8000
        {0x80003274, 0x38635040},                           // addi r3,r3,0x5040
        {0x80003278, 0x7C63982E},                           // lwzx r3,r3,r19
        {0x8000327C, 0x7C6903A6},                           // mtctr r3
        {0x80003280, bctr},
        {0x80003284, P::li(5, 0)},
        {0x80003288, P::b(0x80003288, 0x80003290)},
        {0x8000328C, P::li(5, 1)},
        {0x80003290, 0x3B180001},                           // addi r24,r24,1
        {0x80003294, 0x3A730004},                           // addi r19,r19,4
        {0x80003298, 0x2C180007},                           // cmpwi r24,7
        {0x8000329C, P::bc(0x8000329C, 12, 0, 0x80003268)}, // blt loop top
        {0x800032A0, blr}};
    CHECK(proven_two(run_switch({loop_scaled, {0x80003284, 0x8000328C}}), 0x80003284, 0x8000328C));
    {
        SwitchCase c{loop_scaled, {0x80003284, 0x8000328C}};
        c.code.push_back({0x80003294, 0x3A730008});  // r19 steps by 8: not 4 * r24
        const auto f = run_switch(c);
        CHECK(f && none_found(*f));
    }
    {
        // The scaled index made from the other before the loop (slwi r19,r24,2), both counting down.
        SwitchCase down{loop_scaled, {0x80003284, 0x8000328C}};
        down.code.push_back({0x80003260, P::li(24, 5)});
        down.code.push_back({0x80003264, 0x5713103A});  // slwi r19,r24,2
        down.code.push_back({0x80003290, 0x3B18FFFF});  // addi r24,r24,-1
        down.code.push_back({0x80003294, 0x3A73FFFC});  // addi r19,r19,-4
        CHECK(proven_two(run_switch(down), 0x80003284, 0x8000328C));
        SwitchCase apart = down;
        apart.code.push_back({0x80003290, 0x3B180001});  // one up, the other down
        const auto f = run_switch(apart);
        CHECK(f && none_found(*f));
        SwitchCase other = down;
        other.code.push_back({0x80003264, 0x56F3103A});  // slwi r19,r23,2: four times another register
        const auto g = run_switch(other);
        CHECK(g && none_found(*g));
    }
    // The same (F-Zero AX has one), counting down from the last case.
    for (const int16_t start : {int16_t{4}, int16_t{8}}) {
        SwitchCase c{loop_scaled, {0x80003284, 0x8000328C}};
        c.code.push_back({0x80003260, P::li(24, 1)});
        c.code.push_back({0x80003264, P::li(19, start)});
        c.code.push_back({0x80003290, 0x3B18FFFF});                           // addi r24,r24,-1
        c.code.push_back({0x80003294, 0x3A73FFFC});                           // addi r19,r19,-4
        c.code.push_back({0x80003298, 0x2C180000});                           // cmpwi r24,0
        c.code.push_back({0x8000329C, P::bc(0x8000329C, 4, 0, 0x80003268)});  // bge loop top
        const auto f = run_switch(c);
        if (start == 4) CHECK(proven_two(f, 0x80003284, 0x8000328C));
        else CHECK(f && none_found(*f));  // r19 starts at 8: not 4 * r24
    }
    // The table's upper half set once above several paths, one of which uses the register for another address and
    // leaves: found, unless a path that skips the lis comes to the switch too, or that other path goes on into it.
    for (const int way : {0, 1, 2}) {
        SwitchCase c{{{0x80003260, 0x3CA08001},                                                 // lis r5,0x8001
                      {0x80003264, way == 1 ? P::bc(0x80003264, 12, 6, 0x8000327C) : 0x60000000u},  // beq cr1, past the lis
                      {0x80003268, 0x3CA08000},                                                 // lis r5,0x8000
                      {0x8000326C, P::bc(0x8000326C, 12, 2, 0x8000327C)},                       // beq to the switch
                      {0x80003270, 0x3CA08002},                                                 // lis r5,0x8002
                      {0x80003274, way == 2 ? P::b(0x80003274, 0x8000327C) : blr},
                      {0x80003278, 0x60000000},
                      {0x8000327C, 0x28030001},                                                 // cmplwi r3,1
                      {0x80003280, P::bc(0x80003280, 12, 1, 0x800032A8)},                       // bgt default
                      {0x80003284, 0x5460103A},                                                 // slwi r0,r3,2
                      {0x80003288, 0x38855040},                                                 // addi r4,r5,0x5040
                      {0x8000328C, 0x7C04002E},                                                 // lwzx r0,r4,r0
                      {0x80003290, 0x7C0903A6},                                                 // mtctr r0
                      {0x80003294, bctr},
                      {0x80003298, P::li(3, 0)},
                      {0x8000329C, P::b(0x8000329C, 0x800032A8)},
                      {0x800032A0, P::li(3, 1)},
                      {0x800032A4, 0x60000000},
                      {0x800032A8, 0x2C060000},                                                 // cmpwi r6,0
                      {0x800032AC, P::bc(0x800032AC, 12, 0, 0x8000327C)},                       // blt, to the switch again
                      {0x800032B0, blr}},
                     {0x80003298, 0x800032A0}};
        const auto f = run_switch(c);
        if (way == 0) CHECK(proven_two(f, 0x80003298, 0x800032A0));
        else CHECK(f && none_found(*f));
    }
    // The GameCube SDK's shape (GXSetVtxDescv): the table's whole address in a
    // register set before a loop that is entered by a jump to its condition
    // at the foot, so nothing on the straight line above the switch defines it.
    const std::vector<std::pair<uint32_t, uint32_t>> loop_foot = {
        {0x80003260, 0x3C808000},                           // lis r4,0x8000 (the region's head)
        {0x80003264, 0x38845040},                           // addi r4,r4,0x5040
        {0x80003268, P::b(0x80003268, 0x8000328C)},         // b foot
        {0x8000326C, 0x80A30000},                           // lwz r5,0(r3) (loop top)
        {0x80003270, 0x28050001},                           // cmplwi r5,1
        {0x80003274, P::bc(0x80003274, 12, 1, 0x80003288)}, // bgt next
        {0x80003278, 0x54A5103A},                           // slwi r5,r5,2
        {0x8000327C, 0x7CA4282E},                           // lwzx r5,r4,r5
        {0x80003280, 0x7CA903A6},                           // mtctr r5
        {0x80003284, bctr},
        {0x80003288, 0x38630008},                           // addi r3,r3,8 (case 0, and next)
        {0x8000328C, 0x80030000},                           // lwz r0,0(r3) (foot)
        {0x80003290, 0x2C0000FF},                           // cmpwi r0,255
        {0x80003294, P::bc(0x80003294, 4, 2, 0x8000326C)},  // bne loop top
        {0x80003298, blr},
        {0x8000329C, P::li(6, 1)},                          // case 1
        {0x800032A0, P::b(0x800032A0, 0x80003288)}};
    CHECK(proven_two(run_switch({loop_foot, {0x80003288, 0x8000329C}}), 0x80003288, 0x8000329C));
    {
        SwitchCase c{loop_foot, {0x80003288, 0x8000329C}};
        c.code.push_back({0x8000329C, P::li(4, 0)});  // case 1 rewrites r4 inside the loop
        const auto f = run_switch(c);
        CHECK(f && none_found(*f));
    }
    {
        SwitchCase c{loop_foot, {0x80003288, 0x8000329C}};
        c.code.push_back({0x8000329C, P::b(0x8000329C, 0x800031C0, true)});  // a call in the loop: r4 is volatile
        const auto f = run_switch(c);
        CHECK(f && none_found(*f));
    }
    {
        // ... which a callee-saved register survives; its low half added to
        // another register's `lis` (DHCPProcessOptions: lis r3; addi r31,r3,lo).
        SwitchCase c{loop_foot, {0x80003288, 0x8000329C}};
        c.code.push_back({0x80003260, 0x3CC08000});                          // lis r6,0x8000
        c.code.push_back({0x80003264, 0x3BE65040});                          // addi r31,r6,0x5040
        c.code.push_back({0x8000327C, 0x7CBF282E});                          // lwzx r5,r31,r5
        c.code.push_back({0x8000329C, P::b(0x8000329C, 0x800031C0, true)});  // bl
        CHECK(proven_two(run_switch(c), 0x80003288, 0x8000329C));
        c.code.push_back({0x80003268, P::li(31, 0)});  // no jump to the foot: falls into the loop with r31 rewritten
        const auto f = run_switch(c);
        CHECK(f && none_found(*f));
    }
}

// Data in a text section that reached code addresses (the linker's section
// tables in .init, a string), and a `bla` into low memory.
void test_cfg_data() {
    Program p;
    p.word(0x80003260, 0x3C608000);  // lis r3,0x8000
    p.word(0x80003264, 0x38833280);  // addi r4,r3,0x3280: a table whose first word decodes
    p.word(0x80003268, 0x38633270);  // addi r3,r3,0x3270: a string
    p.word(0x8000326C, 0x4E800020);
    p.word(0x80003270, 0x4D657472);  // "Metr": not an instruction
    p.word(0x80003274, 0x6F776572);  // "ower"
    p.word(0x80003280, 0x80003100);  // an address (decodes as lwz r0,12544(0))
    p.word(0x80003284, 0x000024F4);  // a size: not an instruction
    p.word(0x800032A0, 0x48000063);  // bla 0x60: the exception-vector code, in low memory
    p.word(0x800032A4, 0x4E800020);
    p.word(0x80005020, 0x80003260);
    p.word(0x80005024, 0x800032A0);
    auto dol = Dol::parse(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    CHECK(cfg.functions().contains(0x80003260) && cfg.functions().contains(0x800032A0));
    CHECK(!cfg.functions().contains(0x80003280));
    CHECK(cfg.rejected() == (std::vector<uint32_t>{0x80003280}));  // tried as code (it starts with a valid word)
    CHECK(cfg.suspects().empty());
    if (cfg.functions().contains(0x800032A0)) {
        const Function& f = cfg.functions().at(0x800032A0);
        CHECK(f.absolute == (std::vector<uint32_t>{0x800032A0}) && f.calls.empty() && f.escapes.empty());
        const Lifted l = lift(lift_input(cfg, f));
        CHECK(l.ok && l.code.contains("lr = 0x800032A4u;") && l.code.contains("c.hooks->call(c, 0x00000060u);"));
    }
    const auto cov = cfg.coverage();
    CHECK(cov.size() == 1 && cov[0].data == 4 && cov[0].unknown == 0);
    if (cov.size() == 1) CHECK(cov[0].data_spans == (std::vector<std::pair<uint32_t, uint32_t>>{{0x80003270, 0x80003278}, {0x80003280, 0x80003288}}));
    // Without the code that addresses them, the same words are unknown.
    p.word(0x80003264, 0x60000000);
    p.word(0x80003268, 0x60000000);
    auto dol2 = Dol::parse(p.bytes);
    CHECK(dol2.has_value());
    if (!dol2) return;
    Cfg cfg2(*dol2);
    cfg2.run();
    CHECK(cfg2.coverage()[0].data == 0 && cfg2.coverage()[0].unknown == 4);
}

}  // namespace

// The net under the search for tables (Cfg::catch_unread_switches).
void test_cfg_unread_switches() {
    using P = Program;
    const uint32_t blr = 0x4E800020, mtctr_r0 = 0x7C0903A6, bctr = 0x4E800420;
    // A switch whose table can't be found (its base comes out of memory): the words of data that point into the
    // function are lifted as its cases, reached or not, and any other address is called as before. (RhythmHeavenFever's
    // issue 15: the first case taken ended the game.)
    {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003260, 0x28030001},                            // cmplwi r3,1
                 {0x80003264, P::bc(0x80003264, 12, 1, 0x80003290)},  // bgt default
                 {0x80003268, 0x80850000},                            // lwz r4,0(r5): the table's address
                 {0x8000326C, 0x5460103A},                            // slwi r0,r3,2
                 {0x80003270, 0x7C04002E},                            // lwzx r0,r4,r0
                 {0x80003274, mtctr_r0},
                 {0x80003278, bctr},
                 {0x8000327C, P::li(3, 7)},
                 {0x80003280, P::b(0x80003280, 0x80003290)},
                 {0x80003284, P::li(3, 8)},
                 {0x80003288, P::b(0x80003288, 0x80003290)},
                 {0x8000328C, 0x60000000},
                 {0x80003290, blr},
                 {0x80005040, 0x8000327C}, {0x80005044, 0x80003284}, {0x80005048, 0x80003260}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (dol) {
            Cfg cfg(*dol);
            cfg.run();
            CHECK(cfg.unread_switches().size() == 1 && cfg.unread_switches()[0].start == 0x80003260 && cfg.unread_switches()[0].why.contains("80003278"));
            const Function& f = cfg.functions().at(0x80003260);
            CHECK(f.jtabs.size() == 1 && f.jtabs[0].guessed && !f.jtabs[0].proven && f.jtabs[0].targets == (std::vector<uint32_t>{0x8000327C, 0x80003284}));
            const Lifted l = lift(lift_input(cfg, f));
            CHECK(l.ok && l.code.contains("case 0u: goto L_8000327C; case 2u: goto L_80003284; default: break; }"));
            CHECK(l.code.contains("L_80003284:\n") && l.code.contains("c.hooks->call(c, ") && !l.code.contains("outside its table"));
        }
    }
    // A tail call through a table of functions is no such switch: a leaf and one with a frame, which stay calls (native
    // code may stand in for them), and nothing of theirs is lifted into the caller. With the second word at a place
    // that can't run on its own (its branch goes into the caller), it is one, and only the function with the frame stays out.
    for (const bool cases : {false, true}) {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003260, 0x80850000},                       // lwz r4,0(r5): the table's address
                 {0x80003264, cases ? P::bc(0x80003264, 12, 2, 0x80003268) : 0x60000000u},
                 {0x80003268, 0x5460103A},                       // slwi r0,r3,2
                 {0x8000326C, 0x7C04002E},                       // lwzx r0,r4,r0
                 {0x80003270, mtctr_r0},
                 {0x80003274, bctr},
                 {0x80003278, P::li(3, 7)},
                 {0x8000327C, cases ? P::b(0x8000327C, 0x80003268) : blr},
                 {0x80003280, P::li(3, 8)},
                 {0x80003284, blr},
                 {0x80003288, 0x7C0802A6},                       // mflr r0
                 {0x8000328C, 0x90010004},                       // stw r0,4(r1)
                 {0x80003290, 0x9421FFF0},                       // stwu r1,-16(r1)
                 {0x80003294, 0x38210010},                       // addi r1,r1,16
                 {0x80003298, blr},
                 {0x80005040, 0x80003278}, {0x80005044, 0x80003280}, {0x80005048, 0x80003288}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (!dol) continue;
        Cfg cfg(*dol);
        cfg.run();
        const Function& f = cfg.functions().at(0x80003260);
        CHECK(cfg.functions().contains(0x80003288));
        if (cases) {
            CHECK(cfg.unread_switches().size() == 1 && f.jtabs.size() == 1 && f.jtabs[0].targets == (std::vector<uint32_t>{0x80003278, 0x80003280}));
        } else {
            CHECK(cfg.unread_switches().empty() && f.jtabs.empty() && f.end == 0x80003278);
            CHECK(cfg.table_calls() == (std::vector<uint32_t>{0x80003274}));
        }
    }
    // A switch that can't be read in a case of another: both are caught, and the inner one's cases lifted; also where the
    // function has a fault of its own (a branch into the middle of another), which is no fault of the cases.
    for (const bool fault : {false, true}) {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003260, fault ? P::bc(0x80003260, 12, 2, 0x80003104) : 0x80850000u},  // lwz r4,0(r5)
                 {0x80003264, 0x7C04182E},                            // lwzx r0,r4,r3
                 {0x80003268, mtctr_r0},
                 {0x8000326C, bctr},
                 {0x80003270, P::li(3, 7)},
                 {0x80003274, P::li(6, 1)},                           // (the second case, which the first runs into)
                 {0x80003278, 0x80850004},                            // lwz r4,4(r5)
                 {0x8000327C, 0x7CC43214},                            // add r6,r4,r6
                 {0x80003280, 0x80060000},                            // lwz r0,0(r6)
                 {0x80003284, mtctr_r0},
                 {0x80003288, bctr},
                 {0x8000328C, P::li(3, 8)},
                 {0x80003290, P::li(3, 9)},
                 {0x80003294, blr},
                 {0x80005040, 0x80003270}, {0x80005044, 0x80003274}, {0x80005050, 0x8000328C}, {0x80005054, 0x80003290}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (dol) {
            Cfg cfg(*dol);
            cfg.run();
            const Function& f = cfg.functions().at(0x80003260);
            // (Three named: the first case is taken for a function too, with the inner switch in it.)
            const std::vector<uint32_t> all{0x80003270, 0x80003274, 0x8000328C, 0x80003290};
            CHECK(cfg.unread_switches().size() == 3 && f.jtabs.size() == 2 && f.jtabs[1].at == 0x80003288 && f.jtabs[1].guessed && f.jtabs[1].targets == all);
            const Lifted l = lift(lift_input(cfg, f));
            CHECK(l.ok == !fault && (fault || l.code.contains("L_80003290:\n")));
        }
    }
    // A case that goes back to the loop's head, where the function starts (only data points to it): still a switch, not a
    // table of functions, which would call each other ever deeper.
    {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003264, 0x80850000},                       // lwz r4,0(r5): the loop's head
                 {0x80003268, 0x7C04182E},                       // lwzx r0,r4,r3
                 {0x8000326C, mtctr_r0},
                 {0x80003270, bctr},
                 {0x80003274, P::li(3, 4)},
                 {0x80003278, P::b(0x80003278, 0x80003264)},
                 {0x8000327C, P::li(3, 9)},
                 {0x80003280, blr},
                 {0x80005040, 0x80003274}, {0x80005044, 0x8000327C}, {0x80005048, 0x80003264}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (dol) {
            Cfg cfg(*dol);
            cfg.run();
            CHECK(cfg.functions().contains(0x80003274) && cfg.table_calls().empty() && !cfg.unread_switches().empty());
            const Function& f = cfg.functions().at(0x80003264);
            CHECK(f.jtabs.size() == 1 && f.jtabs[0].targets == (std::vector<uint32_t>{0x80003274, 0x8000327C}));
            CHECK(lift(lift_input(cfg, f)).ok);
        }
    }
    // The same where the head is a function that others call; and with a word beside the cases that points to no code, which
    // is left out alone. Another switch of the function, which can't be read either, gets the same places.
    for (const bool stray : {false, true}) {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003260, 0x7C04182E},                            // lwzx r0,r4,r3: the loop's head
                 {0x80003264, mtctr_r0},
                 {0x80003268, P::bc(0x80003268, 12, 2, 0x80003270)},  // beq
                 {0x8000326C, bctr},
                 {0x80003270, 0x7C05182E},                            // lwzx r0,r5,r3
                 {0x80003274, mtctr_r0},
                 {0x80003278, bctr},
                 {0x8000327C, P::li(3, 4)},
                 {0x80003280, P::b(0x80003280, 0x80003260)},
                 {0x80003284, P::li(3, 5)},
                 {0x80003288, stray ? 0u : blr},                      // (0: no instruction)
                 {0x8000328C, P::li(3, 9)},
                 {0x80003290, blr},
                 {0x800032A0, P::b(0x800032A0, 0x80003260, true)},    // bl to the head
                 {0x800032A4, blr},
                 {0x80005040, 0x8000327C}, {0x80005044, 0x80003284}, {0x80005048, 0x8000328C}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (dol) {
            Cfg cfg(*dol);
            cfg.run();
            const Function& f = cfg.functions().at(0x80003260);
            CHECK(f.origin == Origin::Call && cfg.table_calls().empty() && cfg.unread_switches().size() == 2);
            CHECK(f.jtabs.size() == 2 && f.jtabs[0].at == 0x8000326C && f.jtabs[1].at == 0x80003278 && f.bad.empty());
            const std::vector<uint32_t> cases = stray ? std::vector<uint32_t>{0x8000327C, 0x8000328C} : std::vector<uint32_t>{0x8000327C, 0x80003284, 0x8000328C};
            for (const JumpTable& t : f.jtabs) CHECK(t.guessed && t.targets == cases);
            CHECK(lift(lift_input(cfg, f)).ok);
        }
    }
    // A function that ends in the return block of the one before it (recover_shared_returns), with a switch that can't be
    // read: both are made good, so the block must be shared after the switch is looked at, which explores the function again.
    {
        Program p;
        for (const auto& [a, w] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
                 {0x80003260, P::li(4, 1)},
                 {0x80003264, 0x38630001},                            // addi r3,r3,1: the shared block
                 {0x80003268, blr},
                 {0x80003270, P::bc(0x80003270, 12, 2, 0x80003290)},  // beq
                 {0x80003274, 0x80850000},                            // lwz r4,0(r5)
                 {0x80003278, 0x7C04182E},                            // lwzx r0,r4,r3
                 {0x8000327C, mtctr_r0},
                 {0x80003280, bctr},
                 {0x80003284, P::li(3, 7)},
                 {0x80003288, P::li(3, 8)},
                 {0x8000328C, P::b(0x8000328C, 0x80003284)},
                 {0x80003290, P::li(3, 9)},
                 {0x80003294, P::b(0x80003294, 0x80003264)},          // b into the function before
                 {0x800032A0, P::b(0x800032A0, 0x80003260, true)},
                 {0x800032A4, P::b(0x800032A4, 0x80003270, true)},
                 {0x800032A8, blr},
                 {0x80005040, 0x80003284}, {0x80005044, 0x80003288}})
            p.word(a, w);
        const auto dol = Dol::parse(p.bytes);
        CHECK(dol.has_value());
        if (dol) {
            Cfg cfg(*dol);
            cfg.run();
            const Function& f = cfg.functions().at(0x80003270);
            CHECK(f.escapes.empty() && f.jtabs.size() == 1 && f.jtabs[0].guessed && f.jtabs[0].targets == (std::vector<uint32_t>{0x80003284, 0x80003288}));
            const Lifted l = lift(lift_input(cfg, f));
            CHECK(l.ok && l.code.contains("goto L_80003264;") && l.code.contains("L_80003264:\n") && l.code.contains("L_80003288:\n"));
        }
    }
}


// The helpers behind the overflow-enable forms, mcrfs, the string forms and the locked cache's DMA.
void test_cpu_helpers() {
    CHECK(rt::add_overflow(0x7FFFFFFFu, 1u, 0x80000000u) == 1 && rt::add_overflow(1u, 2u, 3u) == 0);
    CHECK(rt::add_overflow(0x80000000u, 0x80000000u, 0u) == 1 && rt::add_overflow(0xFFFFFFFFu, 1u, 0u) == 0);
    CHECK(rt::add_overflow(~1u, 0x80000000u, 0x7FFFFFFFu) == 1);  // subfo: 0x80000000 - 1
    CHECK(rt::mullw_overflow(0x10000u, 0x8000u) == 1 && rt::mullw_overflow(0xFFFF0000u, 0x8000u) == 0);
    CHECK(rt::divw_overflow(0x80000000u, 0xFFFFFFFFu) == 1 && rt::divw_overflow(5u, 0u) == 1 && rt::divw_overflow(5u, 2u) == 0);
    {
        rt::Cpu c{};
        c.fpscr = 0xA1000000u;  // FX, VX, VXSNAN
        CHECK(rt::fp::move_fpscr_field(c, 0) == 0xAu && c.fpscr == 0x21000000u);  // FX cleared; VX stays (VXSNAN)
        CHECK(rt::fp::move_fpscr_field(c, 1) == 0x1u && c.fpscr == 0u);           // VXSNAN cleared, so VX too
        c.fpscr = 0x000000F8u | 0x4000u;  // the enables and FPRF: copied, never cleared
        CHECK(rt::fp::move_fpscr_field(c, 7) == 0x8u && rt::fp::move_fpscr_field(c, 4) == 0x4u && c.fpscr == 0x000040F8u);
        c.fpscr = 0xC4000010u;  // FX, FEX, ZX under ZE: clearing ZX ends the pending exception
        CHECK(rt::fp::move_fpscr_field(c, 1) == 0x4u && c.fpscr == 0x80000010u && !rt::fp::exception_pending(c));
    }
    rt::GuestMemory mem;
    const bool mapped = mem.reserve() && mem.commit(0x80000000u, 0x01800000u) && mem.commit(0xE0000000u, 0x4000u);
    CHECK(mapped);
    if (!mapped) return;
    rt::Cpu c{};
    c.mem = mem.base();
    const rt::Mem m{c.mem, c};
    for (uint32_t k = 0; k < 8; ++k) c.mem[0x80100000u + k] = static_cast<uint8_t>(k + 1);
    CHECK(rt::string_word(m, 0x80100000u, 3) == 0x01020300u && rt::string_word(m, 0x80100004u, 4) == 0x05060708u);
    rt::string_put(m, 0x80100010u, 0xAABBCCDDu, 2);
    CHECK(c.mem[0x80100010u] == 0xAA && c.mem[0x80100011u] == 0xBB && c.mem[0x80100012u] == 0);
    // Two lines from memory to the locked cache (DMA_LD), then one back to another place.
    for (uint32_t k = 0; k < 64; ++k) c.mem[0x80200000u + k] = static_cast<uint8_t>(k * 3 + 1);
    c.dmau = 0x00200000u;
    rt::lock_dma(c, 0x80003000u, 0xE0000100u | 2u << 2 | 16u | 2u);
    CHECK(std::memcmp(c.mem + 0xE0000100u, c.mem + 0x80200000u, 64) == 0 && c.mem[0xE0000140u] == 0 && !(c.dmal & 2u));
    c.mem[0xE0000100u] = 0x5A;
    c.dmau = 0x80300000u;  // (an effective address: the physical part is used)
    rt::lock_dma(c, 0x80003000u, 0xE0000100u | 1u << 2 | 2u);
    CHECK(c.mem[0x80300000u] == 0x5A && c.mem[0x8030001Fu] == c.mem[0x8020001Fu] && c.mem[0x80300020u] == 0);
    // Without T, DMA_L is only written.
    rt::lock_dma(c, 0x80003000u, 0xE0000000u | 16u);
    CHECK(c.dmal == 0xE0000010u && c.mem[0xE0000000u] == 0);
}

// Poll loops (idle.hpp): waiting on memory, not scanning it.
void test_poll_loops() {
    using namespace qilin;
    const auto loop = [](std::initializer_list<uint32_t> words) {
        std::vector<std::pair<uint32_t, ppc::Insn>> v;
        uint32_t a = 0x80001000;
        for (uint32_t w : words) v.emplace_back(a, ppc::decode(w)), a += 4;
        return poll_loop(v, 0x80001000, a - 4, [](uint32_t, RegEffects&) { return false; });
    };
    // lwz r0,-14408(r13); cmpwi r0,0; beq back: waits for a flag.
    CHECK(loop({0x800DC7B8, 0x2C000000, 0x4182FFF8}));
    // A local kept on its own frame doesn't change that: + stw r0,8(r1).
    CHECK(loop({0x800DC7B8, 0x90010008, 0x2C000000, 0x4082FFF4}));
    // lbzu r0,1(r3); cmpwi; bne back: a scan (r3 advances).
    CHECK(!loop({0x8C030001, 0x2C000000, 0x4082FFF8}));
    // lbz r0,0(r3); addi r3,r3,1; cmpwi; bne back: the same scan, spelt out.
    CHECK(!loop({0x88030000, 0x38630001, 0x2C000000, 0x4082FFF4}));
    // A store anywhere but the frame: stw r0,0(r4).
    CHECK(!loop({0x800DC7B8, 0x90040000, 0x2C000000, 0x4082FFF4}));
    // A list walk through a local: lwz r5,8(r1); lwz r4,0(r5); stw r4,8(r1); cmpwi; bne back.
    CHECK(!loop({0x80A10008, 0x80850000, 0x90810008, 0x2C000000, 0x4082FFF0}));
    // A list walk where the write to r3 is on another path: cmpwi r31,0; bne +12;
    // li r3,1; b out; lwz r3,0(r3); cmpwi r3,0; bne back.
    CHECK(!loop({0x2C1F0000, 0x4082000C, 0x38600001, 0x48000014, 0x80630000, 0x2C030000, 0x4082FFE8}));
    // A flag with a time-out (Super Monkey Ball 2's wait for the GPU): entered at the li; the time
    // since the start as 64 bits, against the bus clock's quarter; past it a message, and out.
    const auto timed = [](uint32_t flag_load) {
        const uint32_t words[] = {0x48001001, 0x801E00F8, 0x7C9C2010, 0x7C7D1910, 0x5400F0BE, 0x6C638000, 0x7C040010, 0x7C63F910, 0x7C7FF910,
                                  0x7C6300D1, 0x41820024, 0x3C608014, 0x38634150, 0x4CC63182, 0x48002001, 0x4800001C, 0x38000000, 0x3FC08000,
                                  0x6C1F8000, flag_load, 0x28000000, 0x4182FFAC};
        std::vector<std::pair<uint32_t, ppc::Insn>> v;
        uint32_t a = 0x80001000;
        for (uint32_t w : words) v.emplace_back(a, ppc::decode(w)), a += 4;
        return poll_loop(v, 0x80001000, a - 4, [](uint32_t to, RegEffects& e) {
            if (to != 0x80002000) return false;  // (the message)
            // OSGetTime: mftb r3; mftb r4; mftb r5; cmpw r3,r5; bne back; blr.
            return pure_function(to, [](uint32_t) {
                std::vector<std::pair<uint32_t, ppc::Insn>> code;
                uint32_t at = 0x80002000;
                for (uint32_t w : {0x7C6D42E6u, 0x7C8C42E6u, 0x7CAD42E6u, 0x7C032800u, 0x4082FFF0u, 0x4E800020u}) code.emplace_back(at, ppc::decode(w)), at += 4;
                return code;
            }, e);
        });
    };
    CHECK(timed(0x880D8A78));   // lbz r0,-30088(r13): the flag
    CHECK(!timed(0x38000000));  // li r0,0: nothing but the clock, a delay
    // mftb r4; subf r0,r3,r4; cmplwi r0,100; blt back: a delay.
    CHECK(!loop({0x7C8C42E6, 0x7C032050, 0x28000064, 0x4180FFF4}));
    // mftb r3; lwz r0,-14408(r13); cmpw r0,r3; blt back: a clock against a deadline in memory, which
    // another thread or an interrupt may move: it may sleep. Against one on its own stack: a delay.
    CHECK(loop({0x7C6C42E6, 0x800DC7B8, 0x7C001800, 0x4180FFF4}));
    CHECK(!loop({0x7C6C42E6, 0x80010008, 0x7C001800, 0x4180FFF4}));
    // lwz r0,0(r13); adde r3,r3,r0; cmpwi; beq back: a sum; and a carry from the pass before (subfe r4,r5,r5).
    CHECK(!loop({0x800D0000, 0x7C630114, 0x2C000000, 0x4182FFF4}));
    CHECK(!loop({0x800D0000, 0x7C852910, 0x2C000000, 0x4182FFF4}));
    // bdnz counts down CTR: a delay loop, not a poll.
    CHECK(!loop({0x800DC7B8, 0x4200FFF8}));
    // A CR field carried between passes: lwz r0,-14408(r13); beq cr1,+8; cmpwi cr1,r0,0; cmpwi r0,0;
    // beq back. The first beq tests what the last pass's compare left in cr1.
    CHECK(!loop({0x800DC7B8, 0x41860008, 0x2C800000, 0x2C000000, 0x4182FFF0}));
    // ... where a compare into cr1 in the same pass, before its test, is a poll as before.
    CHECK(loop({0x800DC7B8, 0x2C800000, 0x4186FFF8}));
    // addo. carries XER's sticky SO into the record form's CR0: lwz; addo. r3,r0,r0; beq back.
    CHECK(!loop({0x800DC7B8, 0x7C600615, 0x4182FFF8}));
    // An overflow-enable form sets the sticky SO, which the next pass's compare copies: addo r4,r3,r3.
    CHECK(!loop({0x800DC7B8, 0x7C831E14, 0x2C000000, 0x4182FFF4}));
    // rlwimi r4,r0,1,0,0 carries r4 from pass to pass, where rlwinm r4,r0,1,0,0 writes it afresh.
    CHECK(!loop({0x800DC7B8, 0x50040800, 0x2C000000, 0x4182FFF4}));
    CHECK(loop({0x800DC7B8, 0x54040800, 0x2C000000, 0x4182FFF4}));

    // A call in a poll loop is to a pure function, which may not touch its caller's frame: with no
    // frame of its own (simple_effects refuses stwu), r1 is the caller's.
    const auto program = [](uint32_t start) {
        std::vector<std::pair<uint32_t, ppc::Insn>> v;
        const auto put = [&](std::initializer_list<uint32_t> words) {
            uint32_t a = start;
            for (uint32_t w : words) v.emplace_back(a, ppc::decode(w)), a += 4;
        };
        if (start == 0x80002000) put({0x80630000, 0x4E800020});  // lwz r3,0(r3); blr
        if (start == 0x80002100) put({0x90610008, 0x4E800020});  // stw r3,8(r1); blr
        if (start == 0x80002200) put({0x80610008, 0x4E800020});  // lwz r3,8(r1); blr
        if (start == 0x80002300) put({0x2C030000, 0x4D820020, 0x38600001, 0x4E800020});  // cmpwi r3,0; beqlr; li r3,1; blr
        if (start == 0x80002400) put({0x4D820020, 0x38600001, 0x4E800020});  // beqlr; li r3,1; blr: tests its caller's cr0
        if (start == 0x80002500) put({0x2C030000, 0x41820008, 0x38C00001, 0x7CC33378, 0x4E800020});
        return v;
    };
    RegEffects e;
    CHECK(pure_function(0x80002000, program, e) && e.reads == 8u && e.writes == 8u);
    RegEffects store, load;
    CHECK(!pure_function(0x80002100, program, store) && !pure_function(0x80002200, program, load));
    RegEffects own, callers;
    CHECK(pure_function(0x80002300, program, own) && own.reads == 8u && own.writes == (8u | RegEffects::cr(0)));
    CHECK(pure_function(0x80002400, program, callers) && callers.reads == RegEffects::cr(0));
    // stw r3,8(r1) at the foot, lhz r4,10(r1) at the head: the halfword is the stored word's.
    CHECK(!loop({0xA081000A, 0x800DC7B8, 0x7C030378, 0x90610008, 0x2C000000, 0x4082FFEC}));
    // A callee that sets r6 on one side of a branch only reads its caller's r6 on the other:
    // cmpwi r3,0; beq +8; li r6,1; mr r3,r6; blr.
    RegEffects maybe;
    CHECK(pure_function(0x80002500, program, maybe) && (maybe.reads & (1u << 6)) && (maybe.writes & (1u << 6)));
    // lbz r4,0(r5); rlwimi r3,r4,8,16,23; cmplwi r3,0x1234; bne back: r3 carries its other bits from
    // the pass before (rlwimi reads rA).
    CHECK(!loop({0x88850000, 0x5083442E, 0x28031234, 0x4082FFF4}));
}

// Single mode's psq_l and psq_st (rt::psq_load_s, psq_store_s) at a GQR other than GQR0, inline
// for the integer types, against the double helpers, for every type, scale and width; and in
// the slow range (the uncached mirror of MEM1), which the inline way leaves to the general one.
void test_psq_single_mode() {
    namespace fp = qilin::rt::fp;
    qilin::rt::GuestMemory memory;
    if (!memory.reserve() || !memory.commit(0x80000000u, 0x01800000u)) {
        CHECK(!"guest memory for the psq test");
        return;
    }
    qilin::rt::Cpu c;
    c.mem = memory.base();
    const qilin::rt::Mem m{c.mem, c};
    int bad = 0, mirrored = 0;
    uint32_t seed = 0x2468ACE1u;
    const auto rnd = [&] { return seed = seed * 1664525u + 1013904223u; };
    const auto same = [](float a, double want) { return fp::fbits(a) == fp::store_single(want); };
    for (unsigned type : {4u, 5u, 6u, 7u}) {
        for (unsigned scale = 0; scale < 64; ++scale) {
            c.gqr[3] = type << 16 | scale << 24 | type | scale << 8;
            for (unsigned n = 0; n < 400; ++n) {
                const bool w = n % 4 == 3, mirror = n % 8 == 5;
                const uint32_t at = 0x80100000u + rnd() % 4096, ea = mirror ? at + 0x40000000u : at;
                mirrored += mirror;
                for (uint32_t k = 0; k < 8; ++k) c.mem[at + k] = static_cast<uint8_t>(rnd() >> 13);
                // Loads: the double helper's values, from the same bytes.
                float s0 = -7.0f, s1 = -7.0f;
                qilin::rt::psq_load_s(m, ea, 3, c.gqr[3], w, s0, s1);
                double d0, d1;
                qilin::rt::psq_load_quantized(c, at, 3, w, d0, d1);
                bad += !same(s0, d0) || !same(s1, d1);
                // Stores: values in and around the type's range, NaNs, infinities and a negative zero;
                // the bytes the double helper writes.
                const float sv[] = {fp::ffrom(rnd()), static_cast<float>(static_cast<int32_t>(rnd()) >> (rnd() % 31)) / 4.0f,
                                    std::numeric_limits<float>::quiet_NaN(), -std::numeric_limits<float>::infinity(), -0.0f};
                const float v0 = sv[rnd() % 5], v1 = sv[rnd() % 5];
                qilin::rt::psq_store_s(m, ea, 3, c.gqr[3], w, v0, w ? 0.0f : v1);
                uint8_t got[8];
                std::memcpy(got, c.mem + at, 8);
                qilin::rt::psq_store_quantized(c, at, 3, w, fp::to_d(v0), w ? 0.0 : fp::to_d(v1));
                bad += std::memcmp(got, c.mem + at, 8) != 0;
            }
        }
    }
    CHECK(bad == 0 && mirrored > 10000);
}

// The int-to-float idiom (lift.cpp, find_forwards): lfd of a stack slot whose words stw has
// just stored takes the double from the stored values, and only where nothing can come between.
// (qilin_seqtest runs such sequences, with stores, branches and register changes mixed in,
// against the reference interpreter.)
void test_int_to_float() {
    auto fn = [](std::initializer_list<uint32_t> words) {
        LiftInput in;
        in.start = 0x80003000;
        uint32_t a = in.start;
        for (uint32_t w : words) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
        in.is_function = [](uint32_t) { return true; };
        return lift(in);
    };
    constexpr uint32_t kLis = 0x3C004330u, kXoris = 0x6C638000u, kStwLo = 0x9061000Cu, kStwHi = 0x90010008u, kLfd = 0xC8210008u;
    constexpr uint32_t kFsub = 0xFC211028u, kFsubs = 0xEC211028u, kBlr = 0x4E800020u;
    const std::string kForwarded = "f1 = fp::from_words(stk0, stk1);";
    // lis r0,0x4330; xoris r3,r3,0x8000; stw r3,12(r1); stw r0,8(r1); lfd f1,8(r1); fsub f1,f1,f2; blr:
    // the stores stay, each value kept, the load goes.
    const Lifted plain = fn({kLis, kXoris, kStwLo, kStwHi, kLfd, kFsub, kBlr});
    CHECK(plain.ok && plain.code.contains("write32_stack(m, r1 + 12u, r3); stk1 = r3;") && plain.code.contains("write32_stack(m, r1 + 8u, r0); stk0 = r0;"));
    CHECK(plain.code.contains(kForwarded) && !plain.code.contains("read64") && plain.code.contains("uint32_t stk1 = 0;"));
    // The register stored changes after its stw (lis r0; stw r0,8(r1); xoris r0,r3,0x8000; stw r0,12(r1)):
    // the kept value is the one stored.
    const Lifted reused = fn({kLis, kStwHi, 0x6C608000u, 0x9001000Cu, kLfd, kFsub, kBlr});
    CHECK(reused.ok && reused.code.contains("write32_stack(m, r1 + 8u, r0); stk0 = r0;") && reused.code.contains("write32_stack(m, r1 + 12u, r0); stk1 = r0;"));
    CHECK(reused.code.contains(kForwarded));
    // The slot's words in the other order, the slot not 8-aligned, and any high word:
    // stw r0,4(r1); stw r3,8(r1); lfd f1,4(r1).
    const Lifted odd = fn({0x90610008u, 0x90010004u, 0xC8210004u, kFsub, kBlr});
    CHECK(odd.ok && odd.code.contains(kForwarded) && odd.code.contains("stk0 = r0;") && odd.code.contains("stk1 = r3;"));
    // Other stores next to the slot, and loads, between: stw r4,16(r1); stw r4,4(r1); lwz r5,8(r1).
    const Lifted near = fn({kStwLo, 0x90810010u, kStwHi, 0x90810004u, 0x80A10008u, kLfd, kFsub, kBlr});
    CHECK(near.ok && near.code.contains(kForwarded));
    // A word stored twice: the later store's value.
    const Lifted twice = fn({0x9081000Cu, kStwHi, kStwLo, kLfd, kFsub, kBlr});
    CHECK(twice.ok && twice.code.contains(kForwarded) && twice.code.contains("write32_stack(m, r1 + 12u, r3); stk1 = r3;") &&
          !twice.code.contains("r4); stk"));
    // Single mode (lfs f2,0(r4) first; fsubs on the loaded double): the double goes to the Cpu's
    // register as lfd's would.
    const Lifted single = fn({0xC0440000u, kLis, kXoris, kStwLo, kStwHi, kLfd, kFsubs, kBlr});
    CHECK(single.ok && single.code.contains("c.ps0[1] = fp::from_words(stk0, stk1);") && !single.code.contains("read64") &&
          single.code.contains("float f1"));
    // Where something can come between, a word is read from memory at the lfd as a word of its
    // own (or, with neither word kept, the slot as before); where nothing can, it's the kept one.
    enum Words { kNone, kBoth, kHighRead, kLowRead, kOther };
    auto words = [&](std::initializer_list<uint32_t> program) {
        const Lifted l = fn(program);
        if (!l.ok) return kOther;
        if (l.code.contains(kForwarded)) return kBoth;
        if (l.code.contains("f1 = fp::from_words(read32_stack(m, r1 + 8u), stk0);")) return kHighRead;
        if (l.code.contains("f1 = fp::from_words(stk0, read32_stack(m, r1 + 12u));")) return kLowRead;
        return l.code.contains("f1 = fp::from_bits(read64_stack(m, r1 + 8u));") && !l.code.contains("stk") ? kNone : kOther;
    };
    CHECK(words({kStwLo, kStwHi, 0x9881000Du, kLfd, kFsub, kBlr}) == kNone);                 // stb r4,13(r1): into the slot
    CHECK(words({kStwLo, kStwHi, 0xD8410008u, kLfd, kFsub, kBlr}) == kNone);                 // stfd f2,8(r1): over it
    CHECK(words({kStwLo, kStwHi, 0xB0810006u, kLfd, kFsub, kBlr}) == kBoth);                 // sth r4,6(r1): next to it
    CHECK(words({kStwLo, 0xB081000Eu, kStwHi, kLfd, kFsub, kBlr}) == kLowRead);              // sth r4,14(r1) into the low word
    CHECK(words({kStwLo, kStwHi, 0x90850000u, kLfd, kFsub, kBlr}) == kBoth);                 // stw r4,0(r5): no pointer into the frame is made
    CHECK(words({0x38A10008u, kStwLo, kStwHi, 0x90850000u, kLfd, kFsub, kBlr}) == kNone);    // ... but addi r5,r1,8 made one: may be the slot
    CHECK(words({0x7C250B78u, kStwLo, 0x90850000u, kStwHi, kLfd, kFsub, kBlr}) == kLowRead); // mr r5,r1 (or), and before the high word's stw
    CHECK(words({0x90250000u, kStwLo, kStwHi, 0x90850000u, kLfd, kFsub, kBlr}) == kNone);    // stw r1,0(r5): the frame's address stored
    CHECK(words({kStwLo, kStwHi, 0x7C85092Eu, kLfd, kFsub, kBlr}) == kNone);                 // stwx r4,r5,r1: through r1
    CHECK(words({kStwLo, kStwHi, 0x38210000u, kLfd, kFsub, kBlr}) == kNone);                 // addi r1,r1,0: r1 written
    CHECK(words({kStwLo, kStwHi, 0x48000101u, kLfd, kFsub, kBlr}) == kNone);                 // bl: a call
    CHECK(words({kStwLo, kLfd, kFsub, kBlr}) == kHighRead);                                  // the low word alone
    CHECK(words({kStwLo, 0x90610008u, kLfd, kFsub, kBlr}) == kBoth);                         // both words from r3
    CHECK(words({0x2C050000u, 0x41820008u, kStwLo, kStwHi, kLfd, kFsub, kBlr}) == kLowRead); // cmpwi r5,0; beq to the second stw
    CHECK(words({0x2C050000u, 0x4182000Cu, kStwLo, kStwHi, kLfd, kFsub, kBlr}) == kNone);    // ... or to the lfd
    CHECK(words({0x2C050000u, 0x41820008u, 0x60000000u, kStwLo, kStwHi, kLfd, kFsub, kBlr}) == kBoth);  // ... or to the first stw
    CHECK(words({kStwLo, 0x7C0004ACu, kStwHi, kLfd, kFsub, kBlr}) == kLowRead);              // sync
    CHECK(words({kStwLo, 0x7C0B1FECu, kStwHi, kLfd, kFsub, kBlr}) == kBoth);                 // dcbz r11,r3: not into the frame
    CHECK(words({kStwLo, 0x7C000FECu, kStwHi, kLfd, kFsub, kBlr}) == kLowRead);              // dcbz 0,r1: the frame's own block
    // Branches within the run after the stores (a loop body's conditional updates): every way to
    // the lfd passes both stores. cmpwi r5,0; beq over li r4,0 to the lfd.
    CHECK(words({kStwLo, kStwHi, 0x2C050000u, 0x41820008u, 0x38800000u, kLfd, kFsub, kBlr}) == kBoth);
    // ... over a store into the low word: that word may be either value, so it is read.
    CHECK(words({kStwLo, kStwHi, 0x2C050000u, 0x41820008u, 0x9081000Cu, kLfd, kFsub, kBlr}) == kLowRead);
    // A label in the run entered from after the lfd (bne back to the nop before it): a way in from
    // outside the run, so nothing is taken from the stores.
    CHECK(words({kStwLo, kStwHi, 0x60000000u, kLfd, kFsub, 0x4082FFF4u, kBlr}) == kNone);
    // The high word stored once before a loop (lis r0,0x4330; stw r0,8(r1); then each pass
    // xoris r3; stw r3,12(r1); lfd; fsub; addi r3,r3,1; bdnz back): the constant, not a read.
    auto loop = [&](std::initializer_list<uint32_t> before, std::initializer_list<uint32_t> inside = {}) {
        std::vector<uint32_t> p(before);
        p.insert(p.end(), {kXoris, kStwLo, kLfd, kFsub, 0x38630001u});
        p.insert(p.end(), inside);
        const uint32_t back = static_cast<uint32_t>(-4 * static_cast<int32_t>(5 + inside.size())) & 0xFFFCu;
        p.insert(p.end(), {0x42000000u | back, kBlr});
        LiftInput in;
        in.start = 0x80003000;
        uint32_t a = in.start;
        for (uint32_t w : p) in.insns.emplace_back(a, ppc::decode(w)), a += 4;
        in.is_function = [](uint32_t) { return true; };
        const Lifted l = lift(in);
        if (!l.ok) return std::string("not lifted");
        // The high word the lfd's double is made with: "0x...", or "read" from memory.
        const size_t at = l.code.find("f1 = fp::from_words(");
        if (at == std::string::npos) return std::string("other");
        const std::string high = l.code.substr(at + 20, l.code.find(", stk0);", at) - at - 20);
        return high == "read32_stack(m, r1 + 8u)" ? std::string("read") : high;
    };
    CHECK(loop({kLis, kStwHi}) == "0x43300000u");
    CHECK(loop({0x38000005u, kStwHi}) == "0x00000005u");                       // li r0,5: any constant
    CHECK(loop({kLis, 0x38A00000u, 0x7C832378u, kStwHi}) == "0x43300000u");    // li r5,0 and mr r3,r4 between: r0 kept
    CHECK(loop({kLis, 0x38000001u, kStwHi}) == "0x00000001u");                // li r0,1 after the lis: the value stored
    CHECK(loop({kLis, 0x30000001u, kStwHi}) == "read");                 // addic r0,r0,1: not a constant known here
    CHECK(loop({kLis, 0x2C050000u, 0x41820008u, kStwHi}) == "read");    // beq over the stw: a way around it
    CHECK(loop({kLis, kStwHi}, {0x90810008u}) == "read");               // stw r4,8(r1) in the loop: another store
    CHECK(loop({kLis, kStwHi}, {0xB081000Au}) == "read");               // sth r4,10(r1): into the word
    CHECK(loop({kLis, kStwHi}, {0x90810010u}) == "0x43300000u");               // stw r4,16(r1): beside it
    CHECK(loop({kLis, kStwHi}, {0x90850000u}) == "0x43300000u");               // stw r4,0(r5): no pointer into the frame
    CHECK(loop({0x38A10008u, kLis, kStwHi}, {0x90850000u}) == "read");  // ... but addi r5,r1,8 made one
    CHECK(loop({kLis, kStwHi}, {0x38210000u}) == "read");               // addi r1,r1,0 in the loop: r1 written
    CHECK(loop({kLis, kStwHi}, {0x48000101u}) == "0x43300000u");               // bl in the loop: a callee can't reach 8(r1)
}

// The floating-point record forms (fp::record, fp::record_pair) and the compares' exception bits:
// what each sets in the FPSCR, and CR1 (FX, FEX, VX, OX); and how the lifter emits them.
void test_fp_record() {
    namespace fp = ::qilin::rt::fp;
    using R = fp::Rec;
    const double inf = std::numeric_limits<double>::infinity(), qnan = std::numeric_limits<double>::quiet_NaN();
    const double snan = fp::from_bits(0x7FF0000000000001ull);
    uint32_t f = 0;
    // Inexact (rounded down): XX, FI, FX; FPRF +normal.
    CHECK(fp::record(f, R::kAdd, false, 1.0, 0x1p-60, 0.0, fp::flush(fp::add(1.0, 0x1p-60))) == 0x8u && f == 0x82024000u);
    // XX already set: nothing new, so no FX; FR and FI are the instruction's own.
    f = 0x02000000u;
    CHECK(fp::record(f, R::kAdd, false, 1.0, 0x1p-60, 0.0, 1.0) == 0x0u && f == 0x02024000u);
    // inf - inf: VXISI (and VX), a quiet NaN's FPRF, FR and FI clear.
    f = 0x00060000u;
    CHECK(fp::record(f, R::kSub, false, inf, inf, 0.0, fp::sub(inf, inf)) == 0xAu && f == 0xA0811000u);
    // 1 / 0: ZX (not in CR1), +infinity. (The zero through a volatile: MSVC refuses a constant division by zero.)
    volatile double zero_v = 0.0;
    const double zero = zero_v;
    f = 0;
    CHECK(fp::record(f, R::kDiv, false, 1.0, 0.0, 0.0, fp::div(1.0, zero)) == 0x8u && f == 0x84005000u);
    // 0 / 0 and inf * 0.
    f = 0;
    CHECK(fp::record(f, R::kDiv, false, 0.0, 0.0, 0.0, fp::div(0.0, zero)) == 0xAu && (f & 0x00200000u));
    f = 0;
    CHECK(fp::record(f, R::kMul, false, inf, 0.0, 0.0, fp::mul(inf, 0.0)) == 0xAu && (f & 0x00100000u));
    // Overflow: OX, XX, FI; +infinity.
    f = 0;
    const double big = std::numeric_limits<double>::max();
    CHECK(fp::record(f, R::kMul, false, big, 0.0, 2.0, fp::flush(fp::mul(big, 2.0))) == 0x9u && f == 0x92025000u);
    // A tiny double result flushed to zero (NI): UX, XX, FI; +zero.
    f = 0;
    CHECK(fp::record(f, R::kMul, false, 0x1p-1000, 0.0, 0x1p-30, fp::flush(fp::mul(0x1p-1000, 0x1p-30))) == 0x8u && f == 0x8A022000u);
    // Single precision: rounded down (1 + 2^-30), then up (1 + 0.75 of a single's ulp): FR.
    f = 0;
    CHECK(fp::record(f, R::kAdd, true, 1.0, 0x1p-30, 0.0, fp::single(fp::add(1.0, 0x1p-30))) == 0x8u && f == 0x82024000u);
    f = 0;
    CHECK(fp::record(f, R::kAdd, true, 1.0, 3 * 0x1p-25, 0.0, fp::single(fp::add(1.0, 3 * 0x1p-25))) == 0x8u && f == 0x82064000u);
    // An exact fmadd sets no exception, FPRF -normal for fnmadd's negated result.
    f = 0;
    CHECK(fp::record(f, R::kMadd, false, 2.0, 1.0, 3.0, fp::neg_unless_nan(fp::flush(fp::madd(2.0, 3.0, 1.0, false))), true) == 0 && f == 0x8000u);
    // A signalling NaN operand: VXSNAN.
    f = 0;
    CHECK(fp::record(f, R::kAdd, false, snan, 1.0, 0.0, fp::add(snan, 1.0)) == 0xAu && f == 0xA1011000u);
    // fctiw: 3.5 to 4 is inexact and rounded up (FPRF left alone); a NaN is VXCVI.
    f = 0x4000u;
    CHECK(fp::record(f, R::kToInt, false, 0.0, 3.5, 0.0, fp::to_int(3.5, false)) == 0x8u && f == 0x82064000u);
    f = 0;
    CHECK(fp::record(f, R::kToInt, false, 0.0, qnan, 0.0, fp::to_int(qnan, false)) == 0xAu && f == 0xA0000100u);
    // frsqrte of a negative number: VXSQRT; of zero: ZX.
    f = 0;
    CHECK(fp::record(f, R::kRsqrte, false, 0.0, -1.0, 0.0, fp::estimate_rsqrt(-1.0)) == 0xAu && f == 0xA0011200u);
    f = 0;
    CHECK(fp::record(f, R::kRsqrte, false, 0.0, 0.0, 0.0, fp::estimate_rsqrt(0.0)) == 0x8u && (f & 0x04000000u));
    // The moves change nothing: CR1 is the FPSCR as it stands.
    f = 0xA0811000u;
    CHECK(fp::record(f, R::kMove, false, 0.0, 1.0, 0.0, 1.0) == 0xAu && f == 0xA0811000u);
    // A pair: exceptions from both halves, FPRF from ps0.
    f = 0;
    CHECK(fp::record_pair(f, R::kAdd, 1.0, 1.0, 0.0, 2.0, R::kAdd, inf, -inf, 0.0, fp::add(inf, -inf)) == 0xAu && f == 0xA0804000u);
    // Compares: a quiet NaN sets nothing for fcmpu, VXVC for fcmpo; a signalling one VXSNAN.
    f = 0;
    CHECK(fp::compare(f, 1.0, qnan, false) == 1 && f == 0);
    CHECK(fp::compare(f, 1.0, 2.0, true) == 8 && f == 0);
    CHECK(fp::compare(f, qnan, 1.0, true) == 1 && f == 0xA0080000u);
    f = 0;
    CHECK(fp::compare(f, snan, 1.0, false) == 1 && f == 0xA1000000u);
    f = 0;
    // A float's signalling NaN too. (Through a volatile, as lifted code reads it from memory: a compiler
    // that works the constant out itself may make it a quiet one.)
    volatile uint32_t snan_s = 0x7F800001u;
    CHECK(fp::compare_s(f, 1.0f, fp::ffrom(snan_s), false) == 1 && f == 0xA1000000u);

    // The lifter: no longer outside the slice; operands copied first, then CR1 from the helper.
    const auto one = [](uint32_t w) {
        LiftInput li;
        li.start = 0x80003000;
        li.insns = {{0x80003000, ppc::decode(w)}, {0x80003004, ppc::decode(0x4E800020u)}};
        return lift(li);
    };
    CHECK(in_slice(ppc::decode(0xFC21102Bu)) && in_slice(ppc::decode(0x1021102Bu)));
    const Lifted fadd = one(0xFC21102Bu);  // fadd. f1,f1,f2
    CHECK(fadd.ok && fadd.code.contains("const double o0 = f1, o1 = f2, o2 = 0.0; f1 = fp::flush(fp::add(f1, f2)); cr1 = fp::record(c.fpscr, fp::Rec::kAdd, false, o0, o1, o2, f1, false);"));
    CHECK(fadd.code.contains("c.cr = "));  // (CR1 goes back)
    const Lifted ps = one(0x1021102Bu);  // ps_add. f1,f1,f2
    CHECK(ps.ok && ps.code.contains("fp::record_pair(c.fpscr, fp::Rec::kAdd, o0, o1, o2, f1, fp::Rec::kAdd, o3, o4, o5, p1, false)"));
    CHECK(!ps.code.contains("float f1"));  // (double mode)
    const Lifted fmr = one(0xFC201091u);  // fmr. f1,f2
    CHECK(fmr.ok && fmr.code.contains("f1 = f2; cr1 = c.fpscr >> 28;"));
    const Lifted fnmadds = one(0xEC2218FFu);  // fnmadds. f1,f2,f3,f3
    CHECK(fnmadds.ok && fnmadds.code.contains("fp::Rec::kMadd, true,") && fnmadds.code.contains(", true); if (fp::exception_pending(c))"));
    const Lifted fcmpo = one(0xFC811040u);  // fcmpo cr1,f1,f2
    CHECK(fcmpo.ok && (fcmpo.code.contains("cr1 = fp::compare(c.fpscr, f1, f2, true);") || fcmpo.code.contains("cr1 = fp::compare_s(c.fpscr, f1, f2, true);")));
}

// FPSCR[RN] and [NI] as the guest writes them (write_fpscr): the host's rounding direction for
// every operation and fctiw, IEEE gradual underflow with NI clear, what the record forms set
// under them; and the lifter around the instructions that write or read the FPSCR.
void test_fp_modes() {
    namespace fp = ::qilin::rt::fp;
    using R = fp::Rec;
    rt::Cpu c;
    // (Operands through volatiles: the compiler would fold arithmetic on constants rounding to nearest.)
    const auto V = [](double d) {
        volatile double x = d;
        return static_cast<double>(x);
    };
    const auto VF = [](float f) {
        volatile float x = f;
        return static_cast<float>(x);
    };
    const double above = 1.0 + 0x1.8p-24;  // three quarters of a single's last place above 1
    const auto low = [](double d) { return static_cast<int32_t>(static_cast<uint32_t>(fp::bits(d))); };
    // Toward zero (NI kept).
    CHECK((fp::write_fpscr(c, 5u, 7u), true) && c.fpscr == 5u && fp::t_mode == 5u && std::fegetround() == FE_TOWARDZERO);
    CHECK(fp::single(V(above)) == 1.0 && fp::single(V(-above)) == -1.0);
    CHECK(low(fp::to_int(V(2.5), false)) == 2 && low(fp::to_int(V(-2.7), false)) == -2 && low(fp::to_int(V(2.7), true)) == 2);
    CHECK(fp::add_s(VF(1.0f), VF(0x1.8p-24f)) == 1.0f);  // (single mode's float arithmetic: the host's, in the same direction)
    {   // An overflow toward zero is the largest double, and still OX.
        uint32_t f = 0;
        const double big = std::numeric_limits<double>::max();
        const double r = fp::flush(fp::mul(V(big), V(2.0)));
        CHECK(r == big && fp::record(f, R::kMul, false, V(big), 0.0, V(2.0), r) == 0x9u && f == 0x92024000u);
        f = 0;  // ... and a single's (frsp of 2^130: the largest single)
        const double s = fp::single(V(0x1p130));
        CHECK(s == static_cast<double>(std::numeric_limits<float>::max()) && fp::record(f, R::kRound, true, 0.0, V(0x1p130), 0.0, s) == 0x9u);
    }
    // Toward +infinity.
    CHECK((fp::write_fpscr(c, 2u, 3u), true) && fp::t_mode == 6u && std::fegetround() == FE_UPWARD);
    CHECK(fp::single(V(above)) == 1.0 + 0x1p-23 && fp::single(V(-above)) == -1.0);
    CHECK(fp::add(V(1.0), V(0x1p-60)) == 1.0 + 0x1p-52);
    CHECK(low(fp::to_int(V(2.1), false)) == 3 && low(fp::to_int(V(-2.5), false)) == -2);
    {   // Rounded up, past the exact sum: XX, FI and FR.
        uint32_t f = 0;
        CHECK(fp::record(f, R::kAdd, false, V(1.0), V(0x1p-60), 0.0, fp::flush(fp::add(V(1.0), V(0x1p-60)))) == 0x8u && f == 0x82064000u);
    }
    // Toward -infinity.
    CHECK((fp::write_fpscr(c, 3u, 3u), true) && fp::t_mode == 7u && std::fegetround() == FE_DOWNWARD);
    CHECK(fp::single(V(above)) == 1.0 && fp::single(V(-above)) == -(1.0 + 0x1p-23));
    CHECK(low(fp::to_int(V(2.9), false)) == 2 && low(fp::to_int(V(-2.1), false)) == -3);
    // Back to nearest: ties to even.
    CHECK((fp::write_fpscr(c, 0u, 3u), true) && fp::t_mode == 4u && std::fegetround() == FE_TONEAREST);
    CHECK(fp::single(V(above)) == 1.0 + 0x1p-23 && low(fp::to_int(V(2.5), false)) == 2 && low(fp::to_int(V(3.5), false)) == 4);
    CHECK(low(fp::to_int(V(-0.4), false)) == 0 && (fp::bits(fp::to_int(V(-0.4), false)) & 0x100000000ull));  // (a negative zero's bit)
    // NI set: subnormal results are signed zeros.
    CHECK(fp::flush(V(0x1p-1030)) == 0.0 && fp::single(V(0x1p-130)) == 0.0 && std::signbit(fp::single(V(-0x1p-130))));
    CHECK(fp::fbits(fp::add_s(VF(fp::ffrom(1u)), VF(0.0f))) == 0u);
    {   // A product that comes out zero on the host as well (2^-1200): still UX, XX and FI.
        uint32_t f = 0;
        CHECK(fp::record(f, R::kMul, false, V(0x1p-600), 0.0, V(0x1p-600), fp::flush(fp::mul(V(0x1p-600), V(0x1p-600)))) == 0x8u && f == 0x8A022000u);
    }
    // NI clear (mtfsb0 29): IEEE gradual underflow.
    CHECK((fp::write_fpscr(c, 0u, 0x4u), true) && fp::t_mode == 0u);
    CHECK(fp::flush(V(0x1p-1030)) == 0x1p-1030 && fp::single(V(0x1p-130)) == 0x1p-130 && fp::single(V(-0x1p-140)) == -0x1p-140);
    CHECK(fp::fbits(fp::add_s(VF(fp::ffrom(1u)), VF(0.0f))) == 1u && fp::fbits(fp::single_s(VF(fp::ffrom(0x80000003u)))) == 0x80000003u);
    {   // A subnormal result that lost bits: UX as well as XX and FI; FPRF +denormal.
        uint32_t f = 0;
        const double a = (1.0 + 0x1p-52) * 0x1p-1000, r = fp::flush(fp::mul(V(a), V(0x1p-60)));
        CHECK(r == 0x1p-1060 && fp::record(f, R::kMul, false, V(a), 0.0, V(0x1p-60), r) == 0x8u && f == 0x8A034000u);
        f = 0;  // an exact one sets nothing
        CHECK(fp::record(f, R::kMul, false, V(0x1p-1000), 0.0, V(0x1p-60), fp::flush(fp::mul(V(0x1p-1000), V(0x1p-60)))) == 0x0u && f == 0x14000u);
    }
    CHECK((fp::write_fpscr(c, 0x4u, 0x4u), true) && fp::t_mode == 4u);  // (mtfsb1 29: the SDK's settings again)
    // The exception enables are kept, and FEX worked out from them (never written): VE with no
    // invalid operation pending is nothing pending; a cause set under its enable (mtfsb1 7,
    // VXSNAN) sets FX, VX and FEX, a program exception only where MSR[FE0] or [FE1] asks.
    c.fpscr = 4u, c.msr = fp::kMsrFE0 | fp::kMsrFE1;
    fp::write_fpscr(c, 0x400000FCu, 0x400000FFu);  // (FEX among the bits written: a summary, worked out again)
    CHECK(c.fpscr == 0xFCu && fp::t_mode == 4u && !fp::exception_pending(c));
    fp::write_fpscr(c, 0x01000000u, 0x01000000u, true);
    CHECK(c.fpscr == 0xE10000FCu && fp::exception_pending(c));
    c.msr = 0;  // ignore-exceptions mode: FEX stands, nothing is taken
    CHECK(!fp::exception_pending(c));
    fp::write_fpscr(c, 0u, 0x80u);  // VE off: VX stays, FEX goes
    CHECK(c.fpscr == 0xA100007Cu);
    fp::write_fpscr(c, 0x10u, 0x10u), c.fpscr |= 0x04000000u;  // ZE, and ZX as a record form would leave it
    {   // merge_fpscr's FEX from the same rule: ZX under ZE.
        uint32_t f = c.fpscr;
        fp::merge_fpscr(f, 0, false, false, 0);
        CHECK(f & fp::kFpscrFEX);
    }
    {   // The program exception's way: the runtime's hook, with the instruction's address; else the trap hook.
        static uint32_t seen = 0;
        fp::g_enabled_exception = [](rt::Cpu&, uint32_t pc) { seen = pc; };
        fp::enabled_exception(c, 0x80001234u);
        CHECK(seen == 0x80001234u);
        fp::g_enabled_exception = nullptr;
    }
    c.fpscr = 4u, c.msr = 0;
    // fcmpu and fcmpo's FPCC, where the function reads the FPSCR back.
    {
        uint32_t f = 0x00010000u;  // (C is left alone)
        CHECK(fp::compare_fpcc(f, 1.0, 2.0, false) == 8u && f == 0x00018000u);
        CHECK(fp::compare_fpcc(f, 2.0, 2.0, false) == 2u && f == 0x00012000u);
        CHECK(fp::compare_fpcc(f, std::numeric_limits<double>::quiet_NaN(), 2.0, false) == 1u && f == 0x00011000u);
    }
    fp::set_mode(fp::kModeNi);

    // The lifter. mtfsfi 7,1; fadds f1,f2,f3; mtfsfi 7,0; blr: double mode (no floats), the FPRs
    // pinned around both writes, the trap only for an exception enable.
    const auto lift_words = [](std::initializer_list<uint32_t> words) {
        LiftInput li;
        li.start = 0x80003000;
        uint32_t a = li.start;
        for (uint32_t w : words) li.insns.push_back({a, ppc::decode(w)}), a += 4;
        return lift(li);
    };
    const Lifted rz = lift_words({0xFF80110Cu, 0xEC22182Au, 0xFF80010Cu, 0x4E800020u});
    CHECK(rz.ok && !rz.code.contains("float f") && rz.code.contains("fp::single(fp::add(f2, f3))"));
    CHECK(rz.code.contains("fp::pin(f1); fp::pin(f2); fp::pin(f3); fp::pin(p1); fp::write_fpscr(c, 0x00000001u, 0x0000000Fu, false);"));
    CHECK(!rz.code.contains("unsupported FPSCR exception enable") && rz.code.contains("if (fp::exception_pending(c)) [[unlikely]] {") &&
          rz.code.contains("fp::enabled_exception(c, 0x80003000u);"));
    // mtfsfi 6,1 (FPSCR bits 24-27: the enables, not RN or NI): no pins, the check for a pending exception.
    const Lifted ve = lift_words({0xFF00110Cu, 0x4E800020u});
    CHECK(ve.ok && !ve.code.contains("fp::pin") && ve.code.contains("fp::enabled_exception(c, 0x80003000u);"));
    // A record form checks too (fadd. f1,f1,f2), with the registers written back for the handler first.
    const Lifted rec = lift_words({0xFC21102Bu, 0x4E800020u});
    CHECK(rec.ok && rec.code.contains("cr1 = fp::record(c.fpscr, fp::Rec::kAdd, false, o0, o1, o2, f1, false); if (fp::exception_pending(c)) [[unlikely]] { c.ps0[1] = f1; c.cr = "));
    // mffs alone never raises one.
    const Lifted mffs = lift_words({0xFC80048Eu, 0x4E800020u});
    CHECK(mffs.ok && !mffs.code.contains("exception_pending"));
    // Which writes may change RN (the strict floating-point environment for the whole program).
    CHECK(changes_rounding(ppc::decode(0xFF80110Cu)) && !changes_rounding(ppc::decode(0xFF00110Cu)));  // mtfsfi 7,1; mtfsfi 6,1
    CHECK(changes_rounding(ppc::decode(0xFFC0004Cu)) && changes_rounding(ppc::decode(0xFFE0008Cu)));    // mtfsb1 30; mtfsb0 31
    CHECK(!changes_rounding(ppc::decode(0xFFA0004Cu)));                                                // mtfsb1 29 (NI)
    CHECK(changes_rounding(ppc::decode(0xFDFE058Eu)) && !changes_rounding(ppc::decode(0xFD00058Eu)));    // mtfsf 0xFF,f0; mtfsf 0x80,f0
    CHECK(!changes_rounding(ppc::decode(0xFC21102Au)) && strict_fp_preamble().contains("#pragma fenv_access(on)") &&
          strict_fp_preamble().contains("#pragma STDC FENV_ACCESS ON"));
    // fadd f1,f1,f2; fcmpu cr0,f1,f2; mffs f4; blr: the FPSCR is read back, so the fadd sets it as
    // a record form does (without CR1) and the compare sets FPCC.
    const Lifted live = lift_words({0xFC21102Au, 0xFC011000u, 0xFC80048Eu, 0x4E800020u});
    CHECK(live.ok && live.code.contains("f1 = fp::flush(fp::add(f1, f2)); (void)fp::record(c.fpscr, fp::Rec::kAdd, false, o0, o1, o2, f1, false);"));
    CHECK(live.code.contains("cr0 = fp::compare_fpcc(c.fpscr, f1, f2, false);"));
    // Without the mffs, neither: arithmetic leaves the FPSCR alone.
    const Lifted quiet = lift_words({0xFC21102Au, 0xFC011000u, 0x4E800020u});
    CHECK(quiet.ok && !quiet.code.contains("fp::record") && !quiet.code.contains("compare_fpcc"));
}

int main() {
    test_fp_record();
    test_fp_modes();
    test_int_to_float();
    test_psq_single_mode();
    test_sha256();
    test_native_memory();
    test_native_memory_model();
    test_native_math();
    test_native_turn();
    test_native_colours();
    test_dol();
    test_rel();
    test_decoder();
    test_cfg();
    test_cfg_ori_table_address();
    test_cfg_loop_callback();
    test_cfg_switches();
    test_cfg_unread_switches();
    test_cfg_data();
    test_lift();
    test_fp();
    test_fp_single_mode();
    test_cpu_helpers();
    test_poll_loops();
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("all tests passed");
    return 0;
}
