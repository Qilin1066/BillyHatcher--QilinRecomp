// A reference interpreter for the lifter's slice, written separately from the
// lifter: from the PowerPC manual's definitions, on the raw instruction word's
// fields, with CR and XER held as the hardware holds them (packed words) and
// memory read and written byte by byte, big-endian. It shares only the
// decoder's identification of the opcode with the lifter, and for floating
// point the arithmetic primitives of rt::fp (rounding, estimates, the bitwise
// single conversions), which have known-answer tests of their own
// (recomp/tests/tests.cpp); what it checks there is the lifter's wiring: the
// operand fields, which half of an FPR is written, flushing, update forms.
#pragma once

#include <cstdint>

#include "decoder.hpp"

namespace qilin::ref {

// Whether an instruction reads the FPSCR back, so that its function keeps it (State::fpscr_live).
bool reads_fpscr(uint32_t word);
// Where a pipe program's hardware registers are: 0xCC000000 up, and a little below, where an update
// form gets to from `lis r23, 0xCC00` alone (a branch went past its ori).
inline bool is_device(uint32_t a) { return a - 0xCBFF0000u < 0x01010000u; }

struct State {
    uint32_t gpr[32] = {};
    uint32_t cr = 0, xer = 0, lr = 0, ctr = 0;
    uint32_t msr = 0, hid0 = 0, hid2 = 0, l2cr = 0, fpscr = 0;
    uint32_t mmcr0 = 0, pmc[4] = {};
    uint32_t dmau = 0;  // the locked cache's DMA_U
    uint32_t gqr[8] = {};
    uint64_t time_base = 0, dec_written_at = 0;
    uint32_t dec_value = 0;
    uint64_t ps0[32] = {}, ps1[32] = {};  // FPRs as bit patterns
    bool reserve = false;
    uint32_t reserve_addr = 0;
    uint8_t* mem = nullptr;  // guest address a is mem[a]
    bool trapped = false;
    // The function being run reads the FPSCR back (an mffs, an mcrfs or a floating-point record
    // form), as the lifter decides it: there its plain arithmetic sets the FPSCR too (CR1 left
    // alone) and its compares FPCC; elsewhere the lifted code leaves them for speed.
    bool fpscr_live = false;
    // Running real code (game.cpp): memory is [lo, hi) and [0, low) only. An
    // access outside them sets `fault` (the load reads 0, the store is
    // dropped), and each store marks its 4 KB page in `dirty` (one byte per
    // page from lo, then one per page of the low range).
    uint32_t lo = 0, hi = 0;  // hi == 0: unchecked
    uint32_t low = 0;
    uint32_t extra = 0, extra_size = 0;  // one more range (the locked cache), not tracked in `dirty`
    bool fault = false;
    uint32_t fault_at = 0;
    uint8_t* dirty = nullptr;
    // Hardware registers (the sequence test's pipe programs): loads and stores of theirs go here (is_device).
    uint32_t (*device_load)(State&, uint32_t a, unsigned n) = nullptr;
    void (*device_store)(State&, uint32_t a, uint32_t v, unsigned n) = nullptr;
};

// Executes one non-branch instruction at pc. Returns false if it isn't one the
// reference knows (the test then fails: every slice instruction must be here).
bool step(State& s, const ppc::Insn& in, uint32_t pc);

// A conditional branch's decision (and its CTR update): taken or not.
bool branch_taken(State& s, uint32_t bo, uint32_t bi);

}  // namespace qilin::ref
