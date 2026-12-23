// The DSP's hardware registers, its DMA and the ARAM sample accelerator: the
// slow paths behind dsp_core.hpp.
//
// 0xFFxx, as the microcode uses them (GameCube DSP User's Manual; the raw
// port's behaviour is Dolphin's Accelerator.cpp as fact):
//   C9 DSCR  bit 0 to the CPU, bit 1 instruction memory (out of it only), bit 2 busy (never: a DMA is done at once)
//   CB DSBL  length in bytes; writing it does the DMA    CD DSPA  word address in the DSP
//   CE/CF    main memory address
//   D1 FORMAT (bits 0-1 the raw port's unit: 0 nibble, 1 byte, 2 word)
//   D3 ACDRAW a unit of ARAM at the current address, which then steps; written, it stores a word
//   D4/D5 start, D6/D7 end, D8/D9 current address (in units; bit 31 is set for writing)
//   DA predictor and scale, DB/DC sample history, DD decoded sample, DE gain, DF PCM input
//   FB DIRQ  bit 0: interrupt the CPU (reads back as written)
//   FC/FD    mail to the CPU (FD sets "unread")    FE/FF  mail from the CPU (reading FF takes it)
#include "dsp_core.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#if defined(__SSE2__) || defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#define QILIN_DSP_SWAP_SSE2 1
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define QILIN_DSP_SWAP_NEON 1
#endif

namespace qilin::dsp {

uint32_t ector_hash(const uint8_t* p, size_t n) {
    uint32_t h = 0;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h = (h << 3) | (h >> 29);
    }
    return h;
}

void Core::die(const char* what, uint32_t a, uint32_t b) const {
    char text[256];
    std::snprintf(text, sizeof text, what, a, b);
    if (fatal) fatal(user, text);
    std::fprintf(stderr, "dsp: %s\n", text);
    std::abort();
}
void Core::bad_pc() const {
    die("the DSP reached %04X, which the lifter did not take for code (microcode %08X)", pc, program ? program->hash : 0);
}

void Core::boot(const Program* p, uint16_t start) {
    r = Regs{};
    r.sr = kIE | kEIE;
    r.config = 0x04;
    std::memset(stack, 0, sizeof stack);
    std::memset(sp, 0, sizeof sp);
    std::memset(dram, 0, sizeof dram);
    std::memset(ifx, 0, sizeof ifx);
    acc_start = acc_end = acc_current = 0;
    acc_samples_stopped = acc_sample_exception = false;
    program = p;
    pc = start;
    ext_int = false;
    progress = true;
    idle_seen = false;
    idle_edge = 0xFFFF;
}

void Core::run() {
    waiting = false;
    for (;;) {
        if (halted || !program || stop) return;
        if (pc >= 0x8000) {
            if (run_rom_mixer(pc)) continue;
            if (!rom) die("the microcode jumped into the DSP's ROM at %04X", pc);
            if (!rom(user, *this, pc)) return;
            continue;
        }
        if (int_due(r.sr)) {
            r.sr = take_int(r.sr, pc);
            pc = 0x000E;
        } else if (sample_exception_due(r.sr)) {
            r.sr = take_sample_exception(r.sr, pc);
            pc = 0x000A;
        }
        program->run(*this);
        if (halted) return;
        if (pc < 0x8000) {
            waiting = true;
            return;
        }
    }
}

bool Core::idle_slow() {
    if (idle_seen && r == idle_regs && !std::memcmp(sp, idle_sp, sizeof sp) && !std::memcmp(stack, idle_stack, sizeof stack)) return true;
    idle_regs = r;
    std::memcpy(idle_sp, sp, sizeof sp);
    std::memcpy(idle_stack, stack, sizeof stack);
    idle_seen = true;
    return false;
}

// The coefficient ROM's stand-in (dsp_core.hpp), made once on first use: in doubles, rounded to Q15.
namespace {
struct CoefficientRom {
    uint16_t w[kCoefRomWords] = {};
    CoefficientRom() {
        constexpr double pi = 3.14159265358979323846;
        const auto sinc = [](double x) { return std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x); };
        // The polyphase converter: at each of 128 places between taps 1 and 2 (the microcode's
        // order: the sample at the voice's position and the three after it), a sinc low-passed to a
        // fraction of the band under a Lanczos window two samples wide. Each place's four taps sum
        // to one; where one tap alone would be one (the full band, on a sample), it is the largest
        // Q15 has, a half of a step short (the DSP's signed multiplier has no +1.0).
        static constexpr double kBand[3] = {0.5, 0.75, 1.0};  // "8 kHz", "12 kHz", "16 kHz" of a 32 kHz voice
        for (unsigned t = 0; t < 3; ++t) {
            for (unsigned p = 0; p < 128; ++p) {
                const double phase = p / 128.0;
                double weight[4], sum = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    const double d = double(k) - 1.0 - phase;
                    weight[k] = kBand[t] * sinc(kBand[t] * d) * sinc(d / 2.0);
                    sum += weight[k];
                }
                int32_t q[4], total = 0;
                unsigned largest = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    q[k] = static_cast<int32_t>(std::lround(weight[k] / sum * 32768.0));
                    total += q[k];
                    if (std::abs(q[k]) > std::abs(q[largest])) largest = k;
                }
                q[largest] += 32768 - total;
                for (unsigned k = 0; k < 4; ++k)
                    w[kRomPolyphase - kCoefRomAt + kRomPolyphaseStride * t + 4 * p + k] =
                        static_cast<uint16_t>(std::clamp(q[k], -32768, 32767));
            }
        }
        // The surround's quarter turn: the ideal Hilbert transformer of an even length, its centre
        // between taps 63 and 64 (all taps 1 / (pi t) at the half-integer t from it, odd about it),
        // under a Blackman window, times 1/sqrt 2 (the surround goes into each of left and right
        // 3 dB down, as Dolby Surround's matrix puts it). Tap k is for the sample k steps old.
        for (unsigned k = 0; k < kRomSurroundTaps; ++k) {
            const double t = double(k) - (kRomSurroundTaps - 1) / 2.0;
            const double x = 2.0 * pi * double(k) / double(kRomSurroundTaps - 1);
            const double window = 0.42 - 0.5 * std::cos(x) + 0.08 * std::cos(2.0 * x);
            const double h = window / (pi * t) * 0.70710678118654752;
            w[kRomSurround - kCoefRomAt + k] = static_cast<uint16_t>(static_cast<int16_t>(std::lround(h * 32768.0)));
        }
    }
};
}  // namespace

const uint16_t* coefficient_rom() {
    static const CoefficientRom rom;
    return rom.w;
}

uint16_t Core::rd_slow(uint16_t a) {
    if (a >= 0xFF00) return hw_read(a);
    // The coefficient ROM: our own tables (a read of it stopped the game: a voice on the polyphase
    // converter, or AX's surround encoder, with the lifted microcode).
    if (a >= kCoefRomAt && a < kCoefRomAt + kCoefRomWords) return coefficient_rom()[a - kCoefRomAt];
    die("the microcode reads data memory at %04X, where there is none", a);
}
void Core::wr_slow(uint16_t a, uint16_t v) {
    if (a >= 0xFF00) return hw_write(a, v);
    die("the microcode writes %04X to data memory at %04X, where there is no RAM", v, a);
}

uint16_t Core::hw_read(uint16_t a) {
    switch (a & 0xFF) {
        case 0xFC: return static_cast<uint16_t>(dsp_mail.load() >> 16);
        case 0xFD: return static_cast<uint16_t>(dsp_mail.load());
        case 0xFE: return static_cast<uint16_t>(cpu_mail.load() >> 16);
        case 0xFF:
            progress = true;
            return static_cast<uint16_t>(cpu_mail.fetch_and(0x7FFFFFFFu));
        case 0xC9: return ifx[0xC9] & ~uint16_t(4);
        case 0xD3: return accelerator_read();
        case 0xD4: return static_cast<uint16_t>(acc_start >> 16);
        case 0xD5: return static_cast<uint16_t>(acc_start);
        case 0xD6: return static_cast<uint16_t>(acc_end >> 16);
        case 0xD7: return static_cast<uint16_t>(acc_end);
        case 0xD8: return static_cast<uint16_t>(acc_current >> 16);
        case 0xD9: return static_cast<uint16_t>(acc_current);
        case 0xDD: return accelerator_sample();
        // DIRQ reads back as last written (the interrupt was raised by the write itself: nothing is
        // left pending). A microcode reading it stopped the game.
        case 0xFB:
        case 0xCB: case 0xCD: case 0xCE: case 0xCF: case 0xD1: case 0xD2: case 0xDA: case 0xDB: case 0xDC: case 0xDE:
        case 0xDF: case 0xEF:
            return ifx[a & 0xFF];
        default:
            if ((a & 0xF0) == 0xA0) return ifx[a & 0xFF];
            die("the microcode reads hardware register %04X (at %04X): not known", a, pc);
    }
}

void Core::hw_write(uint16_t a, uint16_t v) {
    progress = true;
    const unsigned n = a & 0xFF;
    switch (n) {
        case 0xFB:
            ifx[n] = v;
            if ((v & 1) && irq) irq(user);
            return;
        case 0xFC: dsp_mail = (dsp_mail.load() & 0xFFFF) | (uint32_t(v & 0x7FFF) << 16); return;
        case 0xFD: dsp_mail = (dsp_mail.load() & 0x7FFF0000u) | v | 0x80000000u; return;
        case 0xCB:
            ifx[n] = v;
            dma();
            return;
        case 0xD3: accelerator_write(v); return;
        case 0xD4: acc_start = (acc_start & 0xFFFF) | (uint32_t(v) << 16); return;
        case 0xD5: acc_start = (acc_start & 0xFFFF0000u) | v; return;
        case 0xD6: acc_end = (acc_end & 0xFFFF) | (uint32_t(v) << 16); return;
        case 0xD7: acc_end = (acc_end & 0xFFFF0000u) | v; return;
        case 0xD8: acc_current = (acc_current & 0xFFFF) | (uint32_t(v) << 16); return;
        case 0xD9: acc_current = (acc_current & 0xFFFF0000u) | v; return;
        case 0xDA: ifx[n] = v & 0x7Fu; return;
        case 0xDC: acc_samples_stopped = false; ifx[n] = v; return;
        case 0xC9: case 0xCD: case 0xCE: case 0xCF: case 0xD1: case 0xD2: case 0xDB: case 0xDE:
        case 0xDF: case 0xEF:
            ifx[n] = v;
            return;
        default:
            if ((n & 0xF0) == 0xA0) {
                ifx[n] = v;
                return;
            }
            die("the microcode writes %04X to hardware register %04X: not known", v, a);
    }
}

// The AX mixer firmware entries operate on 32-sample batches. Use the
// core's own product, accumulator, and address-register rules so the
// native routines return both the mixed data and the guest register state.
bool Core::run_rom_mixer(uint16_t address) {
    if (address != 0x81F9 && address != 0x845D && address != 0x80E7 && address != 0x8282)
        return false;

    const auto read_next = [&](uint16_t& pointer, uint16_t wrap) {
        const auto value = rd(pointer);
        pointer = ar_inc(pointer, wrap);
        return value;
    };
    const auto write_next = [&](uint16_t& pointer, uint16_t wrap, uint16_t value) {
        wr(pointer, value);
        pointer = ar_inc(pointer, wrap);
    };
    const bool ramp = address == 0x845D || address == 0x8282;
    const auto mix = [&] {
        if (ramp) {
            const auto gain = rd(r.ar1);
            const auto step = rd(ar_inc(r.ar1, r.wr1));
            r.ac0 = set_acl(mov(r.sr, 0), gain);
            r.ac1 = set_acl(mov(r.sr, 0), step);
            r.ix2 = r.ar3;
            for (unsigned i = 0; i < 32; ++i) {
                write_next(r.ar3, r.wr3, acl(r.ac0));
                r.ac0 = add(r.sr, r.ac0, r.ac1);
            }
            write_next(r.ar1, r.wr1, acl(r.ac0));
            r.ix3 = ar_inc(r.ar1, r.wr1);
            r.ar1 = r.ix2;
            r.ar3 = r.ar2;
        } else {
            r.axl1 = read_next(r.ar1, r.wr1);
            r.ar1 = ar_inc(r.ar1, r.wr1);
        }
        for (unsigned i = 0; i < 32; ++i) {
            const auto high = read_next(r.ar2, r.wr2);
            const auto low = read_next(r.ar2, r.wr2);
            const auto mixed = lsl(r.sr, ax(high, low), 16);
            r.axh0 = read_next(r.ar0, r.wr0);
            if (ramp) r.axl1 = read_next(r.ar1, r.wr1);
            r.set_product(mul(r.sr, r.axl1, r.axh0, 2));
            r.ac0 = asr(r.sr, add(r.sr, mixed, r.product()), 16);
            write_next(r.ar3, r.wr3, acm_sat(r.sr, r.ac0));
            write_next(r.ar3, r.wr3, acl(r.ac0));
        }
        r.ac0 = mov(r.sr, r.product());
        r.axl0 = acm_sat(r.sr, r.ac0);
        if (ramp) {
            r.ar1 = r.ix3;
            r.ar3 = r.ix2;
        } else {
            r.axh1 = r.ar3;
        }
    };

    mix();
    if (address == 0x80E7 || address == 0x8282) {
        r.ar0 = r.ix0;
        r.ar2 = r.ix1;
        if (ramp) r.ix1 = r.axl0;
        else {
            r.ar3 = r.ix1;
            r.ix0 = r.axl0;
        }
        mix();
        r.axh1 = r.axl0;
        r.axl0 = ramp ? r.ix1 : r.ix0;
    }
    pc = pop(0);
    return true;
}

void Core::dma() {
    const uint32_t address = (uint32_t(ifx[0xCE]) << 16) | ifx[0xCF];
    const unsigned control = ifx[0xC9] & 3, words = ifx[0xCB] / 2, at = ifx[0xCD];
    // Into instruction memory would change the program under the lifted code: not done. Out of it
    // (a microcode saving its code or tables to main memory) is a copy like any other, which
    // stopped the game before.
    if (control == 2) die("the microcode starts a DMA into its instruction memory (DSCR %04X) at %04X: not handled", ifx[0xC9], pc);
    if (at + words > 0x1000) die("a DSP DMA of %u words at %04X leaves the DSP's RAM", words, at);
    if (!words) return;
    if (!memory) die("a DSP DMA with no main memory to reach");
    uint8_t* p = memory(user, address, words * 2);
    // (A host that can't give that much main memory there says so: before, a null was copied through.)
    if (!p) die("a DSP DMA of %u bytes reaches main memory at %08X, where there is none", words * 2, address);
    dma_bytes += words * 2;
    if (control == 3) {
        for (unsigned i = 0; i < words; ++i) p[2 * i] = static_cast<uint8_t>(iram[at + i] >> 8), p[2 * i + 1] = static_cast<uint8_t>(iram[at + i]);
        return;
    }
    if (dma_hook) dma_hook(user, control, at, words, p);
    // Main memory is big-endian, so every word is turned round: AX moves every voice's parameter
    // block both ways every frame. Eight words at a time where the host has 16-byte vectors
    // (x86-64 always does, and ARM64's NEON), then four within a 64-bit integer, then one.
    uint16_t* d = dram + at;
    unsigned i = 0;
#if defined(QILIN_DSP_SWAP_SSE2)
    const auto* src = control & 1 ? reinterpret_cast<const uint8_t*>(d) : p;
    auto* dst = control & 1 ? p : reinterpret_cast<uint8_t*>(d);
    for (; i + 8 <= words; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 2 * i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 2 * i), _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8)));
    }
#elif defined(QILIN_DSP_SWAP_NEON)
    const auto* src = control & 1 ? reinterpret_cast<const uint8_t*>(d) : p;
    auto* dst = control & 1 ? p : reinterpret_cast<uint8_t*>(d);
    for (; i + 8 <= words; i += 8) vst1q_u8(dst + 2 * i, vrev16q_u8(vld1q_u8(src + 2 * i)));
#endif
    if constexpr (std::endian::native == std::endian::little) {
        constexpr uint64_t kLow = 0x00FF00FF00FF00FFull;
        const auto swap = [](uint64_t v) { return ((v & kLow) << 8) | ((v >> 8) & kLow); };
        if (control & 1) {
            for (; i + 4 <= words; i += 4) {
                uint64_t v;
                std::memcpy(&v, d + i, 8);
                v = swap(v);
                std::memcpy(p + 2 * i, &v, 8);
            }
        } else {
            for (; i + 4 <= words; i += 4) {
                uint64_t v;
                std::memcpy(&v, p + 2 * i, 8);
                v = swap(v);
                std::memcpy(d + i, &v, 8);
            }
        }
    }
    for (; i < words; ++i) {
        if (control & 1) {
            p[2 * i] = static_cast<uint8_t>(d[i] >> 8);
            p[2 * i + 1] = static_cast<uint8_t>(d[i]);
        } else {
            d[i] = static_cast<uint16_t>((p[2 * i] << 8) | p[2 * i + 1]);
        }
    }
}

// accelerator_sample() over a run: ADPCM and PCM from ARAM in loops of their own, anything else
// (a sample from the PCM register, a reserved size or gain) one sample at a time as before.
unsigned Core::accelerator_samples(uint16_t* out, unsigned n) {
    if (acc_samples_stopped) {
        std::fill_n(out, n, uint16_t{0});
        return n;
    }
    const uint16_t format = ifx[0xD1];
    const unsigned decode = (format >> 2) & 3u, size = format & 3u, gain_mode = (format >> 4) & 3u;
    const bool adpcm = decode == 0 && size == 0, pcm = decode == 2 && (size == 1 || size == 2) && gain_mode < 3;
    if (!n || !(adpcm || pcm)) {
        unsigned k = 0;
        while (k < n) {
            out[k++] = accelerator_sample();
            if (acc_sample_exception) break;
        }
        return k;
    }
    progress = true;
    const uint8_t* const ram = aram;
    constexpr uint32_t mask = static_cast<uint32_t>(kAramSize - 1);
    const uint32_t start = acc_start, end = acc_end;
    uint32_t at = acc_current;
    uint16_t predictor_scale = ifx[0xDA], y1 = ifx[0xDB], y2 = ifx[0xDC];
    const auto reg = [&](unsigned at_reg) { return int64_t{std::bit_cast<int16_t>(ifx[at_reg])}; };
    const auto s16 = [](uint16_t v) { return int64_t{std::bit_cast<int16_t>(v)}; };
    uint64_t reads = 0;
    unsigned k = 0;
    bool hit = false;
    if (adpcm) {
        while (k < n) {
            const uint8_t byte = ram[(at / 2) & mask];
            ++reads;
            const int nibble = static_cast<int>((at & 1u) ? byte & 15u : byte >> 4u);
            const unsigned coef = 0xA0u + 2u * ((predictor_scale >> 4) & 7u);
            const int64_t history_1 = reg(coef) * s16(y1), history_2 = reg(coef + 1) * s16(y2);
            const int delta = (nibble < 8 ? nibble : nibble - 16) * (1 << (predictor_scale & 15u));
            const int64_t prediction = (history_1 + history_2 + 1024) >> 11;
            const auto sample = static_cast<uint16_t>(std::clamp<int64_t>(prediction + delta, -32768, 32767));
            uint32_t end_bias = 1;
            ++at;
            if ((end & 15u) == 0 && at == end) {
                at = start + 1;
            } else if ((end & 15u) == 1 && at == end - 1) {
                at = start;
            } else if ((at & 15u) == 0) {  // the next frame's header byte
                predictor_scale = ram[(at / 2) & mask] & 0x7Fu;
                ++reads;
                at += 2;
                end_bias += 2;
            }
            y2 = y1;
            y1 = sample;
            out[k++] = sample;
            if (at == end + end_bias) at = start, hit = true;
            at &= 0xBFFFFFFFu;
            if (hit) break;
        }
    } else {
        constexpr unsigned gain_shift[]{11, 0, 16};
        const unsigned shift = gain_shift[gain_mode];
        const unsigned coef = 0xA0u + 2u * ((predictor_scale >> 4) & 7u);
        const int64_t gain = reg(0xDE), c1 = reg(coef), c2 = reg(coef + 1);
        while (k < n) {
            const int64_t encoded = size == 1 ? int64_t{static_cast<int8_t>(ram[at & mask])}  // (signed, as accelerator_sample's)
                                              : s16(static_cast<uint16_t>((ram[(at * 2) & mask] << 8) | ram[(at * 2 + 1) & mask]));
            ++reads;
            const int64_t scaled = gain * encoded;
            const auto sample = static_cast<uint16_t>((scaled >> shift) + ((c1 * s16(y1)) >> shift) + ((c2 * s16(y2)) >> shift));
            ++at;
            y2 = y1;
            y1 = sample;
            out[k++] = sample;
            if (at == end + 1) at = start, hit = true;
            at &= 0xBFFFFFFFu;
            if (hit) break;
        }
    }
    acc_current = at;
    ifx[0xDA] = predictor_scale;
    ifx[0xDB] = y1;
    ifx[0xDC] = y2;
    aram_reads += reads;
    if (hit) acc_samples_stopped = acc_sample_exception = true;
    return k;
}

// The raw port steps its address a unit at a time; reaching the end address it goes back to the
// start, as the hardware does, and raises nothing (a microcode that streams through a ring of
// ARAM with it, or clears a block and runs one past it, carries on; this stopped the game).
uint16_t Core::accelerator_read() {
    const auto value = accelerator_unit(acc_current, ifx[0xD1] & 3u);
    if (++acc_current >= acc_end) acc_current = acc_start;
    acc_current &= 0xBFFFFFFFu;
    return value;
}

void Core::accelerator_write(uint16_t v) {
    ++aram_writes;
    if ((ifx[0xD1] & 3) != 2) die("the accelerator's raw port is written with format %04X: only words are known", ifx[0xD1]);
    const uint32_t a = acc_current, mask = static_cast<uint32_t>(kAramSize - 1);
    aram[(a * 2) & mask] = static_cast<uint8_t>(v >> 8);
    aram[(a * 2 + 1) & mask] = static_cast<uint8_t>(v);
    if (++acc_current >= acc_end) acc_current = acc_start;
    acc_current &= 0xBFFFFFFFu;
}

}  // namespace qilin::dsp
