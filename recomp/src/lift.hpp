// The lifter: one guest function to one C++ function over qilin::rt::Cpu
// (runtime/include/qilin/rt/cpu.hpp).
//
// Slice 1 (v0.4.0): integer arithmetic, logic, rotates and shifts, compares
// and the condition register, integer loads and stores (with update, indexed,
// byte-reversed, multiple, string, lwarx/stwcx.), the overflow-enable forms, the
// floating-point and paired-single record forms (CR1 and the FPSCR's exceptions), dcbz
// and the cache hints, LR, CTR, XER and the GQRs, traps, and all branches and
// calls. Anything outside the slice (the system instructions, most privileged
// ones) makes the function a stub that traps with the reason when it's called,
// so nothing is skipped silently (docs/recompiler-core.md).
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cfg.hpp"
#include "decoder.hpp"
#include "idle.hpp"

namespace qilin {

// Registers as a set: what a function and everything it calls may load from the
// Cpu or write back to it. A caller writes back before a call, and reads again
// after it, only its registers in the callee's set: the rest stay in its locals,
// where nothing the callee reaches can see or change them.
struct RegSet {
    uint32_t gpr = 0, fpr0 = 0, fpr1 = 0;  // bit n: rn, ps0 of FPR n, ps1 of FPR n
    uint32_t other = 0;                    // bits 0-7: CR fields 0-7; 8 LR, 9 CTR, 10-12 XER's SO, OV, CA; kWritesGqr
    static constexpr uint32_t kWritesGqr = 1u << 13;  // writes a GQR (mtspr): a caller reads its GQR locals again
    bool all = false;                      // everything: it calls through a pointer, or isn't lifted code
    void add(const RegSet& o) { gpr |= o.gpr, fpr0 |= o.fpr0, fpr1 |= o.fpr1, other |= o.other, all |= o.all; }
    bool operator==(const RegSet&) const = default;
};
// One function's own registers, and the functions it calls, tail-calls or falls into.
struct CallSummary {
    RegSet own;
    std::set<uint32_t> callees;
    uint32_t assigned = 0;  // the GPRs its instructions write (bit n: rn): LiftInput::small_data_fixed
};

struct LiftInput {
    uint32_t start = 0;
    std::vector<std::pair<uint32_t, ppc::Insn>> insns;  // reachable instructions, by address
    std::vector<JumpTable> jtabs;
    std::set<uint32_t> not_calls;                       // `bl` to the next instruction (reads the PC)
    uint32_t falls_into = 0;                            // the next function, if execution runs into it
    std::string name;                                   // its C++ name, if not fn_<start> (a wrapped function's body)
    std::string native_entry;                           // optional guarded C++ path before the lifted body
    bool single_leaf_only = false;                      // single mode for leaf functions only, as before v0.23 (to measure against)
    bool paired_vectors = true;                         // single mode with paired-single work keeps each FPR as one vector (cpu.hpp, ps::V)
    // Nothing in the program writes GQR0 (no mtspr to it, lifted or not; the runtime never does):
    // it keeps the SDK's 0 from reset, floats without a scale, and psq_l and psq_st with it take
    // the float pair without looking at the type (cpu.hpp, psq_load0 and the rest).
    bool gqr0_float = false;
    // Nothing in the program sets XER[SO] or XER[OV]: no overflow-enable form and no mtspr to XER
    // in lifted code (mcrxr only clears them), and the runtime starts both at 0 and never sets
    // them. Both are then 0 wherever lifted code runs: compares and record forms put a constant 0
    // in their SO bit, and nothing keeps, writes back or reads again a copy of either.
    bool xer_sticky_zero = false;
    // Nothing in the program writes r2 or r13 (the EABI's small data bases, set once at start-up):
    // they are these constants wherever lifted code runs, and the code names the values instead
    // of the registers (no local, no write-back; an access off either is to a known address).
    bool small_data_fixed = false;
    uint32_t r2_value = 0, r13_value = 0;
    bool pipe_runs = true;                              // stores known to be the write-gather pipe's go into it straight, a run of them at once (cpu.hpp, pipe_at)
    std::function<bool(uint32_t)> is_function;          // a known function start (tail and call targets)
    std::function<bool(uint32_t)> outside_image;        // not in the DOL's image: a `bla` there goes to the dispatcher
    // What a called function, with all it calls, may touch (close_over_calls); null, or a null
    // answer: everything, and every register goes back and forth around the call.
    std::function<const RegSet*(uint32_t)> callee_regs;
    // A call target that is pure (idle.hpp), with its effects: lets poll loops call getters.
    std::function<bool(uint32_t, RegEffects&)> pure_call;
    // A relocatable module's addis with a high-half relocation into the module (0) or its
    // BSS (1), else -1: the register gets the run-time distance from the lifted placement too.
    std::function<int(uint32_t)> rel_ha;
    // In a relocatable module: its jump tables hold the addresses the game linked it at,
    // so a switch takes off the module's distance (g_rel_delta[0]) before matching.
    bool relocatable = false;
};

struct Lifted {
    bool ok = false;
    std::string code;   // the definition, when ok
    std::string why;    // why not, when !ok: the first instruction outside the slice
    uint32_t why_at = 0;
};

std::string fn_name(uint32_t address);  // "fn_80004000"

// Is this instruction in the current slice?
bool in_slice(const ppc::Insn& in, std::string* why = nullptr);

Lifted lift(const LiftInput& f);

// An FPSCR write that may change the rounding direction (RN, bits 30-31): mtfsf with field 7,
// mtfsfi 7, mtfsb0 and mtfsb1 of bit 30 or 31. The lifted code then runs in the host's own
// rounding direction (cpu.hpp, fp), and every lifted file of the program asks the compiler
// to honour the floating-point environment (strict_fp_preamble): with it left out, constant
// folding and code motion assume round to nearest. A program without one needs neither.
bool changes_rounding(const ppc::Insn& in);
// The text a lifted file starts with (before its includes) when the program changes RN.
std::string strict_fp_preamble();

// For LiftInput::callee_regs: each function's summary, then the sets closed over the call
// graph (a callee with no summary makes its callers' sets "all").
CallSummary summarize(const LiftInput& f);
std::map<uint32_t, RegSet> close_over_calls(const std::map<uint32_t, CallSummary>& summaries);

// The input for one of Cfg's functions.
LiftInput lift_input(const Cfg& cfg, const Function& f);

}  // namespace qilin
