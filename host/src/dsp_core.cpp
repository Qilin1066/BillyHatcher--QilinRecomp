// The DSP's hardware registers, its DMA and the ARAM sample accelerator: the
// slow paths behind dsp_core.hpp.
//
// 0xFFxx, as the microcode uses them (GameCube DSP User's Manual; the raw
// port's behaviour is Dolphin's Accelerator.cpp as fact):
//   C9 DSCR  bit 0 to the CPU, bit 1 instruction memory, bit 2 busy (never: a DMA is done at once)
//   CB DSBL  length in bytes; writing it does the DMA    CD DSPA  word address in the DSP
//   CE/CF    main memory address
//   D1 FORMAT (bits 0-1 the raw port's unit: 0 nibble, 1 byte, 2 word)
//   D3 ACDRAW a unit of ARAM at the current address, which then steps; written, it stores a word
//   D4/D5 start, D6/D7 end, D8/D9 current address (in units; bit 31 is set for writing)
//   DA predictor and scale, DB/DC sample history, DD decoded sample, DE gain, DF PCM input
//   FB DIRQ  bit 0: interrupt the CPU
//   FC/FD    mail to the CPU (FD sets "unread")    FE/FF  mail from the CPU (reading FF takes it)
#include "dsp_core.hpp"

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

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

uint16_t Core::rd_slow(uint16_t a) {
    if (a >= 0xFF00) return hw_read(a);
    if (a < 0x1800) die("the microcode reads the DSP's coefficient ROM at %04X (at %04X): the ROM is not here", a, pc);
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
    if (control & 2) die("the microcode starts a DMA on its instruction memory (DSCR %04X) at %04X: not handled", ifx[0xC9], pc);
    if (at + words > 0x1000) die("a DSP DMA of %u words at %04X leaves the data RAM", words, at);
    if (!words) return;
    if (!memory) die("a DSP DMA with no main memory to reach");
    uint8_t* p = memory(user, address, words * 2);
    dma_bytes += words * 2;
    if (dma_hook) dma_hook(user, control, at, words, p);
    // Main memory is big-endian. Four words at a time, each turned round within a 64-bit
    // integer (a vector loop's worth without one): AX moves every voice's parameter block both
    // ways every frame.
    uint16_t* d = dram + at;
    unsigned i = 0;
    if constexpr (std::endian::native == std::endian::little) {
        constexpr uint64_t kLow = 0x00FF00FF00FF00FFull;
        for (; i + 4 <= words; i += 4) {
            uint64_t v;
            if (control & 1) {
                std::memcpy(&v, d + i, 8);
                v = ((v & kLow) << 8) | ((v >> 8) & kLow);
                std::memcpy(p + 2 * i, &v, 8);
            } else {
                std::memcpy(&v, p + 2 * i, 8);
                v = ((v & kLow) << 8) | ((v >> 8) & kLow);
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

uint16_t Core::accelerator_unit(uint32_t address, uint16_t size) {
    progress = true;
    ++aram_reads;
    const auto byte = [&](uint32_t at) { return aram[at & (kAramSize - 1)]; };
    switch (size) {
        case 0: {
            const auto value = byte(address / 2);
            return (address & 1u) ? value & 15u : value >> 4;
        }
        case 1: return byte(address);
        case 2: return static_cast<uint16_t>((byte(address * 2) << 8) | byte(address * 2 + 1));
        default: die("the accelerator reads with reserved sample size (FORMAT %04X)", ifx[0xD1]);
    }
}

uint16_t Core::accelerator_read() {
    const auto value = accelerator_unit(acc_current, ifx[0xD1] & 3u);
    if (++acc_current >= acc_end)
        die("the accelerator's raw port reached its end address %08X (at %04X): not handled", acc_end, pc);
    return value;
}

uint16_t Core::accelerator_sample() {
    if (acc_samples_stopped) return 0;
    progress = true;
    const auto format = ifx[0xD1];
    const auto decode = (format >> 2) & 3u;
    const auto encoded = (decode & 1u) ? ifx[0xDF] : accelerator_unit(acc_current, format & 3u);
    const auto signed_reg = [&](unsigned reg) { return std::bit_cast<int16_t>(ifx[reg]); };
    const auto predictor_scale = ifx[0xDA];
    const auto coef = 0xA0u + 2u * ((predictor_scale >> 4) & 7u);
    const int64_t history_1 = int64_t(signed_reg(coef)) * signed_reg(0xDB);
    const int64_t history_2 = int64_t(signed_reg(coef + 1)) * signed_reg(0xDC);
    uint32_t end_bias = 1;
    uint16_t sample;
    if (decode == 0) {
        const int nibble = encoded & 15u;
        const int delta = (nibble < 8 ? nibble : nibble - 16) * (1 << (predictor_scale & 15u));
        const auto prediction = (history_1 + history_2 + 1024) >> 11;
        sample = static_cast<uint16_t>(std::clamp<int64_t>(prediction + delta, -32768, 32767));

        ++acc_current;
        // A frame is one header byte followed by fourteen four-bit samples.
        // The two end positions inside a header wrap without raising ACSOV.
        if ((acc_end & 15u) == 0 && acc_current == acc_end) {
            acc_current = acc_start + 1;
        } else if ((acc_end & 15u) == 1 && acc_current == acc_end - 1) {
            acc_current = acc_start;
        } else if ((acc_current & 15u) == 0) {
            ifx[0xDA] = accelerator_unit(acc_current / 2, 1) & 0x7Fu;
            acc_current += 2;
            end_bias += 2;
        }
    } else {
        constexpr unsigned gain_shift[]{11, 0, 16};
        const auto gain_mode = (format >> 4) & 3u;
        if (gain_mode >= std::size(gain_shift))
            die("the accelerator reads PCM with reserved gain scale (FORMAT %04X)", format);
        const auto shift = gain_shift[gain_mode];
        const int64_t scaled = int64_t(signed_reg(0xDE)) * std::bit_cast<int16_t>(encoded);
        sample = static_cast<uint16_t>((scaled >> shift) + (history_1 >> shift) + (history_2 >> shift));
        if (decode != 1u) ++acc_current;
    }
    ifx[0xDC] = ifx[0xDB];
    ifx[0xDB] = sample;
    if (acc_current == acc_end + end_bias) {
        acc_current = acc_start;
        acc_samples_stopped = acc_sample_exception = true;
    }
    acc_current &= 0xBFFFFFFFu;
    return sample;
}

void Core::accelerator_write(uint16_t v) {
    ++aram_writes;
    if ((ifx[0xD1] & 3) != 2) die("the accelerator's raw port is written with format %04X: only words are known", ifx[0xD1]);
    const uint32_t a = acc_current, mask = static_cast<uint32_t>(kAramSize - 1);
    aram[(a * 2) & mask] = static_cast<uint8_t>(v >> 8);
    aram[(a * 2 + 1) & mask] = static_cast<uint8_t>(v);
    if (++acc_current >= acc_end)
        die("the accelerator's raw port reached its end address %08X (at %04X): not handled", acc_end, pc);
}

}  // namespace qilin::dsp
