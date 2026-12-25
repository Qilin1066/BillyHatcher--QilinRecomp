// Poll loops: loops that only wait for memory to change under them.
//
// On the console an interrupt handler (or another device) changes that
// memory in the middle of the loop. Lifted code takes interrupts only at
// safe points, so the back edge of such a loop calls hooks->idle, which is
// one (docs/runtime.md, "Interrupts").
//
// A loop is a poll loop when one pass can't tell it from the last: nothing
// that a pass runs stores (except to its own stack frame), calls anything but pure
// functions, or carries a register or stack slot from one pass to the next. (What lies
// between the loop's ends but leaves it, like a time-out's message, doesn't count.) That last
// rule is what tells `while (flag == 0) {}` from `while (*p++) {}`: the
// scan advances a pointer, the poll recomputes everything from memory.
// A false positive costs speed (the hook may sleep up to a millisecond),
// never correctness: an interrupt may arrive at any instruction.
// A loop may read the clock to give up after a while, if it reads something else
// too: one that only waits for time to pass is a delay, often of microseconds.
#pragma once

#include <climits>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "decoder.hpp"

namespace qilin {

// GPRs as bit masks (bit n: rn), XER's carry (kCarry) and the CR fields (cr).
struct RegEffects {
    static constexpr uint64_t kCarry = uint64_t{1} << 32;
    static constexpr uint64_t cr(unsigned field) { return uint64_t{1} << (40 + field); }
    static constexpr uint64_t kCrAll = uint64_t{0xFF} << 40;
    uint64_t reads = 0, writes = 0;
    bool clock = false;  // reads the time base
    // A stack slot (offset from r1) read or written: locals kept in memory
    // carry values between passes just as registers do.
    static constexpr int32_t kNone = INT32_MIN;
    int32_t stack_load = kNone, stack_store = kNone;
};

// The effects on registers of a non-branch instruction, or false if it can do more
// than read memory or the time base and compute into GPRs, CR and the carry: a
// store off the stack, anything with other SPRs, FP, cache, sync or traps.
bool simple_effects(const ppc::Insn& in, RegEffects& e);

// A function's effects when called (`reads`: what it may read of the caller's), if it's pure: only simple
// instructions, branches inside it, returns, and tail calls to pure
// functions, and nothing on the stack (without a frame of its own that is the caller's). `insns(start)` gives a function's instructions (empty if none).
using FunctionInsns = std::function<std::vector<std::pair<uint32_t, ppc::Insn>>(uint32_t)>;
bool pure_function(uint32_t start, const FunctionInsns& insns, RegEffects& e, int depth = 0);

// Is the branch back at `pc` to `target` (within `insns`, by address) a poll
// loop? `pure_call` answers for the functions it calls.
bool poll_loop(std::span<const std::pair<uint32_t, ppc::Insn>> insns, uint32_t target, uint32_t pc,
               const std::function<bool(uint32_t, RegEffects&)>& pure_call);

}  // namespace qilin
