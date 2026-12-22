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
//    reaches its end inside the frame, looping and not. (Its
//    exactness against the lifted microcode is billyhatcher_dsp_bench's
//    --compare, which needs the game.)
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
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
    CHECK_EQ(c.r.axh1, 0x340);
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

// A voice on the polyphase converter (type 0), which the microcode can't run here (its filters are
// in the DSP's ROM) and the native one does with its own: at a ratio of one the "16 kHz" filter
// passes each sample as it is, two places late (the history before it kept in the parameter
// block); the "8 kHz" one passes a steady level as it is (each place's taps sum to one); the last
// four samples and the position go back to the parameter block.
void ax_polyphase(unsigned coef) {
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
    c.iram[0x0D0F + 0] = 0x06A3;  // type 0: the polyphase converter
    c.iram[0x0D12 + coef] = static_cast<uint16_t>(0x1000 + 0x200 * coef);
    c.iram[0x0C9F + 3] = 0x087C;
    c.iram[0x0CAF] = c.iram[0x0CCF] = 0x0863;
    c.boot(&qilin::dsp::kAxNative, 0x0010);
    c.halted = false;
    c.run();
    c.dsp_mail &= 0x7FFFFFFFu;
    c.run();

    constexpr uint32_t list = 0x1000, pb = 0x2000, setup = 0x3000, updates = 0x3100, out_s = 0x4000, out_lr = 0x5000;
    constexpr uint32_t sample_at = 0x800;
    const auto sample = [&](unsigned i) {
        return coef == 2 ? static_cast<int16_t>(((int(i) * 389) % 8000 - 4000) * 4) : int16_t{12000};
    };
    for (unsigned i = 0; i < 170; ++i) {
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
    pb_word(0x53, 1), pb_word(0x54, 0);  // a ratio of one

    c.cpu_mail = 0x80000000u | 0xBABE0000u | 0x40;
    c.run();
    c.cpu_mail = 0x80000000u | list;
    c.run();
    CHECK(c.waiting);
    CHECK_EQ(c.dsp_mail, 0xDCD10002u);
    for (unsigned i = coef == 2 ? 0 : 3; i < 160; ++i) {
        const int y = (i < 2 ? 0 : sample(i - 2)) / 2;
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i + 2)), y);
        CHECK_EQ(static_cast<int16_t>(get16(out_lr + 4 * i)), y / 2);
    }
    CHECK_EQ(get16(pb + 2 * 0x3E), sample_at + 160);
    CHECK_EQ(static_cast<int16_t>(get16(pb + 2 * 0x59)), sample(159));
    CHECK_EQ(static_cast<int16_t>(get16(pb + 2 * 0x56)), sample(156));
    CHECK_EQ(get16(pb + 2 * 0x55), 0);  // the fraction
    CHECK_EQ(c.polyphase_ms, 5);  // (BILLY_AX=check gives the game such a run of the native microcode)
}

}  // namespace

int main() {
    arithmetic();
    program();
    register_moves();
    sample_loop();
    accelerator_runs();
    rom_mixer();
    ax_native();
    ax_loop_and_end(true);
    ax_loop_and_end(false);
    ax_polyphase(2);
    ax_polyphase(0);
    if (g_failed) {
        std::printf("%d checks failed\n", g_failed);
        return 1;
    }
    std::printf("the DSP core, the lifted test program and the native AX microcode: all passed\n");
    return 0;
}
