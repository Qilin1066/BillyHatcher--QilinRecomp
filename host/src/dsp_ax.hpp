// The AX microcode of 2003's Dolphin SDK (image hash E2136399, the one Billy Hatcher links),
// written for the job in C++ instead of lifted: the same program as far as anything outside the
// DSP can tell. It runs on a dsp_core.hpp Core like a lifted program (Program::run), so the host's
// glue (mailboxes, the ROM's task loader, captures, the DSP's thread) is the same for both, and
// either can take over from the other at any point where the DSP waits for the CPU.
//
// What is the same: every mail and interrupt to the CPU, every DMA (its registers, order and
// data), the accelerator's registers, and data memory word for word, scratch included, after
// each run. What is not: the DSP's registers, except where the microcode keeps something in one
// across a wait for the CPU (the command list's length, the mails of a task switch), and the
// order of the reads from memory.
//
// The microcode's polyphase sample-rate converter and its command 8 read the coefficient ROM
// inside the DSP, which isn't here (the lifted program stops at the read). The converter is
// written here with filters of its own (a voice set to it plays, close to but not bit for bit
// as the console would; BILLY_AX=check can't compare it); command 8 still stops.
#pragma once

#include "dsp_core.hpp"

namespace qilin::dsp {

inline constexpr uint32_t kAxHash = 0xE2136399u, kAxBytes = 0x1EC0u;
extern const Program kAxNative;

}  // namespace qilin::dsp
