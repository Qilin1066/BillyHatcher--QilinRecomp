// qilin_seqtest_gen: writes the sequence test's cases as C++ (run at build time; the
// output is compiled into qilin_seqtest).
//
// The differential test (gen.cpp) lifts one instruction at a time, which checks each
// instruction's wiring but none of what the lifter does across instructions: the
// registers kept in locals and written back only where dirty, a call's write-backs cut
// down to what the callee may touch (RegSet), single mode's floats with their "written"
// flags and the double version taking over after a call, the stack's plain accesses,
// the GQR locals, CTR loops and their safe points. Each case here is a small program: a
// caller of random slice instructions with forward branches, conditional returns, a CTR
// loop and calls (or a tail call) to a callee of random instructions, lifted as the
// lifter lifts a game's functions, and run against the reference interpreter.
//
// Memory instructions take their base from registers the programs never write (r1, the
// stack pointer, r2 and r13, the small data bases, and r29-r31), or r27, which only update
// forms move; their index from r28. r25 holds a loop count and r26 a valid GQR value for mtspr.
//
//   qilin_seqtest_gen <out.cpp> [cases] [floating-point cases] [psq cases] [pipe cases] [seed]
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <random>
#include <string>
#include <vector>

#include "decoder.hpp"
#include "lift.hpp"
#include "seq_cases.hpp"

using namespace qilin;
using ppc::Insn;
using ppc::Op;
using ppc::Opnd;

namespace {

using qilin::seqtest::kCaseStride;
using qilin::seqtest::kCalleeOffset;
using qilin::seqtest::kMaxWords;
using qilin::seqtest::kSeqBase;

std::mt19937 g_rng(20261202);
unsigned below(unsigned n) { return static_cast<unsigned>(g_rng() % n); }

bool is_protected(unsigned r) { return r == 1 || r == 2 || r == 13 || r >= 25; }
// The registers instructions compute with: few, so that one's result is often the next one's operand.
unsigned any_gpr() {
    static const unsigned pool[] = {0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    return pool[below(std::size(pool))];
}
unsigned any_fpr() { return below(8) ? below(6) : below(32); }
unsigned base_reg() {
    static const unsigned bases[] = {1, 2, 13, 29, 30, 31};
    return bases[below(6)];
}

uint32_t set_field(uint32_t w, unsigned shift, unsigned v) { return (w & ~(31u << shift)) | ((v & 31u) << shift); }

bool has(const ppc::Spec& s, Opnd o) {
    for (Opnd x : s.operands)
        if (x == o) return true;
    return false;
}
bool updates(const ppc::Spec& s) { return (s.flags & (ppc::kRaNonZero | ppc::kRaNotZeroOrRd)) != 0; }

// The GPR an instruction writes, if any (besides an update form's base).
int gpr_written(const Insn& in) {
    const ppc::Spec& s = ppc::spec(in.op);
    if ((s.flags & ppc::kStore) || in.op == Op::mtmsr || in.op == Op::dcbz_l) return -1;
    if (s.operands[0] == Opnd::rD) return static_cast<int>(in.rd());
    if (s.operands[0] == Opnd::rA) return static_cast<int>(in.ra());
    return -1;
}

// The instructions a program may use: the slice's, but for lmw (it would write the bases).
std::vector<const ppc::Spec*> g_pool;
// The floating-point ones, but the FPSCR's (they end single mode): the programs after the first
// `count` draw three in four instructions from here, so that most of them are single mode, and
// with paired singles among them vector mode (lift.cpp), with scalar single and double
// instructions, calls, loops and the int-to-float idiom mixed in.
std::vector<const ppc::Spec*> g_fp_pool;
bool g_fp_bias = false;
// psq_l, psq_lu, psq_lx, psq_lux and the stores: the programs after those draw half their
// instructions from here and a quarter from the floating-point ones (so vector mode, mostly),
// with a GQR now and then written from r26 between them (seqrun gives these programs GQRs of
// every integer type with a few scales, and values on and around the clamping edges).
std::vector<const ppc::Spec*> g_psq_pool;
bool g_psq_bias = false;

// One random instruction for a program (a callee leaves LR alone: its blr must return).
uint32_t random_insn(bool callee) {
    for (;;) {
        const unsigned draw = g_psq_bias ? below(4) : 0;
        const std::vector<const ppc::Spec*>& pool = g_psq_bias ? (draw < 2 ? g_psq_pool : draw == 2 ? g_fp_pool : g_pool)
                                                               : g_fp_bias && below(4) ? g_fp_pool : g_pool;
        if (g_psq_bias && below(12) == 0) return 0x7C0003A6u | 26u << 21 | ((912u + below(8)) & 31u) << 16 | (912u >> 5) << 11;  // mtspr GQRn, r26
        const ppc::Spec& s = *pool[below(static_cast<unsigned>(pool.size()))];
        uint32_t w = s.match;
        for (Opnd o : s.operands) {
            switch (o) {
            case Opnd::rD: w = set_field(w, 21, any_gpr()); break;
            case Opnd::rA: case Opnd::rA0: w = set_field(w, 16, any_gpr()); break;
            case Opnd::rB: w = set_field(w, 11, any_gpr()); break;
            case Opnd::fD: w = set_field(w, 21, any_fpr()); break;
            case Opnd::fA: w = set_field(w, 16, any_fpr()); break;
            case Opnd::fB: w = set_field(w, 11, any_fpr()); break;
            case Opnd::fC: w = set_field(w, 6, any_fpr()); break;
            default: w |= static_cast<uint32_t>(g_rng()) & ppc::field_mask(o); break;
            }
        }
        // (A floating-point record form only now and then: it keeps its function out of single mode.)
        if (s.flags & ppc::kRc) w |= (s.flags & ppc::kFloat) ? static_cast<uint32_t>(below(32) == 0) : g_rng() & 1;
        if ((s.flags & ppc::kOe) && below(4) == 0) w |= 0x400;  // now and then an overflow-enable form (SO is sticky)
        if (s.op == Op::mfspr || s.op == Op::mtspr || s.op == Op::mftb) {
            // (Not CTR: the loops count with it. Not LR in a callee. A GQR is written from r26.)
            static const unsigned from[] = {1, 8, 9, 22, 268, 269, 912, 913, 914, 915, 916, 917, 918, 919, 920, 952, 953, 1008, 1017};
            static const unsigned to[] = {1, 8, 22, 912, 913, 914, 915, 916, 917, 918, 919, 920, 953, 1008, 1017};
            unsigned n = s.op == Op::mftb ? 268u + below(2) : s.op == Op::mfspr ? from[below(std::size(from))] : to[below(std::size(to))];
            if (s.op == Op::mtspr && callee && n == 8) n = 1;
            w = (w & ~0x001FF800u) | ((n & 31) << 16) | ((n >> 5) << 11);
            if (s.op == Op::mtspr && n >= 912 && n < 920) w = set_field(w, 21, 26);
        }
        // Memory: a protected base and a small displacement, or the index register.
        const bool update = updates(s);
        if (has(s, Opnd::d_rA0)) {
            w = set_field(w, 16, update ? 27 : base_reg());
            const int range = update ? 256 : 512;
            w = (w & 0xFFFF0000u) | (static_cast<uint32_t>(static_cast<int32_t>(below(2 * range + 1)) - range) & 0xFFFFu);
        } else if (has(s, Opnd::psq_d_rA0)) {
            w = set_field(w, 16, update ? 27 : base_reg());
            if (update) w = (w & ~0xFFFu) | (static_cast<uint32_t>(static_cast<int32_t>(below(513)) - 256) & 0xFFFu);
        } else if ((has(s, Opnd::rA) || has(s, Opnd::rA0)) && has(s, Opnd::rB) && (s.flags & (ppc::kLoad | ppc::kStore | ppc::kCache))) {
            if (update) {
                w = set_field(set_field(w, 16, 27), 11, 28);
            } else if (has(s, Opnd::rA0) && below(4) == 0) {
                w = set_field(set_field(w, 16, 0), 11, base_reg());
            } else {
                w = set_field(set_field(w, 16, base_reg()), 11, 28);
            }
        }
        const Insn in = ppc::decode(w);
        if (in.op != s.op || !in_slice(in, nullptr)) continue;
        // (Rarer: a trap or a change of privilege ends most of what follows.)
        if ((in.op == Op::tw || in.op == Op::twi || in.op == Op::mtmsr) && below(4)) continue;
        if (const int r = gpr_written(in); r >= 0 && is_protected(static_cast<unsigned>(r))) continue;
        if (in.op == Op::lwzux || in.op == Op::lbzux || in.op == Op::lhzux || in.op == Op::lhaux || in.op == Op::lwzu || in.op == Op::lbzu ||
            in.op == Op::lhzu || in.op == Op::lhau)
            if (in.rd() == 27) continue;
        return w;
    }
}

// A D-form instruction: primary opcode, the register in bits 6-10, rA and a displacement.
uint32_t d_form(unsigned opcode, unsigned rd, unsigned ra, int32_t d) {
    return opcode << 26 | (rd & 31u) << 21 | (ra & 31u) << 16 | (static_cast<uint32_t>(d) & 0xFFFFu);
}
// The int-to-float idiom (lift.cpp, find_forwards): two stw of a stack slot's words, in either
// order, then lfd of the slot, with what may stand in the way between: other instructions, a
// store into the slot's bytes or next to them, the stored register changed after its stw, a
// word stored twice. The high word is any register's value (not only 0x43300000), the slot
// sometimes not 8-aligned; the caller's forward branches sometimes land in the middle.
std::vector<uint32_t> int_to_float_idiom() {
    const int32_t slot = 4 * static_cast<int32_t>(below(33)) - 64;
    const unsigned hi = any_gpr(), lo = any_gpr(), f = any_fpr();
    std::vector<uint32_t> w;
    auto between = [&] {
        for (unsigned n = below(3); n; --n) {
            switch (below(6)) {
            case 0: w.push_back(random_insn(false)); break;
            case 1: {  // a store near or into the slot: stb, sth, stw, stfs, stfd, or psq_st (W=1, I=0)
                const int32_t at = slot - 8 + static_cast<int32_t>(below(20));
                static const unsigned ops[] = {38, 44, 36, 52, 54};
                const unsigned op = ops[below(5)];
                if (below(6) == 0) w.push_back(60u << 26 | any_fpr() << 21 | 1u << 16 | 1u << 15 | (static_cast<uint32_t>(at) & 0xFFFu));
                else w.push_back(d_form(op, op >= 52 ? any_fpr() : any_gpr(), 1, at));
                break;
            }
            case 2: w.push_back(d_form(14, below(2) ? hi : lo, below(2) ? hi : lo, static_cast<int32_t>(below(65)) - 32)); break;  // addi: a stored register changes
            case 3: w.push_back(d_form(36, any_gpr(), 1, slot + 4 * static_cast<int32_t>(below(2)))); break;  // a word stored again
            default: w.push_back(d_form(32, any_gpr(), 1, slot + 4 * static_cast<int32_t>(below(3)) - 4)); break;  // lwz near or of it
            }
        }
    };
    if (below(2)) w.push_back(d_form(15, hi, 0, 0x4330));  // lis hi, 0x4330 (else whatever hi holds)
    between();
    const bool high_first = below(2);
    w.push_back(d_form(36, high_first ? hi : lo, 1, high_first ? slot : slot + 4));
    between();
    w.push_back(d_form(36, high_first ? lo : hi, 1, high_first ? slot + 4 : slot));
    between();
    w.push_back(d_form(50, f, 1, slot));                                                     // lfd f, slot(r1)
    if (below(2)) w.push_back(63u << 26 | f << 21 | f << 16 | any_fpr() << 11 | 20u << 1);  // fsub f, f, any
    return w;
}

constexpr uint32_t kBlr = 0x4E800020u;
unsigned cond_bo() {
    static const unsigned bos[] = {4, 12, 20};
    return bos[below(3)];
}
// The pipe programs (the last ones): half their instructions are stores to the write-gather pipe,
// 0xCC008000, through r24 (0xCC010000) or r23 (0xCC008000, which update forms move a little), known
// to the lifter where a lis came before on every path and not known where none did (the state has
// them right either way); among them loads and stores of a hardware register that shows the pipe's
// state (r22), and calls through a register (r21): to the callee, or to another function.
bool g_pipe_bias = false;
std::vector<uint32_t> pipe_insns(int region) {
    std::vector<uint32_t> w;
    const auto lis = [&] {
        switch (below(3)) {
        case 0: w.push_back(d_form(15, 24, 0, 0xCC01)); break;                                                      // lis r24, 0xCC01
        case 1: w.push_back(d_form(15, 23, 0, 0xCC00)), w.push_back(d_form(24, 23, 23, 0x8000)); break;             // lis r23, 0xCC00; ori r23, r23, 0x8000
        default: w.push_back(d_form(15, 24, 0, 0xCC01)), w.push_back(d_form(14, 23, 24, -0x8000)); break;           // ... ; addi r23, r24, -0x8000
        }
    };
    const auto store = [&] {
        const bool far_base = below(3) != 0;
        const unsigned ra = far_base ? 24 : 23, at = below(3) ? 0 : below(25);
        const int32_t d = static_cast<int32_t>(at) - (far_base ? 0x8000 : 0);
        switch (below(12)) {
        case 0: case 1: case 2: w.push_back(d_form(38, any_gpr(), ra, d)); break;                  // stb
        case 3: w.push_back(d_form(44, any_gpr(), ra, d)); break;                                  // sth
        case 4: case 5: case 6: w.push_back(d_form(36, any_gpr(), ra, d)); break;                  // stw
        case 7: case 8: w.push_back(d_form(52, any_fpr(), ra, d)); break;                          // stfs
        case 9: w.push_back(d_form(54, any_fpr(), ra, d)); break;                                  // stfd
        case 10:                                                                                   // psq_st, any GQR
            w.push_back(60u << 26 | any_fpr() << 21 | 23u << 16 | below(2) << 15 | (below(2) ? 0u : below(8)) << 12 | (at & 0xFFFu));
            break;
        default: {                                                                                 // an update form, and back
            static const unsigned ops[] = {39, 45, 37, 53, 55};  // stbu, sthu, stwu, stfsu, stfdu
            const unsigned op = ops[below(5)];
            w.push_back(d_form(op, op >= 53 ? any_fpr() : any_gpr(), 23, 4));
            w.push_back(d_form(37, any_gpr(), 23, -4));
            break;
        }
        }
    };
    switch (below(8)) {
    case 0: lis(); break;
    case 1:
        if (below(2)) w.push_back(d_form(below(2) ? 32 : 40, any_gpr(), 22, static_cast<int32_t>(4 * below(8))));  // lwz, lhz of the register
        else w.push_back(d_form(36, any_gpr(), 22, static_cast<int32_t>(4 * below(8))));                           // stw: the pipe's reset
        break;
    case 2: {
        const unsigned bo = below(3) ? 20u : cond_bo() & 12u, bi = below(32);
        if (region != 1 && below(2)) w.push_back(0x7EA903A6u), w.push_back(0x4C000421u | (bo ? bo : 20u) << 21 | bi << 16);  // mtctr r21; bcctrl
        else w.push_back(0x7EA803A6u), w.push_back(0x4C000021u | (bo ? bo : 20u) << 21 | bi << 16);                          // mtlr r21; bclrl
        break;
    }
    default:
        if (below(3) == 0) lis();
        for (unsigned n = 1 + below(7); n; --n) store();
        break;
    }
    return w;
}

uint32_t branch(uint32_t from, uint32_t to, bool link) { return 0x48000000u | ((to - from) & 0x03FFFFFCu) | (link ? 1u : 0u); }
uint32_t bc(unsigned bo, unsigned bi, int32_t words) { return 0x40000000u | (bo << 21) | (bi << 16) | (static_cast<uint32_t>(words * 4) & 0xFFFCu); }

// The callee: random instructions, a conditional return now and then, a forward branch, blr.
std::vector<uint32_t> make_callee() {
    std::vector<uint32_t> w;
    const unsigned n = 1 + below(10);
    for (unsigned k = 0; k < n; ++k) {
        if (below(8) == 0) w.push_back(0x4C000020u | (cond_bo() & 12u) << 21 | below(32) << 16);  // bclr 4/12, bi
        else w.push_back(random_insn(true));
    }
    if (n >= 3 && below(2)) {  // a forward branch over part of it
        const unsigned at = below(n - 1), over = 1 + below(n - at);
        w.insert(w.begin() + at, bc(cond_bo(), below(32), static_cast<int32_t>(over) + 1));
    }
    w.push_back(kBlr);
    return w;
}

// The caller: [A] mtctr r25 [B] bdnz B [C], forward branches that don't enter the loop from
// outside, conditional returns, calls, and blr or a tail call at the end.
std::vector<uint32_t> make_caller(uint32_t start, bool has_callee, uint32_t callee) {
    enum Kind { kPlain, kCall, kLoopTop, kLoopEnd, kEnd };
    struct Entry {
        Kind kind;
        uint32_t word;
        int region;  // 0 before the loop (and its mtctr), 1 its body and bdnz, 2 after it
    };
    std::vector<Entry> e;
    auto block = [&](unsigned n, int region) {
        for (unsigned k = 0; k < n; ++k) {
            if (g_pipe_bias && below(2)) {
                for (uint32_t x : pipe_insns(region)) e.push_back({kPlain, x, region});
                continue;
            }
            const unsigned pick = below(16);
            if (pick == 0 && has_callee) e.push_back({kCall, 0, region});
            else if (pick == 1) e.push_back({kPlain, 0x4C000020u | (cond_bo() & 12u) << 21 | below(32) << 16, region});
            else if (pick == 2) for (uint32_t x : int_to_float_idiom()) e.push_back({kPlain, x, region});
            else e.push_back({kPlain, random_insn(false), region});
        }
    };
    const bool loop = below(3) == 0;
    block(below(10), 0);
    size_t body = 0;
    if (loop) {
        e.push_back({kPlain, 0x7F2903A6u, 0});  // mtctr r25
        body = e.size();
        block(1 + below(6), 1);
        e.push_back({kLoopEnd, 0, 1});
    }
    block(below(loop ? 6 : 12), 2);
    e.push_back({kEnd, 0, 2});
    // Forward branches: inserted before entry `at`, to entry `to`.
    struct Fwd {
        size_t at, to;
        uint32_t bo, bi;
    };
    std::vector<Fwd> fwd;
    for (unsigned k = below(4); k-- > 0;) {
        const size_t at = below(static_cast<unsigned>(e.size())), to = at + 1 + below(static_cast<unsigned>(e.size() - at));
        if (to >= e.size() || !(e[to].region == e[at].region || e[to].region == 2)) continue;
        fwd.push_back({at, to, cond_bo(), below(32)});
    }
    // Layout.
    std::vector<size_t> index(e.size());
    size_t n = 0;
    for (size_t k = 0; k < e.size(); ++k) {
        for (const Fwd& f : fwd) n += f.at == k;
        index[k] = n++;
    }
    std::vector<uint32_t> w(n, 0);
    for (size_t k = 0, pos = 0; k < e.size(); ++k) {
        for (const Fwd& f : fwd)
            if (f.at == k) {
                w[pos] = bc(f.bo, f.bi, static_cast<int32_t>(index[f.to] - pos));
                ++pos;
            }
        const uint32_t pc = start + 4 * static_cast<uint32_t>(pos);
        switch (e[k].kind) {
        case kPlain: w[pos] = e[k].word; break;
        case kCall: w[pos] = branch(pc, callee, true); break;
        case kLoopTop: break;
        case kLoopEnd: w[pos] = bc(16, 0, static_cast<int32_t>(index[body]) - static_cast<int32_t>(pos)); break;  // bdnz
        case kEnd: w[pos] = has_callee && below(4) == 0 ? branch(pc, callee, false) : kBlr; break;
        }
        ++pos;
    }
    return w;
}

LiftInput input_for(uint32_t start, const std::vector<uint32_t>& words, uint32_t callee) {
    LiftInput in;
    in.start = start;
    for (size_t i = 0; i < words.size(); ++i) in.insns.emplace_back(start + 4 * static_cast<uint32_t>(i), ppc::decode(words[i]));
    in.is_function = [callee](uint32_t a) { return callee && a == callee; };
    return in;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println(stderr, "usage: qilin_seqtest_gen <out.cpp> [cases] [floating-point cases] [psq cases] [pipe cases] [seed]");
        return 2;
    }
    const unsigned count = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 1500;
    const unsigned fp_count = argc > 3 ? static_cast<unsigned>(std::atoi(argv[3])) : 600;
    const unsigned psq_count = argc > 4 ? static_cast<unsigned>(std::atoi(argv[4])) : 400;
    const unsigned pipe_count = argc > 5 ? static_cast<unsigned>(std::atoi(argv[5])) : 900;
    if (argc > 6) g_rng.seed(static_cast<unsigned>(std::strtoul(argv[6], nullptr, 10)));
    for (const ppc::Spec& s : ppc::specs()) {
        // (Not lmw, nor the string forms: they write registers from rD on, the bases among them.)
        if (s.op == Op::invalid || (s.flags & ppc::kBranch) || s.op == Op::lmw || s.op == Op::lswi || s.op == Op::lswx || s.op == Op::stswi ||
            s.op == Op::stswx)
            continue;
        Insn bare;
        bare.op = s.op;
        bare.word = s.match;
        if (in_slice(bare, nullptr) || s.op == Op::mfspr || s.op == Op::mtspr || s.op == Op::mftb) g_pool.push_back(&s);
    }
    for (const ppc::Spec* s : g_pool)
        if ((s->flags & ppc::kFloat) && s->op != Op::mffs && s->op != Op::mtfsf && s->op != Op::mtfsfi && s->op != Op::mtfsb0 && s->op != Op::mtfsb1 &&
            s->op != Op::mcrfs)
            g_fp_pool.push_back(s);
    for (const ppc::Spec* s : g_pool)
        if (s->op == Op::psq_l || s->op == Op::psq_lu || s->op == Op::psq_lx || s->op == Op::psq_lux || s->op == Op::psq_st || s->op == Op::psq_stu ||
            s->op == Op::psq_stx || s->op == Op::psq_stux)
            g_psq_pool.push_back(s);
    if (g_psq_pool.size() != 8) {
        std::println(stderr, "seqtest_gen: {} psq instructions in the slice, not 8", g_psq_pool.size());
        return 1;
    }
    unsigned single = 0, vector = 0, runs = 0;
    std::string fns, table;
    for (unsigned k = 0; k < count + fp_count + psq_count + pipe_count; ++k) {
        const unsigned pipe_from = count + fp_count + psq_count;
        g_pipe_bias = k >= pipe_from;
        g_fp_bias = (k >= count && k < count + fp_count) || (g_pipe_bias && k % 3 == 1);  // (single and vector mode among the pipe's too)
        g_psq_bias = (k >= count + fp_count && !g_pipe_bias) || (g_pipe_bias && k % 3 == 2);
        const uint32_t start = kSeqBase + kCaseStride * k, callee = below(3) ? start + kCalleeOffset : 0;
        const std::vector<uint32_t> cw = callee ? make_callee() : std::vector<uint32_t>{};
        const std::vector<uint32_t> w = make_caller(start, callee != 0, callee);
        if (w.size() > kMaxWords || cw.size() > kMaxWords) {
            --k;
            continue;
        }
        // As the lifter lifts a game: each function's summary, closed over the calls, cuts a
        // call's write-backs down to what the callee may touch.
        LiftInput caller_in = input_for(start, w, callee), callee_in = input_for(callee, cw, 0);
        std::map<uint32_t, CallSummary> summaries;
        summaries[start] = summarize(caller_in);
        if (callee) summaries[callee] = summarize(callee_in);
        const std::map<uint32_t, RegSet> effects = close_over_calls(summaries);
        const auto regs = [&effects](uint32_t a) {
            const auto it = effects.find(a);
            return it == effects.end() ? nullptr : &it->second;
        };
        caller_in.callee_regs = regs;
        callee_in.callee_regs = regs;
        // SO, OV, r2 and r13 known, as the lifter has them for a game where nothing sets the
        // first two or writes the others (main.cpp), for half the programs where that holds.
        const auto sets_xer = [](const std::vector<uint32_t>& ws) {
            for (uint32_t x : ws) {
                const Insn in = ppc::decode(x);
                if (((ppc::spec(in.op).flags & ppc::kOe) && in.oe()) || (in.op == Op::mtspr && in.spr() == 1)) return true;
            }
            return false;
        };
        const auto sets_gqr0 = [](const std::vector<uint32_t>& ws) {
            for (uint32_t x : ws)
                if (const Insn in = ppc::decode(x); in.op == Op::mtspr && in.spr() == 912) return true;
            return false;
        };
        const bool constants = !sets_xer(w) && !sets_xer(cw) && below(2);
        for (LiftInput* in : {&caller_in, &callee_in}) {
            in->xer_sticky_zero = in->small_data_fixed = constants;
            in->gqr0_float = constants && !sets_gqr0(w) && !sets_gqr0(cw);
            in->r2_value = seqtest::kSmallData2, in->r13_value = seqtest::kSmallData13;
        }
        std::string words = "{", cwords = "{";
        for (uint32_t x : w) words += std::format("0x{:08X}u,", x);
        for (uint32_t x : cw) cwords += std::format("0x{:08X}u,", x);
        words += "}", cwords += "}";
        if (callee) {
            const Lifted l = lift(callee_in);
            if (!l.ok) {
                std::println(stderr, "seqtest_gen: case {}: callee: {} at {:08X}", k, l.why, l.why_at);
                return 1;
            }
            fns += l.code + "\n";
            single += l.code.contains("float f") || l.code.contains("ps::V q"), vector += l.code.contains("ps::V q");
        }
        const Lifted l = lift(caller_in);
        if (!l.ok) {
            std::println(stderr, "seqtest_gen: case {}: {} at {:08X}", k, l.why, l.why_at);
            return 1;
        }
        fns += l.code + "\n";
        single += l.code.contains("float f") || l.code.contains("ps::V q"), vector += l.code.contains("ps::V q");
        runs += l.code.contains("pipe_at()");
        table += std::format("    {{0x{:08X}u, {}u, {}, {}u, {}, ::qilin::gen::{}, {}, {}}},\n", start, w.size(), words, cw.size(), cwords, fn_name(start),
                             callee ? "::qilin::gen::" + fn_name(callee) : "nullptr", constants);
    }
    std::ofstream f(argv[1], std::ios::binary);
    f << "// Generated by qilin_seqtest_gen: the sequence test's cases.\n"
         "#include \"qilin/rt/cpu.hpp\"\n#include \"seq_cases.hpp\"\n\n"
         "namespace qilin::gen {\nusing namespace ::qilin::rt;\n\n"
      << fns << "}  // namespace qilin::gen\n\nnamespace qilin::seqtest {\nextern const Case kCases[] = {\n" << table
      << std::format("}};\nextern const unsigned kCaseCount = {};\nextern const unsigned kPsqFrom = {};\nextern const unsigned kPipeFrom = {};\n}}  // namespace qilin::seqtest\n",
                     count + fp_count + psq_count + pipe_count, count + fp_count, count + fp_count + psq_count);
    if (!f) {
        std::println(stderr, "seqtest_gen: cannot write {}", argv[1]);
        return 1;
    }
    std::println("seqtest_gen: {} programs; {} functions in single mode, {} of them with paired singles as vectors; {} with runs of stores to the pipe",
                 count + fp_count + psq_count + pipe_count, single, vector, runs);
    return 0;
}
