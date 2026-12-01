// A DSP capture: the DSP core, main memory and ARAM as they were when the CPU sent one AX
// frame's command list, and the CPU's mails for that frame, so that the frame can be mixed
// again outside the game (tests/dsp_bench.cpp: timing, profiling, and proof that a change to
// the DSP's host code leaves its output byte for byte the same). Written by the game with
// BILLY_DSP_CAPTURE=<file> (dsp.cpp). The file is game data: keep it out of the repository.
//
// Layout, in the host's byte order (read back only by a build of the same source):
// "BHDSPCAP", the version, the microcode's hash, the core's fields in for_each_field's order,
// main memory (kCaptureMain bytes), ARAM, then the number of mails and the mails.
#pragma once

#include <cstddef>
#include <cstdint>

#include "dsp_core.hpp"

namespace billy::dsp {

inline constexpr char kCaptureMagic[8] = {'B', 'H', 'D', 'S', 'P', 'C', 'A', 'P'};
inline constexpr uint32_t kCaptureVersion = 1;
inline constexpr uint32_t kCaptureMain = 24u << 20;
inline constexpr unsigned kCaptureMails = 3;  // 0xBABE0180, the list's address, the answer to the frame's yield

// Each of the core's fields that a run reads or writes, as (address, bytes). The atomics are
// visited through plain copies by the caller's function (see dsp.cpp and dsp_bench.cpp).
template <class Core_, class F>
void for_each_plain_field(Core_& c, F f) {
    f(&c.r, sizeof c.r);
    f(c.stack, sizeof c.stack);
    f(c.sp, sizeof c.sp);
    f(&c.pc, sizeof c.pc);
    f(&c.waiting, sizeof c.waiting);
    f(&c.progress, sizeof c.progress);
    f(&c.idle_seen, sizeof c.idle_seen);
    f(&c.idle_edge, sizeof c.idle_edge);
    f(&c.idle_regs, sizeof c.idle_regs);
    f(c.idle_stack, sizeof c.idle_stack);
    f(c.idle_sp, sizeof c.idle_sp);
    f(c.ifx, sizeof c.ifx);
    f(&c.acc_start, sizeof c.acc_start);
    f(&c.acc_end, sizeof c.acc_end);
    f(&c.acc_current, sizeof c.acc_current);
    f(&c.acc_samples_stopped, sizeof c.acc_samples_stopped);
    f(&c.acc_sample_exception, sizeof c.acc_sample_exception);
    f(c.dram, sizeof c.dram);
    f(c.iram, sizeof c.iram);
}

}  // namespace billy::dsp
