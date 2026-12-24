// The DSP core and the microcode lifter, without game data.
//
// 1. dsp_core.hpp's arithmetic on values worked out by hand from the DSP's
//    documented rules: flags, the 40-bit modes, the multiplier, the address
//    registers' wrapping, the raw port.
// 2. A program written for this test (dsp_synth.txt), lifted by qilin-dsp at
//    build time and run here with this file as the CPU: mails with and
//    without the interrupt, DMA both ways, block and single loops, a filter
//    by MADD with extended loads, saturating stores, a ring, the accelerator,
//    a computed jump, an interrupt handler, the idle detection and HALT. What
//    it must leave in memory is computed here in plain C++.
// 3. The native AX microcode (dsp_ax.hpp) through a frame: its handshake, a
//    command list with one 16-bit PCM voice mixed into L and R, the 16-bit
//    output, the voice's parameter block written back, and the yield; a voice that
//    reaches its end inside the frame, looping and not; the polyphase converter and the Dolby
//    Surround encoder against the coefficient ROM's stand-in. (Its
//    exactness against the lifted microcode is billyhatcher_dsp_bench's
//    --compare, which needs the game.)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include "dsp_ax.hpp"
#include "dsp_core.hpp"

namespace {

using qilin::dsp::Core;

int g_failed = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failed;                                                          \
        }                                                                        \
    } while (0)
#define CHECK_EQ(a, b)                                                                                         \
    do {                                                                                                       \
        const long long a_ = static_cast<long long>(a), b_ = static_cast<long long>(b);                        \
        if (a_ != b_) {                                                                                        \
            std::printf("FAILED %s:%d: %s = %llX, expected %llX\n", __FILE__, __LINE__, #a, a_, b_);           \
            ++g_failed;                                                                                        \
        }                                                                                                      \
    } while (0)

void arithmetic() {
    using namespace qilin::dsp;
    uint16_t sr = 0;
    const int64_t max40 = (int64_t(1) << 39) - 1, min40 = -(int64_t(1) << 39);
    // Add: carry when the unsigned 40-bit sum wraps, overflow when the signed one does.
    CHECK_EQ(add(sr, 1, 2), 3);
    CHECK_EQ(sr & 0x3F, kTB);
    CHECK_EQ(add(sr, -1, 1), 0);
    CHECK_EQ(sr & 0x3F, kC | kZ | kTB);
    CHECK_EQ(add(sr, max40, 1), min40);
    CHECK_EQ(sr & 0xBF, kO | kOS | kS | kAS | kTB);
    add(sr, 1, 1);
    CHECK_EQ(sr & 0xBF, kOS | kTB);  // the sticky overflow stays
    CHECK_EQ(add(max40, 1), min40);  // the forms without flags give the same values
    sr = 0;
    // Subtract and compare: carry is "no borrow".
    CHECK_EQ(sub(sr, 5, 5), 0);
    CHECK_EQ(sr & 0x3F, kC | kZ | kTB);
    CHECK_EQ(sub(sr, 3, 5), -2);
    CHECK_EQ(sr & 0x3F, kS | kTB);
    CHECK_EQ(sub(sr, min40, 1), max40);
    CHECK_EQ(sr & 0x3F, kC | kO | kAS | kTB);
    CHECK_EQ(sub(min40, 1), max40);
    sr = 0;
    CHECK_EQ(neg(sr, 0), 0);
    CHECK_EQ(sr & 0x3F, kC | kZ | kTB);
    CHECK_EQ(neg(sr, min40), min40);
    CHECK(sr & kO);
    sr = 0;
    // "Top two bits equal" and "above 32 bits" of a result.
    flags64(sr, 0x40000000);
    CHECK_EQ(sr & 0x3F, 0);
    flags64(sr, 0x100000000ll);
    CHECK_EQ(sr & 0x3F, kAS | kTB);
    flags16(sr, 0x4000, false);
    CHECK_EQ(sr & 0x3F, 0);
    flags16(sr, 0xC000, true);
    CHECK_EQ(sr & 0x3F, kS | kAS | kTB);
    // Shifts on the 40 bits.
    CHECK_EQ(lsr(sr, -1, 4), 0x0FFFFFFFFFll);
    CHECK_EQ(lsr(-1, 4), 0x0FFFFFFFFFll);
    CHECK_EQ(asr(sr, -256, 4), -16);
    CHECK_EQ(lsl(sr, max40, 1), -2);
    CHECK_EQ(lsl(max40, 1), -2);
    CHECK_EQ(lsrn(sr, 0x100, 0x7C), 0x10);  // bit 6: right by 64 - 60
    CHECK_EQ(lsrn(sr, 0x100, 0x04), 0x1000);
    CHECK_EQ(asrn(sr, -0x100, 0x7C), -0x10);
    CHECK_EQ(asrn(-0x100, 0x7C), -0x10);
    CHECK_EQ(lsrn(sr, 0x100, 0x40), 0x100);
    // LSRN and ASRN (ac0 by ac1.m) have the opposite sense: a plain count is a right shift.
    CHECK_EQ(lsrn_ac(sr, 0x100, 0x04), 0x10);
    CHECK_EQ(lsrn_ac(0x100, 0x7C), 0x1000);
    CHECK_EQ(lsrn_ac(-1, 0x01), 0x7FFFFFFFFFll);
    CHECK_EQ(asrn_ac(sr, -0x100, 0x04), -0x10);
    CHECK_EQ(asrn_ac(-0x100, 0x7C), -0x1000);
    CHECK_EQ(lsrn_ac(0x100, 0x00), 0x100);

    // Accumulator parts and the two modes.
    int64_t a = set_ach(0, 0x12FF);
    CHECK_EQ(a, -(int64_t(1) << 32));
    CHECK_EQ(ach(a), 0xFFFF);
    a = set_acm(0, a, 0x8000);  // 16-bit mode: only the middle
    CHECK_EQ(acm(a), 0x8000);
    CHECK_EQ(ach(a), 0xFFFF);
    a = set_acl(a, 0x1234);
    CHECK_EQ(acl(a), 0x1234);
    a = set_acm(kSXM, a, 0x7000);  // 40-bit mode: the whole accumulator
    CHECK_EQ(a, 0x70000000);
    CHECK_EQ(set_acm(kSXM, a, 0x8000), -0x80000000ll);
    CHECK_EQ(acm_sat(kSXM, 0x180000000ll), 0x7FFF);
    CHECK_EQ(acm_sat(kSXM, -0x180000000ll), 0x8000);
    CHECK_EQ(acm_sat(0, 0x180001234ll), 0x8000);  // (16-bit mode: the plain middle word)
    CHECK_EQ(acm_sat(kSXM, 0x1ABCD1234ll), 0x7FFF);
    CHECK_EQ(acm_sat(0, 0x1ABCD1234ll), 0xABCD);
    CHECK_EQ(acm_sat(kSXM, 0x12341234ll), 0x1234);
    sr = 0;
    a = logic(sr, 0x1ABCD1234ll, 0);
    CHECK_EQ(a, 0x100001234ll);
    CHECK_EQ(sr & 0x3F, kZ | kAS | kTB);  // zero is the middle word's; "above" the whole's
    CHECK_EQ(ax(0xFFFF, 0x0001), -0xFFFF);

    // The multiplier: doubled unless AM; unsigned operands only with SU and the mode that allows them.
    CHECK_EQ(mul(0, 0x4000, 0x4000), 0x20000000);
    CHECK_EQ(mul(kAM, 0x4000, 0x4000), 0x10000000);
    CHECK_EQ(mul(kAM, 0xFFFF, 2), -2);
    CHECK_EQ(mul(kAM, 0xFFFF, 0xFFFF, 1), 1);
    CHECK_EQ(mul(kAM | kSU, 0xFFFF, 0xFFFF, 1), 0xFFFE0001ll);
    CHECK_EQ(mul(kAM | kSU, 0xFFFF, 2, 2), 0x1FFFE);
    CHECK_EQ(mul(kAM | kSU, 0xFFFF, 0xFFFF, 2), -0xFFFF);
    CHECK_EQ(mul(kAM | kSU, 0xFFFF, 2, 0), -2);
    CHECK_EQ(sx40((int64_t(1) << 39) + 5), min40 + 5);
    // Rounding the low word away, to even.
    CHECK_EQ(round_low(0x00018000), 0x00020000);
    CHECK_EQ(round_low(0x00028000), 0x00020000);
    CHECK_EQ(round_low(0x00028001), 0x00030000);

    // Address registers. With wr = 2^k - 1 the low k bits wrap in place.
    for (unsigned k = 1; k <= 8; ++k) {
        const uint16_t w = static_cast<uint16_t>((1u << k) - 1);
        for (uint16_t base : {uint16_t(0x0400), uint16_t(0x0F00)}) {
            for (unsigned low = 0; low <= w; ++low) {
                const uint16_t at = static_cast<uint16_t>(base | low);
                CHECK_EQ(ar_inc(at, w), base | ((low + 1) & w));
                CHECK_EQ(ar_dec(at, w), base | ((low - 1) & w));
                for (int step : {1, 2, 3, -1, -2}) {
                    if (static_cast<unsigned>(step < 0 ? -step : step) > w) continue;
                    CHECK_EQ(ar_add(at, w, static_cast<uint16_t>(step)), base | ((low + static_cast<unsigned>(step)) & w));
                    CHECK_EQ(ar_sub(at, w, static_cast<uint16_t>(step)), base | ((low - static_cast<unsigned>(step)) & w));
                }
            }
        }
    }
    CHECK_EQ(ar_inc(0xFFFF, 0xFFFF), 0);
    CHECK_EQ(ar_add(0xFFFF, 0xFFFF, 0x8000), 0x7FFF);
    CHECK_EQ(ar_dec(0, 0xFFFF), 0xFFFF);

    // Stacks and the block loop's bookkeeping.
    Core c;
    c.loop_begin(0x0123, 0x0130, 2);
    CHECK(c.loop_hit(0x0130) && !c.loop_hit(0x0131));
    CHECK(c.loop_again() && c.loop_start() == 0x0123);
    CHECK(!c.loop_again() && c.sp[0] == 0 && c.sp[2] == 0 && c.sp[3] == 0);

    // The raw port: bytes, words and nibbles of ARAM; the second of two loads on one page.
    std::vector<uint8_t> aram(qilin::dsp::kAramSize);
    c.aram = aram.data();
    aram[0x10] = 0x12, aram[0x11] = 0x34, aram[0x12] = 0xAB;
    c.acc_end = 0xFFFFFFFFu;
    c.ifx[0xD1] = 0x0A;
    c.acc_current = 0x08;
    CHECK_EQ(c.hw_read(0xFFD3), 0x1234);
    CHECK_EQ(c.acc_current, 9);
    c.ifx[0xD1] = 0x05;
    c.acc_current = 0x12;
    CHECK_EQ(c.hw_read(0xFFD3), 0xAB);
    c.ifx[0xD1] = 0x00;
    c.acc_current = 0x25;
    CHECK_EQ(c.hw_read(0xFFD3), 0xB);
    c.ifx[0xD1] = 0x0A;
    c.hw_write(0xFFD8, 0x8000), c.hw_write(0xFFD9, 0x0040);
    c.hw_write(0xFFD3, 0xBEEF);
    CHECK(aram[0x80] == 0xBE && aram[0x81] == 0xEF);
    // Reaching its end address the raw port goes back to the start, reading and writing (it stopped the game).
    c.acc_start = 0x08, c.acc_end = 0x0A, c.acc_current = 0x09;
    CHECK_EQ(c.hw_read(0xFFD3), (aram[0x12] << 8) | aram[0x13]);
    CHECK_EQ(c.acc_current, 0x08);
    c.acc_current = 0x09;
    c.hw_write(0xFFD3, 0xCAFE);
    CHECK(aram[0x12] == 0xCA && aram[0x13] == 0xFE && c.acc_current == 0x08);
    c.acc_end = 0xFFFFFFFFu;
    c.hw_write(0xFFD1, 0);
    c.hw_write(0xFFDA, 0x12);
    c.hw_write(0xFFDB, 100);
    c.hw_write(0xFFDC, 20);
    c.hw_write(0xFFA2, 2048);
    c.hw_write(0xFFA3, uint16_t(-1024));
    c.acc_current = 15;
    c.acc_end = 0x100;
    aram[7] = 0x0D;
    aram[8] = 0x21;
    aram[9] = 0x70;
    CHECK_EQ(c.hw_read(0xFFDD), 78);
    CHECK_EQ(c.acc_current, 18);
    CHECK_EQ(c.hw_read(0xFFDA), 0x21);
    CHECK_EQ(c.hw_read(0xFFDD), 14);
    CHECK_EQ(c.hw_read(0xFFDC), 78);

    c.hw_write(0xFFD1, 0x1A);
    c.hw_write(0xFFDE, 1);
    c.acc_start = 7;
    c.acc_current = c.acc_end = 0x08;
    CHECK_EQ(c.hw_read(0xFFDD), 0x1234);
    CHECK(c.sample_exception_due(kIE) && !c.sample_exception_due(0));
    CHECK_EQ(c.acc_current, 7);
    CHECK_EQ(c.hw_read(0xFFDD), 0);
    c.hw_write(0xFFDC, 0);
    CHECK(!c.acc_samples_stopped && c.sample_exception_due(kIE));

    // A DMA out of instruction memory: its words to main memory, big-endian (it stopped the game).
    {
        static uint8_t main_memory[16];
        c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* { return address + bytes <= sizeof main_memory ? main_memory + address : nullptr; };
        c.iram[0x0200] = 0x1234, c.iram[0x0201] = 0xABCD;
        c.ifx[0xC9] = 3, c.ifx[0xCD] = 0x0200, c.ifx[0xCE] = 0, c.ifx[0xCF] = 4, c.ifx[0xCB] = 4;
        c.dma();
        CHECK(main_memory[4] == 0x12 && main_memory[5] == 0x34 && main_memory[6] == 0xAB && main_memory[7] == 0xCD);
        c.memory = nullptr;
    }

    // DIRQ reads back as written (a read of it stopped the game).
    {
        static int raised = 0;
        c.irq = [](void*) { ++raised; };
        c.hw_write(0xFFFB, 1);
        CHECK(raised == 1 && c.hw_read(0xFFFB) == 1);
        c.hw_write(0xFFFB, 0);
        CHECK(raised == 1 && c.hw_read(0xFFFB) == 0);
        c.irq = nullptr;
    }

    c.dram[0x0100] = 1, c.dram[0x0120] = 2, c.dram[0x0500] = 3;
    CHECK_EQ(c.rd_second(0x0100, 0x0120), 1);
    CHECK_EQ(c.rd_second(0x0100, 0x0500), 3);
    CHECK_EQ(qilin::dsp::ector_hash(reinterpret_cast<const uint8_t*>("\x01\x02"), 2), 0x50);
}

// round_low at the half way points: to the even multiple, below zero too.
void rounding() {
    using qilin::dsp::round_low;
    constexpr int64_t k = 0x10000;
    for (int64_t whole = -6; whole <= 6; ++whole) {
        const int64_t even = whole % 2 == 0 ? whole : whole + 1;  // of whole and whole + 1
        CHECK_EQ(round_low(whole * k), whole * k);
        CHECK_EQ(round_low(whole * k + 0x7FFF), whole * k);
        CHECK_EQ(round_low(whole * k + 0x8000), even * k);
        CHECK_EQ(round_low(whole * k + 0x8001), (whole + 1) * k);
    }
    CHECK_EQ(round_low((int64_t{1} << 39) - 1), int64_t{1} << 39);  // (40 bits are kept elsewhere)
}

// The address registers against their rule: a ring of w + 1 words that ends just under a multiple of the
// smallest power of two not under w + 1.
void address_rings() {
    using namespace qilin::dsp;
    std::vector<uint32_t> wraps = {2, 4, 5, 6, 0x27, 0x9F, 0x140, 0x1234, 0x7FFE, 0x8000, 0xFFFE};
    for (uint32_t size = 1; size <= 0x10000; size *= 2) wraps.push_back(size - 1);
    const auto u16 = [](int64_t v) { return static_cast<uint16_t>(v); };
    for (const uint32_t w : wraps) {
        const int failed_before = g_failed;
        const uint32_t size = w + 1;
        uint32_t block = 1;
        while (block < size) block *= 2;

        // Every index, from a few places: one word at a time round the ring, both ways.
        const uint32_t under = block - size;  // the words of the block before the ring
        const uint32_t last_block = 0x10000 - block, middle_block = 0x8000 / block * block;
        for (const uint32_t start : {under, middle_block + under + w / 2, last_block + under + w}) {
            const uint32_t first = start / block * block + under, last = first + w;
            uint32_t ahead = start, behind = start;
            for (int32_t n = 0; n <= 0x8000 && g_failed == failed_before; ++n) {
                if (n < 0x8000) {
                    CHECK_EQ(ar_add(start, w, u16(n)), ahead);
                    CHECK_EQ(ar_sub(start, w, u16(n)), behind);
                }
                CHECK_EQ(ar_add(start, w, u16(-n)), behind);
                CHECK_EQ(ar_sub(start, w, u16(-n)), ahead);
                ahead = ahead == last ? first : ahead + 1;
                behind = behind == first ? last : behind - 1;
            }
        }

        // Addresses throughout, by the remainder.
        for (uint32_t at = 0; at <= 0xFFFF && g_failed == failed_before; at += 17) {
            const int64_t offset = int64_t{at % block} - under, first = at - offset;
            const auto moved = [&](int64_t step) { return first + ((offset + step) % size + size) % size; };
            // Under the ring the rule says nothing: the result stays in the block.
            const bool inside = offset >= 0;
            if (inside) {
                CHECK_EQ(ar_inc(at, w), moved(1));
                CHECK_EQ(ar_dec(at, w), moved(-1));
            } else {
                CHECK_EQ(ar_inc(at, w) / block, at / block);
                CHECK_EQ(ar_dec(at, w) / block, at / block);
            }
            for (const int step : {0, 1, -1, 2, -3, 0x7F, -0x140, 0x7FFF, -0x7FFF, -0x8000}) {
                if (inside) {
                    CHECK_EQ(ar_add(at, w, u16(step)), moved(step));
                    CHECK_EQ(ar_sub(at, w, u16(step)), moved(-int64_t{step}));
                } else {
                    CHECK_EQ(ar_add(at, w, u16(step)) / block, at / block);
                    CHECK_EQ(ar_sub(at, w, u16(step)) / block, at / block);
                }
            }
        }
        if (g_failed != failed_before) {
            std::printf("address_rings: failed with w = %X\n", static_cast<unsigned>(w));
            return;
        }
    }

    // By hand. 128 words at 0x1F80, one word, all of memory.
    CHECK_EQ(ar_inc(0x1FFF, 0x7F), 0x1F80);
    CHECK_EQ(ar_dec(0x1F80, 0x7F), 0x1FFF);
    CHECK_EQ(ar_add(0x1FFF, 0x7F, 2), 0x1F81);
    CHECK_EQ(ar_sub(0x1F81, 0x7F, 2), 0x1FFF);
    CHECK_EQ(ar_inc(0x1234, 0), 0x1234);
    CHECK_EQ(ar_sub(0x1234, 0xFFFF, 0x8000), 0x9234);
    // The Wii's sound microcode: five words at 0x0D03 (the one step known is the first line's).
    CHECK_EQ(ar_inc(0x0D07, 4), 0x0D03);
    for (uint16_t at = 0x0D03; at < 0x0D07; ++at) {
        CHECK_EQ(ar_inc(at, 4), at + 1);
        CHECK_EQ(ar_dec(at + 1u, 4), at);
    }
    CHECK_EQ(ar_dec(0x0D03, 4), 0x0D07);
    CHECK_EQ(ar_add(0x0D06, 4, 3), 0x0D04);
    CHECK_EQ(ar_add(0x0D04, 4, 0xFFFD), 0x0D06);
    CHECK_EQ(ar_sub(0x0D04, 4, 3), 0x0D06);
    CHECK_EQ(ar_sub(0x0D06, 4, 0xFFFD), 0x0D04);
    CHECK_EQ(ar_add(0x0D05, 4, 5), 0x0D05);
    CHECK_EQ(ar_add(0x0D05, 4, 12), 0x0D07);
    // Forty words at 0x0458, where 0x8000 steps are 819 rounds and 8 words.
    CHECK_EQ(ar_add(0x0458, 0x27, 40), 0x0458);
    CHECK_EQ(ar_sub(0x0458, 0x27, 0x8000), 0x0460);
    CHECK_EQ(ar_add(0x0458, 0x27, 0x8000), 0x0478);
    // Forty-eight, up to a multiple of 64. Mario Kart: Double Dash!!'s microcode has its queue of 48 at
    // 0x0280: by this rule it goes through 0x02BF once and then round 0x0290 to 0x02BF, the writer and
    // the reader alike. (Whether the console does so is not known.)
    CHECK_EQ(ar_inc(0x02BF, 0x2F), 0x0290);
    CHECK_EQ(ar_dec(0x0290, 0x2F), 0x02BF);
    uint16_t at = 0x0280;
    for (unsigned i = 0; i < 64; ++i, at = ar_inc(at, 0x2F)) CHECK_EQ(at, 0x0280 + i);
    CHECK_EQ(at, 0x0290);
    for (unsigned i = 0; i < 48; ++i) at = ar_inc(at, 0x2F);
    CHECK_EQ(at, 0x0290);
}

// The sample port by hand: what one read gives, and where the address goes.
void accelerator_by_hand() {
    std::vector<uint8_t> aram(qilin::dsp::kAramSize);
    const auto fresh = [&](uint16_t format, uint32_t start, uint32_t end, uint32_t current) {
        auto c = std::make_unique<Core>();
        c->aram = aram.data();
        c->ifx[0xD1] = format, c->acc_start = start, c->acc_end = end, c->acc_current = current;
        return c;
    };
    const auto s16 = [](int v) { return static_cast<uint16_t>(v); };
    // ADPCM is limited to 16 bits: 7 x 2^15, and -8 x 2^15.
    aram[0x101] = 0x78;
    auto c = fresh(0, 0, 0x1000, 0x202);
    c->ifx[0xDA] = 0x0F;
    CHECK_EQ(c->accelerator_sample(), 0x7FFF);
    CHECK_EQ(c->accelerator_sample(), 0x8000);
    CHECK(c->ifx[0xDB] == 0x8000 && c->ifx[0xDC] == 0x7FFF && c->acc_current == 0x204 && c->progress);
    // Its prediction, in 64 bits: 2 x (-32768 x -32768) + 1024 is 2^31 + 1024, over 2048 past 32767.
    c = fresh(0, 0, 0x1000, 0x210 + 4);
    c->ifx[0xDA] = 0x30, c->ifx[0xA6] = c->ifx[0xA7] = c->ifx[0xDB] = c->ifx[0xDC] = 0x8000;
    CHECK_EQ(c->accelerator_sample(), 0x7FFF);
    // PCM16, gain 3, last 100, before -7, coefficients 5 and 2. Shift 0: 3 x -2 + 500 - 14 = 480.
    // Shift 11, each on its own: -6 >> 11 = -1, 500 >> 11 = 0, -14 >> 11 = -1. Shift 16 the same.
    aram[0x40] = 0xFF, aram[0x41] = 0xFE;
    struct { uint16_t format; int expected; } const kShifts[] = {{0x1A, 480}, {0x0A, -2}, {0x2A, -2}};
    for (const auto& [format, expected] : kShifts) {
        c = fresh(format, 0, 0x1000, 0x20);
        c->ifx[0xDE] = 3, c->ifx[0xDB] = 100, c->ifx[0xDC] = s16(-7), c->ifx[0xA0] = 5, c->ifx[0xA1] = 2;
        CHECK_EQ(c->accelerator_sample(), s16(expected));
        CHECK_EQ(c->acc_current, 0x21);
    }
    // PCM isn't limited: 2 x 0x7FFF keeps its low 16 bits. A byte has a sign.
    aram[0x42] = 0x7F, aram[0x43] = 0xFF, aram[0x44] = 0x80;
    c = fresh(0x1A, 0, 0x1000, 0x21), c->ifx[0xDE] = 2;
    CHECK_EQ(c->accelerator_sample(), 0xFFFE);
    c = fresh(0x19, 0, 0x1000, 0x44), c->ifx[0xDE] = 1;
    CHECK_EQ(c->accelerator_sample(), 0xFF80);
    // From the register: 1 leaves the address (at its end too), 3 moves it. Neither reads ARAM.
    c = fresh(0x16, 5, 0x30, 0x30), c->ifx[0xDE] = 1, c->ifx[0xDF] = s16(-9);
    CHECK_EQ(c->accelerator_sample(), s16(-9));
    CHECK(c->acc_current == 0x30 && !c->acc_sample_exception);
    c->ifx[0xD1] = 0x1E;
    CHECK_EQ(c->accelerator_sample(), s16(-9));
    CHECK(c->acc_current == 5 && c->acc_sample_exception && c->acc_samples_stopped && c->aram_reads == 0);
    // Stopped: zeros, and nothing moves.
    uint16_t out[4] = {1, 1, 1, 1};
    CHECK_EQ(c->accelerator_samples(out, 4), 4);
    CHECK(!out[0] && !out[1] && !out[2] && !out[3] && c->acc_current == 5 && c->ifx[0xDB] == s16(-9));
    // Bit 30 of the address never survives a step.
    c = fresh(0x1A, 0, 0x1000, 0x40000020);
    c->accelerator_sample();
    CHECK_EQ(c->acc_current, 0x21);
    c = fresh(0x1A, 0, 0xFFFFFFFF, 0x3FFFFFFE);
    CHECK_EQ(c->accelerator_samples(out, 4), 4);
    CHECK_EQ(c->acc_current, 2);

    // Where an ADPCM frame ends: at 0x2F, the next one's header in 0x30 and 0x31, its byte 0x95.
    aram[0x18] = 0x95;
    struct { uint32_t end, next; bool stops; uint16_t scale; } const kEnds[] = {
        {0x1000, 0x32, false, 0x15},  // no end near: the header is read (seven bits) and passed
        {0x2F, 0x07, true, 0x15},     // the last sample is the end, though the header was passed
        {0x30, 0x08, false, 0x02},    // the end on a header's first nibble: the start and one
        {0x31, 0x07, false, 0x02},    // on its second: the start
        {0x32, 0x32, false, 0x15},    // on the first sample after: not yet
    };
    for (const auto& e : kEnds) {
        c = fresh(0, 0x07, e.end, 0x2F), c->ifx[0xDA] = 0x02;
        c->accelerator_sample();
        CHECK_EQ(c->acc_current, e.next);
        CHECK_EQ(c->ifx[0xDA], e.scale);
        CHECK(c->acc_sample_exception == e.stops && c->acc_samples_stopped == e.stops);
        c = fresh(0, 0x07, e.end, 0x22), c->ifx[0xDA] = 0x02;  // the same at the end of a run
        uint16_t frame[14];
        CHECK_EQ(c->accelerator_samples(frame, 14), 14);
        CHECK(c->acc_current == e.next && c->ifx[0xDA] == e.scale && c->acc_sample_exception == e.stops);
    }
}

// Core::accelerator_samples (runs of samples, as the native AX microcode reads them) gives what
// accelerator_sample gives one at a time: the samples, where the end-address exception comes,
// and the state after. Random ARAM, coefficients and histories; ADPCM (its frames' headers, the
// two end positions inside a header), PCM8 and PCM16 at each gain, the PCM register; ends near
// the start, runs of random lengths, the voice started again after its end or not.
void accelerator_runs() {
    std::vector<uint8_t> aram(qilin::dsp::kAramSize);
    uint32_t seed = 20261202u;
    const auto rnd = [&seed] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    for (uint8_t& b : aram) b = static_cast<uint8_t>(rnd());
    static constexpr uint16_t kFormats[] = {0x00, 0x00, 0x00, 0x09, 0x0A, 0x19, 0x1A, 0x29, 0x2A, 0x04, 0x0E, 0x1E};
    int exceptions = 0, mismatches = 0;
    for (unsigned trial = 0; trial < 3000; ++trial) {
        auto one = std::make_unique<Core>(), run = std::make_unique<Core>();
        one->aram = run->aram = aram.data();
        const uint16_t format = kFormats[trial % std::size(kFormats)];
        const uint32_t start = rnd() & 0xFFFFF, end = start + 2 + rnd() % (trial & 1 ? 40 : 400);
        const uint32_t current = start + rnd() % (end - start);
        for (unsigned r = 0xA0; r < 0xB0; ++r) one->ifx[r] = static_cast<uint16_t>(rnd());
        one->ifx[0xD1] = format, one->ifx[0xDE] = static_cast<uint16_t>(rnd()), one->ifx[0xDF] = static_cast<uint16_t>(rnd());
        std::memcpy(run->ifx, one->ifx, sizeof one->ifx);
        for (Core* c : {one.get(), run.get()}) c->acc_start = start, c->acc_end = end, c->acc_current = current;
        const uint16_t ps = rnd() & 0x7F, y1 = static_cast<uint16_t>(rnd()), y2 = static_cast<uint16_t>(rnd());
        for (Core* c : {one.get(), run.get()}) c->ifx[0xDA] = ps, c->ifx[0xDB] = y1, c->ifx[0xDC] = y2;
        const bool restart = rnd() & 1;
        uint16_t a[600], b[600];
        unsigned n = 0;
        while (n < 600) {
            unsigned want = 1 + rnd() % 70;
            want = std::min(want, 600 - n);
            const unsigned got = run->accelerator_samples(b + n, want);
            for (unsigned k = 0; k < got; ++k) {
                a[n + k] = one->accelerator_sample();
                if (k + 1 < got && one->acc_sample_exception) ++mismatches;  // (an exception inside a run)
            }
            if (got != want && !run->acc_sample_exception) ++mismatches;
            if (one->acc_sample_exception != run->acc_sample_exception) ++mismatches;
            n += got;
            if (run->acc_sample_exception) {
                ++exceptions;
                one->acc_sample_exception = run->acc_sample_exception = false;
                if (restart) one->hw_write(0xFFDC, y2), run->hw_write(0xFFDC, y2);
            }
        }
        if (std::memcmp(a, b, sizeof a) != 0 || one->acc_current != run->acc_current || one->acc_samples_stopped != run->acc_samples_stopped ||
            one->aram_reads != run->aram_reads || std::memcmp(one->ifx, run->ifx, sizeof one->ifx) != 0)
            ++mismatches;
    }
    CHECK_EQ(mismatches, 0);
    CHECK(exceptions > 3000);
}

// ---- the lifted program ----

std::vector<uint8_t> g_mem(0x1000), g_aram(qilin::dsp::kAramSize);
int g_irqs = 0;

void program() {
    CHECK_EQ(qilin::dsp::g_program_count, 1);
    Core c;
    c.aram = g_aram.data();
    c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* {
        const uint32_t a = address & 0x0FFFFFFFu;
        if (a + bytes > g_mem.size()) std::printf("FAILED: a DMA outside the test's memory (%08X)\n", address), std::exit(1);
        return g_mem.data() + a;
    };
    c.irq = [](void*) { ++g_irqs; };
    c.boot(qilin::dsp::g_programs, 0);
    c.halted = false;

    constexpr unsigned n = 20;
    int16_t x[n];
    for (unsigned i = 0; i < n; ++i) x[i] = static_cast<int16_t>(i * 3301 - 31000 + (i % 3) * 700);
    constexpr uint32_t at = 0x100;
    for (unsigned i = 0; i < n; ++i) g_mem[at + 2 * i] = static_cast<uint8_t>(x[i] >> 8), g_mem[at + 2 * i + 1] = static_cast<uint8_t>(x[i]);

    auto take_mail = [&] {
        const uint32_t m = c.dsp_mail;
        c.dsp_mail &= 0x7FFFFFFFu;
        c.run();
        return m;
    };
    auto send = [&](uint32_t m) {
        c.cpu_mail = m | 0x80000000u;
        c.run();
    };

    c.run();
    CHECK(c.waiting && !c.halted);
    CHECK_EQ(g_irqs, 1);
    CHECK_EQ(c.dsp_mail, 0x88880001u);
    c.run();  // nothing has changed: it must still be waiting, at once
    CHECK(c.waiting);
    CHECK_EQ(take_mail(), 0x88880001u);
    send(n);
    CHECK_EQ(c.cpu_mail, n);  // taken
    send(0x80000000u | at);
    // It has done all its sums and waits for its second mail to be read.
    CHECK_EQ(g_irqs, 2);
    CHECK_EQ(take_mail(), 0x88880002u);
    CHECK(c.waiting);

    int16_t out[n] = {};
    for (unsigned i = 0; i + 2 < n; ++i) {
        const int64_t p = int64_t(0x4000) * x[i] + int64_t(0x2000) * x[i + 1] - int64_t(0x2000) * x[i + 2];
        out[i] = static_cast<int16_t>(p >> 16);
        CHECK_EQ(c.dram[0x200 + i], static_cast<uint16_t>(out[i]));
    }
    for (unsigned i = 0; i < 8; ++i) {
        const int64_t v = qilin::dsp::sx40((int64_t(x[i]) * 0x7FFF) << 3);
        const uint16_t expect = v != static_cast<int32_t>(v) ? (v > 0 ? 0x7FFF : 0x8000) : static_cast<uint16_t>(v >> 16);
        CHECK_EQ(c.dram[0x280 + i], expect);
    }
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ(c.dram[0x40 + i], 0x0A08 + i);
    CHECK_EQ(c.dram[0x44], 0);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK_EQ((g_aram[0x200 + 2 * i] << 8) | g_aram[0x201 + 2 * i], static_cast<uint16_t>(out[i]));
        CHECK_EQ((g_mem[at + 0x40 + 2 * i] << 8) | g_mem[at + 0x41 + 2 * i], static_cast<uint16_t>(out[i]));
    }
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ(c.dram[0x300 + i], static_cast<uint16_t>(out[2 + i]));
    CHECK_EQ(c.dram[0x310], static_cast<uint16_t>(out[0] >= out[1] ? out[0] : out[1]));
    CHECK_EQ(c.dram[0x311], 0xF842);
    CHECK_EQ(c.dram[0x312], 0x1124);
    CHECK_EQ(c.dram[0x313], 0xFFF8);
    CHECK_EQ(c.dram[0x314], 0x4211);
    CHECK_EQ(c.dram[0x315], 0x0FFF);

    // An interrupt with an even mail: answered, and it waits again. Then an odd one: answered, halt.
    c.cpu_mail = 0x80000004u;
    c.ext_int = true;
    c.run();
    CHECK_EQ(g_irqs, 3);
    CHECK_EQ(take_mail(), 0x88880E0Eu);
    CHECK(c.waiting && !c.halted && !c.ext_int);
    c.cpu_mail = 0x80000007u;
    c.ext_int = true;
    c.run();
    CHECK_EQ(take_mail(), 0x88880D0Du);
    CHECK(c.halted);
    CHECK_EQ(c.sp[0], 0);
    CHECK_EQ(c.sp[1], 0);
}

void register_moves() {
    Core c;
    c.boot(qilin::dsp::g_programs, 0x011Bu);
    c.halted = false;
    c.run();
    CHECK(c.halted);
    CHECK_EQ(c.r.ar0, 0x1234);
    CHECK_EQ(c.r.ar1, 0x5678);
    CHECK_EQ(c.sp[0], 0);
    CHECK_EQ(c.sp[1], 0);
    CHECK_EQ(c.sp[2], 0);
    CHECK_EQ(c.r.ar2, 0xFF);
    CHECK_EQ(c.r.ar3, 3);
    CHECK_EQ(c.r.product(), 0x17654);
    c.r.clear_product();
    CHECK_EQ(c.r.product(), 0);
    CHECK_EQ(c.r.product_word(1), 0xFFF0);
    CHECK_EQ(c.r.product_word(3), 0x0010);
    c.r.set_product(-1);
    CHECK_EQ(c.r.product(), -1);
    CHECK_EQ(c.r.product_word(3), 0);
}

void rom_mixer() {
    using namespace qilin::dsp;
    Core c;
    c.r.ar0 = 0x100;
    c.r.ar1 = 0x200;
    c.r.ar2 = 0x300;
    c.r.ar3 = 0x300;
    c.r.sr = kAM;
    c.dram[0x200] = 0x4000;
    for (unsigned i = 0; i < 32; ++i) {
        c.dram[0x100 + i] = 100;
        c.dram[0x301 + i * 2] = 7;
    }
    c.push(0, 0x0040);
    CHECK(c.run_rom_mixer(0x81F9));
    CHECK_EQ(c.pc, 0x0040);
    CHECK_EQ(c.r.axl0, 25);
    for (unsigned i = 0; i < 32; ++i) CHECK_EQ(c.dram[0x301 + i * 2], 32);

    // The ramp updates the starting gain and uses its own work area.
    c.r.ar0 = 0x100;
    c.r.ar1 = 0x200;
    c.r.ar2 = 0x300;
    c.r.ar3 = 0x400;
    c.dram[0x200] = 0;
    c.dram[0x201] = 8;
    for (unsigned i = 0; i < 32; ++i) c.dram[0x100 + i] = 0x4000;
    c.push(0, 0x0041);
    CHECK(c.run_rom_mixer(0x845D));
    CHECK_EQ(c.pc, 0x0041);
    CHECK_EQ(c.r.axl0, 62);
    CHECK_EQ(c.dram[0x200], 256);
    CHECK_EQ(c.r.ar3, 0x400);
    for (unsigned i = 0; i < 32; ++i) CHECK_EQ(c.dram[0x301 + i * 2], 32 + i * 2);

    for (const bool ramp : {false, true}) {
        Core pair;
        pair.r.ar0 = 0x100;
        pair.r.ix0 = 0x180;
        pair.r.ar1 = 0x200;
        pair.r.ar2 = 0x300;
        pair.r.ar3 = ramp ? 0x500 : 0x300;
        pair.r.ix1 = 0x400;
        pair.r.sr = kAM;
        pair.dram[0x200] = 256;
        pair.dram[0x201] = 4;
        pair.dram[0x202] = 512;
        pair.dram[0x203] = 8;
        for (unsigned i = 0; i < 32; ++i) {
            pair.dram[0x100 + i] = 16384;
            pair.dram[0x180 + i] = uint16_t(-8192);
        }
        pair.push(0, 0x0042);
        CHECK(pair.run_rom_mixer(ramp ? 0x8282 : 0x80E7));
        CHECK_EQ(pair.pc, 0x0042);
        CHECK_EQ(pair.r.axl0, ramp ? 95 : 64);
        CHECK_EQ(pair.r.axh1, uint16_t(ramp ? -95 : -64));
        for (unsigned i = 0; i < 32; ++i) {
            const auto gain = uint16_t(64 + (ramp ? i : 0));
            CHECK_EQ(pair.dram[0x301 + i * 2], gain);
            CHECK_EQ(pair.dram[0x401 + i * 2], uint16_t(-gain));
        }
    }
}

// The ROM's mixers as the AX microcodes call them: SU and SXM set, AM clear. By hand: a sample s at
// volume v adds s * v * 2 / 65536, rounded down, to a bus value; the volume has no sign.
void rom_mixer_as_called() {
    using namespace qilin::dsp;
    const auto fresh = [] {
        auto c = std::make_unique<Core>();
        c->r.sr = kSU | kSXM;
        c->r.ar0 = 0x100, c->r.ix0 = 0x180, c->r.ar1 = 0x200;
        c->r.ar2 = c->r.ar3 = 0x300, c->r.ix1 = 0x400;
        c->push(0, 0x0040);
        return c;
    };
    const auto bus = [](const Core& c, unsigned at, unsigned i) { return (uint32_t{c.dram[at + 2 * i]} << 16) | c.dram[at + 2 * i + 1]; };
    const auto set_bus = [](Core& c, unsigned at, unsigned i, uint32_t v) {
        c.dram[at + 2 * i] = static_cast<uint16_t>(v >> 16), c.dram[at + 2 * i + 1] = static_cast<uint16_t>(v);
    };

    // Not a mixer: nothing happens.
    auto c = fresh();
    CHECK(!c->run_rom_mixer(0x8000) && !c->run_rom_mixer(0x80B5) && c->sp[0] == 1 && c->pc == 0);

    // Volume 0xC000 is one and a half. 1000 gives 1500; -1 gives -1.5, down to -2.
    c->dram[0x200] = 0xC000, c->dram[0x201] = 0x1234;  // (a fixed volume's step is not used)
    c->dram[0x100] = 1000, set_bus(*c, 0x300, 0, 7);
    c->dram[0x101] = 0xFFFF;
    c->dram[0x102] = 0xFFFF, set_bus(*c, 0x300, 2, 0x00010001);
    c->dram[0x103] = 2, set_bus(*c, 0x300, 3, 0x0000FFFF);  // + 3: a carry into the high word
    c->dram[0x104] = 1000, set_bus(*c, 0x300, 4, 0xFFFFFC18);  // -1000
    c->dram[0x11F] = 0xFFFF;
    CHECK(c->run_rom_mixer(0x81F9));
    CHECK_EQ(c->pc, 0x0040);
    CHECK_EQ(c->sp[0], 0);
    CHECK_EQ(bus(*c, 0x300, 0), 1507);
    CHECK_EQ(bus(*c, 0x300, 1), 0xFFFFFFFE);
    CHECK_EQ(bus(*c, 0x300, 2), 0x0000FFFF);
    CHECK_EQ(bus(*c, 0x300, 3), 0x00010002);
    CHECK_EQ(bus(*c, 0x300, 4), 500);
    CHECK_EQ(bus(*c, 0x300, 5), 0);
    CHECK_EQ(c->r.axl0, 0xFFFE);
    CHECK_EQ(c->dram[0x200], 0xC000);

    // The loudest: 32767 * 65535 * 2 is 65533 and a bit, -32768 * 65535 * 2 is -65535. Past 32 bits,
    // the click remover's words are the largest there are.
    c = fresh();
    c->dram[0x200] = c->dram[0x202] = 0xFFFF;
    for (unsigned i = 0; i < 32; ++i) c->dram[0x100 + i] = 0x7FFF, c->dram[0x180 + i] = 0x8000;
    CHECK(c->run_rom_mixer(0x80E7));
    for (const unsigned i : {0u, 31u}) {
        CHECK_EQ(bus(*c, 0x300, i), 65533);
        CHECK_EQ(bus(*c, 0x400, i), 0xFFFF0001);
    }
    CHECK_EQ(c->r.axl0, 0x7FFF);
    CHECK_EQ(c->r.axh1, 0x8000);

    // The accumulator keeps 24 bits of a bus: the largest and one more is the smallest. Volume 0x8000 is one.
    c = fresh();
    c->dram[0x200] = 0x8000, c->dram[0x100] = 1, set_bus(*c, 0x300, 0, 0x007FFFFF);
    CHECK(c->run_rom_mixer(0x81F9));
    CHECK_EQ(bus(*c, 0x300, 0), 0xFF800000);

    // Two ramps: 256 at 0x8000 + 0x100 i gives 256 + 2 i; 0x4000 gives half the volume, which starts
    // at 0xFFF0 and goes round to 0 on the second sample.
    c = fresh();
    c->r.ar3 = 0x500;
    c->dram[0x200] = 0x8000, c->dram[0x201] = 0x100, c->dram[0x202] = 0xFFF0, c->dram[0x203] = 0x10;
    for (unsigned i = 0; i < 32; ++i) c->dram[0x100 + i] = 256, c->dram[0x180 + i] = 0x4000;
    CHECK(c->run_rom_mixer(0x8282));
    for (unsigned i = 0; i < 32; ++i) {
        CHECK_EQ(bus(*c, 0x300, i), 256 + 2 * i);
        CHECK_EQ(bus(*c, 0x400, i), i == 0 ? 0x7FF8 : 8 * (i - 1));
        CHECK_EQ(c->dram[0x500 + i], i == 0 ? 0xFFF0 : 16 * (i - 1));  // the work area: the last ramp's volumes
    }
    CHECK_EQ(c->r.axl0, 318);
    CHECK_EQ(c->r.axh1, 240);
    CHECK(c->dram[0x200] == 0xA000 && c->dram[0x201] == 0x100 && c->dram[0x202] == 0x01F0 && c->dram[0x203] == 0x10);
    CHECK(c->r.ix0 == 0x180 && c->r.ar3 == 0x500);  // (a caller uses ix0 again as it is)

    // A wrap register goes for the steps: the samples a ring of 32 words, begun in its middle.
    c = fresh();
    c->r.ar0 = 0x110, c->r.wr0 = 31;
    c->dram[0x200] = 0x8000;
    for (unsigned i = 0; i < 32; ++i) c->dram[0x100 + i] = static_cast<uint16_t>(i);
    CHECK(c->run_rom_mixer(0x81F9));
    for (unsigned i = 0; i < 32; ++i) CHECK_EQ(bus(*c, 0x300, i), (16 + i) % 32);
}

void sample_loop() {
    Core c;
    c.aram = g_aram.data();
    c.boot(qilin::dsp::g_programs, 0x012d);
    c.halted = false;
    c.hw_write(0xFFD1, 0x1A);
    c.hw_write(0xFFDE, 1);
    c.acc_start = 0x20;
    c.acc_end = c.acc_current = 0x22;
    g_aram[0x40] = 0x80;
    g_aram[0x41] = 0x00;
    g_aram[0x42] = 0x23;
    g_aram[0x43] = 0x45;
    g_aram[0x44] = 0x12;
    g_aram[0x45] = 0x34;
    c.run();
    CHECK(c.halted && !c.acc_sample_exception);
    CHECK_EQ(c.dram[0x60], 0x2345);
    CHECK_EQ(c.dram[0x61], 1);
    CHECK_EQ(c.acc_current, 0x22);
    CHECK(c.sp[0] == 0 && c.sp[1] == 0 && c.sp[2] == 0 && c.sp[3] == 0);
}

// ---- the native AX microcode ----

std::vector<uint8_t> g_ax_mem(0x10000);
void put16(uint32_t a, uint16_t v) { g_ax_mem[a] = static_cast<uint8_t>(v >> 8), g_ax_mem[a + 1] = static_cast<uint8_t>(v); }
uint16_t get16(uint32_t a) { return static_cast<uint16_t>((g_ax_mem[a] << 8) | g_ax_mem[a + 1]); }

void ax_native() {
    Core c;
    c.aram = g_aram.data();
    c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* {
        const uint32_t a = address & 0x0FFFFFFFu;
        if (a + bytes > g_ax_mem.size()) std::printf("FAILED: a DMA outside the test's memory (%08X)\n", address), std::exit(1);
        return g_ax_mem.data() + a;
    };
    g_irqs = 0;
    c.irq = [](void*) { ++g_irqs; };
    // The microcode's tables in instruction memory, as far as this frame reads them: the
    // resampler for type 2 (none), the main mixer for L and R, no aux mixers.
    c.iram[0x0D0F + 2] = 0x0802;
    c.iram[0x0D12] = 0x1000;
    c.iram[0x0C9F + 3] = 0x087C;
    c.iram[0x0CAF] = c.iram[0x0CCF] = 0x0863;
    c.boot(&qilin::dsp::kAxNative, 0x0010);
    c.halted = false;
    c.run();
    CHECK(c.waiting);
    CHECK_EQ(c.dsp_mail, 0xDCD10000u);
    CHECK_EQ(g_irqs, 1);
    c.dsp_mail &= 0x7FFFFFFFu;
    c.run();

    // A voice: 160 samples of 16-bit PCM from ARAM, no resampling, envelope one half, L at
    // full volume and R at half.
    constexpr uint32_t list = 0x1000, pb = 0x2000, setup = 0x3000, updates = 0x3100, out_s = 0x4000, out_lr = 0x5000;
    constexpr uint32_t sample_at = 0x100;  // (in samples)
    for (unsigned i = 0; i < 170; ++i) {
        const auto v = static_cast<uint16_t>(static_cast<int16_t>((int(i) * 389) % 8000 - 4000) * 4);
        g_aram[2 * (sample_at + i)] = static_cast<uint8_t>(v >> 8), g_aram[2 * (sample_at + i) + 1] = static_cast<uint8_t>(v);
    }
    const uint16_t words[] = {0, setup >> 16, setup & 0xFFFF, 2, pb >> 16, pb & 0xFFFF, 3, 14, out_s >> 16, out_s & 0xFFFF, out_lr >> 16, out_lr & 0xFFFF, 15};
    for (unsigned i = 0; i < std::size(words); ++i) put16(list + 2 * i, words[i]);
    const auto pb_word = [&](unsigned w, uint16_t v) { put16(pb + 2 * w, v); };
    pb_word(2, pb >> 16), pb_word(3, pb & 0xFFFF);
    pb_word(4, 2);       // no resampling
    pb_word(6, 3);       // main L and R
    pb_word(7, 1);       // running
    pb_word(9, 0x8000);  // L
    pb_word(11, 0x4000);  // R
    pb_word(0x27, updates >> 16), pb_word(0x28, updates & 0xFFFF);
    pb_word(0x32, 0x4000);  // the envelope
    pb_word(0x38, 0x000A);  // 16-bit PCM
    pb_word(0x39, 0), pb_word(0x3A, sample_at);
    pb_word(0x3B, 0), pb_word(0x3C, sample_at + 1000);
    pb_word(0x3D, 0), pb_word(0x3E, sample_at);
    pb_word(0x4F, 0x0800);  // the PCM gain: one

    c.cpu_mail = 0x80000000u | 0xBABE0000u | 0x40;
    c.run();
    CHECK_EQ(c.cpu_mail, 0xBABE0040u & 0x7FFFFFFFu);  // taken
    c.cpu_mail = 0x80000000u | list;
    c.run();
    CHECK(c.waiting);
    CHECK_EQ(c.dsp_mail, 0xDCD10002u);
    CHECK_EQ(g_irqs, 2);
    for (unsigned i = 0; i < 160; ++i) {
        const auto s = static_cast<int16_t>((g_aram[2 * (sample_at + i)] << 8) | g_aram[2 * (sample_at + i) + 1]);
        const int y = s / 2;  // (s is a multiple of 4: every step exact)
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i + 2)), y);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i)), y / 2);
        CHECK_EQ(get16(out_s + 4 * i), 0);
    }
    CHECK_EQ(get16(pb + 2 * 0x3E), sample_at + 160);  // the current address, written back
    CHECK_EQ(get16(pb + 2 * 7), 1);
    c.dsp_mail &= 0x7FFFFFFFu;
    c.cpu_mail = 0x80000000u | 0xCDD10003u;  // resume, quietly
    c.run();
    CHECK(c.waiting && c.pc == 0x004A && c.sp[0] == 0);
    CHECK_EQ(g_irqs, 2);
}

// The same voice reaching its end address inside the frame (the accelerator's exception,
// handler 0EB6): with the loop flag it goes on from the loop address, as often as it comes
// round; without, it stops there (its state 0 written back) and gives silence from then on.
void ax_loop_and_end(bool loop) {
    std::fill(g_ax_mem.begin(), g_ax_mem.end(), uint8_t{0});
    Core c;
    c.aram = g_aram.data();
    c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* {
        const uint32_t a = address & 0x0FFFFFFFu;
        if (a + bytes > g_ax_mem.size()) std::printf("FAILED: a DMA outside the test's memory (%08X)\n", address), std::exit(1);
        return g_ax_mem.data() + a;
    };
    g_irqs = 0;
    c.irq = [](void*) { ++g_irqs; };
    c.iram[0x0D0F + 2] = 0x0802;
    c.iram[0x0D12] = 0x1000;
    c.iram[0x0C9F + 3] = 0x087C;
    c.iram[0x0CAF] = c.iram[0x0CCF] = 0x0863;
    c.boot(&qilin::dsp::kAxNative, 0x0010);
    c.halted = false;
    c.run();
    c.dsp_mail &= 0x7FFFFFFFu;
    c.run();

    constexpr uint32_t list = 0x1000, pb = 0x2000, setup = 0x3000, updates = 0x3100, out_s = 0x4000, out_lr = 0x5000;
    constexpr uint32_t sample_at = 0x400, loop_at = sample_at + 7, end_at = sample_at + 45;  // (in samples)
    for (unsigned i = 0; i < 64; ++i) {
        const auto v = static_cast<uint16_t>(static_cast<int16_t>((int(i) * 977) % 8000 - 4000) * 4);
        g_aram[2 * (sample_at + i)] = static_cast<uint8_t>(v >> 8), g_aram[2 * (sample_at + i) + 1] = static_cast<uint8_t>(v);
    }
    const uint16_t words[] = {0, setup >> 16, setup & 0xFFFF, 2, pb >> 16, pb & 0xFFFF, 3, 14, out_s >> 16, out_s & 0xFFFF, out_lr >> 16, out_lr & 0xFFFF, 15};
    for (unsigned i = 0; i < std::size(words); ++i) put16(list + 2 * i, words[i]);
    const auto pb_word = [&](unsigned w, uint16_t v) { put16(pb + 2 * w, v); };
    pb_word(2, pb >> 16), pb_word(3, pb & 0xFFFF);
    pb_word(4, 2);
    pb_word(6, 3);
    pb_word(7, 1);
    pb_word(9, 0x8000);
    pb_word(11, 0x4000);
    pb_word(0x27, updates >> 16), pb_word(0x28, updates & 0xFFFF);
    pb_word(0x32, 0x4000);
    pb_word(0x37, loop ? 1 : 0);  // the loop flag
    pb_word(0x38, 0x000A);
    pb_word(0x39, 0), pb_word(0x3A, loop_at);
    pb_word(0x3B, 0), pb_word(0x3C, end_at);
    pb_word(0x3D, 0), pb_word(0x3E, sample_at);
    pb_word(0x4F, 0x0800);

    c.cpu_mail = 0x80000000u | 0xBABE0000u | 0x40;
    c.run();
    c.cpu_mail = 0x80000000u | list;
    c.run();
    CHECK(c.waiting);
    CHECK_EQ(c.dsp_mail, 0xDCD10002u);
    // Sample i of the frame comes from: the start to the end, then the loop to the end again and
    // again; without the loop, nothing after the end.
    unsigned at = sample_at, stopped_at = 160;
    for (unsigned i = 0; i < 160; ++i) {
        int y = 0;
        if (i < stopped_at) {
            const auto s = static_cast<int16_t>((g_aram[2 * at] << 8) | g_aram[2 * at + 1]);
            y = s / 2;
            if (at == end_at) {
                if (loop) at = loop_at;
                else stopped_at = i + 1;
            } else {
                ++at;
            }
        }
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i + 2)), y);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i)), y / 2);
    }
    CHECK_EQ(get16(pb + 2 * 7), loop ? 1 : 0);  // the state written back: stopped without the loop
    if (loop) CHECK_EQ(get16(pb + 2 * 0x3E), at);  // where the next frame goes on
}

// The AX core set up as the frame tests use it: the microcode's tables in instruction memory as
// far as these frames read them (resampler `type`, the main mixer for L and R, no aux mixers),
// booted and past its first mail; main memory is g_ax_mem.
void ax_core(Core& c, unsigned type, uint16_t resampler) {
    std::fill(g_ax_mem.begin(), g_ax_mem.end(), uint8_t{0});
    c.aram = g_aram.data();
    c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* {
        const uint32_t a = address & 0x0FFFFFFFu;
        if (a + bytes > g_ax_mem.size()) std::printf("FAILED: a DMA outside the test's memory (%08X)\n", address), std::exit(1);
        return g_ax_mem.data() + a;
    };
    g_irqs = 0;
    c.irq = [](void*) { ++g_irqs; };
    c.iram[0x0D0F + type] = resampler;
    for (unsigned k = 0; k < 3; ++k) c.iram[0x0D12 + k] = static_cast<uint16_t>(qilin::dsp::kRomPolyphase + qilin::dsp::kRomPolyphaseStride * k);
    c.iram[0x0C9F + 3] = 0x087C;
    c.iram[0x0CAF] = c.iram[0x0CCF] = 0x0863;
    c.boot(&qilin::dsp::kAxNative, 0x0010);
    c.halted = false;
    c.run();
    c.dsp_mail &= 0x7FFFFFFFu;
    c.run();
}
void ax_frame(Core& c, uint32_t list) {
    c.cpu_mail = 0x80000000u | 0xBABE0000u | 0x40;
    c.run();
    c.cpu_mail = 0x80000000u | list;
    c.run();
    CHECK(c.waiting);
    CHECK_EQ(c.dsp_mail, 0xDCD10002u);
}
int64_t sat_high(int64_t v) { return v > 0x7FFFFFFFll ? 0x7FFF : v < -0x80000000ll ? -0x8000 : v >> 16; }

// The coefficient ROM's stand-in (dsp_core.hpp): the polyphase filters' places each sum to one
// (a steady level passes as it is) but where one tap alone is the largest Q15 has; the full band's
// place 0 is the sample itself; the surround's filter is odd about its centre, and turns a tone a
// quarter period with 3 dB less, from 1 kHz to the top of the band.
void rom_tables() {
    using namespace qilin::dsp;
    const uint16_t* rom = qilin::dsp::coefficient_rom();
    const auto at = [&](unsigned a) { return int(static_cast<int16_t>(rom[a - kCoefRomAt])); };
    int bad = 0;
    for (unsigned t = 0; t < 3; ++t)
        for (unsigned p = 0; p < 128; ++p) {
            int sum = 0, largest = 0;
            for (unsigned k = 0; k < 4; ++k) sum += at(kRomPolyphase + kRomPolyphaseStride * t + 4 * p + k), largest = std::max(largest, at(kRomPolyphase + kRomPolyphaseStride * t + 4 * p + k));
            if (sum != 32768 && !(sum == 32767 && largest == 32767)) ++bad;
        }
    CHECK_EQ(bad, 0);
    const unsigned full = kRomPolyphase + 2 * kRomPolyphaseStride;
    CHECK(at(full) == 0 && at(full + 1) == 32767 && at(full + 2) == 0 && at(full + 3) == 0);
    for (unsigned k = 0; k < kRomSurroundTaps; ++k) CHECK_EQ(at(kRomSurround + k), -at(kRomSurround + kRomSurroundTaps - 1 - k));
    for (const double hz : {1000.0, 4000.0, 12000.0, 15000.0}) {
        // The response at hz (of 32 kHz), its delay of 63.5 samples taken out: -j times 0.707.
        const double w = 2.0 * 3.14159265358979323846 * hz / 32000.0;
        double re = 0, im = 0;
        for (unsigned k = 0; k < kRomSurroundTaps; ++k) {
            const double c = at(kRomSurround + k) / 32768.0, phase = w * (double(k) - 63.5);
            re += c * std::cos(phase), im -= c * std::sin(phase);
        }
        CHECK(std::fabs(re) < 0.02 && std::fabs(im + 0.7071) < 0.02);
    }
    CHECK_EQ(at(0x1600), 0);  // (the rest reads as 0)
}

// A voice on the polyphase converter (type 0), which both programs run with the ROM's stand-in:
// every output as the microcode makes it (the four samples from each place times the taps for its
// fraction, products doubled, the high word saturated), across the frame's five milliseconds, with
// the last four samples and the fraction carried in the parameter block; the places kept beside
// the taps' addresses. At a ratio of one the full band's filter passes each sample within a step,
// two places late; a steady level passes as it is.
void ax_polyphase(unsigned coef, uint32_t ratio) {
    Core c;
    ax_core(c, 0, 0x06A3);
    constexpr uint32_t list = 0x1000, pb = 0x2000, setup = 0x3000, updates = 0x3100, out_s = 0x4000, out_lr = 0x5000;
    constexpr uint32_t sample_at = 0x800;
    const auto sample = [&](unsigned i) {
        return coef != 0 ? static_cast<int16_t>(((int(i) * 389) % 8000 - 4000) * 4) : int16_t{12000};
    };
    for (unsigned i = 0; i < 400; ++i) {
        const auto v = static_cast<uint16_t>(sample(i));
        g_aram[2 * (sample_at + i)] = static_cast<uint8_t>(v >> 8), g_aram[2 * (sample_at + i) + 1] = static_cast<uint8_t>(v);
    }
    const uint16_t words[] = {0, setup >> 16, setup & 0xFFFF, 2, pb >> 16, pb & 0xFFFF, 3, 14, out_s >> 16, out_s & 0xFFFF, out_lr >> 16, out_lr & 0xFFFF, 15};
    for (unsigned i = 0; i < std::size(words); ++i) put16(list + 2 * i, words[i]);
    const auto pb_word = [&](unsigned w, uint16_t v) { put16(pb + 2 * w, v); };
    pb_word(2, pb >> 16), pb_word(3, pb & 0xFFFF);
    pb_word(4, 0);  // the polyphase converter
    pb_word(5, static_cast<uint16_t>(coef));
    pb_word(6, 3);
    pb_word(7, 1);
    pb_word(9, 0x8000);
    pb_word(11, 0x4000);
    pb_word(0x27, updates >> 16), pb_word(0x28, updates & 0xFFFF);
    pb_word(0x32, 0x4000);
    pb_word(0x38, 0x000A);
    pb_word(0x39, 0), pb_word(0x3A, sample_at);
    pb_word(0x3B, 0), pb_word(0x3C, sample_at + 1000);
    pb_word(0x3D, 0), pb_word(0x3E, sample_at);
    pb_word(0x4F, 0x0800);
    pb_word(0x53, static_cast<uint16_t>(ratio >> 16)), pb_word(0x54, static_cast<uint16_t>(ratio));
    ax_frame(c, list);

    // The reference: the stream with the four (silent) samples of history before it, its place
    // stepped by the ratio from 0.
    const uint16_t* rom = qilin::dsp::coefficient_rom();
    const auto stream = [&](uint64_t i) { return i < 4 ? int64_t{0} : int64_t{sample(static_cast<unsigned>(i - 4))}; };
    uint64_t place = 0;
    for (unsigned i = 0; i < 160; ++i) {
        place += ratio;
        const uint64_t where = place >> 16;
        const unsigned taps = qilin::dsp::kRomPolyphase + qilin::dsp::kRomPolyphaseStride * coef + ((place & 0xFFFF) >> 9) * 4 - qilin::dsp::kCoefRomAt;
        int64_t sum = 0;
        for (unsigned k = 0; k < 4; ++k) sum += 2 * stream(where + k) * static_cast<int16_t>(rom[taps + k]);
        const int64_t y = sat_high(sum), e = y >> 1;  // (the envelope's half)
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i + 2)), e);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i)), e >> 1);
        if (ratio == 0x10000 && coef == 2) CHECK(std::abs(y - (i < 2 ? 0 : sample(i - 2))) <= 1);
        if (coef == 0 && i >= 8) CHECK_EQ(y, 12000);
    }
    const uint64_t read = place >> 16;  // the samples the frame took
    CHECK_EQ(get16(pb + 2 * 0x3E), sample_at + read);
    CHECK_EQ(static_cast<int16_t>(get16(pb + 2 * 0x59)), stream(read + 3));
    CHECK_EQ(static_cast<int16_t>(get16(pb + 2 * 0x56)), stream(read));
    CHECK_EQ(get16(pb + 2 * 0x55), place & 0xFFFF);  // the fraction
    // The last millisecond's places: the sample's address, then its taps' (in the coefficient ROM).
    CHECK_EQ(c.dram[0x0D80 + 2 * 31 + 1], qilin::dsp::kRomPolyphase + qilin::dsp::kRomPolyphaseStride * coef + ((place & 0xFFFF) >> 9) * 4);
    CHECK_EQ(c.polyphase_ms, 5);
}

// AX's command 8, the Dolby Surround encoder: the surround bus from main memory through the ROM's
// 128 taps (its last 128 inputs a ring kept in main memory between frames), onto left as it comes
// and right negated, the surround bus left silent; the ring written back.
void ax_surround() {
    Core c;
    ax_core(c, 2, 0x0802);
    constexpr uint32_t list = 0x1000, history = 0x2000, surround = 0x2400, setup = 0x3000, out_s = 0x4000, out_lr = 0x5000;
    int16_t ring[128];
    for (unsigned k = 0; k < 128; ++k) ring[k] = static_cast<int16_t>((int(k) * 1237) % 20000 - 10000), put16(history + 2 * k, static_cast<uint16_t>(ring[k]));
    int32_t s[160];
    for (unsigned i = 0; i < 160; ++i) {
        s[i] = i == 40 ? 40000 : i == 41 ? -50000 : (int(i) * 2911) % 30000 - 15000;  // (two past 16 bits: saturated into the filter)
        put16(surround + 4 * i, static_cast<uint16_t>(uint32_t(s[i]) >> 16)), put16(surround + 4 * i + 2, static_cast<uint16_t>(s[i]));
    }
    const uint16_t words[] = {0, setup >> 16, setup & 0xFFFF, 8, history >> 16, history & 0xFFFF, surround >> 16, surround & 0xFFFF,
                              14, out_s >> 16, out_s & 0xFFFF, out_lr >> 16, out_lr & 0xFFFF, 15};
    for (unsigned i = 0; i < std::size(words); ++i) put16(list + 2 * i, words[i]);
    ax_frame(c, list);
    const uint16_t* rom = qilin::dsp::coefficient_rom();
    unsigned at = 0;
    for (unsigned i = 0; i < 160; ++i) {
        ring[at] = static_cast<int16_t>(std::clamp(s[i], -32768, 32767));
        int64_t sum = 0;
        for (unsigned k = 0; k < 128; ++k) sum += 2 * int64_t{ring[(at + k) % 128]} * static_cast<int16_t>(rom[qilin::dsp::kRomSurround - qilin::dsp::kCoefRomAt + k]);
        const int64_t y = sat_high(sum);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i + 2)), y);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i)), std::min<int64_t>(-y, 32767));
        CHECK_EQ(get16(out_s + 4 * i), 0);
        CHECK_EQ(get16(out_s + 4 * i + 2), 0);
        at = (at + 127) % 128;
    }
    for (unsigned k = 0; k < 128; ++k) CHECK_EQ(static_cast<int16_t>(get16(history + 2 * k)), ring[k]);
    CHECK_EQ(c.dram[0x0E1B], 0x0E80 + at);
}

// 8-bit PCM from ARAM is signed: a byte of 0x80 is -128 (it read as 128), one at a time and in runs.
void pcm8() {
    std::vector<uint8_t> aram(qilin::dsp::kAramSize);
    aram[0x100] = 0x80, aram[0x101] = 0xFF, aram[0x102] = 0x7F, aram[0x103] = 0x01;
    for (const bool runs : {false, true}) {
        Core c;
        c.aram = aram.data();
        c.hw_write(0xFFD1, 0x09);  // PCM8, the gain over 2048
        c.hw_write(0xFFDE, 0x0800);
        c.acc_start = 0x100, c.acc_end = 0x200, c.acc_current = 0x100;
        uint16_t got[4];
        if (runs) CHECK_EQ(c.accelerator_samples(got, 4), 4);
        else for (uint16_t& g : got) g = c.hw_read(0xFFDD);
        CHECK_EQ(static_cast<int16_t>(got[0]), -128);
        CHECK_EQ(static_cast<int16_t>(got[1]), -1);
        CHECK_EQ(static_cast<int16_t>(got[2]), 127);
        CHECK_EQ(static_cast<int16_t>(got[3]), 1);
    }
}

}  // namespace

int main() {
    arithmetic();
    rounding();
    address_rings();
    accelerator_by_hand();
    program();
    register_moves();
    sample_loop();
    accelerator_runs();
    rom_mixer();
    rom_mixer_as_called();
    ax_native();
    ax_loop_and_end(true);
    ax_loop_and_end(false);
    rom_tables();
    ax_polyphase(2, 0x10000);
    ax_polyphase(0, 0x10000);
    ax_polyphase(1, 0x0000B000);   // slower than the output (a voice pitched down)
    ax_polyphase(2, 0x00017AE1);   // faster, with a fraction that wanders over every place
    ax_surround();
    pcm8();
    if (g_failed) {
        std::printf("%d checks failed\n", g_failed);
        return 1;
    }
    std::printf("the DSP core, the lifted test program and the native AX microcode: all passed\n");
    return 0;
}
