// The AX microcode E2136399 natively (dsp_ax.hpp).
//
// The frame. The CPU mails 0xBABE0000 | the command list's length in bytes, then the list's
// address; the microcode copies the list to 0x0C00 and runs its commands, then mails DCD10002
// with the interrupt and waits for the CPU's answer (CDD1000n: 0 resume with DCD10001, 1 switch
// task, 2 reset into the ROM, 3 resume quietly). A frame is 5 ms: 160 samples at 32 kHz.
//
// Data memory (words; a mix sample is 32 bits, high word first):
//   0000/0140/0280 main L/R/S, 0400/0540/0680 aux A L/R/S, 07C0/0900/0A40 aux B L/R/S
//   0B80 the voice's parameter block (0x62 words; names below), 0C00 the command list,
//   0CC0 the delay line's last 32 samples (the initial time delay), 0CE0 the voice's 160
//   samples, 0D80 the resampler's positions, 0E04.. the microcode's variables, 0E48 scratch.
//
// Arithmetic is the DSP's, step for step: sums in the 40-bit accumulator (sx40), stores of a
// high word saturated where the microcode runs in 40-bit mode, products doubled where it does.
// The comments give the microcode's addresses; the code is written from what it does.
#include "dsp_ax.hpp"

#include <array>

namespace qilin::dsp {
namespace {

// The microcode's variables.
enum : uint16_t {
    kMainL = 0x0000, kMainR = 0x0140, kMainS = 0x0280, kAuxA = 0x0400, kAuxB = 0x07C0, kAuxBS = 0x0A40,
    kUpdates = 0x03C0, kList = 0x0C00, kDelay = 0x0CC0, kVoice = 0x0CE0, kPositions = 0x0D80,
    kMsLeft = 0x0E04, kUpdatePtr = 0x0E05, kUpdateCountPtr = 0x0E06, kListPtr = 0x0E07,
    kOut = 0x0E08,  // nine pointers: main L R S, aux A L R S, aux B L R S
    kMainMixer = 0x0E14, kResampler = 0x0E15, kCoefTable = 0x0E16, kMixAddrHi = 0x0E17, kMixAddrLo = 0x0E18,
    kRing = 0x0E1B, kDelayOut = 0x0E1C, kMixNextHi = 0x0E1D, kMixNextLo = 0x0E1E, kE31 = 0x0E31,
    kSrcL = 0x0E40, kSrcR = 0x0E41, kSrcAt = 0x0E42, kSrcS = 0x0E43, kHold = 0x0E44, kHoldList = 0x0E45,
    kAuxAMixer = 0x0E46, kAuxBMixer = 0x0E47, kScratch = 0x0E48, kScratch2 = 0x0EA8,
};
// The parameter block, at 0x0B80 (Dolphin's AXPB for the GameCube names the same fields).
enum : uint16_t {
    kPbNextHi = 0x0B80, kPbNextLo, kPbHi, kPbLo, kPbSrcType, kPbCoefSel, kPbMixer, kPbState, kPbType,
    kPbVolL = 0x0B89, kPbVolR = 0x0B8B, kPbAuxAL = 0x0B8D, kPbAuxAR = 0x0B8F, kPbAuxBL = 0x0B91, kPbAuxBR = 0x0B93,
    kPbAuxBS = 0x0B95, kPbVolS = 0x0B97, kPbAuxAS = 0x0B99,
    kPbItdOn = 0x0B9B, kPbItdHi, kPbItdLo, kPbShiftL, kPbShiftR, kPbTargetL, kPbTargetR,
    kPbUpdateCounts = 0x0BA2, kPbUpdateHi = 0x0BA7, kPbUpdateLo = 0x0BA8,
    kPbPopL = 0x0BA9, kPbPopAL, kPbPopBL, kPbPopR, kPbPopAR, kPbPopBR, kPbPopS, kPbPopAS, kPbPopBS,
    kPbEnvelope = 0x0BB2, kPbEnvelopeDelta = 0x0BB3, kPbLoop = 0x0BB7, kPbAccel = 0x0BB8,  // format, loop, end, current
    kPbYn1 = 0x0BD1, kPbYn2 = 0x0BD2, kPbRatioHi = 0x0BD3, kPbRatioLo, kPbFrac, kPbLast = 0x0BD6,
    kPbLoopPredScale = 0x0BDA, kPbLoopYn1, kPbLoopYn2, kPbLpfOn = 0x0BDD, kPbLpfYn1, kPbLpfA0, kPbLpfB0, kPbLoops = 0x0BE1,
};
constexpr unsigned kPbWords = 0x62;

// High word of an accumulator as a store in 40-bit mode reads it: saturated.
inline uint16_t hi_sat(int64_t a) {
    if (above32(a)) return a > 0 ? 0x7FFF : 0x8000;
    return static_cast<uint16_t>(a >> 16);
}
inline int64_t s16(uint16_t v) { return static_cast<int16_t>(v); }

// The mixer routines the voice's mixer control picks (IRAM tables 0C9F, 0CAF, 0CCF). Each
// entry of a table is the address of the routine, kept here as the microcode has them: the
// routine is found by its address in data memory (0E14, 0E46, 0E47), which the voice's
// parameter block chose when it was loaded.
constexpr std::array<uint16_t, 16> kMainTable{0x0863, 0x0864, 0x0870, 0x087C, 0x088E, 0x089A, 0x08B1, 0x08C8,
                                               0x0863, 0x08E5, 0x08F2, 0x08FF, 0x0912, 0x091F, 0x0938, 0x0951};
constexpr std::array<uint16_t, 32> kAuxATable{0x0863, 0x0970, 0x097C, 0x0988, 0x0863, 0x099A, 0x09A7, 0x09B4, 0x09C7, 0x09D3, 0x09E0,
                                               0x09ED, 0x09C7, 0x09FA, 0x0A07, 0x0A14, 0x0863, 0x0970, 0x097C, 0x0988, 0x0863, 0x099A,
                                               0x09A7, 0x09B4, 0x0A21, 0x0A2E, 0x0A3C, 0x0A4A, 0x0A21, 0x0A58, 0x0A66, 0x0A74};
constexpr std::array<uint16_t, 64> kAuxBTable{
    0x0863, 0x0A82, 0x0A8E, 0x0A9A, 0x0863, 0x0AAC, 0x0AB9, 0x0AC6, 0x0AD9, 0x0AE5, 0x0AF2, 0x0AFF, 0x0AD9, 0x0B0C, 0x0B19, 0x0B26,
    0x0863, 0x0A82, 0x0A8E, 0x0A9A, 0x0863, 0x0AAC, 0x0AB9, 0x0AC6, 0x0B33, 0x0B3E, 0x0B4C, 0x0B5A, 0x0B33, 0x0B68, 0x0B76, 0x0B84,
    0x0863, 0x0B92, 0x0B9E, 0x0BAA, 0x0863, 0x0BBC, 0x0BC9, 0x0BD6, 0x0AD9, 0x0BE9, 0x0BF6, 0x0C03, 0x0AD9, 0x0C10, 0x0C1D, 0x0C2A,
    0x0863, 0x0B92, 0x0B9E, 0x0BAA, 0x0863, 0x0BBC, 0x0BC9, 0x0BD6, 0x0B33, 0x0C37, 0x0C45, 0x0C53, 0x0B33, 0x0C61, 0x0C6F, 0x0C7D};

// One mix of the voice's 32 samples of a millisecond into a bus.
struct MixOp {
    uint16_t source;  // the variable holding the samples' address (0E40, 0E41, 0E43)
    uint16_t volume;  // the volume (and, after it, its step) in the parameter block
    uint16_t out;     // the variable holding the bus's address (0E08..0E10)
    uint16_t pop;     // where the last sample's contribution goes in the parameter block (0: nowhere)
    bool ramp;        // the volume steps each sample
};
struct MixPlan {
    MixOp op[3];
    unsigned count = 0;
    void add(MixOp m) { op[count++] = m; }
};

// Main bus: bits 0-2 L, R, S; bit 3 ramps them all. L, R, then S.
MixPlan main_plan(unsigned i) {
    MixPlan p;
    const bool ramp = i & 8;
    if (i & 1) p.add({kSrcL, kPbVolL, kOut + 0, kPbPopL, ramp});
    if (i & 2) p.add({kSrcR, kPbVolR, kOut + 1, kPbPopR, ramp});
    if (i & 4) p.add({kSrcS, kPbVolS, kOut + 2, kPbPopS, ramp});
    return p;
}
// Aux A: bits 0-1 L, R, bit 2 ramps them, bit 3 S, bit 4 ramps S. S first.
MixPlan aux_a_plan(unsigned i) {
    MixPlan p;
    if (i & 8) p.add({kSrcS, kPbAuxAS, kOut + 5, kPbPopAS, (i & 16) != 0});
    if (i & 1) p.add({kSrcL, kPbAuxAL, kOut + 3, kPbPopAL, (i & 4) != 0});
    if (i & 2) p.add({kSrcR, kPbAuxAR, kOut + 4, kPbPopAR, (i & 4) != 0});
    return p;
}
// Aux B: as aux A, and bit 5 feeds L and R from the S samples. A ramped S alone keeps no pop
// value (routine 0B33 doesn't store it).
MixPlan aux_b_plan(unsigned i) {
    MixPlan p;
    const bool from_s = i & 32, lr = i & 3;
    if (i & 8) p.add({kSrcS, kPbAuxBS, kOut + 8, uint16_t((i & 16) && !lr ? 0 : kPbPopBS), (i & 16) != 0});
    if (i & 1) p.add({from_s ? kSrcS : kSrcL, kPbAuxBL, kOut + 6, kPbPopBL, (i & 4) != 0});
    if (i & 2) p.add({from_s ? kSrcS : kSrcR, kPbAuxBR, kOut + 7, kPbPopBR, (i & 4) != 0});
    return p;
}

// Routine address -> plan, for each of the three tables (several indices share a routine, and
// a routine always means the same mixes).
struct Plans {
    std::array<MixPlan, 3> none{};
    std::array<std::array<int8_t, 0x1000>, 3> index{};
    MixPlan main[16], aux_a[32], aux_b[64];
    Plans() {
        for (auto& t : index) t.fill(-1);
        for (unsigned i = 0; i < 16; ++i) main[i] = main_plan(i), index[0][kMainTable[i]] = index[0][kMainTable[i]] < 0 ? int8_t(i) : index[0][kMainTable[i]];
        for (unsigned i = 0; i < 32; ++i) aux_a[i] = aux_a_plan(i), index[1][kAuxATable[i]] = index[1][kAuxATable[i]] < 0 ? int8_t(i) : index[1][kAuxATable[i]];
        for (unsigned i = 0; i < 64; ++i) aux_b[i] = aux_b_plan(i), index[2][kAuxBTable[i]] = index[2][kAuxBTable[i]] < 0 ? int8_t(i) : index[2][kAuxBTable[i]];
    }
};
const Plans g_plans;

struct Ax {
    Core& s;
    uint16_t* m;
    explicit Ax(Core& core) : s(core), m(core.dram) {}

    [[noreturn]] void die(const char* what, uint32_t a = 0, uint32_t b = 0) const { s.die(what, a, b); }
    uint16_t& at(uint32_t a) {
        if (a >= 0x1000) die("the AX microcode reaches data memory at %04X, where there is none", a);
        return m[a];
    }

    // DMA with main memory: the registers as the microcode writes them, then the copy.
    void dma(uint16_t hi, uint16_t lo, uint16_t dsp, uint16_t to_main, uint16_t bytes) {
        s.ifx[0xCE] = hi;
        s.ifx[0xCF] = lo;
        s.ifx[0xCD] = dsp;
        s.ifx[0xC9] = to_main;
        s.ifx[0xCB] = bytes;
        s.dma();
    }
    void mail(uint16_t hi, uint16_t lo, bool interrupt) {
        s.hw_write(0xFFFC, hi);
        s.hw_write(0xFFFD, lo);
        if (interrupt) s.hw_write(0xFFFB, 1);
    }
    bool mail_waiting() const { return (s.cpu_mail.load() & 0x80000000u) != 0; }
    uint16_t take_mail() { return s.hw_read(0xFFFF); }

    // ---- the accelerator ----

    void accelerator_from_pb() {  // 06A3.. (the same in each resampler)
        static constexpr uint8_t kRegs[] = {0xD1, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6,
                                            0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xDE, 0xDA, 0xDB, 0xDC};
        for (unsigned i = 0; i < sizeof kRegs; ++i) s.hw_write(static_cast<uint16_t>(0xFF00 | kRegs[i]), m[kPbAccel + i]);
    }
    void accelerator_to_pb() {
        m[kPbYn2] = s.hw_read(0xFFDC);
        m[kPbYn1] = s.hw_read(0xFFDB);
        m[kPbYn1 - 1] = s.hw_read(0xFFDA);
        m[kPbAccel + 6] = s.hw_read(0xFFD9);
        m[kPbAccel + 5] = s.hw_read(0xFFD8);
    }
    // n samples, each followed (where it comes) by the exception the accelerator raises at its
    // end address (handler 0EB6): without the loop flag the voice stops (and the accelerator
    // gives zeros from then on); with it, the loop's ADPCM context goes back in, or for a stream
    // only its predictor. The samples come in runs up to the exception (Core::accelerator_samples).
    void samples(uint16_t* out, unsigned n) {
        while (n) {
            const unsigned got = s.accelerator_samples(out, n);
            out += got, n -= got;
            if (!s.acc_sample_exception) [[likely]] continue;
            s.acc_sample_exception = false;
            if (m[kPbLoop] != 1) {
                m[kPbState] = 0;
            } else if (m[kPbType] != 1) {
                s.hw_write(0xFFDA, m[kPbLoopPredScale]);
                s.hw_write(0xFFDB, m[kPbLoopYn1]);
                s.hw_write(0xFFDC, m[kPbLoopYn2]);
            } else {
                s.hw_write(0xFFDA, m[kPbLoopPredScale]);
                s.hw_write(0xFFDB, s.hw_read(0xFFDB));
                s.hw_write(0xFFDC, s.hw_read(0xFFDC));
                ++m[kPbLoops];
            }
        }
    }
    // The last four samples written before `end`, and the position's fraction.
    void keep_last(uint16_t end, uint16_t frac) {
        m[kPbLast + 3] = at(uint16_t(end - 1));
        m[kPbLast + 2] = at(uint16_t(end - 2));
        m[kPbLast + 1] = at(uint16_t(end - 3));
        m[kPbLast + 0] = at(uint16_t(end - 4));
        m[kPbFrac] = frac;
    }

    // ---- resamplers: 32 samples at 0E42, which moves on ----

    void resample_none() {  // 0802
        accelerator_from_pb();
        uint16_t out = m[kSrcAt], v[32];
        samples(v, 32);
        for (unsigned i = 0; i < 32; ++i) at(out++) = v[i];
        m[kSrcAt] = out;
        keep_last(out, 0);  // (the fraction: the accumulator's low word, 0 here)
        accelerator_to_pb();
    }
    void resample_linear() {  // 0758
        accelerator_from_pb();
        const int64_t ratio = ax(m[kPbRatioHi], m[kPbRatioLo]);
        const uint16_t frac = m[kPbFrac];
        m[kScratch] = m[kPbLast + 2];
        m[kScratch + 1] = m[kPbLast + 3];
        // Samples to read: (32 * ratio + frac) >> 16, in fours and the rest.
        const int64_t quarter = lsr(add(lsl(ratio, 5), frac), 2);
        const uint16_t fours = acm(quarter), rest = static_cast<uint16_t>(acl(quarter) >> 14);
        const uint16_t tail = acl(neg(asr(add(quarter, -(int64_t(32) << 16)), 16)));
        if (fours > 32) die("an AX voice resamples by more than 4 (ratio %08X): its positions overrun", static_cast<uint32_t>(ratio));
        // (The microcode reads the samples between the positions' steps: neither touches the other.)
        const uint16_t out = static_cast<uint16_t>(kScratch + 2 + 4 * fours + rest);
        samples(&m[kScratch + 2], 4u * fours + rest);
        int64_t pos = (int64_t(kScratch + 1) << 16) | frac;
        uint16_t p = kPositions;
        for (unsigned n = fours; n; --n) {
            pos = add(pos, ratio);
            m[p++] = acm(pos);
            m[p++] = acl(pos);
        }
        for (unsigned n = tail; n; --n) {
            pos = add(pos, ratio);
            at(p++) = acm(pos);
            at(p++) = acl(pos);
        }
        keep_last(out, acl(pos));
        accelerator_to_pb();
        // Linear interpolation, the fraction unsigned, rounded half to even.
        uint16_t dst = m[kSrcAt];
        for (unsigned j = 0; j < 32; ++j) {
            const uint16_t where = m[kPositions + 2 * j], f = m[kPositions + 2 * j + 1];
            if (where == 0 || where >= 0x1000) die("an AX voice's resampling position is %04X", where);
            const uint16_t before = m[where - 1];
            const uint16_t d = hi_sat(sub(s16(m[where]) << 16, s16(before) << 16));
            const int64_t y = sx40(round_low(int64_t(f) * static_cast<int16_t>(d)) + (s16(before) << 16));
            at(dst++) = hi_sat(y);
        }
        m[kSrcAt] = dst;
    }
    // Type 0, the polyphase converter (0x06A3), as the microcode runs it: the samples read as the
    // linear converter reads them (in fours and the rest) behind the last four kept in the
    // parameter block; 32 places stepped by the ratio, each kept beside the coefficients for its
    // fraction (0D80: the sample's address, then the four taps' address in the coefficient ROM:
    // the voice's table, chosen at its set-up, plus four times the fraction's top seven bits);
    // then each output the sum of the four samples from the place times their taps, products
    // doubled, the high word saturated (not rounded). The filters are the ROM's stand-in's
    // (dsp_core.hpp), which the lifted microcode reads too.
    void resample_polyphase() {  // 06A3
        ++s.polyphase_ms;
        accelerator_from_pb();
        const int64_t ratio = ax(m[kPbRatioHi], m[kPbRatioLo]);
        const uint16_t frac = m[kPbFrac];
        for (unsigned k = 0; k < 4; ++k) m[kScratch + k] = m[kPbLast + k];
        const int64_t quarter = lsr(add(lsl(ratio, 5), frac), 2);
        const uint16_t fours = acm(quarter), rest = static_cast<uint16_t>(acl(quarter) >> 14);
        const uint16_t tail = acl(neg(asr(add(quarter, -(int64_t(32) << 16)), 16)));
        if (fours > 32) die("an AX voice resamples by more than 4 (ratio %08X): its positions overrun", static_cast<uint32_t>(ratio));
        const uint16_t out = static_cast<uint16_t>(kScratch + 4 + 4 * fours + rest);
        samples(&m[kScratch + 4], 4u * fours + rest);
        const uint16_t table = m[kCoefTable];
        int64_t pos = (int64_t(kScratch) << 16) | frac;
        uint16_t p = kPositions;
        for (unsigned n = 0u + fours + tail; n; --n) {
            pos = add(pos, ratio);
            at(p++) = acm(pos);
            at(p++) = static_cast<uint16_t>(table + ((acl(pos) >> 7) & 0x1FC));
        }
        keep_last(out, acl(pos));
        accelerator_to_pb();
        uint16_t dst = m[kSrcAt];
        for (unsigned j = 0; j < 32; ++j) {
            const uint16_t where = m[kPositions + 2 * j], taps = m[kPositions + 2 * j + 1];
            int64_t acc = 0;
            for (unsigned k = 0; k < 4; ++k) {
                const uint16_t x = at(uint32_t(where) + k), c = s.rd_second(static_cast<uint16_t>(where + k), static_cast<uint16_t>(taps + k));
                acc = add(acc, s16(x) * s16(c) * 2);
            }
            at(dst++) = hi_sat(acc);
        }
        m[kSrcAt] = dst;
    }

    // ---- one voice ----

    void voice_setup() {  // 0261..02FA, 046F..050C
        static constexpr uint16_t kBuses[9] = {0x000, 0x140, 0x280, 0x400, 0x540, 0x680, 0x7C0, 0x900, 0xA40};
        for (unsigned i = 0; i < 9; ++i) m[kOut + i] = kBuses[i];
        dma(m[kPbUpdateHi], m[kPbUpdateLo], kUpdates, 0, 0x80);
        m[kResampler] = s.irom(uint16_t(m[kPbSrcType] + 0x0D0F));
        m[kCoefTable] = s.irom(uint16_t(m[kPbCoefSel] + 0x0D12));
        const uint16_t mixer = m[kPbMixer];
        m[kMainMixer] = s.irom(uint16_t(0x0C9F + (mixer & 15)));
        m[kAuxAMixer] = s.irom(uint16_t(0x0CAF + ((mixer >> 4) & 31)));
        m[kAuxBMixer] = s.irom(uint16_t(0x0CCF + (mixer >> 9)));
        if (m[kPbItdOn]) {
            m[kSrcL] = uint16_t(m[kPbShiftL] + kDelay);
            m[kSrcR] = uint16_t(m[kPbShiftR] + kDelay);
            m[kSrcAt] = m[kSrcS] = kVoice;
            dma(m[kPbItdHi], m[kPbItdLo], kDelay, 0, 0x40);
        } else {
            m[kSrcAt] = m[kSrcL] = m[kSrcR] = m[kSrcS] = kVoice;
        }
    }

    // One of the mixer routines in the DSP's ROM (dsp_core's run_rom_mixer has them as the
    // lifted program calls them): 32 samples times the volume (unsigned), doubled, added to the
    // bus's 32-bit samples through the accumulator (whose 40 bits drop a sum's top byte).
    void mix(const MixOp& op) {
        const uint16_t src = m[op.source];
        const uint16_t dst = m[op.out];
        uint16_t vol = m[op.volume];
        if (op.ramp) {
            const int64_t step = m[op.volume + 1];
            int64_t g = vol;
            for (unsigned i = 0; i < 32; ++i, g += step) m[kScratch + i] = static_cast<uint16_t>(g);
            m[op.volume] = static_cast<uint16_t>(g);
        }
        int64_t product = 0;
        for (unsigned i = 0; i < 32; ++i) {
            if (op.ramp) vol = m[kScratch + i];
            uint16_t& h = at(uint32_t(dst) + 2 * i);
            uint16_t& l = m[dst + 2 * i + 1];
            product = int64_t(vol) * static_cast<int16_t>(at(uint32_t(src) + i)) * 2;
            const int64_t sum = asr(add(lsl(ax(h, l), 16), product), 16);
            h = hi_sat(sum);
            l = acl(sum);
        }
        if (op.pop) m[op.pop] = hi_sat(sx40(product));
    }
    void mix_with(uint16_t routine, unsigned table) {
        const int8_t i = g_plans.index[table][routine & 0xFFF];
        if (routine >= 0x1000 || i < 0) die("an AX voice's mixer routine is %04X: not one of the microcode's", routine);
        const MixPlan& p = table == 0 ? g_plans.main[i] : table == 1 ? g_plans.aux_a[i] : g_plans.aux_b[i];
        for (unsigned k = 0; k < p.count; ++k) mix(p.op[k]);
    }

    void voice_ms() {  // 031B..0411
        m[kDelayOut] = m[kSrcAt];
        switch (m[kResampler]) {
            case 0x0758: resample_linear(); break;
            case 0x0802: resample_none(); break;
            case 0x06A3: resample_polyphase(); break;
            default: die("an AX voice's resampler routine is %04X: not one of the microcode's", m[kResampler]);
        }
        // The volume envelope: one step a sample, the voice's samples times it (both signed).
        const uint16_t env = m[kPbEnvelope], step = m[kPbEnvelopeDelta];
        for (unsigned i = 0; i < 32; ++i) m[kScratch + i] = static_cast<uint16_t>(env + i * step);
        m[kPbEnvelope] = static_cast<uint16_t>(env + 32 * step);
        const uint16_t src = m[kSrcS];
        for (unsigned i = 0; i < 32; ++i) {
            uint16_t& x = at(uint32_t(src) + i);
            x = hi_sat(s16(m[kScratch + i]) * s16(x) * 2);
        }
        // The one-pole low-pass filter: y = a0 x + b0 y', coefficients unsigned.
        if (m[kPbLpfOn]) {
            const int64_t a0 = m[kPbLpfA0], b0 = m[kPbLpfB0];
            uint16_t y = m[kPbLpfYn1];
            for (unsigned i = 0; i < 32; ++i) {
                uint16_t& x = m[src + i];
                y = hi_sat(sx40(a0 * s16(x) * 2 + b0 * s16(y) * 2));
                x = y;
            }
            m[kPbLpfYn1] = y;
        }
        mix_with(m[kMainMixer], 0);
        mix_with(m[kAuxAMixer], 1);
        mix_with(m[kAuxBMixer], 2);
        // The initial time delay: each shift one step nearer its target, the sources behind
        // the samples just made by it.
        if (m[kPbItdOn]) {
            m[kSrcS] = m[kSrcAt];
            const auto side = [&](uint16_t shift, uint16_t target, uint16_t source) {
                int64_t a = s16(m[shift]) << 16;
                if (s16(m[shift]) > s16(m[target])) a -= int64_t(1) << 16;
                else if (s16(m[shift]) < s16(m[target])) a += int64_t(1) << 16;
                m[shift] = hi_sat(a);
                m[source] = hi_sat(add(a, add(s16(m[kSrcS]) << 16, -(int64_t(32) << 16))));
            };
            side(kPbShiftL, kPbTargetL, kSrcL);
            side(kPbShiftR, kPbTargetR, kSrcR);
        } else {
            m[kSrcL] = m[kSrcR] = m[kSrcS] = m[kSrcAt];
        }
    }

    // ---- commands ----

    uint16_t next(uint16_t& list) { return at(list++); }

    void setup(uint16_t& list) {  // 0: 011C. Nine buses start from a value and step.
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kScratch, 0, 0x40);
        uint16_t from = kScratch, to = 0;
        for (unsigned bus = 0; bus < 9; ++bus) {
            if (bus == 3) to = kAuxA;
            if (bus == 6) to = kAuxB;
            int64_t v = ax(m[from], m[from + 1]);
            const int64_t step = s16(m[from + 2]);
            from += 3;
            if (v == 0) {
                for (unsigned i = 0; i < 0x140; ++i) m[to++] = 0;
                continue;
            }
            for (unsigned i = 0; i < 160; ++i) {
                if (i) v = add(v, step);
                m[to++] = hi_sat(v);
                m[to++] = acl(v);
            }
        }
    }
    // Commands 1: 48 samples a time from main memory, times an unsigned volume, doubled, added.
    void mix_in_chunk(uint16_t src, uint16_t& dst, uint16_t vol) {  // 0647
        for (unsigned i = 0; i < 48; ++i) {
            const uint16_t hi = m[src + 2 * i], lo = m[src + 2 * i + 1];
            const int64_t v = add(asr(int64_t(lo) * vol * 2, 16), int64_t(vol) * static_cast<int16_t>(hi) * 2);
            const int64_t d = add(ax(m[dst], m[dst + 1]), v);
            m[dst] = hi_sat(d);
            m[dst + 1] = acl(d);
            dst += 2;
        }
    }
    void mix_in(uint16_t hi, uint16_t lo, uint16_t dst, uint16_t vol) {  // 05EC
        const auto fetch = [&](uint16_t to, bool keep) {
            dma(m[kMixNextHi], m[kMixNextLo], to, 0, 0xC0);
            if (keep) {
                const int64_t a = add(0xC0, ax(m[kMixNextHi], m[kMixNextLo]));
                m[kMixNextHi] = acm(a);
                m[kMixNextLo] = acl(a);
            }
        };
        dma(hi, lo, kScratch, 0, 0xC0);
        const int64_t a = add(0xC0, ax(hi, lo));
        m[kMixNextHi] = acm(a);
        m[kMixNextLo] = acl(a);
        for (unsigned k = 0; k < 4; ++k) {
            fetch(kScratch2, true);
            mix_in_chunk(kScratch, dst, vol);
            fetch(kScratch, true);
            mix_in_chunk(kScratch2, dst, vol);
        }
        fetch(kScratch2, false);
        mix_in_chunk(kScratch, dst, vol);
        mix_in_chunk(kScratch2, dst, vol);
    }
    void mix_in_three(uint16_t& list) {  // 1: 01D8
        const uint16_t hi = next(list), lo = next(list);
        m[kMixAddrHi] = hi;
        m[kMixAddrLo] = lo;
        mix_in(hi, lo, kMainL, next(list));
        mix_in(m[kMixAddrHi], m[kMixAddrLo], kAuxA, next(list));
        mix_in(m[kMixAddrHi], m[kMixAddrLo], kAuxB, next(list));
    }

    void pb_addr(uint16_t& list) {  // 2: 0256
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kPbNextHi, 0, kPbWords * 2);
        voice_setup();
    }
    void process(uint16_t& list) {  // 3: 02FC
        for (;;) {
            m[kListPtr] = list;
            uint16_t counts = kPbUpdateCounts, updates = kUpdates;
            m[kMsLeft] = 5;
            do {
                for (unsigned n = m[counts++]; n; --n) {
                    const uint16_t word = at(updates++), value = at(updates++);
                    // (A word past the block lands where the microcode's own store puts it, in the
                    // DSP's memory; that stopped the game.)
                    at(uint32_t(kPbNextHi) + word) = value;
                }
                m[kUpdatePtr] = updates;
                m[kUpdateCountPtr] = counts;
                if (m[kPbState] == 1) voice_ms();
                for (unsigned i = 0; i < 9; ++i) m[kOut + i] = static_cast<uint16_t>(m[kOut + i] + 0x40);
                updates = m[kUpdatePtr];
                counts = m[kUpdateCountPtr];
                --m[kMsLeft];
            } while (m[kMsLeft] != 0);
            if (m[kPbItdOn]) dma(m[kPbItdHi], m[kPbItdLo], m[kDelayOut], 1, 0x40);
            dma(m[kPbHi], m[kPbLo], kPbNextHi, 1, kPbWords * 2);
            if (!m[kPbNextHi] && !m[kPbNextLo]) {
                list = m[kListPtr];
                return;
            }
            dma(m[kPbNextHi], m[kPbNextLo], kPbNextHi, 0, kPbWords * 2);
            voice_setup();
            list = m[kListPtr];
        }
    }

    // 32-bit samples added: `count` from `src` onto `dst` (the extended loads' shared bus: a
    // source and a destination in one 1K page would read the source twice).
    void add_into(uint16_t src, uint16_t dst, unsigned count, bool subtract = false) {
        for (unsigned i = 0; i < count; ++i, src += 2, dst += 2) {
            const uint16_t dh = ((src ^ dst) >> 10) ? m[dst] : m[src], dl = (((src + 1) ^ (dst + 1)) >> 10) ? m[dst + 1] : m[src + 1];
            const int64_t a = ax(m[src], m[src + 1]);
            const int64_t v = subtract ? add(neg(a), ax(dh, dl)) : add(ax(dh, dl), a);
            m[dst] = hi_sat(v);
            m[dst + 1] = acl(v);
        }
    }
    // The aux bus's return: 0x780 bytes in 0xC0 at a time into the bus's own buffer (now
    // free), each added onto the main buses.
    void aux_return(uint16_t& list, uint16_t bus) {  // 057F
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, bus, 0, 0xC0);
        int64_t a = add(0xC0, ax(hi, lo));
        m[kScratch] = acm(a);
        m[kScratch + 1] = acl(a);
        m[kScratch + 2] = static_cast<uint16_t>(bus + 0x60);
        uint16_t src = bus, dst = kMainL;
        for (unsigned k = 0; k < 9; ++k) {
            dma(m[kScratch], m[kScratch + 1], m[kScratch + 2], 0, 0xC0);
            a = add(0xC0, ax(m[kScratch], m[kScratch + 1]));
            m[kScratch] = acm(a);
            m[kScratch + 1] = acl(a);
            m[kScratch + 2] = static_cast<uint16_t>(m[kScratch + 2] + 0x60);
            add_into(src, dst, 48);
            src += 0x60, dst += 0x60;
        }
        add_into(src, dst, 48);
    }
    void aux(uint16_t& list, uint16_t bus) {  // 4, 5: 050E, 0522
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, bus, 1, 0x780);
        aux_return(list, bus);
    }
    void upload(uint16_t& list) {  // 6: 01FF
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kMainL, 1, 0x780);
    }
    void set_lr(uint16_t& list, bool opposite) {  // 7: 066F, 17: 020F. L and R from main memory, S silent.
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kScratch, 0, 0x20);
        const int64_t a = add((int64_t(hi) << 16) | lo, 0x20);
        dma(acm(a), acl(a), kScratch + 0x10, 0, 0x260);
        for (unsigned i = 0; i < 160; ++i) {
            int64_t v = ax(m[kScratch + 2 * i], m[kScratch + 2 * i + 1]);
            m[kMainS + 2 * i] = m[kMainS + 2 * i + 1] = 0;
            m[kMainR + 2 * i] = hi_sat(v);
            m[kMainR + 2 * i + 1] = acl(v);
            if (opposite) v = neg(v);
            m[kMainL + 2 * i] = hi_sat(v);
            m[kMainL + 2 * i + 1] = acl(v);
        }
    }
    void more(uint16_t& list) {  // 13: 0243. The list goes on elsewhere.
        const uint16_t hi = next(list), lo = next(list), length = next(list);
        dma(hi, lo, kList, 0, static_cast<uint16_t>((length + 3) & 0xFFF0));
        list = kList;
    }
    void output(uint16_t& list) {  // 14: 0536. S out as it is; L and R out as 16-bit pairs, R first.
        uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kMainS, 1, 0x280);
        hi = next(list), lo = next(list);
        uint16_t out = kAuxA, l = kMainL, r = kMainR;
        for (unsigned k = 0; k < 5; ++k) {
            const uint16_t chunk = out;
            for (unsigned i = 0; i < 32; ++i, l += 2, r += 2) {
                m[out++] = hi_sat(lsl(ax(m[r], m[r + 1]), 16));
                m[out++] = hi_sat(lsl(ax(m[l], m[l + 1]), 16));
            }
            const int64_t a = ax(hi, lo);
            dma(hi_sat(a), acl(a), chunk, 1, 0x80);
            const int64_t b = add(a, 0x80);
            hi = hi_sat(b), lo = acl(b);
        }
    }
    void aux_b_lr(uint16_t& list) {  // 16: 0D8F. Aux B's L and R out, back in, onto L and from R.
        uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kAuxB, 1, 0x500);
        hi = next(list), lo = next(list);
        dma(hi, lo, kAuxB, 0, 0x20);
        const int64_t a = add((int64_t(hi) << 16) | lo, 0x20);
        dma(acm(a), acl(a), kAuxB + 0x10, 0, 0x4E0);
        add_into(kAuxB, kMainL, 160);
        add_into(kAuxB + 0x140, kMainR, 160, true);
    }
    void send_and_mix(uint16_t& list) {  // 19: 0E05. Aux A and aux B's S out; four buses in.
        uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kAuxA, 1, 0x780);
        hi = next(list), lo = next(list);
        dma(hi, lo, kAuxBS, 1, 0x280);
        static constexpr uint16_t kBuses[4] = {kMainL, kMainR, kAuxB, kAuxB + 0x140};
        for (const uint16_t bus : kBuses) {
            hi = next(list), lo = next(list);
            dma(hi, lo, kScratch, 0, 0x280);
            add_into(kScratch, bus, 160);
        }
    }
    // 18: 0082. Where L or R reaches the threshold, a gain table from main memory (index: the
    // hold count before) and the hold count restarts; while it runs down, the release tables.
    void compressor(uint16_t& list) {
        const int64_t threshold = next(list);
        bool over = false;
        for (unsigned i = 0; i < 320 && !over; ++i) {
            int64_t v = ax(m[2 * i], m[2 * i + 1]);
            if (v < 0) v = sx40(-v);
            over = v >= threshold;
        }
        const uint16_t hold = m[kHold];
        int64_t address;
        if (over) {
            m[kHold] = next(list);
            const uint16_t hi = next(list), lo = next(list);
            address = add(ax(hi, lo), int64_t(hold) * 0x140);
        } else if (hold) {
            const uint16_t left = hi_sat(sx40((s16(hold) << 16) - 1));
            m[kHold] = left;
            ++list;
            const uint16_t hi = next(list), lo = next(list);
            address = add(add(ax(hi, lo), int64_t(left) * 0x140), 0x0DC0);
        } else {
            list += 3;
            m[kHoldList] = list;
            return;
        }
        m[kHoldList] = list;
        dma(hi_sat(address), acl(address), kScratch, 0, 0x140);
        for (const uint16_t bus : {uint16_t(kMainL), uint16_t(kMainR)}) {
            for (unsigned i = 0; i < 160; ++i) {
                const uint16_t g = m[kScratch + i];
                uint16_t& h = m[bus + 2 * i];
                uint16_t& l = m[bus + 2 * i + 1];
                const int64_t v = asr(add(lsl(sx40(int64_t(g) * static_cast<int16_t>(h) * 2), 16), int64_t(l) * g * 2), 16);
                h = hi_sat(v);
                l = acl(v);
            }
        }
    }

    // 8: 0D15, the Dolby Surround encoder. The filter's last 128 inputs (a ring in 0E80, its place
    // at 0E1B) from main memory; the surround bus from main memory; each of its 160 samples into
    // the ring (saturated to 16 bits) and through the coefficient ROM's 128 taps at 16B4 (the
    // newest sample times the first; products doubled, summed in 40 bits, the high word saturated)
    // into 0F00, the ring stepping back one a sample; then the surround bus cleared, left given
    // the filtered sound and right its negative (both replaced, not added to); the ring back to
    // main memory. It stopped the game: the ROM's taps weren't here (dsp_core.hpp has its own).
    void surround(uint16_t& list) {
        constexpr uint16_t kHistory = 0x0E80, kFiltered = 0x0F00;
        const uint16_t hi = next(list), lo = next(list);
        dma(hi, lo, kHistory, 0, 0x100);
        const uint16_t shi = next(list), slo = next(list);
        dma(shi, slo, kMainS, 0, 0x280);
        uint16_t ring = m[kRing];
        for (unsigned i = 0; i < 160; ++i) {
            at(ring) = hi_sat(lsl(ax(m[kMainS + 2 * i], m[kMainS + 2 * i + 1]), 16));
            int64_t p = 0;
            uint16_t a = ring;
            for (unsigned k = 0; k < kRomSurroundTaps; ++k) {
                const uint16_t x = at(a), c = s.rd_second(a, static_cast<uint16_t>(kRomSurround + k));
                p = sx40(p + s16(x) * s16(c) * 2);
                if (k + 1 < kRomSurroundTaps) a = ar_inc(a, 127);  // (not after the last: the next sample goes one back)
            }
            m[kFiltered + i] = hi_sat(p);
            ring = a;
        }
        m[kRing] = ring;
        for (unsigned i = 0; i < 160; ++i) {
            int64_t v = s16(m[kFiltered + i]);
            m[kMainS + 2 * i] = m[kMainS + 2 * i + 1] = 0;
            m[kMainL + 2 * i] = hi_sat(v);
            m[kMainL + 2 * i + 1] = acl(v);
            v = neg(v);
            m[kMainR + 2 * i] = hi_sat(v);
            m[kMainR + 2 * i + 1] = acl(v);
        }
        dma(hi, lo, kHistory, 1, 0x100);
    }

    // The list from 0x0C00 until its end (15). False: a bad command halted the DSP.
    bool run_list() {
        uint16_t list = kList;
        for (;;) {
            const uint16_t command = next(list);
            switch (command) {
                case 0: setup(list); break;
                case 1: mix_in_three(list); break;
                case 2: pb_addr(list); break;
                case 3: process(list); break;
                case 4: aux(list, kAuxA); break;
                case 5: aux(list, kAuxB); break;
                case 6: upload(list); break;
                case 7: set_lr(list, false); break;
                case 8: surround(list); break;
                case 9: {
                    aux_return(list, kAuxB);
                    break;
                }
                case 10: case 11: case 12: break;
                case 13: more(list); break;
                case 14: output(list); break;
                case 15: return true;
                case 16: aux_b_lr(list); break;
                case 17: set_lr(list, true); break;
                case 18: compressor(list); break;
                case 19: send_and_mix(list); break;
                default:  // 007E
                    s.hw_write(0xFFFC, 0xBAAD);
                    s.hw_write(0xFFFD, command);
                    s.halted = true;
                    s.pc = 0x0082;
                    return false;
            }
        }
    }

    // The status register as the microcode's entries leave it (for the external interrupt).
    void entry_status() {
        s.r.sr = static_cast<uint16_t>(((s.r.sr | 0x0100 | 0x0200 | 0x0800 | 0x1000 | 0x2000) & ~0x0400) & ~(0x4000 | 0x8000));
        s.r.config = 0xFF;
    }
    void call_wait(uint16_t wait, uint16_t back) {
        s.push(0, back);
        s.pc = wait;
    }

    // The program: from s.pc until the DSP can only wait for the CPU. The places it waits are
    // the microcode's (a lifted run and this one can hand over at any of them), with what the
    // microcode keeps in registers across them.
    void run() {
        for (;;) {
            switch (s.pc) {
                case 0x000E:  // the CPU's interrupt: nothing but RTI
                    s.r.sr = static_cast<uint16_t>(s.pop(1) & ~0x0100);
                    s.pc = s.pop(0);
                    continue;
                case 0x0010:  // init: mail DCD10000, wait until it is read
                    entry_status();
                    m[kRing] = 0x0E80;
                    m[kE31] = 0;
                    mail(0xDCD1, 0x0000, true);
                    s.pc = 0x0029;
                    continue;
                case 0x0030:  // resume: mail DCD10001, wait until it is read
                    entry_status();
                    mail(0xDCD1, 0x0001, true);
                    s.pc = 0x0040;
                    continue;
                case 0x0029:
                case 0x0040:
                    if (s.dsp_mail.load() & 0x80000000u) return;
                    s.pc = 0x004A;
                    continue;
                case 0x0045:
                case 0x004A:  // a frame's first mail, BABE and the list's length (else left unread)
                    if (!mail_waiting() || (s.cpu_mail.load() >> 16) != 0xBABE) {
                        s.pc = 0x004A;
                        return;
                    }
                    s.r.axh1 = take_mail();
                    s.pc = 0x0054;
                    continue;
                case 0x0054: {  // the list's address
                    if (!mail_waiting()) return;
                    const uint16_t hi = static_cast<uint16_t>((s.cpu_mail.load() >> 16) & 0x7FFF);
                    const uint16_t lo = take_mail();
                    dma(hi, lo, kList, 0, s.r.axh1);
                    if (!run_list()) return;
                    mail(0xDCD1, 0x0002, true);  // 0575: done; wait for the CPU's answer
                    call_wait(0x0F46, 0x0EFC);
                    continue;
                }
                case 0x0F46:  // wait for a mail (its high half into ac0.m)
                case 0x0F4C:  // (into ac1.m)
                    if (!mail_waiting()) return;
                    if (s.pc == 0x0F46) s.r.ac0 = set_acm_raw(s.r.ac0, static_cast<uint16_t>(s.cpu_mail.load() >> 16));
                    else s.r.ac1 = set_acm_raw(s.r.ac1, static_cast<uint16_t>(s.cpu_mail.load() >> 16));
                    s.pc = s.pop(0);
                    continue;
                case 0x0EFC: {  // the answer
                    const uint16_t answer = take_mail();
                    s.r.ac1 = set_acm_raw(s.r.ac1, answer);
                    switch (answer) {
                        case 0: s.pc = 0x0030; continue;
                        case 1: s.r.ac0 = s.r.ac1 = 0; call_wait(0x0F46, 0x0F0C); continue;
                        case 2: s.pc = 0x8000; return;  // the ROM's reset
                        case 3: s.pc = 0x004A; continue;
                        default: die("the CPU answered the AX microcode's yield with %04X: not 0-3", answer);
                    }
                }
                // A task switch (0F08): this task's data memory out, then the next task's
                // particulars into registers for the ROM's loader (entry 80B5).
                case 0x0F0C: s.r.ac0 = set_acl(s.r.ac0, take_mail()); call_wait(0x0F4C, 0x0F0F); continue;
                case 0x0F0F: s.r.ac1 = set_acl(s.r.ac1, take_mail()); call_wait(0x0F4C, 0x0F12); continue;
                case 0x0F12:
                    s.r.ac1 = set_acm_raw(s.r.ac1, take_mail());
                    dma(acm(s.r.ac0), acl(s.r.ac0), acm(s.r.ac1), 1, acl(s.r.ac1));
                    s.r.ac0 = s.r.ac1 = 0;
                    call_wait(0x0F46, 0x0F1D);
                    continue;
                case 0x0F1D:
                    s.r.ac0 = set_acl(s.r.ac0, take_mail());
                    s.r.ix0 = acm(s.r.ac0);
                    s.r.ix1 = acl(s.r.ac0);
                    call_wait(0x0F4C, 0x0F22);
                    continue;
                case 0x0F22: s.r.ac1 = set_acl(s.r.ac1, take_mail()); call_wait(0x0F4C, 0x0F25); continue;
                case 0x0F25:
                    s.r.ac1 = set_acm_raw(s.r.ac1, take_mail());
                    s.r.ix2 = acm(s.r.ac1);
                    s.r.ix3 = acl(s.r.ac1);
                    s.r.ac0 = 0;
                    call_wait(0x0F46, 0x0F2B);
                    continue;
                case 0x0F2B:
                    s.r.ac0 = set_acm_raw(s.r.ac0, take_mail());
                    s.r.ar0 = acm(s.r.ac0);
                    s.r.ac1 = 0;
                    call_wait(0x0F4C, 0x0F30);
                    continue;
                case 0x0F30:
                    s.r.axl0 = take_mail();
                    s.r.axh0 = acm(s.r.ac1);
                    call_wait(0x0F46, 0x0F34);
                    continue;
                case 0x0F34: s.r.axl1 = take_mail(); call_wait(0x0F46, 0x0F37); continue;
                case 0x0F37:
                    s.r.axh1 = take_mail();
                    s.pc = 0x80B5;
                    return;
                default: die("the native AX microcode was entered at %04X: not a place it stops", s.pc);
            }
        }
    }
};

void run_ax(Core& s) { Ax(s).run(); }

}  // namespace

const Program kAxNative{kAxHash, kAxBytes, run_ax, "billyhatcher-usa (native AX)"};

}  // namespace qilin::dsp
