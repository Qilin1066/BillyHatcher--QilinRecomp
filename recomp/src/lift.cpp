#include "lift.hpp"
#include "idle.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <map>
#include <optional>
#include <string_view>

namespace qilin {

using ppc::Insn;
using ppc::Op;

std::string fn_name(uint32_t address) { return std::format("fn_{:08X}", address); }

namespace {

constexpr unsigned kDec = 22, kTbl = 268, kTbu = 269;
constexpr unsigned kXer = 1, kLr = 8, kCtr = 9, kGqr0 = 912, kHid2 = 920, kHid0 = 1008, kL2cr = 1017;
constexpr unsigned kMmcr0 = 952, kPmc1 = 953, kPmc2 = 954, kMmcr1 = 956, kPmc3 = 957, kPmc4 = 958;
constexpr unsigned kPvr = 287, kDmaU = 922, kDmaL = 923;

constexpr std::string_view supervisor_register(unsigned spr) {
    switch (spr) {
    case kDec: return "c.read_decrementer()";
    case kHid0: return "c.hid0";
    case kHid2: return "c.hid2";
    case kL2cr: return "c.l2cr";
    case kMmcr0: return "c.mmcr0";
    case kMmcr1: return "0u";
    case kPmc1: return "c.pmc[0]";
    case kPmc2: return "c.pmc[1]";
    case kPmc3: return "c.pmc[2]";
    case kPmc4: return "c.pmc[3]";
    case kPvr: return "0x00083214u";  // Gekko's processor version (read only)
    case kDmaU: return "c.dmau";
    case kDmaL: return "c.dmal";
    default: return {};
    }
}

// The mask rlwinm and friends build from MB and ME (IBM bit numbering).
uint32_t rot_mask(unsigned mb, unsigned me) {
    const uint32_t from = 0xFFFFFFFFu >> mb;
    const uint32_t to = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? (from & to) : (from | to);
}

std::string hex(uint32_t v) { return std::format("0x{:08X}u", v); }

// `x` rotated left by n and masked, as the plainest expression: a shift where the mask
// leaves out the bits the rotation brought round, no mask where it keeps everything.
std::string rotated(const std::string& x, unsigned n, uint32_t mask) {
    const uint32_t low = n ? (1u << n) - 1 : 0;  // the bits that came round from the top
    std::string v;
    if (n == 0) v = x;
    else if (!(mask & low)) v = std::format("({} << {})", x, n), mask = (mask == ~low) ? 0xFFFFFFFFu : mask;
    else if (!(mask & ~low)) v = std::format("({} >> {})", x, 32 - n), mask = (mask == low) ? 0xFFFFFFFFu : mask;
    else v = std::format("rotl32({}, {}u)", x, n);
    return mask == 0xFFFFFFFFu ? v : std::format("{} & {}", v, hex(mask));
}

// " + 16u" or " - 16u": an offset added to an address, as a reader would write it.
std::string plus(int32_t v) {
    return v < 0 ? std::format(" - {}u", 0u - static_cast<uint32_t>(v)) : std::format(" + {}u", static_cast<uint32_t>(v));
}

}  // namespace

bool in_slice(const Insn& in, std::string* why) {
    auto no = [&](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    if (!in.valid()) return no(std::format("an invalid word ({:08X})", in.word));
    const ppc::Spec& s = ppc::spec(in.op);
    // (The floating-point and paired-single record forms are lifted: fp::record, in cpu.hpp.)
    if ((s.flags & ppc::kPrivileged) && in.op != Op::mfmsr && in.op != Op::mtmsr && in.op != Op::dcbi)
        return no(std::format("privileged ({})", s.name));
    if (ppc::lmw_loads_base(in)) return no("lmw with its base among the registers loaded");
    switch (in.op) {
    case Op::sc: return no("system call");
    case Op::mftb: return (in.spr() == kTbl || in.spr() == kTbu) || no("invalid time-base selector");
    case Op::eciwx: case Op::ecowx: return no("external control");
    case Op::mfspr: case Op::mtspr: {
        const unsigned n = in.spr();
        if (in.op == Op::mfspr && (n == kTbl || n == kTbu)) return true;
        if (n == kXer || n == kLr || n == kCtr || (n >= kGqr0 && n < kGqr0 + 8) ||
            !supervisor_register(n).empty())
            return true;
        return no(std::format("special-purpose register {}", n));
    }
    default: return true;
    }
}

namespace {

// Accesses through the stack pointer, r1 plus a displacement, as the stack's (cpu.hpp, read32_stack
// and the rest): plain memory without the test for the slow range. In an instruction's text, a
// "read32(m, r1 + 8u)" (or "r1 - 16u", or "r1" alone) becomes "read32_stack(m, r1 + 8u)".
// The same for the EABI's small data bases, r2 and r13 (set once at start-up to the middle of
// the small data areas, in MEM1): the game's constants and globals, a tenth of its accesses.
// Were either ever in the slow range, the access would fault on the unbacked mirror, as loudly.
std::string stack_accesses(std::string s) {
    static constexpr std::string_view kNames[] = {"read8", "read16", "read32", "read64", "write8", "write16", "write32", "write64"};
    for (const std::string_view base : {std::string_view("(m, r1"), std::string_view("(m, r2"), std::string_view("(m, r13")})
    for (size_t at = s.find(base); at != std::string::npos; at = s.find(base, at + 1)) {
        const size_t after = at + base.size();
        if (after >= s.size()) break;
        bool plain = s[after] == ')' || s[after] == ',';
        if (!plain && (s.compare(after, 3, " + ") == 0 || s.compare(after, 3, " - ") == 0)) {
            size_t k = after + 3;
            while (k < s.size() && s[k] >= '0' && s[k] <= '9') ++k;
            plain = k > after + 3 && k + 1 < s.size() && s[k] == 'u' && (s[k + 1] == ')' || s[k + 1] == ',');
        }
        if (!plain) continue;
        for (std::string_view n : kNames)
            if (at >= n.size() && std::string_view(s).substr(at - n.size(), n.size()) == n &&
                (at == n.size() || !(std::isalnum(static_cast<unsigned char>(s[at - n.size() - 1])) || s[at - n.size() - 1] == '_'))) {
                s.insert(at, "_stack");
                at += 6;
                break;
            }
    }
    // The same where the address is named first: "{ const uint32_t ea = r1 + 272u; write64(m, ea, ...); }"
    // (a prologue's stfd and psq_st of the registers it saves, stwu, lmw and stmw, and their
    // loads in the epilogue). Inside that block, each access through ea is the stack's.
    static constexpr std::string_view kEaNames[] = {"read8", "read16", "read32", "read64", "write8", "write16", "write32", "write64",
                                                    "psq_load", "psq_store", "psq_load_s", "psq_store_s", "psq_load_v", "psq_store_v",
                                                    "psq_load0", "psq_store0", "psq_load_s0", "psq_store_s0", "psq_load_v0", "psq_store_v0"};
    static constexpr std::string_view kHead = "{ const uint32_t ea = r1";
    for (size_t at = s.find(kHead); at != std::string::npos; at = s.find(kHead, at + 1)) {
        size_t k = at + kHead.size();
        if (s.compare(k, 3, " + ") == 0 || s.compare(k, 3, " - ") == 0) {
            const size_t digits = k + 3;
            k = digits;
            while (k < s.size() && s[k] >= '0' && s[k] <= '9') ++k;
            if (k == digits || k >= s.size() || s[k] != 'u') continue;
            ++k;
        }
        if (k >= s.size() || s[k] != ';') continue;
        size_t end = k, depth = 1;  // the block's closing brace
        while (++end < s.size() && depth) depth += s[end] == '{' ? 1 : s[end] == '}' ? -1 : 0;
        std::string block = s.substr(k, end - k);
        for (size_t p = 0; p < block.size(); ++p) {
            if (block.compare(p, 12, "is_slow_n(ea") == 0 && (p == 0 || !(std::isalnum(static_cast<unsigned char>(block[p - 1])) || block[p - 1] == '_'))) {
                block.replace(p, 9, "is_slow_stack");
                continue;
            }
            for (std::string_view n : kEaNames) {
                if (block.compare(p, n.size(), n) != 0 || (p > 0 && (std::isalnum(static_cast<unsigned char>(block[p - 1])) || block[p - 1] == '_')))
                    continue;
                const size_t q = p + n.size();
                if (block.compare(q, 7, "(m, ea,") == 0 || block.compare(q, 7, "(m, ea)") == 0) {
                    block.insert(q, "_stack");
                } else if (n.starts_with("write") && block.compare(q, 7, "(c, ea,") == 0) {  // stwu and the like
                    block.replace(q, 2, "_stack(m");
                } else {
                    continue;
                }
                p = q;
                break;
            }
        }
        s.replace(k, end - k, block);
    }
    return s;
}

// ---- single mode (cpu.hpp, "single mode"): a function whose floating point
// is all single precision keeps its FPR halves as floats. Halves are bits of
// a mask: ps0 of FPR n is bit n, ps1 bit 32 + n.
constexpr uint64_t F0(unsigned n) { return uint64_t{1} << n; }
constexpr uint64_t P1(unsigned n) { return uint64_t{1} << (32 + n); }
constexpr uint64_t FP(unsigned n) { return F0(n) | P1(n); }

bool uses_fpr(Op op) {
    for (ppc::Opnd o : ppc::spec(op).operands)
        if (o == ppc::Opnd::fD || o == ppc::Opnd::fA || o == ppc::Opnd::fB || o == ppc::Opnd::fC) return true;
    return false;
}

// The halves a single-mode instruction reads and writes. False for a
// floating-point instruction single mode doesn't have (double arithmetic,
// lfd and stfd, the conversions to integers, frsqrte: their values aren't
// single-precision ones).
bool single_effect(const Insn& in, uint64_t& use, uint64_t& def) {
    const unsigned d = in.rd(), a = in.ra(), b = in.rb(), c = in.rc_reg();
    use = def = 0;
    switch (in.op) {
    case Op::fadds: case Op::fsubs: case Op::fdivs: use = F0(a) | F0(b), def = FP(d); return true;
    case Op::fmuls: use = F0(a) | F0(c), def = FP(d); return true;
    case Op::fmadds: case Op::fmsubs: case Op::fnmadds: case Op::fnmsubs: use = F0(a) | F0(b) | F0(c), def = FP(d); return true;
    case Op::frsp: case Op::fres: use = F0(b), def = FP(d); return true;
    case Op::fmr:
        if (d == b) return true;  // (a move to itself reads and writes nothing: the emitter names no float for it)
        use = F0(b), def = F0(d);
        return true;
    case Op::fneg: case Op::fabs: case Op::fnabs: use = F0(b), def = F0(d); return true;  // ps1 stays
    case Op::fsel: use = F0(a) | F0(b) | F0(c), def = F0(d); return true;
    case Op::fcmpu: case Op::fcmpo: case Op::ps_cmpu0: case Op::ps_cmpo0: use = F0(a) | F0(b); return true;
    case Op::ps_cmpu1: case Op::ps_cmpo1: use = P1(a) | P1(b); return true;
    case Op::lfs: case Op::lfsx: case Op::lfsu: case Op::lfsux: def = FP(d); return true;
    case Op::stfs: case Op::stfsx: case Op::stfsu: case Op::stfsux: use = F0(d); return true;
    case Op::psq_l: case Op::psq_lu: case Op::psq_lx: case Op::psq_lux: def = FP(d); return true;
    case Op::psq_st: case Op::psq_stu: use = in.psq_w() ? F0(d) : FP(d); return true;
    case Op::psq_stx: case Op::psq_stux: use = in.psqx_w() ? F0(d) : FP(d); return true;
    case Op::ps_add: case Op::ps_sub: case Op::ps_div: use = FP(a) | FP(b), def = FP(d); return true;
    case Op::ps_mul: use = FP(a) | FP(c), def = FP(d); return true;
    case Op::ps_muls0: use = FP(a) | F0(c), def = FP(d); return true;
    case Op::ps_muls1: use = FP(a) | P1(c), def = FP(d); return true;
    case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub: case Op::ps_sel:
        use = FP(a) | FP(b) | FP(c), def = FP(d);
        return true;
    case Op::ps_madds0: use = FP(a) | FP(b) | F0(c), def = FP(d); return true;
    case Op::ps_madds1: use = FP(a) | FP(b) | P1(c), def = FP(d); return true;
    case Op::ps_sum0: use = F0(a) | P1(b) | P1(c), def = FP(d); return true;
    case Op::ps_sum1: use = F0(a) | P1(b) | F0(c), def = FP(d); return true;
    case Op::ps_merge00: use = F0(a) | F0(b), def = FP(d); return true;
    case Op::ps_merge01: use = F0(a) | P1(b), def = FP(d); return true;
    case Op::ps_merge10: use = P1(a) | F0(b), def = FP(d); return true;
    case Op::ps_merge11: use = P1(a) | P1(b), def = FP(d); return true;
    case Op::ps_mr: case Op::ps_neg: case Op::ps_abs: case Op::ps_nabs: case Op::ps_res: case Op::ps_rsqrte:
        use = FP(b), def = FP(d);
        return true;
    default: return false;
    }
}

// Instructions whose result isn't a single-precision value (an estimate, an
// integer's bits, double arithmetic): in single mode their destination is one
// of the function's doubles, both halves, as in double mode.
bool makes_double(Op op) {
    switch (op) {
    case Op::frsqrte: case Op::fctiw: case Op::fctiwz: case Op::fadd: case Op::fsub: case Op::fmul: case Op::fdiv:
    case Op::fmadd: case Op::fmsub: case Op::fnmadd: case Op::fnmsub:
        return true;
    default: return false;
    }
}
// The FPRs an instruction names (bit n: FPR n), and those it reads (all but a non-store's fD).
uint32_t fprs_named(const Insn& in, bool sources_only = false) {
    uint32_t m = 0;
    const bool store = (ppc::spec(in.op).flags & ppc::kStore) != 0;
    for (ppc::Opnd o : ppc::spec(in.op).operands) {
        if (o == ppc::Opnd::fD && (!sources_only || store)) m |= 1u << in.rd();
        if (o == ppc::Opnd::fA) m |= 1u << in.ra();
        if (o == ppc::Opnd::fB) m |= 1u << in.rb();
        if (o == ppc::Opnd::fC) m |= 1u << in.rc_reg();
    }
    return m;
}

// What single mode needs to know of a function: whether it can be lifted so,
// the halves it reads before writing them (they must hold single-precision
// values on entry, or the double version runs instead), and before each
// instruction the halves it has written on every path there and on some path
// (what to write back on the ways out: a half only read keeps its register).
//
// A function may also call, and save and restore FPRs as doubles (stfd, lfd):
// what a compiler's prologue and epilogue do around paired-single code. After
// a call every half is the Cpu's again, and after lfd that register's ps0
// (`kill`); the halves read later as singles are fetched again there, and if
// one doesn't hold a single-precision value the double version takes over
// from that very point (`resume`, a number the double version switches on).
struct SingleInfo {
    bool ok = false;
    uint64_t live_in = 0, flags = 0;   // flags: halves written on some paths only, somewhere
    std::vector<uint64_t> must, may;   // per instruction
    std::vector<uint64_t> def, kill, need;  // per instruction; need: the halves to fetch again after it
    std::vector<unsigned> resume;      // per instruction: where the double version takes over after it (0: nowhere): a call, or fres of a double
    std::vector<bool> call;            // per instruction: a call
    unsigned resumes = 0;
    // Doubles in the Cpu: a value that isn't a single (makes_double's results, what lfd loads,
    // a move of either) stays in the Cpu's register, where double mode would have it, and is
    // read from there as a double; nothing fetches or checks it. `cpu`: per instruction, the
    // halves (ps0 only) that hold such a value on every path there. `mixed`: the instructions
    // that read one, or make one (lifted with the double helpers).
    std::vector<uint64_t> cpu;
    std::vector<bool> mixed;
    std::vector<uint64_t> store_cpu;  // per store: the halves it takes as the register stands (not all ours)
};

// fcmpo and ps_cmpo0/1, which also note an unordered compare in VXVC (fp::compare's argument).
const char* ordered(Op op) { return op == Op::fcmpo || op == Op::ps_cmpo0 || op == Op::ps_cmpo1 ? "true" : "false"; }

bool double_store(Op op) { return op == Op::stfd || op == Op::stfdx || op == Op::stfdu || op == Op::stfdux; }
bool double_load(Op op) { return op == Op::lfd || op == Op::lfdx || op == Op::lfdu || op == Op::lfdux; }

SingleInfo analyse_single(const LiftInput& f) {
    SingleInfo info;
    const size_t n = f.insns.size();
    if (n == 0 || f.insns[0].first != f.start) return info;
    if (std::ranges::any_of(f.jtabs, &JumpTable::guessed)) return info;  // (rare: doubles do)
    std::map<uint32_t, size_t> index;
    for (size_t k = 0; k < n; ++k) index[f.insns[k].first] = k;
    std::map<uint32_t, const JumpTable*> tables;
    for (const JumpTable& t : f.jtabs) tables[t.at] = &t;
    std::vector<uint64_t> use(n), def(n), kill(n, 0);
    std::vector<bool> is_fp(n, false), doubled(n, false);  // a floating-point instruction; one that makes a double
    info.call.assign(n, false);
    std::vector<std::vector<size_t>> succ(n), pred(n);
    for (size_t k = 0; k < n; ++k) {
        const auto& [a, in] = f.insns[k];
        // A floating-point record form works out its FPSCR from doubles (fp::record): double mode.
        if ((ppc::spec(in.op).flags & (ppc::kFloat | ppc::kRc)) == (ppc::kFloat | ppc::kRc) && in.rc()) return info;
        // So does one that reads the FPSCR back (its arithmetic keeps it: Emitter::fpscr_live_), or
        // writes it (a new rounding direction: its FPRs pass through fp::pin, doubles).
        if (in.op == Op::mcrfs || in.op == Op::mffs || in.op == Op::mtfsf || in.op == Op::mtfsfi || in.op == Op::mtfsb0 ||
            in.op == Op::mtfsb1)
            return info;
        if (double_store(in.op)) {
            if (f.single_leaf_only) return info;
            // (reads the register as it stands, single or not: no use, no definition)
        } else if (double_load(in.op)) {
            if (f.single_leaf_only) return info;
            kill[k] = F0(in.rd());
        } else if (uses_fpr(in.op) || in.op == Op::ps_cmpu0 || in.op == Op::ps_cmpo0 || in.op == Op::ps_cmpu1 || in.op == Op::ps_cmpo1) {
            is_fp[k] = true;
            if (makes_double(in.op) || in.op == Op::stfiwx) {
                if (f.single_leaf_only) return info;
                use[k] = fprs_named(in, true);  // (ps0 of each source)
                if (in.op != Op::stfiwx) kill[k] = F0(in.rd()), doubled[k] = true;
            } else if (!single_effect(in, use[k], def[k])) {
                return info;
            }
        }
        const bool branch = in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr;
        // A call comes back with every register the callee's. (A conditional call would leave
        // them ours on one path only: no single mode then; compilers don't emit one.)
        if (branch && in.lk() && !(in.op == Op::b && f.not_calls.contains(a)) && !(in.op == Op::bc && in.branch_target(a) == a + 4)) {
            if (f.single_leaf_only || (in.op != Op::b && (in.rd() & 0x14) != 0x14)) return info;
            kill[k] = ~uint64_t{0};  // ... or only the halves the callee, with all it calls, may touch
            if (in.op == Op::b && f.callee_regs)
                if (const RegSet* t = f.callee_regs(in.branch_target(a)); t && !t->all) kill[k] = uint64_t{t->fpr1} << 32 | t->fpr0;
            info.call[k] = true;
        }
        bool next = !Cfg::is_terminator(in);
        if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
            if (const auto it = index.find(in.branch_target(a)); it != index.end()) succ[k].push_back(it->second);
        }
        if (const auto it = tables.find(a); it != tables.end()) {
            for (uint32_t t : it->second->targets)
                if (const auto ti = index.find(t); ti != index.end()) succ[k].push_back(ti->second);
            next = false;
        }
        if (next && k + 1 < n && f.insns[k + 1].first == a + 4) succ[k].push_back(k + 1);
    }
    for (size_t k = 0; k < n; ++k)
        for (size_t t : succ[k]) pred[t].push_back(k);
    // The doubles in the Cpu, forwards to a fixed point: on every path (cpu) and on some (maybe).
    // lfd and makes_double make one; a move of one (fmr and the sign changes, fsel picking from
    // one) is one; a single result ends one; a call leaves it where it is.
    const auto move_from = [](const Insn& in) -> uint64_t {
        switch (in.op) {
        case Op::fmr: case Op::fneg: case Op::fabs: case Op::fnabs: return F0(in.rb());
        case Op::fsel: return F0(in.rb()) | F0(in.rc_reg());
        default: return 0;
        }
    };
    std::vector<uint64_t> cpu(n, ~uint64_t{0}), maybe(n, 0);
    const auto after = [&](size_t k, uint64_t c) {
        const Insn& in = f.insns[k].second;
        if (double_load(in.op) || doubled[k] || (move_from(in) & c)) return c | F0(in.rd());
        return c & ~def[k];
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = 0; k < n; ++k) {
            uint64_t must = k == 0 || pred[k].empty() ? 0 : ~uint64_t{0}, may = 0;
            for (size_t p : pred[k]) must &= after(p, cpu[p]), may |= after(p, maybe[p]);
            if (must != cpu[k] || may != maybe[k]) cpu[k] = must, maybe[k] = may, changed = true;
        }
    }
    // Each instruction reads a half as a float, or (always the same way) a double in the Cpu.
    info.mixed.assign(n, false);
    bool any = false;
    for (size_t k = 0; k < n; ++k) {
        const Insn& in = f.insns[k].second;
        if (!is_fp[k]) continue;
        const uint64_t read = use[k] & cpu[k];
        if ((use[k] | move_from(in)) & maybe[k] & ~cpu[k]) return info;  // a float on some paths, a double on others
        if (read && (ppc::spec(in.op).flags & ppc::kPaired)) return info;  // (paired singles stay with floats)
        if (doubled[k] || in.op == Op::stfiwx || read || (move_from(in) & cpu[k])) {
            info.mixed[k] = true;
            if (move_from(in) & cpu[k]) {
                if (in.op == Op::fsel && (move_from(in) & ~cpu[k])) return info;  // (one choice a float, the other a double)
                def[k] = 0, kill[k] = F0(in.rd()), doubled[k] = true;
            }
            use[k] &= ~read;
        } else {
            any = any || use[k] || def[k];
        }
    }
    if (!any) return info;  // (nothing would be done in floats)
    // Written by the function on every path to an instruction (a "must"
    // analysis: start from everything and narrow), and on some path: forwards
    // to a fixed point. An instruction nothing here leads to (there should be
    // none) assumes the least: nothing surely written, anything possibly.
    uint64_t all_defs = 0;
    for (size_t k = 0; k < n; ++k) all_defs |= def[k];
    info.must.assign(n, ~uint64_t{0});
    info.may.assign(n, 0);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = 0; k < n; ++k) {
            uint64_t must = k == 0 || pred[k].empty() ? 0 : ~uint64_t{0};
            uint64_t may = k != 0 && pred[k].empty() ? all_defs : 0;
            for (size_t p : pred[k]) must &= (info.must[p] | def[p]) & ~kill[p], may |= (info.may[p] | def[p]) & ~kill[p];
            if (must != info.must[k] || may != info.may[k]) info.must[k] = must, info.may[k] = may, changed = true;
        }
    }
    // A store of a half this run hasn't written (or not on every path) stores the register as it
    // stands, as stfd does: the Cpu's own value, single or not, where it isn't ours. Then nothing
    // need check it on entry or fetch it again after a call: a prologue saving the caller's FPRs,
    // or a value stored again after the calls in between.
    info.store_cpu.assign(n, 0);
    for (size_t k = 0; k < n; ++k)
        if (is_fp[k] && !info.mixed[k] && (ppc::spec(f.insns[k].second.op).flags & ppc::kStore)) {
            info.store_cpu[k] = use[k] & ~info.must[k];
            use[k] &= info.must[k];
        }
    for (size_t k = 0; k < n; ++k) info.flags |= info.may[k] & ~info.must[k];
    // Read before written on some path from the entry: liveness, backwards to a fixed point.
    std::vector<uint64_t> live(n, 0);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = n; k-- > 0;) {
            uint64_t out = 0;
            for (size_t t : succ[k]) out |= live[t];
            const uint64_t in = use[k] | (out & ~def[k] & ~kill[k]);
            if (in != live[k]) live[k] = in, changed = true;
        }
    }
    info.live_in = live[0];
    info.need.assign(n, 0);
    info.resume.assign(n, 0);
    for (size_t k = 0; k < n; ++k) {
        if (!kill[k]) continue;
        for (size_t t : succ[k]) info.need[k] |= live[t] & kill[k];
        // A double in the Cpu read later as a float (on a path where it's read as one) would send
        // the double version in every time: no single mode then.
        if (info.need[k] && !info.call[k]) return info;
        if (info.need[k]) info.resume[k] = ++info.resumes;
    }
    // fres of a double in the Cpu: a NaN's estimate is that NaN made quiet, the double's whole
    // payload in both halves, which a float can't hold; the double version takes over after it then.
    for (size_t k = 0; k < n; ++k)
        if (info.mixed[k] && f.insns[k].second.op == Op::fres) info.resume[k] = ++info.resumes;
    // Likewise frsp of a value this function didn't make: the compiler put it there because the
    // value is a double (an argument, or what a call returned).
    for (size_t k = 0; k < n; ++k)
        if (const Insn& in = f.insns[k].second; in.op == Op::frsp && !info.mixed[k] && !(info.must[k] & F0(in.rb()))) return info;
    info.def = std::move(def);
    info.kill = std::move(kill);
    info.cpu = std::move(cpu);
    info.ok = true;
    return info;
}

// The registers whose local may differ from the Cpu's copy ("dirty"): only those need writing
// back. A local is clean where it was loaded from the Cpu (on entry, after a call reads the
// callee's part back) or written back, until the function writes it: then nothing need store
// it again before a call or a way out. Bits: g, GPR n is bit n, CR field n bit 32 + n; f, ps0
// of FPR n bit n, ps1 bit 32 + n (double mode's locals); LR, CTR, XER's SO, OV and CA bits 40-44 of g.
struct Regs {
    uint64_t g = 0, f = 0;
    Regs& operator|=(const Regs& o) { return g |= o.g, f |= o.f, *this; }
    bool operator==(const Regs&) const = default;
};

// The locals an emitted line assigns (`r3 = ...`, `cr0 = ...`, `f1 = t;`, `ctr -= 1u` is a special's):
// what the text says, so it can't disagree with the code it describes. Out-parameters are noted
// by the emitter (psq_load's halves).
Regs assigned(const std::string& line) {
    Regs d;
    auto ident = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_'; };
    for (size_t p = line.find('='); p != std::string::npos; p = line.find('=', p + 1)) {
        if (p + 1 < line.size() && line[p + 1] == '=') {  // ==
            ++p;
            continue;
        }
        size_t e = p;  // the end of the target: before " = " or " op= "
        if (e > 0 && std::string_view("+-|&^").contains(line[e - 1])) --e;
        if (e == 0 || line[e - 1] != ' ') continue;  // (so not <=, >=, !=: the space comes before the operator)
        size_t b = --e;  // the identifier: [b, e)
        while (b > 0 && ident(line[b - 1])) --b;
        if (b == e || (b > 0 && (line[b - 1] == '.' || line[b - 1] == ':' || line[b - 1] == '>' || line[b - 1] == ']'))) continue;
        const std::string_view id = std::string_view(line).substr(b, e - b);
        auto number = [&](size_t from, unsigned& n) {
            if (from >= id.size()) return false;
            n = 0;
            for (size_t k = from; k < id.size(); ++k) {
                if (id[k] < '0' || id[k] > '9') return false;
                n = n * 10 + static_cast<unsigned>(id[k] - '0');
            }
            return true;
        };
        unsigned n;
        constexpr std::string_view kSpecials[] = {"lr", "ctr", "so", "ov", "ca"};
        for (unsigned k = 0; k < 5; ++k)
            if (id == kSpecials[k]) d.g |= uint64_t{1} << (40 + k);
        if (id.starts_with("cr") && number(2, n) && n < 8) d.g |= uint64_t{1} << (32 + n);
        else if (id[0] == 'r' && number(1, n) && n < 32) d.g |= uint64_t{1} << n;
        else if (id[0] == 'f' && number(1, n) && n < 32) d.f |= uint64_t{1} << n;
        else if (id[0] == 'p' && number(1, n) && n < 32) d.f |= uint64_t{1} << (32 + n);
    }
    if (line.contains("add_carry(") || line.contains("sraw(")) d.g |= uint64_t{1} << 44;  // (CA, an out-parameter)
    return d;
}

// Each instruction's successors in the function (calls go on to the next instruction).
std::vector<std::vector<size_t>> successors(const LiftInput& f) {
    const size_t n = f.insns.size();
    std::map<uint32_t, size_t> index;
    for (size_t k = 0; k < n; ++k) index[f.insns[k].first] = k;
    std::map<uint32_t, const JumpTable*> tables;
    for (const JumpTable& t : f.jtabs) tables[t.at] = &t;
    std::vector<std::vector<size_t>> succ(n);
    for (size_t k = 0; k < n; ++k) {
        const auto& [a, in] = f.insns[k];
        bool next = !Cfg::is_terminator(in);
        if ((in.op == Op::b || in.op == Op::bc) && !in.lk())
            if (const auto it = index.find(in.branch_target(a)); it != index.end()) succ[k].push_back(it->second);
        if (const auto it = tables.find(a); it != tables.end()) {
            for (uint32_t t : it->second->targets)
                if (const auto ti = index.find(t); ti != index.end()) succ[k].push_back(ti->second);
            next = false;
        }
        if (next && k + 1 < n && f.insns[k + 1].first == a + 4) succ[k].push_back(k + 1);
    }
    return succ;
}

// ---- doubles from the stack's words (Emitter::find_forwards) ----
// A store through the stack pointer by displacement, without update: its offset from r1 and
// its width (a paired store's, the most it can write). False for any other store.
bool stack_store(const Insn& in, int32_t& offset, unsigned& width) {
    if (in.ra() != 1) return false;
    offset = in.simm();
    switch (in.op) {
    case Op::stb: width = 1; return true;
    case Op::sth: width = 2; return true;
    case Op::stw: case Op::stfs: width = 4; return true;
    case Op::stfd: width = 8; return true;
    case Op::psq_st: offset = in.psq_d(), width = 8; return true;
    default: return false;
    }
}
// Not a store, branch or call, and leaves memory and r1 alone: what may stand between a stack
// slot's stores and its load. (A load's slow way reads a hardware register: none writes MEM1.)
bool keeps_stack(const Insn& in) {
    const ppc::Spec& s = ppc::spec(in.op);
    if (s.flags & (ppc::kBranch | ppc::kStore | ppc::kPrivileged | ppc::kCache | ppc::kSync)) return false;
    switch (in.op) {
    case Op::sc: case Op::tw: case Op::twi: case Op::mtspr: case Op::lmw: case Op::lswi: case Op::lswx: case Op::lwarx:
    case Op::eciwx: case Op::ecowx:
        return false;
    default: break;
    }
    // The GPR it writes: its first operand where that's rD or rA, and an update form's base.
    if ((s.operands[0] == ppc::Opnd::rD && in.rd() == 1) || (s.operands[0] == ppc::Opnd::rA && in.ra() == 1)) return false;
    return !((s.flags & (ppc::kRaNonZero | ppc::kRaNotZeroOrRd)) && in.ra() == 1);
}

class Emitter {
public:
    // With `single`, the function in single mode (the caller has checked it can be).
    // `resume`: for the double version behind a single-mode one, the points it can take over at.
    // `twin`: this is the double version behind a single-mode function (local to its file).
    // `vectors`: single mode keeps each FPR's halves as one vector (cpu.hpp, ps::V).
    explicit Emitter(const LiftInput& f, const SingleInfo* single = nullptr, const SingleInfo* resume = nullptr, bool twin = false,
                     bool vectors = false)
        : f_(f), single_(single), resume_(resume && resume->resumes ? resume : nullptr), twin_(twin), vec_(single && vectors),
          name_((f.name.empty() ? fn_name(f.start) : f.name) + (twin ? "_d" : "")) {
        for (const auto& [a, in] : f.insns) {
            present_.insert(a);
            // The function reads the FPSCR back: mffs and mcrfs, and the record forms (CR1 copies
            // its sticky OX and VX).
            if (in.op == Op::mffs || in.op == Op::mcrfs ||
                ((ppc::spec(in.op).flags & (ppc::kFloat | ppc::kRc)) == (ppc::kFloat | ppc::kRc) && in.rc()))
                fpscr_live_ = true;
        }
        for (const JumpTable& t : f.jtabs) tables_[t.at] = &t;
    }

    Lifted run() {
        Lifted out;
        for (const auto& [a, in] : f_.insns) {
            std::string why;
            if (!in_slice(in, &why)) {
                out.why = why;
                out.why_at = a;
                return out;
            }
        }
        // Labels: every branch target inside the function.
        for (const auto& [a, in] : f_.insns) {
            if ((in.op == Op::b || in.op == Op::bc) && !(in.lk() && f_.not_calls.contains(a))) {
                const uint32_t t = in.branch_target(a);
                if (present_.contains(t) && !in.lk()) labels_.insert(t);
            }
            if (auto it = tables_.find(a); it != tables_.end())
                for (uint32_t t : it->second->targets) labels_.insert(t);
        }
        find_forwards();
        defs_.assign(f_.insns.size(), Regs{});
        pieces_.assign(f_.insns.size(), Piece{});
        kind_.assign(f_.insns.size(), kPlain);
        callee_.assign(f_.insns.size(), 0);
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            const auto& [a, in] = f_.insns[k];
            cur_ = k;
            if (labels_.contains(a)) pieces_[k].label = std::format("L_{:08X}:\n", a);
            std::string& after = pieces_[k].after;
            std::string line;
            if (!insn(a, in, line)) {
                out.why = error_;
                out.why_at = a;
                return out;
            }
            if (const auto s = kept_.find(k); s != kept_.end())  // (a stw whose word an lfd takes: the value kept)
                line.insert(line.size() - 1, std::format(" stk{} = {};", s->second, R(in.rd())));
            line = stack_accesses(std::move(line));
            uses_memory_ = uses_memory_ || line.contains("(m, ");
            defs_[k] |= assigned(line);
            pieces_[k].text = std::move(line);
            if (single_ && single_->call[k]) after += after_call();
            if (resume_ && resume_->resume[k]) after += std::format("R_{}:\n", resume_->resume[k]);
            const bool last = k + 1 == f_.insns.size();
            const uint32_t next = last ? 0 : f_.insns[k + 1].first;
            if (!Cfg::is_terminator(in) && !(tables_.contains(a)) && (last || next != a + 4)) {
                // Execution continues past this instruction into code that isn't the next one we have.
                if (f_.falls_into == a + 4) {
                    after += std::format("    {} {}(c); return;\n", sync_out(), fn_name(a + 4));
                    callees_.insert(a + 4);
                } else {
                    out.why = std::format("execution runs on to {:08X}", a + 4);
                    out.why_at = a;
                    return out;
                }
            }
        }
        if (f_.pipe_runs) pipe_runs();
        std::string body;
        for (const Piece& p : pieces_) body += p.label + p.text + p.after;
        std::string enter;
        if (resume_) {
            enter = "    switch (resume) {";
            for (unsigned r = 1; r <= resume_->resumes; ++r) enter += std::format(" case {0}: goto R_{0};", r);
            enter += " default: break; }\n";
        }
        body += polls_;  // (the body ends in a return or a jump: nothing falls into the safe points' blocks)
        find_dirty();
        out.code = std::format("{}void {}(Cpu& c{}) {{\n{}{}{}{}}}\n", twin_ ? "QILIN_TWIN static " : "", name_,
                               resume_ ? ", unsigned resume" : "", twin_ ? "" : f_.native_entry,
                               prologue(), enter, body);
        out.ok = true;
        return out;
    }

private:
    // ---- stores to the write-gather pipe ----
    // GX writes its commands to one address, 0xCC008000, a byte, a halfword or a word at a time: a
    // game's drawing is tens of thousands of such stores a picture. The address is in a register
    // set a few instructions before (lis r4, 0xCC01, then -0x8000(r4)), so the lifter can know it.
    //
    // What each register is known to hold before an instruction, whatever path led there.
    using Knowns = std::array<std::optional<uint32_t>, 32>;
    void step(Knowns& v, size_t k) const {
        const Insn& in = f_.insns[k].second;
        const uint32_t simm = static_cast<uint32_t>(in.simm());
        std::optional<uint32_t> made;
        unsigned to = 32;
        switch (in.op) {
        case Op::addi: case Op::addis: {
            const uint32_t n = in.op == Op::addi ? simm : simm << 16;
            to = in.rd();
            if (in.ra() == 0) made = n;
            else if (v[in.ra()]) made = *v[in.ra()] + n;
            break;
        }
        case Op::ori:
            to = in.ra();
            if (v[in.rd()]) made = *v[in.rd()] | in.uimm();
            break;
        case Op::or_:
            if (in.rd() == in.rb()) to = in.ra(), made = v[in.rd()];
            break;
        case Op::stbu: case Op::sthu: case Op::stwu: case Op::stfsu: case Op::stfdu:
            to = in.ra();
            if (v[in.ra()]) made = *v[in.ra()] + simm;
            break;
        case Op::psq_stu:
            to = in.ra();
            if (v[in.ra()]) made = *v[in.ra()] + static_cast<uint32_t>(in.psq_d());
            break;
        default: break;
        }
        uint32_t gone = static_cast<uint32_t>(defs_[k].g);
        if (kind_[k] == kReadAll || (kind_[k] == kPlain && pieces_[k].text.contains("@IN"))) gone = ~0u;  // (a conditional call, a poll loop)
        if (kind_[k] == kCall) {
            const RegSet* t = regs_of(callee_[k]);
            gone |= t && !pieces_[k].text.contains("@IN@") ? t->gpr : ~0u;
        }
        for (unsigned n = 0; n < 32; ++n)
            if (gone >> n & 1) v[n].reset();
        if (to < 32) v[to] = made;
    }
    std::vector<Knowns> find_known() const {
        const size_t n = f_.insns.size();
        const auto succ = successors(f_);
        std::vector<Knowns> in(n);
        std::vector<bool> reached(n, false);
        std::vector<size_t> work;
        const auto enter = [&](size_t k) { if (k < n && !reached[k]) reached[k] = true, work.push_back(k); };
        enter(0);
        if (resume_)  // (the double version is entered in the middle too)
            for (size_t k = 0; k + 1 < n; ++k)
                if (resume_->resume[k]) enter(k + 1);
        while (!work.empty()) {
            const size_t k = work.back();
            work.pop_back();
            Knowns v = in[k];
            step(v, k);
            for (size_t t : succ[k]) {
                if (!reached[t]) {
                    reached[t] = true, in[t] = v, work.push_back(t);
                    continue;
                }
                bool changed = false;
                for (unsigned r = 0; r < 32; ++r)
                    if (in[t][r] && in[t][r] != v[r]) in[t][r].reset(), changed = true;
                if (changed) work.push_back(t);
            }
        }
        for (size_t k = 0; k < n; ++k)
            if (!reached[k]) in[k] = {};
        return in;
    }
    // The store at `k` as one into the pipe through the local `pipe`, where its address is the
    // pipe's; its size in bytes, or 0 if it's anything else.
    unsigned pipe_store(size_t k, const Knowns& known) {
        const Insn& in = f_.insns[k].second;
        int32_t disp = in.simm();
        unsigned size = 0;
        const char* name = nullptr;
        switch (in.op) {
        case Op::stb: case Op::stbu: size = 1, name = "write8(m, "; break;
        case Op::sth: case Op::sthu: size = 2, name = "write16(m, "; break;
        case Op::stw: case Op::stwu: case Op::stfs: case Op::stfsu: size = 4, name = "write32(m, "; break;
        case Op::stfd: case Op::stfdu: size = 8, name = "write64(m, "; break;
        case Op::psq_st: case Op::psq_stu: size = in.psq_w() ? 4 : 8, name = "psq_store", disp = in.psq_d(); break;
        default: return 0;
        }
        if (in.ra() == 0 || !known[in.ra()]) return 0;
        const uint32_t at = *known[in.ra()] + static_cast<uint32_t>(disp);
        if ((at & ~31u) != 0xCC008000u || (at & 31u) + size > 32) return 0;
        std::string& s = pieces_[k].text;
        const size_t p = s.find(name);
        if (p == std::string::npos || s.find("(m, ", s.find("(m, ") + 1) != std::string::npos) return 0;
        const size_t open = s.find("(m, ", p), comma = s.find(", ", open + 4);
        if (open == std::string::npos || comma == std::string::npos) return 0;
        if (std::string_view(name) == "psq_store") {  // psq_store_v(m, ea, ... -> psq_pipe_v(m, pipe, ea, ...
            s.insert(open + 4, "pipe, ");
            s.replace(p, 9, "psq_pipe");
        } else {  // write32(m, r5 - 32768u, r0) -> pipe_put32(pipe, r0)
            s.replace(p, comma + 2 - p, std::format("pipe_put{}(pipe, ", size * 8));
        }
        return size;
    }
    // Whether `text` may stand between two stores to the pipe of one run, made ready for it: only
    // arithmetic, and accesses to memory by one address, before which the pipe goes on if it must
    // (cpu.hpp, pipe_before). Nothing that leaves the function, waits or can be interrupted: that
    // is where another piece of code could look at the pipe, and there the run has ended.
    static bool within_run(std::string& text) {
        for (const std::string_view w : {"@", "goto ", "return", "hooks", "stwcx", "lwarx", "(c)", "(c,", "_slow"})
            if (text.contains(w)) return false;
        static constexpr std::string_view kAccesses[] = {"read8", "read16", "read32", "read64", "write8", "write16", "write32", "write64", "psq_load", "psq_store",
                                                         "psq_load_s", "psq_store_s", "psq_load_v", "psq_store_v", "zero_block",
                                                         "psq_load0", "psq_store0", "psq_load_s0", "psq_store_s0", "psq_load_v0", "psq_store_v0"};
        const auto word = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
        std::string address;
        size_t first = std::string::npos;
        bool stack = false, store = false;
        for (size_t p = text.find("(m, "); p != std::string::npos; p = text.find("(m, ", p + 1)) {
            size_t b = p;
            while (b > 0 && word(text[b - 1])) --b;
            std::string_view name = std::string_view(text).substr(b, p - b);
            if (name.ends_with("_stack")) {
                stack = true;
                continue;
            }
            if (std::ranges::find(kAccesses, name) == std::end(kAccesses)) return false;
            size_t e = p + 4;
            while (e < text.size() && text[e] != ',' && text[e] != ')' && text[e] != '(') ++e;
            if (e == text.size() || text[e] == '(') return false;
            const std::string a = text.substr(p + 4, e - p - 4);
            if (!address.empty() && a != address) return false;
            if (address.empty()) address = a, first = b;
            store = store || !(name.starts_with("read") || name.starts_with("psq_load"));
        }
        if (address.empty()) {
            if (stack) text.insert(0, "    pipe_before(c, pipe);\n");
            return true;
        }
        size_t at = 0;
        if (address == "ea") {  // named first: "{ const uint32_t ea = r4 + 8u; ..."
            static constexpr std::string_view kHead = "{ const uint32_t ea = ";
            const size_t head = text.find(kHead);
            if (head == std::string::npos) return false;
            at = text.find(';', head) + 1;
            if (at > first) return false;
            const size_t end = text.rfind(" }");
            if (end == std::string::npos || end < first) return false;
            if (store) text.insert(end, " pipe_after(pipe, ea);");
            text.insert(at, " pipe_before(c, pipe, ea);");
            return true;
        }
        if (text.find(';') < first || text.find("ea") < first) return false;
        text.insert(0, std::format("    pipe_before(c, pipe, {});\n", address));
        if (store) text += std::format("    pipe_after(pipe, {});\n", address);
        return true;
    }
    // Stores to the pipe that follow each other in a block become one run: `pipe = pipe_at()` before
    // the first, pipe_end after the last. One alone is a run too (it saves the test of its address
    // and two calls).
    void pipe_runs() {
        const std::vector<Knowns> known = find_known();
        size_t from = 0, last = 0;  // a run under way: its first and latest store
        unsigned bytes = 0;         // (0: none)
        std::vector<std::pair<size_t, std::string>> between;  // the pieces since the latest store, made ready
        const auto end_run = [&] {
            if (bytes) {
                uses_pipe_ = true;
                pieces_[from].text.insert(0, "    pipe = pipe_at();\n");
                pieces_[last].text += "    pipe_end(c, pipe);\n";
            }
            bytes = 0;
            between.clear();
        };
        for (size_t k = 0; k < pieces_.size(); ++k) {
            Piece& p = pieces_[k];
            if (!p.label.empty()) end_run();
            if (const unsigned size = kind_[k] == kPlain ? pipe_store(k, known[k]) : 0) {
                if (bytes + size > kPipeRunMost) end_run();
                if (!bytes) from = k;
                for (auto& [j, text] : between) pieces_[j].text = std::move(text);
                between.clear();
                last = k, bytes += size;
            } else if (bytes) {
                std::string text = p.text;
                if (kind_[k] == kPlain && within_run(text)) between.emplace_back(k, std::move(text));
                else end_run();
            }
            if (!p.after.empty()) end_run();
        }
        end_run();
    }

    // Register uses, recorded as the body is emitted.
    std::string R(unsigned n) {
        if (f_.small_data_fixed && (n == 2 || n == 13)) return hex(n == 2 ? f_.r2_value : f_.r13_value);  // (LiftInput::small_data_fixed)
        gprs_.insert(n);
        return std::format("r{}", n);
    }
    std::string RA0(unsigned n) { return n == 0 ? "0u" : R(n); }
    std::string F(unsigned n) {  // an FPR's ps0 (in vector mode, a value: writes go through Q)
        fprs_.insert(n);
        return vec_ ? std::format("ps::lo(q{})", n) : std::format("f{}", n);
    }
    std::string P(unsigned n) {  // an FPR's ps1
        ps1s_.insert(n);
        return vec_ ? std::format("ps::hi(q{})", n) : std::format("p{}", n);
    }
    std::string Q(unsigned n) {  // vector mode: an FPR's two halves
        fprs_.insert(n), ps1s_.insert(n);
        return std::format("q{}", n);
    }
    std::string CR(unsigned n) {
        crs_.insert(n);
        return std::format("cr{}", n);
    }
    std::string SO() { return f_.xer_sticky_zero ? "0u" : use("so"); }  // (LiftInput::xer_sticky_zero)
    std::string OV() { return f_.xer_sticky_zero ? "0u" : use("ov"); }
    std::string CA() { return use("ca"); }
    std::string LR() { return use("lr"); }
    std::string CTR() { return use("ctr"); }
    // A GQR the psq instructions use, kept in a local: read on entry and after a call that may
    // write it (RegSet::kWritesGqr), written through to the Cpu and the local by mtspr. A GQR
    // only written (the SDK's setters) has no local.
    std::string GQR(unsigned n) {
        gqrs_.insert(n);
        return std::format("gqr{}", n);
    }
    std::string use(const char* n) {
        specials_.insert(n);
        return n;
    }
    // A psq_l or psq_st helper's call at ea (cpu.hpp): `name` with GQR i's number and value, or,
    // for GQR0 in a program that never writes it (LiftInput::gqr0_float), its float form ("psq_load0").
    std::string psq(const char* name, unsigned i, bool w, const std::string& regs) {
        if (i == 0 && f_.gqr0_float) return std::format("{}0(m, ea, {}, {})", name, w, regs);
        return std::format("{}(m, ea, {}, {}, {}, {})", name, i, GQR(i), w, regs);
    }

    std::string prologue() {
        std::string p;
        for (unsigned n : gprs_) p += std::format("    uint32_t r{0} = c.r[{0}];\n", n);
        for (unsigned n : crs_) p += std::format("    uint32_t cr{0} = (c.cr >> {1}) & 15u;\n", n, 28 - 4 * n);
        if (single_) {
            // Floats, written back only where written (the ways out say which); the halves read
            // first come from the registers, which must hold single-precision values for that.
            // In vector mode one vector for both halves.
            if (vec_) {
                std::set<unsigned> all = fprs_;
                all.insert(ps1s_.begin(), ps1s_.end());
                for (unsigned n : all) p += std::format("    ps::V q{0} = ps::zero();\n", n);
            } else {
                for (unsigned n : fprs_) p += std::format("    float f{0} = 0.0f;\n", n);
                for (unsigned n : ps1s_) p += std::format("    float p{0} = 0.0f;\n", n);
            }
            // The halves written on some paths only: which of them this run has written, one bit
            // each (ps0 of FPR n is bit n, ps1 bit 32 + n).
            if (single_->flags) p += "    uint64_t written = 0;\n";
            if (single_->live_in) {
                std::string all;
                for (unsigned h = 0; h < 64; ++h)
                    if (single_->live_in & (uint64_t{1} << h))
                        all += std::format("{}int({})", all.empty() ? "" : " & ", fetch_half(h));
                p += std::format("    if (!({})) [[unlikely]] {{ {}; return; }}\n", all, twin(0));
            }
        } else {
            for (unsigned n : fprs_) p += std::format("    double f{0} = c.ps0[{0}];\n", n);
            for (unsigned n : ps1s_) p += std::format("    double p{0} = c.ps1[{0}];\n", n);
        }
        if (uses_memory_) p += "    const Mem m{c.mem, c};\n";  // (cpu.hpp, Mem)
        if (uses_pipe_) p += "    uint8_t* pipe;\n";  // (cpu.hpp, pipe_at)
        for (unsigned n = 0; n < kept_count_; ++n) p += std::format("    uint32_t stk{} = 0;\n", n);
        for (unsigned n : gqrs_) p += std::format("    uint32_t gqr{0} = c.gqr[{0}];\n", n);
        if (specials_.contains("lr")) p += "    uint32_t lr = c.lr;\n";
        if (specials_.contains("ctr")) p += "    uint32_t ctr = c.ctr;\n";
        if (specials_.contains("so")) p += "    uint32_t so = c.xer_so;\n";
        if (specials_.contains("ov")) p += "    uint32_t ov = c.xer_ov;\n";
        if (specials_.contains("ca")) p += "    uint32_t ca = c.xer_ca;\n";
        return p;
    }
    // What an instruction does to the Cpu's copy of the registers (find_dirty): nothing; a call
    // that reads back the callee's part (callee_); one that reads back everything.
    enum Kind : uint8_t { kPlain, kCall, kReadAll };
    // The dirty registers before each instruction, forwards to a fixed point over the function's
    // paths (a union: dirty on some path is dirty). Nothing is dirty on entry; an instruction
    // nothing leads to (there should be none) assumes everything is.
    void find_dirty() {
        const size_t n = f_.insns.size();
        const auto succ = successors(f_);
        std::vector<bool> reached(n, false);
        if (n) reached[0] = true;
        for (size_t k = 0; k < n; ++k)
            for (size_t t : succ[k]) reached[t] = true;
        din_.assign(n, Regs{});
        for (size_t k = 0; k < n; ++k)
            if (!reached[k]) din_[k] = Regs{~uint64_t{0}, ~uint64_t{0}};
        auto after = [&](size_t k) {
            Regs d = din_[k];
            d |= defs_[k];
            if (kind_[k] == kReadAll) return Regs{};
            if (kind_[k] == kCall) {
                if (const RegSet* t = regs_of(callee_[k])) {
                    d.g &= ~(uint64_t{t->gpr} | uint64_t{t->other & 0x1FFFu} << 32);  // (CR fields, then LR, CTR, SO, OV, CA)
                    d.f &= ~(uint64_t{t->fpr0} | uint64_t{t->fpr1} << 32);
                } else {
                    d = Regs{};
                }
            }
            return d;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = 0; k < n; ++k) {
                const Regs d = after(k);
                for (size_t t : succ[k]) {
                    Regs u = din_[t];
                    u |= d;
                    if (!(u == din_[t])) din_[t] = u, changed = true;
                }
            }
        }
    }

    // Written back before anything outside the function can see the state
    // (calls, returns, traps); read again after a call. The text is a
    // placeholder until the function's uses are known.
    // `callee`: before a call to it, only what it (and all it calls) may touch goes back.
    const RegSet* regs_of(uint32_t callee) const {
        const RegSet* t = callee && f_.callee_regs ? f_.callee_regs(callee) : nullptr;
        return t && !t->all ? t : nullptr;
    }
    std::string sync_out(uint64_t except = 0, uint32_t callee = 0) {
        const std::string head = callee ? std::format("@OUT:{:08X}#{}@", callee, cur_) : std::format("@OUT#{}@", cur_);
        if (!single_) return head;
        // Single mode: the halves written on every path here go back as doubles, those written on
        // some paths if this run wrote them, the rest are the registers' own still.
        std::string s = head + " ";
        if (const RegSet* t = regs_of(callee)) except |= ~(uint64_t{t->fpr1} << 32 | t->fpr0);
        // In vector mode a register whose two halves both go back unconditionally goes as one
        // conversion of the pair (cpu.hpp, ps::put).
        uint64_t done = 0;
        if (vec_)
            for (unsigned n = 0; n < 32; ++n) {
                const uint64_t both = FP(n);
                if ((single_->must[cur_] & single_->may[cur_] & both) != both || (except & both)) continue;
                fprs_.insert(n), ps1s_.insert(n);
                s += std::format("ps::put(c.ps0[{0}], c.ps1[{0}], q{0}); ", n);
                done |= both;
            }
        for (unsigned h = 0; h < 64; ++h) {
            const uint64_t bit = uint64_t{1} << h;
            if (!(single_->may[cur_] & bit) || ((except | done) & bit)) continue;
            (h < 32 ? fprs_ : ps1s_).insert(h & 31);
            const std::string store = std::format("c.ps{}[{}] = fp::to_d({}); ", h < 32 ? 0 : 1, h & 31, half(h));
            if (!(single_->must[cur_] & bit)) flags_read_ |= bit;
            s += (single_->must[cur_] & bit) ? store : std::format("if (written & 0x{:X}ull) {}", bit, store);
        }
        return s;
    }
    std::string half(unsigned h) const {
        if (vec_) return std::format("ps::{}(q{})", h < 32 ? "lo" : "hi", h & 31);
        return std::format("{}{}", h < 32 ? 'f' : 'p', h & 31);
    }
    // A half fetched from the Cpu's register, true if it holds a single-precision value.
    std::string fetch_half(unsigned h) const {
        if (vec_) return std::format("ps::fetch_{}(c.ps{}[{}], q{})", h < 32 ? "lo" : "hi", h < 32 ? 0 : 1, h & 31, h & 31);
        return std::format("fp::to_f_exact(c.ps{}[{}], {})", h < 32 ? 0 : 1, h & 31, half(h));
    }
    // Single mode: after writing these halves, their "written" flags (those that have one).
    std::string wrote(uint64_t halves, bool written = true) const {
        const uint64_t m = halves & single_->flags;
        if (!m) return {};
        if (written) return std::format(" written |= 0x{:X}ull;", m);
        return m == single_->flags ? std::string(" written = 0;") : std::format(" written &= ~0x{:X}ull;", m);
    }
    // The double version, entered at the start (0) or taking over at a resume point.
    std::string twin(unsigned resume) const {
        return single_->resumes ? std::format("{}_d(c, {})", name_, resume) : std::format("{}_d(c)", name_);
    }
    // Single mode: these halves, now the Cpu's, as floats again; the double version takes over
    // from here if one isn't a single-precision value. `out`: what to write back first.
    std::string fetch(uint64_t halves, const std::string& out) {
        if (!halves) return {};
        std::string all;
        for (unsigned h = 0; h < 64; ++h)
            if (halves & (uint64_t{1} << h)) {
                (h < 32 ? fprs_ : ps1s_).insert(h & 31);
                all += std::format("{}int({})", all.empty() ? "" : " & ", fetch_half(h));
            }
        return std::format(" if (!({})) [[unlikely]] {{ {}{}; return; }}", all, out, twin(single_->resume[cur_]));
    }
    // Single mode, after a call's line: the halves the callee may have touched are the Cpu's (the
    // call wrote ours back). If the double version must take over, everything else goes back first:
    // the call only wrote the callee's part.
    std::string after_call() {
        const uint64_t kill = single_->kill[cur_], need = single_->need[cur_];
        const std::string s = wrote(kill, false) + (need ? fetch(need, sync_out(kill)) : std::string());
        return s.empty() ? s : "   " + s + "\n";
    }
    std::string sync_in() { return "@IN@"; }

    // The int-to-float idiom: a compiler converts an integer by storing it and 0x43300000 as the
    // two words of a stack slot, loading the slot with lfd and subtracting the magic constant.
    // Loaded straight back, the double waits for the stores to reach memory (a host can't
    // forward a narrower store, let alone two, into a wider load). Where stw through r1 stored a
    // word of the slot before the lfd on every way to it (in the run of instructions just
    // before it, with no resume point or call after it, r1 unchanged, no other store that can
    // reach the word, and every label in between entered only from in between: branches that
    // skip forward within the run, the if-then-else a loop body makes of a few conditional
    // updates, are no way around the store; a store through another register can't reach the
    // word where the function never makes a pointer into its frame, frame_private), the lfd takes that word from the value stored,
    // kept in a local at the stw (the register may change after it); the stores still happen.
    // A word not stored so (often the high one, stored once before a loop) is read from memory
    // as a word of its own, there and then.
    static constexpr size_t kForwardWindow = 32;  // instructions looked back from the lfd
    // The branches into each label (instruction indices): b and bc to it, and a jump table's dispatch.
    std::map<uint32_t, std::vector<size_t>> entries_;
    void find_entries() {
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            const auto& [a, in] = f_.insns[k];
            if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) entries_[in.branch_target(a)].push_back(k);
            if (auto it = tables_.find(a); it != tables_.end())
                for (uint32_t t : it->second->targets) entries_[t].push_back(k);
        }
    }
    // Whether every way into instruction k's run from the store at j passes through j: each label
    // after j up to k is entered only from instructions after j and before k.
    bool dominated(size_t j, size_t k) const {
        for (size_t i = j + 1; i <= k; ++i) {
            const auto it = entries_.find(f_.insns[i].first);
            if (it == entries_.end()) continue;
            for (size_t from : it->second)
                if (from <= j || from >= k) return false;
        }
        return true;
    }
    // Whether no pointer into the function's stack frame is ever made: r1 is read only as a load's
    // or store's base, or to move r1 itself (the frame made and let go), and never stored but as
    // stwu's back chain. Then a store through any other register can't reach the frame's slots:
    // a callee's frame is below it, a caller's above, and nothing is given its address.
    bool frame_private() const {
        for (const auto& [a, in] : f_.insns) {
            const ppc::Spec& s = ppc::spec(in.op);
            if (s.flags & (ppc::kLoad | ppc::kStore)) {
                if (!(s.flags & ppc::kStore)) continue;
                if (in.op == Op::stswi || in.op == Op::stswx) return false;  // (registers stored round to r0: r1 may be among them)
                if (in.op == Op::stmw) {
                    if (in.rd() <= 1) return false;  // (r1 among the registers stored)
                    continue;
                }
                if (s.operands[0] == ppc::Opnd::rD && in.rd() == 1 && !(in.op == Op::stwu && in.ra() == 1)) return false;
                continue;
            }
            bool reads = false;
            for (unsigned k = 0; k < 5; ++k) {
                const ppc::Opnd o = s.operands[k];
                const unsigned r = o == ppc::Opnd::rD ? in.rd() : (o == ppc::Opnd::rA || o == ppc::Opnd::rA0) ? in.ra() : o == ppc::Opnd::rB ? in.rb() : 32;
                if (r == 1 && (k > 0 || (s.flags & ppc::kPrivileged) || in.op == Op::mtspr || in.op == Op::mtcrf)) reads = true;
            }
            if (!reads) continue;
            const ppc::Opnd d = s.operands[0];
            const unsigned to = d == ppc::Opnd::rD ? in.rd() : d == ppc::Opnd::rA ? in.ra() : 32;
            if (to != 1 || (s.flags & ppc::kPrivileged) || in.op == Op::mtspr || in.op == Op::mtcrf) return false;
        }
        return true;
    }
    void find_forwards() {
        find_entries();
        const bool private_frame = frame_private();
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            const Insn& load = f_.insns[k].second;
            if (load.op != Op::lfd || load.ra() != 1) continue;
            const int32_t slot = load.simm();
            size_t word[2] = {k, k};  // the stw of the high word (slot) and of the low one (slot + 4); k: none yet
            for (size_t j = k; j-- > 0 && k - j <= kForwardWindow;) {
                const auto& [a, in] = f_.insns[j];
                if (f_.insns[j + 1].first != a + 4 || (resume_ && resume_->resume[j])) break;
                // A branch within the run: where it goes is a label, which dominated() looks at.
                if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) continue;
                if (!(ppc::spec(in.op).flags & ppc::kStore)) {
                    if (!keeps_stack(in)) break;
                    continue;
                }
                int32_t at;
                unsigned width;
                if (!stack_store(in, at, width)) {
                    // Through another register, with no pointer into the frame: not the slot. (An
                    // indexed store with r1 in it, stmw and the update forms through r1 still end the run.)
                    bool through_r1 = false;
                    for (const ppc::Opnd o : ppc::spec(in.op).operands)
                        through_r1 = through_r1 || ((o == ppc::Opnd::rA || o == ppc::Opnd::rA0 || o == ppc::Opnd::d_rA0 || o == ppc::Opnd::psq_d_rA0) && in.ra() == 1) ||
                                     (o == ppc::Opnd::rB && in.rb() == 1);
                    if (private_frame && !through_r1 && in.op != Op::stmw && in.op != Op::stswi && in.op != Op::stswx) continue;
                    break;
                }
                bool clash = false;
                for (unsigned w = 0; w < 2; ++w) {
                    const int32_t from = slot + 4 * static_cast<int32_t>(w);
                    if (word[w] != k || at + static_cast<int32_t>(width) <= from || at >= from + 4) continue;  // settled, or missed
                    if (in.op == Op::stw && at == from) word[w] = j;
                    else clash = true;
                }
                if (clash || (word[0] != k && word[1] != k)) break;
            }
            for (size_t& w : word)
                if (w != k && !dominated(w, k)) w = k;  // (a way around it: the word is read)
            uint32_t high = 0;
            if (word[0] == k && private_frame && constant_word(k, slot, high)) high_const_[k] = high;
            if (word[0] == k && word[1] == k && !high_const_.contains(k)) continue;
            int kept[2];
            for (unsigned w = 0; w < 2; ++w) {
                if (word[w] != k && !kept_.contains(word[w])) kept_[word[w]] = kept_count_++;
                kept[w] = word[w] == k ? -1 : static_cast<int>(kept_.at(word[w]));
            }
            forwards_[k] = {kept[0], kept[1]};
        }
    }
    // The lfd being emitted as its double from its words (kept, or read): fp::from_words, which
    // keeps the compiler from folding arithmetic on it as if in round to nearest. Or empty.
    std::string forwarded() {
        const auto it = forwards_.find(cur_);
        if (it == forwards_.end()) return {};
        const int32_t slot = f_.insns[cur_].second.simm();
        auto word = [&](int kept, int32_t at) { return kept >= 0 ? std::format("stk{}", kept) : std::format("read32(m, {}{})", R(1), plus(at)); };
        const auto high = high_const_.find(cur_);
        const std::string hi = high != high_const_.end() ? std::format("0x{:08X}u", high->second) : word(it->second.first, slot);
        return std::format("fp::from_words({}, {})", hi, word(it->second.second, slot + 4));
    }
    // The high word of the slot lfd k reads, where it is a constant on every way to k (the
    // int-to-float idiom's 0x43300000, stored once before a loop that converts each pass): the one
    // store in the function that can reach slot..slot+3 is a stw of a register just set by li or
    // lis in its own block; every way from the function's start to k passes it; r1 is written on
    // no way from it to k. Only where the frame is private (no other register can point into it),
    // and above the 8 bytes a callee writes (the back chain and the saved LR).
    bool constant_word(size_t k, int32_t slot, uint32_t& value) {
        if (slot < 8) return false;
        const size_t n = f_.insns.size();
        size_t store = n;
        std::vector<size_t> r1_writes;
        for (size_t i = 0; i < n; ++i) {
            const Insn& in = f_.insns[i].second;
            const ppc::Spec& s = ppc::spec(in.op);
            int32_t at;
            unsigned width;
            if ((s.flags & ppc::kStore) && stack_store(in, at, width)) {
                if (at + static_cast<int32_t>(width) <= slot || at >= slot + 4) continue;
                if (in.op != Op::stw || at != slot || store != n) return false;
                store = i;
                continue;
            }
            if (s.flags & ppc::kStore) {
                // stwu r1,-N(r1) makes the frame (its back chain below the slot); stmw through r1
                // covers rS..r31; any other store through r1 (indexed, or with update) may be anywhere.
                if (in.op == Op::stwu && in.ra() == 1 && in.rd() == 1) {
                    r1_writes.push_back(i);
                    continue;
                }
                if (in.op == Op::stmw && in.ra() == 1) {
                    if (in.simm() + 4 * static_cast<int32_t>(32 - in.rd()) <= slot || in.simm() >= slot + 4) continue;
                    return false;
                }
                bool through_r1 = in.ra() == 1;
                for (const ppc::Opnd o : s.operands) through_r1 = through_r1 || (o == ppc::Opnd::rB && in.rb() == 1);
                if (through_r1) return false;
                continue;  // (through another register: not into a private frame)
            }
            if (!keeps_stack(in) && !(s.flags & ppc::kBranch)) {
                // What else may write r1: anything keeps_stack refuses for it, counted as a write.
                if ((s.operands[0] == ppc::Opnd::rD && in.rd() == 1) || (s.operands[0] == ppc::Opnd::rA && in.ra() == 1) ||
                    ((s.flags & (ppc::kRaNonZero | ppc::kRaNotZeroOrRd)) && in.ra() == 1) || (in.op == Op::lmw && in.rd() <= 1) ||
                    in.op == Op::lswi || in.op == Op::lswx)
                    r1_writes.push_back(i);
            }
        }
        if (store == n) return false;
        // The value stored: the last write to its register before it, in its own block.
        const unsigned rs = f_.insns[store].second.rd();
        bool found = false;
        for (size_t i = store; i-- > 0;) {
            if (f_.insns[i + 1].first != f_.insns[i].first + 4 || entries_.contains(f_.insns[i + 1].first)) return false;
            const Insn& in = f_.insns[i].second;
            const ppc::Spec& s = ppc::spec(in.op);
            if ((in.op == Op::addis || in.op == Op::addi) && in.ra() == 0 && in.rd() == rs) {
                value = in.op == Op::addis ? static_cast<uint32_t>(in.simm()) << 16 : static_cast<uint32_t>(in.simm());
                found = true;
                break;
            }
            if (s.flags & ppc::kBranch) return false;
            const std::string_view name = s.name;
            if ((s.flags & (ppc::kFloat | ppc::kPaired)) && !(s.flags & ppc::kPrivileged) && !name.ends_with("u") && !name.ends_with("ux") &&
                in.op != Op::mfspr)
                continue;  // (no GPR written)
            RegEffects e;
            if (!simple_effects(in, e) || (e.writes & (uint64_t{1} << rs))) return false;
        }
        if (!found) return false;
        // The function's ways: from its start, does any reach k without passing the store? And may
        // a way from the store to k write r1?
        if (succ_.empty()) {
            succ_ = successors(f_);
            pred_.assign(n, {});
            for (size_t i = 0; i < n; ++i)
                for (size_t t : succ_[i]) pred_[t].push_back(i);
        }
        size_t entry = n;
        for (size_t i = 0; i < n; ++i)
            if (f_.insns[i].first == f_.start) entry = i;
        if (entry == n || entry == k) return false;
        auto reach = [&](size_t from, const std::vector<std::vector<size_t>>& edges, size_t avoid) {
            std::vector<bool> seen(n, false);
            std::vector<size_t> todo{from};
            seen[from] = true;
            while (!todo.empty()) {
                const size_t i = todo.back();
                todo.pop_back();
                if (i == avoid) continue;
                for (size_t t : edges[i])
                    if (!seen[t]) seen[t] = true, todo.push_back(t);
            }
            return seen;
        };
        if (entry != store && reach(entry, succ_, store)[k]) return false;
        const std::vector<bool> after = reach(store, succ_, n), before = reach(k, pred_, n);
        for (size_t i : r1_writes)
            if (after[i] && before[i]) return false;
        return true;
    }

public:
    // Single mode: the "written" flags some way out reads (the others needn't exist).
    uint64_t flags_read() const { return flags_read_; }

    // The function's own registers (after run()), and whom it calls.
    CallSummary summary() const {
        CallSummary s;
        for (unsigned n : gprs_) s.own.gpr |= 1u << n;
        for (unsigned n : fprs_) s.own.fpr0 |= 1u << n;
        for (unsigned n : ps1s_) s.own.fpr1 |= 1u << n;
        for (unsigned n : crs_) s.own.other |= 1u << n;
        unsigned bit = 8;
        for (const char* name : {"lr", "ctr", "so", "ov", "ca"}) s.own.other |= specials_.contains(name) ? 1u << bit : 0u, ++bit;
        if (writes_gqr_) s.own.other |= RegSet::kWritesGqr;
        for (const Regs& d : defs_) s.assigned |= static_cast<uint32_t>(d.g);
        s.callees = callees_;
        return s;
    }

    // The text that writes the registers back, and the text that reads them again: all of the
    // function's, or (around a call) those in `only`. The stack pointer goes back either way:
    // an interrupt's handler, at a safe point inside the callee, puts its frame below it.
    // `dirty`: write back only these (the rest hold what the Cpu has already); null: all.
    std::pair<std::string, std::string> sync_texts(const RegSet* only, const Regs* dirty = nullptr) const {
        std::string out_s, in_s;
        auto changed = [&](uint64_t bits, uint64_t bit) { return !dirty || (bits & bit); };
        for (unsigned n : gprs_) {
            const bool in = !only || (only->gpr & (1u << n));
            if ((in || n == 1) && changed(dirty ? dirty->g : 0, uint64_t{1} << n)) out_s += std::format("c.r[{0}] = r{0}; ", n);
            if (in) in_s += std::format("r{0} = c.r[{0}]; ", n);
        }
        for (unsigned n : fprs_) {
            if (single_) break;  // (single mode writes its halves back at each way out: sync_out)
            if (only && !(only->fpr0 & (1u << n))) continue;
            if (changed(dirty ? dirty->f : 0, uint64_t{1} << n)) out_s += std::format("c.ps0[{0}] = f{0}; ", n);
            in_s += std::format("f{0} = c.ps0[{0}]; ", n);
        }
        for (unsigned n : ps1s_) {
            if (single_) break;
            if (only && !(only->fpr1 & (1u << n))) continue;
            if (changed(dirty ? dirty->f : 0, uint64_t{1} << (32 + n))) out_s += std::format("c.ps1[{0}] = p{0}; ", n);
            in_s += std::format("p{0} = c.ps1[{0}]; ", n);
        }
        uint32_t keep = 0xFFFFFFFFu;
        std::string merged;
        for (unsigned n : crs_) {
            if (only && !(only->other & (1u << n))) continue;
            in_s += std::format("cr{0} = (c.cr >> {1}) & 15u; ", n, 28 - 4 * n);
            if (!changed(dirty ? dirty->g : 0, uint64_t{1} << (32 + n))) continue;
            keep &= ~(15u << (28 - 4 * n));
            merged += std::format(" | (cr{} << {})", n, 28 - 4 * n);
        }
        if (!merged.empty()) out_s += std::format("c.cr = (c.cr & {}){}; ", hex(keep), merged);
        if (!only || (only->other & RegSet::kWritesGqr))
            for (unsigned n : gqrs_) in_s += std::format("gqr{0} = c.gqr[{0}]; ", n);
        unsigned bit = 8;
        for (const char* s : {"lr", "ctr", "so", "ov", "ca"}) {
            const bool in = specials_.contains(s) && (!only || (only->other & (1u << bit)));
            const char* field = bit < 10 ? "" : "xer_";
            if (in) {
                if (changed(dirty ? dirty->g : 0, uint64_t{1} << (32 + bit))) out_s += std::format("c.{1}{0} = {0}; ", s, field);
                in_s += std::format("{0} = c.{1}{0}; ", s, field);
            }
            ++bit;
        }
        return {out_s, in_s};
    }

    // The placeholders: @OUT#k@ and @OUT:callee#k@ (write back before instruction k's way out
    // or call, as k may leave them), @IN@ and @IN:callee@ (read back), @SP@ (the stack pointer).
    std::string expand(const std::string& code) const {
        std::string r;
        r.reserve(code.size() * 2);
        const std::string sp = gprs_.contains(1) ? "c.r[1] = r1; " : "";
        std::map<uint32_t, std::string> reads;  // per callee (0: all)
        for (size_t at = 0;;) {
            const size_t p = code.find('@', at);
            if (p == std::string::npos) {
                r.append(code, at, std::string::npos);
                break;
            }
            const size_t q = code.find('@', p + 1);
            r.append(code, at, p - at);
            const std::string_view ph = std::string_view(code).substr(p + 1, q - p - 1);
            at = q + 1;
            uint32_t callee = 0;
            if (const size_t colon = ph.find(':'); colon != std::string_view::npos)
                callee = static_cast<uint32_t>(std::stoul(std::string(ph.substr(colon + 1, 8)), nullptr, 16));
            if (ph == "SP") {
                r += sp;
            } else if (ph == "PIN") {  // (double mode: analyse_single sees to that)
                if (!single_) {
                    for (unsigned n : fprs_) r += std::format("fp::pin(f{}); ", n);
                    for (unsigned n : ps1s_) r += std::format("fp::pin(p{}); ", n);
                }
            } else if (ph.starts_with("GQ")) {
                const size_t eq = ph.find('=');
                const unsigned n = static_cast<unsigned>(std::stoul(std::string(ph.substr(2, eq - 2))));
                if (gqrs_.contains(n)) r += std::format(" gqr{} = {};", n, ph.substr(eq + 1));
            } else if (ph.starts_with("IN")) {
                auto it = reads.find(callee);
                if (it == reads.end()) it = reads.emplace(callee, sync_texts(callee ? regs_of(callee) : nullptr).second).first;
                r += it->second;
            } else {  // OUT
                const size_t k = std::stoul(std::string(ph.substr(ph.find('#') + 1)));
                Regs dirty = din_[k];
                dirty |= defs_[k];
                r += sync_texts(callee ? regs_of(callee) : nullptr, &dirty).first;
            }
        }
        // A function that touches no state (a lone blr) leaves its parameter unnamed.
        static constexpr std::string_view kParam = "(Cpu& c) {\n";
        if (const size_t p = r.find(kParam); p != std::string::npos) {
            const std::string_view rest = std::string_view(r).substr(p + kParam.size());
            if (!rest.contains("c.") && !rest.contains("(c")) r.replace(p, kParam.size(), "(Cpu&) {\n");
        }
        return r;
    }

private:
    // The condition of a bc/bclr/bcctr, after decrementing CTR if BO says so.
    std::string condition(const Insn& in, std::string& pre) {
        const unsigned bo = in.rd(), bi = in.ra();
        std::vector<std::string> parts;
        if (!(bo & 4)) {
            pre += std::format("{0} -= 1u; ", CTR());
            parts.push_back((bo & 2) ? "ctr == 0u" : "ctr != 0u");
        }
        if (!(bo & 0x10)) {
            const unsigned m = 8u >> (bi & 3);
            const std::string field = CR(bi >> 2);
            parts.push_back((bo & 8) ? std::format("({} & {}u)", field, m) : std::format("!({} & {}u)", field, m));
        }
        if (parts.empty()) return "true";
        std::string c = parts[0];
        for (size_t k = 1; k < parts.size(); ++k) c += " && " + parts[k];
        return c;
    }

    // A transfer to `target` that leaves the function: a tail call.
    bool tail_to(uint32_t target, std::string& out) {
        if (!f_.is_function || !f_.is_function(target)) {
            error_ = std::format("branch to {:08X}, which is neither in the function nor a function", target);
            return false;
        }
        callees_.insert(target);
        out = std::format("{} {}(c); return;", sync_out(), fn_name(target));
        return true;
    }
    // A poll loop's back edge calls hooks->idle (idle.hpp).
    bool idle_loop(uint32_t pc, uint32_t target) const {
        if (!f_.pure_call) return false;
        return poll_loop(f_.insns, target, pc, f_.pure_call);
    }
    // Any other backward branch: a safe point when the runtime says one is due (cpu.hpp, g_poll_due).
    // The registers stay in the locals; the stack pointer goes back first if the function has it.
    std::string back_to(uint32_t pc, uint32_t target) {
        if (target > pc || target < f_.start) return std::format("goto L_{:08X};", target);
        // (The call sits at the function's end, out of the loop's way: one block per back edge.)
        polls_ += std::format("P_{:08X}: @SP@c.hooks->poll(c); goto L_{:08X};\n", pc, target);
        return std::format("{{ if (poll_due()) [[unlikely]] goto P_{:08X}; goto L_{:08X}; }}", pc, target);
    }
    std::string idle_then(uint32_t target) {
        return std::format("{{ {} c.hooks->idle(c); {} goto L_{:08X}; }}", sync_out(), sync_in(), target);
    }

    std::string call_to(uint32_t target) {
        callees_.insert(target);
        return std::format("{} {}(c); @IN:{:08X}@", sync_out(0, target), fn_name(target), target);
    }

    // A paired result: each half computed from the old values, then both written.
    bool pair(std::string& out, unsigned d, const std::string& v0, const std::string& v1) {
        if (vec_)
            out = std::format("    {} = ps::make({}, {});{}\n", Q(d), v0, v1, wrote(FP(d)));
        else if (single_)
            out = std::format("    {{ const float t0 = {}; const float t1 = {}; {} = t0; {} = t1;{} }}\n", v0, v1, F(d), P(d), wrote(FP(d)));
        else
            out = std::format("    {{ const double t0 = {}; const double t1 = {}; {} = t0; {} = t1; }}\n", v0, v1, F(d), P(d));
        return true;
    }

    // A single-precision result: both halves of the FPR (Broadway with paired singles on).
    bool fill(std::string& out, unsigned d, const std::string& value) {
        if (vec_)
            out = std::format("    {} = ps::splat({});{}\n", Q(d), value, wrote(FP(d)));
        else if (single_)
            out = std::format("    {{ const float t = {}; {} = t; {} = t;{} }}\n", value, F(d), P(d), wrote(FP(d)));
        else
            out = std::format("    {{ const double t = {}; {} = t; {} = t; }}\n", value, F(d), P(d));
        return true;
    }

    // Vector mode: a paired result, both halves from one vector expression of the old values.
    bool vpair(std::string& out, unsigned d, const std::string& v) {
        out = std::format("    {} = {};{}\n", Q(d), v, wrote(FP(d)));
        return true;
    }
    // ps0 alone (ps1 stays).
    std::string set_ps0(unsigned d, const std::string& v) {
        if (vec_) return std::format("{0} = ps::set_lo({0}, {1});", Q(d), v);
        return std::format("{} = {};", F(d), v);
    }

    // Single mode's floating point (cpu.hpp's fp::..._s). False: not one of its instructions.
    bool single_insn(const Insn& in, std::string& out) {
        const unsigned d = in.rd(), a = in.ra(), b = in.rb(), cr = in.rc_reg();
        auto line = [&](std::string s) { out = "    " + s + "\n"; };
        auto ea_d = [&]() { return a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm())); };
        auto ea_x = [&]() { return std::format("{} + {}", RA0(a), R(b)); };
        auto op2 = [](const char* f, const std::string& x, const std::string& y) { return std::format("fp::{}({}, {})", f, x, y); };
        auto one = [&](unsigned dst, const std::string& v) { line(std::format("{}{}", set_ps0(dst, v), wrote(F0(dst)))); return true; };
        auto madd = [&](const std::string& x, const std::string& cv, const std::string& y, bool sub, bool neg) {
            const std::string v = std::format("fp::madd_s({}, {}, {}, {})", x, cv, y, sub);
            return neg ? "fp::neg_unless_nan_s(" + v + ")" : v;
        };
        if (double_store(in.op) || double_load(in.op)) {
            const bool x = in.op == Op::stfdx || in.op == Op::stfdux || in.op == Op::lfdx || in.op == Op::lfdux;
            const bool u = in.op == Op::stfdu || in.op == Op::stfdux || in.op == Op::lfdu || in.op == Op::lfdux;
            const std::string ea = u ? (x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm())) : (x ? ea_x() : ea_d());
            const std::string update = u ? std::format(" {} = ea;", R(a)) : std::string();
            const uint64_t bit = F0(d);
            if (double_load(in.op)) {
                // The register is the Cpu's from here; fetched again as a float if it's read as one.
                // (sync_out only where there is a fetch: it notes the "written" flags it reads.)
                const std::string again = single_->need[cur_] ? fetch(single_->need[cur_], sync_out(bit)) : std::string();
                if (const std::string words = forwarded(); !words.empty())
                    line(std::format("{{ c.ps0[{}] = {};{}{} }}", d, words, wrote(bit, false), again));
                else
                    line(std::format("{{ const uint32_t ea = {}; c.ps0[{}] = fp::from_bits(read64(m, ea));{}{}{} }}", ea, d, update,
                                     wrote(bit, false), again));
                return true;
            }
            // Ours if we wrote it (a flag says, where only some paths did), else the Cpu's.
            std::string value = std::format("c.ps0[{}]", d);
            if (single_->must[cur_] & bit) value = std::format("fp::to_d({})", F(d));
            else if (single_->may[cur_] & bit) flags_read_ |= bit, value = std::format("((written & 0x{:X}ull) ? fp::to_d({}) : c.ps0[{}])", bit, F(d), d);
            line(std::format("{{ const uint32_t ea = {}; write64(m, ea, fp::bits({}));{} }}", ea, value, update));
            return true;
        }
        // A store taking a half as the register stands (SingleInfo::store_cpu): its double, from
        // our float where this run wrote it, else from the Cpu, through double mode's store.
        if (const uint64_t cpu = single_->store_cpu[cur_]) {
            auto dv = [&](unsigned h) {
                const uint64_t bit = uint64_t{1} << h;
                const std::string theirs = std::format("c.ps{}[{}]", h < 32 ? 0 : 1, h & 31);
                if ((cpu & bit) && !(single_->may[cur_] & bit)) return theirs;  // (naming no float: none is declared)
                const std::string ours = std::format("fp::to_d({})", h < 32 ? F(h) : P(h & 31));
                if (!(cpu & bit)) return ours;
                flags_read_ |= bit;
                return std::format("((written & 0x{:X}ull) ? {} : {})", bit, ours, theirs);
            };
            const bool x = in.op == Op::stfsx || in.op == Op::stfsux || in.op == Op::psq_stx || in.op == Op::psq_stux;
            const bool u = in.op == Op::stfsu || in.op == Op::stfsux || in.op == Op::psq_stu || in.op == Op::psq_stux;
            std::string ea, s;
            if (in.op == Op::stfs || in.op == Op::stfsx || in.op == Op::stfsu || in.op == Op::stfsux) {
                ea = u ? (x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm())) : (x ? ea_x() : ea_d());
                s = std::format("write32(m, ea, fp::store_single({}));", dv(d));
            } else {
                const unsigned i = x ? in.psqx_i() : in.psq_i(), w = x ? in.psqx_w() : in.psq_w();
                const std::string base = u ? R(a) : RA0(a);
                ea = x ? (base == "0u" ? R(b) : std::format("{} + {}", base, R(b)))
                       : (base == "0u" ? std::format("{}u", static_cast<uint32_t>(in.psq_d())) : base + plus(in.psq_d()));
                s = psq("psq_store", i, w != 0, std::format("{}, {}", dv(d), w ? std::string("0.0") : dv(32 + d))) + ";";
            }
            line(std::format("{{ const uint32_t ea = {}; {}{} }}", ea, s, u ? std::format(" {} = ea;", R(a)) : ""));
            return true;
        }
        switch (in.op) {
        case Op::fadds: return fill(out, d, op2("add_s", F(a), F(b)));
        case Op::fsubs: return fill(out, d, op2("sub_s", F(a), F(b)));
        case Op::fmuls: return fill(out, d, op2("mul_s", F(a), F(cr)));
        case Op::fdivs: return fill(out, d, op2("div_s", F(a), F(b)));
        case Op::fmadds: case Op::fmsubs: case Op::fnmadds: case Op::fnmsubs:
            return fill(out, d, madd(F(a), F(cr), F(b), in.op == Op::fmsubs || in.op == Op::fnmsubs, in.op == Op::fnmadds || in.op == Op::fnmsubs));
        case Op::frsp: return fill(out, d, std::format("fp::single_s({})", F(b)));
        case Op::fres: return fill(out, d, std::format("fp::res_s({})", F(b)));
        case Op::fmr: return d == b ? (line("/* fmr to itself */"), true) : one(d, F(b));
        case Op::fneg: return one(d, std::format("fp::neg_s({})", F(b)));
        case Op::fabs: return one(d, std::format("fp::abs_s({})", F(b)));
        case Op::fnabs: return one(d, std::format("fp::nabs_s({})", F(b)));
        case Op::fsel: return one(d, std::format("{} >= -0.0f ? {} : {}", F(a), F(cr), F(b)));
        case Op::fcmpu: case Op::fcmpo: case Op::ps_cmpu0: case Op::ps_cmpo0:
            line(std::format("{} = fp::compare_s(c.fpscr, {}, {}, {});", CR(in.crfd()), F(a), F(b), ordered(in.op)));
            return true;
        case Op::ps_cmpu1: case Op::ps_cmpo1:
            line(std::format("{} = fp::compare_s(c.fpscr, {}, {}, {});", CR(in.crfd()), P(a), P(b), ordered(in.op)));
            return true;
        case Op::lfs: return fill(out, d, std::format("fp::ffrom(read32(m, {}))", ea_d()));
        case Op::lfsx: return fill(out, d, std::format("fp::ffrom(read32(m, {}))", ea_x()));
        case Op::lfsu: case Op::lfsux: {
            const std::string ea = in.op == Op::lfsux ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            if (vec_)
                line(std::format("{{ const uint32_t ea = {}; {} = ps::splat(fp::ffrom(read32(m, ea))); {} = ea;{} }}", ea, Q(d), R(a), wrote(FP(d))));
            else
                line(std::format("{{ const uint32_t ea = {}; const float t = fp::ffrom(read32(m, ea)); {} = t; {} = t; {} = ea;{} }}", ea, F(d), P(d), R(a),
                                 wrote(FP(d))));
            return true;
        }
        case Op::stfs: line(std::format("write32(m, {}, fp::fbits({}));", ea_d(), F(d))); return true;
        case Op::stfsx: line(std::format("write32(m, {}, fp::fbits({}));", ea_x(), F(d))); return true;
        case Op::stfsu: case Op::stfsux: {
            const std::string ea = in.op == Op::stfsux ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            line(std::format("{{ const uint32_t ea = {}; write32(m, ea, fp::fbits({})); {} = ea; }}", ea, F(d), R(a)));
            return true;
        }
        case Op::psq_l: case Op::psq_lu: case Op::psq_lx: case Op::psq_lux:
        case Op::psq_st: case Op::psq_stu: case Op::psq_stx: case Op::psq_stux: {
            const bool x = in.op == Op::psq_lx || in.op == Op::psq_lux || in.op == Op::psq_stx || in.op == Op::psq_stux;
            const bool u = in.op == Op::psq_lu || in.op == Op::psq_lux || in.op == Op::psq_stu || in.op == Op::psq_stux;
            const bool load = in.op == Op::psq_l || in.op == Op::psq_lu || in.op == Op::psq_lx || in.op == Op::psq_lux;
            const unsigned i = x ? in.psqx_i() : in.psq_i(), w = x ? in.psqx_w() : in.psq_w();
            const std::string base = u ? R(a) : RA0(a);
            const std::string ea = x ? (base == "0u" ? R(b) : std::format("{} + {}", base, R(b)))
                                     : (base == "0u" ? std::format("{}u", static_cast<uint32_t>(in.psq_d())) : base + plus(in.psq_d()));
            std::string s = std::format("{{ const uint32_t ea = {}; ", ea);
            if (vec_)
                s += load ? std::format("{};{}", psq("psq_load_v", i, w != 0, Q(d)), wrote(FP(d))) : psq("psq_store_v", i, w != 0, Q(d)) + ";";
            else
                s += load ? std::format("{};{}", psq("psq_load_s", i, w != 0, std::format("{}, {}", F(d), P(d))), wrote(FP(d)))
                          : psq("psq_store_s", i, w != 0, std::format("{}, {}", F(d), w ? std::string("0.0f") : P(d))) + ";";
            if (u) s += std::format(" {} = ea;", R(a));
            line(s + " }");
            return true;
        }
        default: break;
        }
        if (vec_) {
            const bool sub = in.op == Op::ps_msub || in.op == Op::ps_nmsub, neg = in.op == Op::ps_nmadd || in.op == Op::ps_nmsub;
            auto vop = [&](const char* f, const std::string& x, const std::string& y) { return std::format("ps::{}({}, {})", f, x, y); };
            switch (in.op) {
            case Op::ps_add: return vpair(out, d, vop("add", Q(a), Q(b)));
            case Op::ps_sub: return vpair(out, d, vop("sub", Q(a), Q(b)));
            case Op::ps_div: return vpair(out, d, vop("div", Q(a), Q(b)));
            case Op::ps_mul: return vpair(out, d, vop("mul", Q(a), Q(cr)));
            case Op::ps_muls0: return vpair(out, d, vop("mul", Q(a), std::format("ps::dup_lo({})", Q(cr))));
            case Op::ps_muls1: return vpair(out, d, vop("mul", Q(a), std::format("ps::dup_hi({})", Q(cr))));
            case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub: case Op::ps_madds0: case Op::ps_madds1: {
                const std::string c = in.op == Op::ps_madds0 ? std::format("ps::dup_lo({})", Q(cr))
                                    : in.op == Op::ps_madds1 ? std::format("ps::dup_hi({})", Q(cr)) : Q(cr);
                const std::string v = std::format("ps::madd({}, {}, {}, {})", Q(a), c, Q(b), sub);
                return vpair(out, d, neg ? "ps::neg_unless_nan(" + v + ")" : v);
            }
            case Op::ps_sum0: return vpair(out, d, std::format("ps::sum0({}, {}, {})", Q(a), Q(b), Q(cr)));
            case Op::ps_sum1: return vpair(out, d, std::format("ps::sum1({}, {}, {})", Q(a), Q(b), Q(cr)));
            case Op::ps_merge00: return vpair(out, d, vop("merge00", Q(a), Q(b)));
            case Op::ps_merge01: return vpair(out, d, vop("merge01", Q(a), Q(b)));
            case Op::ps_merge10: return vpair(out, d, vop("merge10", Q(a), Q(b)));
            case Op::ps_merge11: return vpair(out, d, vop("merge11", Q(a), Q(b)));
            case Op::ps_mr: return d == b ? (line("/* ps_mr to itself */" + wrote(FP(d))), true) : vpair(out, d, Q(b));
            case Op::ps_neg: return vpair(out, d, std::format("ps::neg({})", Q(b)));
            case Op::ps_abs: return vpair(out, d, std::format("ps::abs({})", Q(b)));
            case Op::ps_nabs: return vpair(out, d, std::format("ps::nabs({})", Q(b)));
            case Op::ps_sel: return vpair(out, d, std::format("ps::sel({}, {}, {})", Q(a), Q(cr), Q(b)));
            case Op::ps_res: return vpair(out, d, std::format("ps::res({})", Q(b)));
            case Op::ps_rsqrte: return vpair(out, d, std::format("ps::rsqrte({})", Q(b)));
            default: return false;
            }
        }
        switch (in.op) {
        case Op::ps_add: return pair(out, d, op2("add_s", F(a), F(b)), op2("add_s", P(a), P(b)));
        case Op::ps_sub: return pair(out, d, op2("sub_s", F(a), F(b)), op2("sub_s", P(a), P(b)));
        case Op::ps_div: return pair(out, d, op2("div_s", F(a), F(b)), op2("div_s", P(a), P(b)));
        case Op::ps_mul: return pair(out, d, op2("mul_s", F(a), F(cr)), op2("mul_s", P(a), P(cr)));
        case Op::ps_muls0: return pair(out, d, op2("mul_s", F(a), F(cr)), op2("mul_s", P(a), F(cr)));
        case Op::ps_muls1: return pair(out, d, op2("mul_s", F(a), P(cr)), op2("mul_s", P(a), P(cr)));
        case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub: case Op::ps_madds0: case Op::ps_madds1: {
            const bool sub = in.op == Op::ps_msub || in.op == Op::ps_nmsub, neg = in.op == Op::ps_nmadd || in.op == Op::ps_nmsub;
            const std::string c0 = in.op == Op::ps_madds1 ? P(cr) : F(cr), c1 = in.op == Op::ps_madds0 ? F(cr) : P(cr);
            return pair(out, d, madd(F(a), c0, F(b), sub, neg), madd(P(a), c1, P(b), sub, neg));
        }
        case Op::ps_sum0: return pair(out, d, op2("add_s", F(a), P(b)), std::format("fp::single_s({})", P(cr)));
        case Op::ps_sum1: return pair(out, d, std::format("fp::single_s({})", F(cr)), op2("add_s", F(a), P(b)));
        case Op::ps_merge00: return pair(out, d, F(a), F(b));
        case Op::ps_merge01: return pair(out, d, F(a), P(b));
        case Op::ps_merge10: return pair(out, d, P(a), F(b));
        case Op::ps_merge11: return pair(out, d, P(a), P(b));
        case Op::ps_mr: return pair(out, d, F(b), P(b));
        case Op::ps_neg: return pair(out, d, std::format("fp::neg_s({})", F(b)), std::format("fp::neg_s({})", P(b)));
        case Op::ps_abs: return pair(out, d, std::format("fp::abs_s({})", F(b)), std::format("fp::abs_s({})", P(b)));
        case Op::ps_nabs: return pair(out, d, std::format("fp::nabs_s({})", F(b)), std::format("fp::nabs_s({})", P(b)));
        case Op::ps_sel:
            return pair(out, d, std::format("{} >= -0.0f ? {} : {}", F(a), F(cr), F(b)), std::format("{} >= -0.0f ? {} : {}", P(a), P(cr), P(b)));
        case Op::ps_res: return pair(out, d, std::format("fp::res_s({})", F(b)), std::format("fp::res_s({})", P(b)));
        case Op::ps_rsqrte: return pair(out, d, std::format("fp::rsqrte_s({})", F(b)), std::format("fp::rsqrte_s({})", P(b)));
        default: return false;
        }
    }

    // Single mode: an instruction that reads a double in the Cpu, or makes one (SingleInfo::cpu),
    // lifted with the double helpers as double mode lifts it. A float operand is read as its
    // double; a single result goes to a float (that double's float, which loses nothing); a
    // double result goes to the Cpu's register.
    bool mixed() const { return single_->mixed[cur_]; }
    bool mixed_insn(const Insn& in, std::string& out) {
        const unsigned d = in.rd(), a = in.ra(), b = in.rb(), cr = in.rc_reg();
        const uint64_t cpu = single_->cpu[cur_];
        auto line = [&](std::string s) { out = "    " + s + "\n"; return true; };
        auto v = [&](unsigned n) { return (cpu & F0(n)) ? std::format("c.ps0[{}]", n) : std::format("fp::to_d({})", F(n)); };
        auto vp = [&](unsigned n) { return std::format("fp::to_d({})", P(n)); };  // (only a ps0 is ever a double in the Cpu)
        const bool x = in.op == Op::stfsx || in.op == Op::stfsux || in.op == Op::stfiwx;
        const bool u = in.op == Op::stfsu || in.op == Op::stfsux;
        auto mem = [&](const std::string& s) {
            const std::string ea = u ? (x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm()))
                                     : x ? std::format("{} + {}", RA0(a), R(b))
                                         : a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm()));
            return line(std::format("{{ const uint32_t ea = {}; {}{} }}", ea, s, u ? std::format(" {} = ea;", R(a)) : ""));
        };
        // A double result: ps0 in the Cpu.
        auto dbl = [&](const std::string& value) { return line(std::format("c.ps0[{}] = {};{}", d, value, wrote(F0(d), false))); };
        // A single-precision result, both halves: floats.
        auto sgl = [&](const std::string& value) {
            if (vec_) return line(std::format("{} = ps::splat(fp::to_f({}));{}", Q(d), value, wrote(FP(d))));
            return line(std::format("{{ const float t = fp::to_f({}); {} = t; {} = t;{} }}", value, F(d), P(d), wrote(FP(d))));
        };
        // The same for a double rounded to single precision (fp::single's): to_f(single(value)) in one.
        auto rounded = [&](const std::string& value) {
            if (vec_) return line(std::format("{} = ps::splat(fp::single_to_f({}));{}", Q(d), value, wrote(FP(d))));
            return line(std::format("{{ const float t = fp::single_to_f({}); {} = t; {} = t;{} }}", value, F(d), P(d), wrote(FP(d))));
        };
        auto madd = [&](bool single) {
            const bool sub = in.op == Op::fmsub || in.op == Op::fnmsub || in.op == Op::fmsubs || in.op == Op::fnmsubs;
            const bool neg = in.op == Op::fnmadd || in.op == Op::fnmsub || in.op == Op::fnmadds || in.op == Op::fnmsubs;
            const std::string r = single ? std::format("fp::single(fp::madd_single({}, {}, {}, {}))", v(a), v(cr), v(b), sub)
                                         : std::format("fp::flush(fp::madd({}, {}, {}, {}))", v(a), v(cr), v(b), sub);
            return neg ? "fp::neg_unless_nan(" + r + ")" : r;
        };
        switch (in.op) {
        case Op::fadd: return dbl(std::format("fp::flush(fp::add({}, {}))", v(a), v(b)));
        case Op::fsub: return dbl(std::format("fp::flush(fp::sub({}, {}))", v(a), v(b)));
        case Op::fmul: return dbl(std::format("fp::flush(fp::mul({}, {}))", v(a), v(cr)));
        case Op::fdiv: return dbl(std::format("fp::flush(fp::div({}, {}))", v(a), v(b)));
        case Op::fmadd: case Op::fmsub: case Op::fnmadd: case Op::fnmsub: return dbl(madd(false));
        case Op::fadds: return rounded(std::format("fp::add({}, {})", v(a), v(b)));
        case Op::fsubs: return rounded(std::format("fp::sub({}, {})", v(a), v(b)));
        case Op::fmuls: return rounded(std::format("fp::mul({}, fp::round25({}))", v(a), v(cr)));
        case Op::fdivs: return rounded(std::format("fp::div({}, {})", v(a), v(b)));
        case Op::fmadds: case Op::fmsubs: return rounded(std::format("fp::madd_single({}, {}, {}, {})", v(a), v(cr), v(b), in.op == Op::fmsubs));
        case Op::fnmadds: case Op::fnmsubs: return sgl(madd(true));
        case Op::frsp: return rounded(v(b));
        case Op::fres:  // (of a double in the Cpu, the analysis made it a resume point: see analyse_single)
            return line(std::format("{{ const double r = fp::estimate_reciprocal({}); float t; if (!fp::to_f_exact(r, t)) [[unlikely]] {{ {}c.ps0[{}] = r; "
                                    "c.ps1[{}] = r; {}; return; }} {} }}",
                                    v(b), sync_out(), d, d, twin(single_->resume[cur_]),
                                    vec_ ? std::format("{} = ps::splat(t);{}", Q(d), wrote(FP(d))) : std::format("{} = t; {} = t;{}", F(d), P(d), wrote(FP(d)))));
        case Op::frsqrte: return dbl(std::format("fp::estimate_rsqrt({})", v(b)));
        case Op::fctiw: return dbl(std::format("fp::to_int({}, false)", v(b)));
        case Op::fctiwz: return dbl(std::format("fp::to_int({}, true)", v(b)));
        // A move of a double in the Cpu (the analysis made it one).
        case Op::fmr: return d == b ? line("/* fmr to itself */") : dbl(v(b));
        case Op::fneg: return dbl(std::format("fp::from_bits(fp::bits({}) ^ fp::kSign)", v(b)));
        case Op::fabs: return dbl(std::format("fp::from_bits(fp::bits({}) & ~fp::kSign)", v(b)));
        case Op::fnabs: return dbl(std::format("fp::from_bits(fp::bits({}) | fp::kSign)", v(b)));
        case Op::fsel:  // (choosing between two doubles, or between two floats on a double)
            if (cpu & (F0(b) | F0(cr))) return dbl(std::format("{} >= -0.0 ? {} : {}", v(a), v(cr), v(b)));
            return line(std::format("{}{}", set_ps0(d, std::format("{} >= -0.0 ? {} : {}", v(a), F(cr), F(b))), wrote(F0(d))));
        case Op::fcmpu: case Op::fcmpo: case Op::ps_cmpu0: case Op::ps_cmpo0:
            return line(std::format("{} = fp::compare(c.fpscr, {}, {}, {});", CR(in.crfd()), v(a), v(b), ordered(in.op)));
        case Op::ps_cmpu1: case Op::ps_cmpo1:
            return line(std::format("{} = fp::compare(c.fpscr, {}, {}, {});", CR(in.crfd()), vp(a), vp(b), ordered(in.op)));
        case Op::stfs: case Op::stfsx: case Op::stfsu: case Op::stfsux: return mem(std::format("write32(m, ea, fp::store_single({}));", v(d)));
        case Op::stfiwx: return mem(std::format("write32(m, ea, static_cast<uint32_t>(fp::bits({})));", v(d)));
        default:
            error_ = std::format("single mode: {} with a double in the Cpu", ppc::spec(in.op).name);
            return false;
        }
    }

    // A floating-point or paired-single record form ("fadd.", "ps_add." and the rest; double
    // mode only, analyse_single sees to that): the instruction as without the record bit, on
    // copies of its operands taken first (frD may be one of them), then fp::record with what
    // it computed, for the FPSCR and CR1.
    // `cr1`: false for an instruction without the record bit in a function that reads the FPSCR
    // back (fpscr_live_): the FPSCR as the instruction leaves it, and nothing else.
    bool float_record(uint32_t pc, const Insn& in, std::string& out, bool cr1 = true) {
        Insn plain = in;
        plain.word &= ~1u;
        std::string body;
        in_record_ = true;
        const bool lifted = insn(pc, plain, body);
        in_record_ = false;
        if (!lifted) return false;
        while (!body.empty() && (body.back() == '\n' || body.back() == ' ')) body.pop_back();
        while (!body.empty() && body.front() == ' ') body.erase(body.begin());
        const unsigned d = in.rd(), a = in.ra(), b = in.rb(), cc = in.rc_reg();
        // One half's computation: its kind, and its operands (frA, frB, frC; "0.0" where none).
        struct Half {
            const char* rec = "kMove";
            std::string x = "0.0", y = "0.0", z = "0.0";
        };
        Half h0, h1;
        bool is_single = false, negated = false;
        const bool paired = (ppc::spec(in.op).flags & ppc::kPaired) != 0;
        auto both = [&](const char* rec, bool ua, bool ub, bool uc, bool c0_only = false, bool c1_only = false) {
            h0.rec = h1.rec = rec;
            if (ua) h0.x = F(a), h1.x = P(a);
            if (ub) h0.y = F(b), h1.y = P(b);
            if (uc) h0.z = c1_only ? P(cc) : F(cc), h1.z = c0_only ? F(cc) : P(cc);
        };
        switch (in.op) {
        case Op::fadds: case Op::fsubs: case Op::fmuls: case Op::fdivs: case Op::fmadds: case Op::fmsubs: case Op::fnmadds:
        case Op::fnmsubs: case Op::frsp: case Op::fres:
            is_single = true;
            break;
        default: break;
        }
        switch (in.op) {
        case Op::fadd: case Op::fadds: h0 = {"kAdd", F(a), F(b), "0.0"}; break;
        case Op::fsub: case Op::fsubs: h0 = {"kSub", F(a), F(b), "0.0"}; break;
        case Op::fmul: case Op::fmuls: h0 = {"kMul", F(a), "0.0", F(cc)}; break;
        case Op::fdiv: case Op::fdivs: h0 = {"kDiv", F(a), F(b), "0.0"}; break;
        case Op::fnmadd: case Op::fnmadds: negated = true; [[fallthrough]];
        case Op::fmadd: case Op::fmadds: h0 = {"kMadd", F(a), F(b), F(cc)}; break;
        case Op::fnmsub: case Op::fnmsubs: negated = true; [[fallthrough]];
        case Op::fmsub: case Op::fmsubs: h0 = {"kMsub", F(a), F(b), F(cc)}; break;
        case Op::frsp: h0 = {"kRound", "0.0", F(b), "0.0"}; break;
        case Op::fres: h0 = {"kRes", "0.0", F(b), "0.0"}; break;
        case Op::frsqrte: h0 = {"kRsqrte", "0.0", F(b), "0.0"}; break;
        case Op::fctiw: h0 = {"kToInt", "0.0", F(b), "0.0"}; break;
        case Op::fctiwz: h0 = {"kToIntZ", "0.0", F(b), "0.0"}; break;
        case Op::ps_add: both("kAdd", true, true, false); break;
        case Op::ps_sub: both("kSub", true, true, false); break;
        case Op::ps_div: both("kDiv", true, true, false); break;
        case Op::ps_mul: both("kMul", true, false, true); break;
        case Op::ps_muls0: both("kMul", true, false, true, true); break;
        case Op::ps_muls1: both("kMul", true, false, true, false, true); break;
        case Op::ps_nmadd: negated = true; [[fallthrough]];
        case Op::ps_madd: both("kMadd", true, true, true); break;
        case Op::ps_nmsub: negated = true; [[fallthrough]];
        case Op::ps_msub: both("kMsub", true, true, true); break;
        case Op::ps_madds0: both("kMadd", true, true, true, true); break;
        case Op::ps_madds1: both("kMadd", true, true, true, false, true); break;
        case Op::ps_sum0: h0 = {"kAdd", F(a), P(b), "0.0"}, h1 = {"kRound", "0.0", P(cc), "0.0"}; break;
        case Op::ps_sum1: h0 = {"kRound", "0.0", F(cc), "0.0"}, h1 = {"kAdd", F(a), P(b), "0.0"}; break;
        case Op::ps_res: both("kRes", false, true, false); break;
        case Op::ps_rsqrte: both("kRsqrte", false, true, false); break;
        default: break;  // the moves, sign changes and selects: kMove
        }
        if (std::string_view(h0.rec) == "kMove" && std::string_view(h1.rec) == "kMove") {
            out = cr1 ? std::format("    {} {} = c.fpscr >> 28;\n", body, CR(1)) : std::format("    {}\n", body);
            return true;
        }
        // The operands, as they were.
        std::string saves = std::format("const double o0 = {}, o1 = {}, o2 = {};", h0.x, h0.y, h0.z);
        if (paired) saves += std::format(" const double o3 = {}, o4 = {}, o5 = {};", h1.x, h1.y, h1.z);
        const std::string call = paired
            ? std::format("fp::record_pair(c.fpscr, fp::Rec::{}, o0, o1, o2, {}, fp::Rec::{}, o3, o4, o5, {}, {})", h0.rec, F(d), h1.rec, P(d), negated)
            : std::format("fp::record(c.fpscr, fp::Rec::{}, {}, o0, o1, o2, {}, {})", h0.rec, is_single, F(d), negated);
        out = cr1 ? std::format("    {{ {} {} {} = {};{} }}\n", saves, body, CR(1), call, enabled_check(pc))
                  : std::format("    {{ {} {} (void){};{} }}\n", saves, body, call, enabled_check(pc));
        return true;
    }
    // After an instruction that may leave FPSCR[FEX] set (an FPSCR write; one whose FPSCR effects
    // fp::record works out): the program exception, if the MSR lets it through (cpu.hpp,
    // fp::exception_pending), with the registers written back for the handler and read again.
    std::string enabled_check(uint32_t pc) {
        return std::format(" if (fp::exception_pending(c)) [[unlikely]] {{ {} fp::enabled_exception(c, {}); {} }}", sync_out(), hex(pc), sync_in());
    }
    // The instructions whose FPSCR effects fp::record works out (the arithmetic, rounding,
    // estimates and conversions; not the moves, selects, merges, loads and stores, which have none).
    static bool sets_fpscr(Op op) {
        switch (op) {
        case Op::fadd: case Op::fsub: case Op::fmul: case Op::fdiv: case Op::fadds: case Op::fsubs: case Op::fmuls: case Op::fdivs:
        case Op::fmadd: case Op::fmsub: case Op::fnmadd: case Op::fnmsub: case Op::fmadds: case Op::fmsubs: case Op::fnmadds:
        case Op::fnmsubs: case Op::frsp: case Op::fres: case Op::frsqrte: case Op::fctiw: case Op::fctiwz:
        case Op::ps_add: case Op::ps_sub: case Op::ps_div: case Op::ps_mul: case Op::ps_muls0: case Op::ps_muls1: case Op::ps_madd:
        case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub: case Op::ps_madds0: case Op::ps_madds1: case Op::ps_sum0:
        case Op::ps_sum1: case Op::ps_res: case Op::ps_rsqrte:
            return true;
        default: return false;
        }
    }
    // A double-mode compare: with FPSCR[FPCC] where the function reads the FPSCR back.
    const char* compare_fn() const { return fpscr_live_ ? "compare_fpcc" : "compare"; }

    std::string trap(uint32_t pc, const char* why) {
        return std::format("{} c.hooks->trap(c, {}, \"{}\");", sync_out(), hex(pc), why);
    }

    bool insn(uint32_t pc, const Insn& in, std::string& out) {
        if (f_.rel_ha) {
            if (const int k = f_.rel_ha(pc); k >= 0) {
                if (in.op != Op::addis) {
                    out = "    " + trap(pc, "a REL high-half relocation on an instruction other than addis") + "\n";
                    return true;
                }
                out = std::format("    {} = {} + {}u + ::qilin::rt::g_rel_delta[{}];\n", R(in.rd()), RA0(in.ra()),
                                  static_cast<uint32_t>(in.simm()) << 16, k);
                return true;
            }
        }
        if (single_ && mixed()) return mixed_insn(in, out);
        if (single_ && single_insn(in, out)) return true;
        if ((ppc::spec(in.op).flags & (ppc::kFloat | ppc::kRc)) == (ppc::kFloat | ppc::kRc) && in.rc() && in.op != Op::mffs &&
            in.op != Op::mtfsf && in.op != Op::mtfsfi && in.op != Op::mtfsb0 && in.op != Op::mtfsb1)
            return float_record(pc, in, out);
        if (fpscr_live_ && !in_record_ && sets_fpscr(in.op)) return float_record(pc, in, out, false);
        const unsigned d = in.rd(), a = in.ra(), b = in.rb();
        const bool record_form = (ppc::spec(in.op).flags & ppc::kRc) && in.rc();
        auto line = [&](std::string s) { out = "    " + s + "\n"; };
        // The result register, then the record form on it.
        auto arith = [&](unsigned dst, std::string expr) {
            std::string s = std::format("{} = {};", R(dst), expr);
            if (record_form) s += std::format(" {} = record(r{}, {});", CR(0), dst, SO());
            line(s);
        };
        auto ea_d = [&]() { return a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm())); };
        auto ea_x = [&]() { return std::format("{} + {}", RA0(a), R(b)); };
        // An overflow-enable form ("o"): the operands as added (rA's complement for subf and its
        // kin) in temporaries first, as rD may be one of them; the result, then XER[OV] (by
        // default the signed sum's overflow) and the sticky SO, then the record form, which
        // copies the new SO.
        const bool overflow_form = (ppc::spec(in.op).flags & ppc::kOe) && in.oe();
        auto with_ov = [&](const std::string& x, const std::string& y, const std::string& expr, std::string ov = {}) {
            const std::string rd = R(d);
            if (ov.empty()) ov = std::format("add_overflow(x, y, {})", rd);
            std::string s = std::format("{{ const uint32_t x = {}, y = {}; {} = {}; {} = {}; {} |= {};", x, y, rd, expr, OV(), ov, SO(), OV());
            if (record_form) s += std::format(" {} = record({}, {});", CR(0), rd, SO());
            line(s + " }");
            return true;
        };
        if (overflow_form && f_.xer_sticky_zero) {  // (the program was said to have none)
            error_ = std::format("{}o in a program said never to set XER[SO]", ppc::spec(in.op).name);
            return false;
        }
        if (overflow_form) {
            const std::string carry = std::format("add_carry(x, y, {0}, {0})", CA());
            switch (in.op) {
            case Op::add: return with_ov(R(a), R(b), "x + y");
            case Op::addc: return with_ov(R(a), R(b), std::format("add_carry(x, y, 0u, {})", CA()));
            case Op::adde: return with_ov(R(a), R(b), carry);
            case Op::addme: return with_ov(R(a), "0xFFFFFFFFu", carry);
            case Op::addze: return with_ov(R(a), "0u", carry);
            case Op::subf: return with_ov("~" + R(a), R(b), "x + y + 1u");
            case Op::subfc: return with_ov("~" + R(a), R(b), std::format("add_carry(x, y, 1u, {})", CA()));
            case Op::subfe: return with_ov("~" + R(a), R(b), carry);
            case Op::subfme: return with_ov("~" + R(a), "0xFFFFFFFFu", carry);
            case Op::subfze: return with_ov("~" + R(a), "0u", carry);
            case Op::neg: return with_ov("~" + R(a), "0u", "x + y + 1u");
            case Op::mullw: return with_ov(R(a), R(b), "x * y", "mullw_overflow(x, y)");
            case Op::divw: return with_ov(R(a), R(b), "divw(x, y)", "divw_overflow(x, y)");
            case Op::divwu: return with_ov(R(a), R(b), "divwu(x, y)", "static_cast<uint32_t>(y == 0u)");
            default:
                error_ = std::format("{}o isn't handled by the lifter", ppc::spec(in.op).name);
                return false;
            }
        }
        switch (in.op) {
        // ---------------------------------------------------------------- integer arithmetic
        case Op::addi: arith(d, a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm()))); return true;
        case Op::addis: arith(d, std::format("{} + {}u", RA0(a), static_cast<uint32_t>(in.simm()) << 16)); return true;
        case Op::add: arith(d, std::format("{} + {}", R(a), R(b))); return true;
        case Op::subf: arith(d, std::format("{} - {}", R(b), R(a))); return true;
        case Op::neg: arith(d, std::format("0u - {}", R(a))); return true;
        case Op::addic: arith(d, std::format("add_carry({}, {}u, 0u, {})", R(a), static_cast<uint32_t>(in.simm()), CA())); return true;
        case Op::addic_rc:
            line(std::format("{0} = add_carry({1}, {2}u, 0u, {3}); {4} = record({0}, {5});", R(d), R(a),
                             static_cast<uint32_t>(in.simm()), CA(), CR(0), SO()));
            return true;
        case Op::addc: arith(d, std::format("add_carry({}, {}, 0u, {})", R(a), R(b), CA())); return true;
        case Op::adde: arith(d, std::format("add_carry({}, {}, {}, {})", R(a), R(b), CA(), CA())); return true;
        case Op::addme: arith(d, std::format("add_carry({}, 0xFFFFFFFFu, {}, {})", R(a), CA(), CA())); return true;
        case Op::addze: arith(d, std::format("add_carry({}, 0u, {}, {})", R(a), CA(), CA())); return true;
        case Op::subfc: arith(d, std::format("add_carry(~{}, {}, 1u, {})", R(a), R(b), CA())); return true;
        case Op::subfe: arith(d, std::format("add_carry(~{}, {}, {}, {})", R(a), R(b), CA(), CA())); return true;
        case Op::subfic: arith(d, std::format("add_carry(~{}, {}u, 1u, {})", R(a), static_cast<uint32_t>(in.simm()), CA())); return true;
        case Op::subfme: arith(d, std::format("add_carry(~{}, 0xFFFFFFFFu, {}, {})", R(a), CA(), CA())); return true;
        case Op::subfze: arith(d, std::format("add_carry(~{}, 0u, {}, {})", R(a), CA(), CA())); return true;
        case Op::mulli: arith(d, std::format("{} * {}u", R(a), static_cast<uint32_t>(in.simm()))); return true;
        case Op::mullw: arith(d, std::format("{} * {}", R(a), R(b))); return true;
        case Op::mulhw: arith(d, std::format("mulhw({}, {})", R(a), R(b))); return true;
        case Op::mulhwu: arith(d, std::format("mulhwu({}, {})", R(a), R(b))); return true;
        case Op::divw: arith(d, std::format("divw({}, {})", R(a), R(b))); return true;
        case Op::divwu: arith(d, std::format("divwu({}, {})", R(a), R(b))); return true;
        // ---------------------------------------------------------------- compare
        case Op::cmp: line(std::format("{} = compare_signed(static_cast<int32_t>({}), static_cast<int32_t>({}), {});", CR(in.crfd()), R(a), R(b), SO())); return true;
        case Op::cmpl: line(std::format("{} = compare_unsigned({}, {}, {});", CR(in.crfd()), R(a), R(b), SO())); return true;
        case Op::cmpi: line(std::format("{} = compare_signed(static_cast<int32_t>({}), {}, {});", CR(in.crfd()), R(a), in.simm(), SO())); return true;
        case Op::cmpli: line(std::format("{} = compare_unsigned({}, {}u, {});", CR(in.crfd()), R(a), in.uimm(), SO())); return true;
        // ---------------------------------------------------------------- logical (rA = op(rS, ...))
        case Op::and_: arith(a, std::format("{} & {}", R(d), R(b))); return true;
        case Op::andc: arith(a, std::format("{} & ~{}", R(d), R(b))); return true;
        case Op::or_: arith(a, std::format("{} | {}", R(d), R(b))); return true;
        case Op::orc: arith(a, std::format("{} | ~{}", R(d), R(b))); return true;
        case Op::xor_: arith(a, std::format("{} ^ {}", R(d), R(b))); return true;
        case Op::nor: arith(a, std::format("~({} | {})", R(d), R(b))); return true;
        case Op::nand: arith(a, std::format("~({} & {})", R(d), R(b))); return true;
        case Op::eqv: arith(a, std::format("~({} ^ {})", R(d), R(b))); return true;
        case Op::andi_rc: line(std::format("{0} = {1} & {2}u; {3} = record({0}, {4});", R(a), R(d), in.uimm(), CR(0), SO())); return true;
        case Op::andis_rc: line(std::format("{0} = {1} & {2}u; {3} = record({0}, {4});", R(a), R(d), in.uimm() << 16, CR(0), SO())); return true;
        case Op::ori: arith(a, std::format("{} | {}u", R(d), in.uimm())); return true;
        case Op::oris: arith(a, std::format("{} | {}u", R(d), in.uimm() << 16)); return true;
        case Op::xori: arith(a, std::format("{} ^ {}u", R(d), in.uimm())); return true;
        case Op::xoris: arith(a, std::format("{} ^ {}u", R(d), in.uimm() << 16)); return true;
        case Op::cntlzw: arith(a, std::format("static_cast<uint32_t>(std::countl_zero({}))", R(d))); return true;
        case Op::extsb: arith(a, std::format("static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>({})))", R(d))); return true;
        case Op::extsh: arith(a, std::format("static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>({})))", R(d))); return true;
        // ---------------------------------------------------------------- rotate and shift
        case Op::rlwinm: arith(a, rotated(R(d), b, rot_mask(in.mb(), in.me()))); return true;
        case Op::rlwnm: {
            const uint32_t m = rot_mask(in.mb(), in.me());
            const std::string v = std::format("rotl32({}, {})", R(d), R(b));
            arith(a, m == 0xFFFFFFFFu ? v : std::format("{} & {}", v, hex(m)));
            return true;
        }
        case Op::rlwimi: {
            const uint32_t m = rot_mask(in.mb(), in.me());
            arith(a, std::format("({}) | ({} & {})", rotated(R(d), b, m), R(a), hex(~m)));
            return true;
        }
        case Op::slw: arith(a, std::format("slw({}, {})", R(d), R(b))); return true;
        case Op::srw: arith(a, std::format("srw({}, {})", R(d), R(b))); return true;
        case Op::sraw: arith(a, std::format("sraw({}, {}, {})", R(d), R(b), CA())); return true;
        case Op::srawi: arith(a, std::format("sraw({}, {}u, {})", R(d), b, CA())); return true;
        // ---------------------------------------------------------------- loads and stores
        case Op::lbz: arith(d, std::format("read8(m, {})", ea_d())); return true;
        case Op::lhz: arith(d, std::format("read16(m, {})", ea_d())); return true;
        case Op::lha: arith(d, std::format("static_cast<uint32_t>(static_cast<int16_t>(read16(m, {})))", ea_d())); return true;
        case Op::lwz: arith(d, std::format("read32(m, {})", ea_d())); return true;
        case Op::lbzx: arith(d, std::format("read8(m, {})", ea_x())); return true;
        case Op::lhzx: arith(d, std::format("read16(m, {})", ea_x())); return true;
        case Op::lhax: arith(d, std::format("static_cast<uint32_t>(static_cast<int16_t>(read16(m, {})))", ea_x())); return true;
        case Op::lwzx: arith(d, std::format("read32(m, {})", ea_x())); return true;
        case Op::lhbrx: arith(d, std::format("std::byteswap(static_cast<uint16_t>(read16(m, {})))", ea_x())); return true;
        case Op::lwbrx: arith(d, std::format("std::byteswap(read32(m, {}))", ea_x())); return true;
        case Op::lbzu: case Op::lhzu: case Op::lhau: case Op::lwzu:
        case Op::lbzux: case Op::lhzux: case Op::lhaux: case Op::lwzux: {
            const bool x = in.op == Op::lbzux || in.op == Op::lhzux || in.op == Op::lhaux || in.op == Op::lwzux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            std::string load;
            switch (in.op) {
            case Op::lbzu: case Op::lbzux: load = "read8(m, ea)"; break;
            case Op::lhzu: case Op::lhzux: load = "read16(m, ea)"; break;
            case Op::lhau: case Op::lhaux: load = "static_cast<uint32_t>(static_cast<int16_t>(read16(m, ea)))"; break;
            default: load = "read32(m, ea)"; break;
            }
            line(std::format("{{ const uint32_t ea = {}; {} = {}; {} = ea; }}", ea, R(d), load, R(a)));
            return true;
        }
        case Op::stb: line(std::format("write8(m, {}, {});", ea_d(), R(d))); return true;
        case Op::sth: line(std::format("write16(m, {}, {});", ea_d(), R(d))); return true;
        case Op::stw: line(std::format("write32(m, {}, {});", ea_d(), R(d))); return true;
        case Op::stbx: line(std::format("write8(m, {}, {});", ea_x(), R(d))); return true;
        case Op::sthx: line(std::format("write16(m, {}, {});", ea_x(), R(d))); return true;
        case Op::stwx: line(std::format("write32(m, {}, {});", ea_x(), R(d))); return true;
        case Op::sthbrx: line(std::format("write16(m, {}, std::byteswap(static_cast<uint16_t>({})));", ea_x(), R(d))); return true;
        case Op::stwbrx: line(std::format("write32(m, {}, std::byteswap({}));", ea_x(), R(d))); return true;
        case Op::stbu: case Op::sthu: case Op::stwu: case Op::stbux: case Op::sthux: case Op::stwux: {
            const bool x = in.op == Op::stbux || in.op == Op::sthux || in.op == Op::stwux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            const char* w = (in.op == Op::stbu || in.op == Op::stbux) ? "write8" : (in.op == Op::sthu || in.op == Op::sthux) ? "write16" : "write32";
            line(std::format("{{ const uint32_t ea = {}; {}(m, ea, {}); {} = ea; }}", ea, w, R(d), R(a)));
            return true;
        }
        // One check for all the words (cpu.hpp, is_slow_n); the slow way goes through the Cpu's registers.
        case Op::lmw: case Op::stmw: {
            const bool load = in.op == Op::lmw;
            std::string fast, slow;
            for (unsigned r = d; r < 32; ++r) {
                fast += load ? std::format(" {} = get32(m, ea + {}u);", R(r), 4 * (r - d)) : std::format(" put32(m, ea + {}u, {});", 4 * (r - d), R(r));
                slow += load ? std::format(" {0} = c.r[{1}];", R(r), r) : std::format(" c.r[{1}] = {0};", R(r), r);
            }
            slow = load ? std::format(" load_words_slow(c, ea, {});{}", d, slow) : std::format("{} store_words_slow(c, ea, {});", slow, d);
            line(std::format("{{ const uint32_t ea = {}; if (is_slow_n(ea, {}u)) [[unlikely]] {{{} }} else {{{} }} }}", ea_d(), 4 * (32 - d), slow, fast));
            return true;
        }
        // The string forms: lswi's count is the instruction's (0 means 32), lswx's XER[BC]'s (at most
        // 127 bytes); the registers from rD on, round past r31 to r0, four bytes each.
        case Op::lswi: case Op::stswi: {
            const bool load = in.op == Op::lswi;
            const unsigned n = b ? b : 32;
            std::string s = std::format("{{ const uint32_t ea = {};", RA0(a));
            for (unsigned k = 0; k < n; k += 4) {
                const unsigned r = (d + k / 4) & 31, left = n - k;
                const std::string at = k ? std::format("ea + {}u", k) : std::string("ea");
                if (load) s += left >= 4 ? std::format(" {} = read32(m, {});", R(r), at) : std::format(" {} = string_word(m, {}, {}u);", R(r), at, left);
                else s += left >= 4 ? std::format(" write32(m, {}, {});", at, R(r)) : std::format(" string_put(m, {}, {}, {}u);", at, R(r), left);
            }
            line(s + " }");
            return true;
        }
        case Op::lswx: case Op::stswx: {
            const bool load = in.op == Op::lswx;
            std::string s = std::format("{{ const uint32_t ea = {}; const uint32_t n = c.xer_bc & 0x7Fu;", ea_x());
            for (unsigned k = 0; k < 128; k += 4) {
                const unsigned r = (d + k / 4) & 31;
                const std::string at = k ? std::format("ea + {}u", k) : std::string("ea"), left = k ? std::format("n - {}u", k) : std::string("n");
                s += load ? std::format(" if (n > {}u) {} = string_word(m, {}, {});", k, R(r), at, left)
                          : std::format(" if (n > {}u) string_put(m, {}, {}, {});", k, at, R(r), left);
            }
            line(s + " }");
            return true;
        }
        case Op::lwarx:
            line(std::format("{{ const uint32_t ea = {}; {} = read32(m, ea); c.reserve = 1; c.reserved = ea; }}", ea_x(), R(d)));
            return true;
        case Op::stwcx_rc:
            line(std::format("{{ const uint32_t ea = {0}; if (c.reserve && c.reserved == ea) {{ write32(m, ea, {1}); {2} = 2u | {3}; }} "
                             "else {{ {2} = {3}; }} c.reserve = 0; }}",
                             ea_x(), R(d), CR(0), SO()));
            return true;
        case Op::dcbz: line(std::format("zero_block(m, {});", ea_x())); return true;
        case Op::dcbz_l:
            // HID2.LCE and HID0.DCE must both be enabled. The native
            // runtime already maps the guest's 16 KiB locked cache.
            line(std::format("if (!(c.hid2 & 0x10000000u) || !(c.hid0 & 0x4000u)) {{ {} }} zero_block(m, {});",
                             trap(pc, "locked-cache zero requires enabled locked and data caches"), ea_x()));
            return true;
        case Op::dcbi:
            // Guest RAM has no separate dirty cache lines to discard.
            line(std::format("if (c.msr & Cpu::kProblemState) {{ {} }}", trap(pc, "privileged data-cache invalidate")));
            return true;
        case Op::dcbf: case Op::dcbst: case Op::dcbt: case Op::dcbtst: case Op::icbi:
        case Op::sync: case Op::isync: case Op::eieio:
            line("/* cache or ordering hint: nothing to do on a coherent host */");
            return true;
        // ---------------------------------------------------------------- condition register
        case Op::crand: case Op::crandc: case Op::creqv: case Op::crnand:
        case Op::crnor: case Op::cror: case Op::crorc: case Op::crxor: {
            auto bit = [&](unsigned n) { return std::format("(({} >> {}u) & 1u)", CR(n >> 2), 3 - (n & 3)); };
            const std::string x = bit(a), y = bit(b);
            std::string v;
            switch (in.op) {
            case Op::crand: v = x + " & " + y; break;
            case Op::crandc: v = x + " & (" + y + " ^ 1u)"; break;
            case Op::creqv: v = "(" + x + " ^ " + y + ") ^ 1u"; break;
            case Op::crnand: v = "(" + x + " & " + y + ") ^ 1u"; break;
            case Op::crnor: v = "(" + x + " | " + y + ") ^ 1u"; break;
            case Op::cror: v = x + " | " + y; break;
            case Op::crorc: v = x + " | (" + y + " ^ 1u)"; break;
            default: v = x + " ^ " + y; break;
            }
            const unsigned sh = 3 - (d & 3);
            const std::string f = CR(d >> 2);
            line(std::format("{{ const uint32_t v = {}; {} = ({} & {}u) | (v << {}u); }}", v, f, f, 15u & ~(1u << sh), sh));
            return true;
        }
        case Op::mcrf:
            line(in.crfd() == in.crfs() ? std::string("/* mcrf to itself */") : std::format("{} = {};", CR(in.crfd()), CR(in.crfs())));
            return true;
        case Op::mcrxr:
            if (f_.xer_sticky_zero) line(std::format("{} = {} << 1; {} = 0u;", CR(in.crfd()), CA(), CA()));
            else line(std::format("{} = ({} << 3) | ({} << 2) | ({} << 1); {} = 0u; {} = 0u; {} = 0u;", CR(in.crfd()), SO(), OV(), CA(), SO(), OV(), CA()));
            return true;
        case Op::mfcr: {
            std::string v;
            for (unsigned n = 0; n < 8; ++n) v += std::format("{}({} << {})", n ? " | " : "", CR(n), 28 - 4 * n);
            line(std::format("{} = {};", R(d), v));
            return true;
        }
        case Op::mtcrf: {
            std::string s;
            for (unsigned n = 0; n < 8; ++n)
                if (in.crm() & (0x80u >> n)) s += std::format("{} = ({} >> {}) & 15u; ", CR(n), R(d), 28 - 4 * n);
            line(s.empty() ? "/* mtcrf with an empty mask */" : s);
            return true;
        }
        // ---------------------------------------------------------------- special-purpose registers
        case Op::mfmsr: case Op::mtmsr: {
            const auto reg = R(d);
            line(std::format("if (c.msr & Cpu::kProblemState) {{ {} }} else {{ {}; }}",
                             trap(pc, "supervisor register access"), in.op == Op::mfmsr ? reg + " = c.msr" : "c.msr = " + reg));
            return true;
        }
        case Op::mftb: case Op::mfspr: {
            const unsigned n = in.spr();
            if (n == kTbl || n == kTbu)
                line(std::format("{} = static_cast<uint32_t>(c.hooks->time_base(){});", R(d), n == kTbu ? " >> 32" : ""));
            else if (n == kLr) line(std::format("{} = {};", R(d), LR()));
            else if (n == kCtr) line(std::format("{} = {};", R(d), CTR()));
            else if (n == kXer) {
                line(std::format("{} = ({} << 31) | ({} << 30) | ({} << 29) | (c.xer_bc & 0x7Fu);", R(d), SO(), OV(), CA()));
            } else if (const auto value = supervisor_register(n); !value.empty()) {
                const auto reg = R(d);
                line(std::format("if (c.msr & Cpu::kProblemState) {{ {} }} else {{ {} = {}; }}",
                                 trap(pc, "supervisor register access"), reg, value));
            } else line(std::format("{} = c.gqr[{}];", R(d), n - kGqr0));
            return true;
        }
        case Op::mtspr: {
            const unsigned n = in.spr();
            if (n == kLr) line(std::format("{} = {};", LR(), R(d)));
            else if (n == kCtr) line(std::format("{} = {};", CTR(), R(d)));
            else if (n == kXer && f_.xer_sticky_zero) {
                error_ = "mtxer in a program said never to set XER[SO]";
                return false;
            } else if (n == kXer)
                line(std::format("{0} = {4} >> 31; {1} = ({4} >> 30) & 1u; {2} = ({4} >> 29) & 1u; c.xer_bc = {4} & 0x7Fu;", SO(), OV(), CA(), "", R(d)));
            else if (const auto value = supervisor_register(n); !value.empty()) {
                const auto reg = R(d);
                std::string write;
                if (n == kHid0) write = std::format("c.hid0 = {} & ~Cpu::kInstructionCacheInvalidate;", reg);
                else if (n == kHid2) write = std::format("c.hid2 = (c.hid2 & Cpu::kHid2QueueLength) | ({} & Cpu::kHid2Writable);", reg);
                else if (n == kL2cr) write = std::format("c.set_l2cr({});", reg);
                else if (n == kDec) write = std::format("c.write_decrementer({});", reg);
                else if (n == kDmaL) write = std::format("{} lock_dma(c, {}, {});", sync_out(), hex(pc), reg);  // (the registers out first: it may trap)
                else if (n == kPvr) write = trap(pc, "write to the read-only processor version register");
                else if (n == kMmcr0)
                    write = std::format("if ({} & ~Cpu::kPerformanceFreeze) {{ {} }} else {{ c.mmcr0 = {}; }}",
                                        reg, trap(pc, "unsupported performance counter configuration"), reg);
                else if (n == kMmcr1)
                    write = std::format("if ({}) {{ {} }}", reg, trap(pc, "unsupported performance counter configuration"));
                else write = std::format("{} = {};", value, reg);
                line(std::format("if (c.msr & Cpu::kProblemState) {{ {} }} else {{ {} }}",
                                 trap(pc, "supervisor register access"), write));
            } else {
                // Through to the Cpu (native code and the out-of-line psq helpers read it there) and the local.
                writes_gqr_ = true;
                // (@GQn=rX@: the local's update, if a psq instruction uses that GQR; expand() knows.)
                line(std::format("c.gqr[{0}] = {1};@GQ{0}={1}@", n - kGqr0, R(d)));
            }
            return true;
        }
        // ---------------------------------------------------------------- traps
        case Op::tw: case Op::twi: {
            const unsigned to = d;
            const std::string x = R(a), y = in.op == Op::tw ? R(b) : std::format("{}u", static_cast<uint32_t>(in.simm()));
            if (to == 31) {
                line(trap(pc, "unconditional trap"));
                return true;
            }
            std::vector<std::string> c;
            if (to & 16) c.push_back(std::format("static_cast<int32_t>({}) < static_cast<int32_t>({})", x, y));
            if (to & 8) c.push_back(std::format("static_cast<int32_t>({}) > static_cast<int32_t>({})", x, y));
            if (to & 4) c.push_back(std::format("{} == {}", x, y));
            if (to & 2) c.push_back(std::format("{} < {}", x, y));
            if (to & 1) c.push_back(std::format("{} > {}", x, y));
            std::string cond = c.empty() ? "false" : c[0];
            for (size_t k = 1; k < c.size(); ++k) cond += " || " + c[k];
            line(std::format("if ({}) {{ {} }}", cond, trap(pc, "conditional trap")));
            return true;
        }
        // ---------------------------------------------------------------- branches
        case Op::b: {
            const uint32_t t = in.branch_target(pc);
            if (in.lk()) {
                if (f_.not_calls.contains(pc)) {  // reads the PC: where the code runs, in a module that moved
                    line(f_.relocatable ? std::format("{} = {} + ::qilin::rt::g_rel_delta[0];", LR(), hex(pc + 4))
                                        : std::format("{} = {};", LR(), hex(pc + 4)));
                    return true;
                }
                if (in.aa() && f_.outside_image && f_.outside_image(t)) {
                    // `bla` into low memory (exception-vector code, copied there at run time): the dispatcher's.
                    line(std::format("{} = {}; {} c.hooks->call(c, {}); {}", LR(), hex(pc + 4), sync_out(), hex(t), sync_in()));
                    kind_[cur_] = kReadAll;
                    return true;
                }
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("call to {:08X}, which isn't a known function", t);
                    return false;
                }
                line(std::format("{} = {}; {}", LR(), hex(pc + 4), call_to(t)));
                kind_[cur_] = kCall, callee_[cur_] = t;
                return true;
            }
            if (present_.contains(t)) {
                if (idle_loop(pc, t)) line(idle_then(t)), kind_[cur_] = kReadAll;
                else line(back_to(pc, t));
                return true;
            }
            std::string s;
            if (!tail_to(t, s)) return false;
            line(s);
            return true;
        }
        case Op::bc: {
            const uint32_t t = in.branch_target(pc);
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                pre += std::format("{} = {}; ", LR(), hex(pc + 4));
                if (t == pc + 4) {  // the get-PC idiom: only LR changes
                    line(pre);
                    return true;
                }
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("conditional call to {:08X}, which isn't a known function", t);
                    return false;
                }
                line(std::format("{}if ({}) {{ {} }}", pre, cond, call_to(t)));
                return true;
            }
            if (present_.contains(t)) {
                if (idle_loop(pc, t)) line(std::format("{}if ({}) {}", pre, cond, idle_then(t)));
                else line(std::format("{}if ({}) {}", pre, cond, back_to(pc, t)));
                return true;
            }
            std::string s;
            if (!tail_to(t, s)) return false;
            line(std::format("{}if ({}) {{ {} }}", pre, cond, s));
            return true;
        }
        case Op::bclr: {
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                line(std::format("{{ const uint32_t t = {0}; {1}{0} = {2}; if ({3}) {{ {4} c.hooks->call(c, t & ~3u); {5} }} }}", LR(), pre,
                                 hex(pc + 4), cond, sync_out(), sync_in()));
                if (cond == "true") kind_[cur_] = kReadAll;
                return true;
            }
            line(cond == "true" ? std::format("{}{} return;", pre, sync_out()) : std::format("{}if ({}) {{ {} return; }}", pre, cond, sync_out()));
            return true;
        }
        case Op::bcctr: {
            if (auto it = tables_.find(pc); it != tables_.end()) {
                // By the target's word from the lowest one: dense cases, a jump table a quarter of
                // the size of one indexed by address (whose cases are four bytes apart at best). The
                // branch goes to CTR with its low two bits clear, as bcctr does; below the lowest
                // target the difference wraps round to the default.
                uint32_t base = 0xFFFFFFFFu;
                for (uint32_t t : it->second->targets) base = std::min(base, t);
                const std::string target = f_.relocatable ? std::format("(({} - ::qilin::rt::g_rel_delta[0]) & ~3u)", CTR())
                                                          : std::format("({} & ~3u)", CTR());
                std::string s = std::format("switch (({} - {}) >> 2) {{", target, hex(base));
                for (uint32_t t : it->second->targets) s += std::format(" case {}u: goto L_{:08X};", (t - base) / 4, t);
                if (it->second->guessed) {  // (Cfg::catch_unread_switches: any other address is called, as below)
                    line(s + std::format(" default: break; }} {{ {} c.hooks->call(c, {} & ~3u); return; }}", sync_out(), CTR()));
                    return true;
                }
                s += std::format(" default: {} }}", trap(pc, "switch to an address outside its table"));
                line(s);
                return true;
            }
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                line(std::format("{}{} = {}; if ({}) {{ {} c.hooks->call(c, {} & ~3u); {} }}", pre, LR(), hex(pc + 4), cond, sync_out(), CTR(), sync_in()));
                if (cond == "true") kind_[cur_] = kReadAll;
                return true;
            }
            line(std::format("{}if ({}) {{ {} c.hooks->call(c, {} & ~3u); return; }}", pre, cond, sync_out(), CTR()));
            return true;
        }
        // ---------------------------------------------------------------- floating point (rt::fp)
        case Op::mffs: case Op::mtfsf: case Op::mtfsfi: case Op::mtfsb0: case Op::mtfsb1: case Op::mcrfs: {
            std::string body;
            if (in.op == Op::mcrfs) {
                body = std::format("{} = fp::move_fpscr_field(c, {}u);", CR(in.crfd()), in.crfs());
            } else if (in.op == Op::mffs) {
                body = std::format("{} = fp::from_bits(0xFFF8000000000000ull | c.fpscr);", F(d));
            } else {
                uint32_t mask = 0;
                std::string value;
                if (in.op == Op::mtfsf) {
                    for (unsigned field = 0; field < 8; ++field)
                        if (in.fm() & (1u << field)) mask |= 15u << (4 * field);
                    value = std::format("static_cast<uint32_t>(fp::bits({}))", F(b));
                } else if (in.op == Op::mtfsfi) {
                    const unsigned shift = 28 - 4 * in.crfd();
                    mask = 15u << shift;
                    value = hex(((in.word >> 12) & 15u) << shift);
                } else {
                    mask = 0x80000000u >> d;
                    value = hex(in.op == Op::mtfsb1 ? mask : 0u);
                }
                body = std::format("fp::write_fpscr(c, {}, {}, {});", value, hex(mask), in.op == Op::mtfsb1);
                // A write that may change the rounding direction (or NI): the function's FPRs go
                // through fp::pin on both sides of it, so no arithmetic moves across (@PIN@: expand()).
                if (mask & 7u) body = "@PIN@" + body + " @PIN@";
            }
            if (record_form) body += std::format(" {} = c.fpscr >> 28;", CR(1));
            // An exception enable (the SDK's OSSetErrorHandler for OS_ERROR_FPE), or a cause set
            // under one: the instruction done, a program exception if the MSR lets it through.
            if (in.op == Op::mtfsf || in.op == Op::mtfsfi || in.op == Op::mtfsb1) body += enabled_check(pc);
            line(std::format("if (!(c.msr & Cpu::kFloatingPointAvailable)) {{ {} }} else {{ {} }}",
                             trap(pc, "floating-point unit unavailable"), body));
            return true;
        }
        case Op::fadd: line(std::format("{} = fp::flush(fp::add({}, {}));", F(d), F(a), F(b))); return true;
        case Op::fsub: line(std::format("{} = fp::flush(fp::sub({}, {}));", F(d), F(a), F(b))); return true;
        case Op::fmul: line(std::format("{} = fp::flush(fp::mul({}, {}));", F(d), F(a), F(in.rc_reg()))); return true;
        case Op::fdiv: line(std::format("{} = fp::flush(fp::div({}, {}));", F(d), F(a), F(b))); return true;
        case Op::fadds: return fill(out, d, std::format("fp::single(fp::add({}, {}))", F(a), F(b)));
        case Op::fsubs: return fill(out, d, std::format("fp::single(fp::sub({}, {}))", F(a), F(b)));
        case Op::fmuls: return fill(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), F(in.rc_reg())));
        case Op::fdivs: return fill(out, d, std::format("fp::single(fp::div({}, {}))", F(a), F(b)));
        case Op::fmadd: case Op::fmsub: case Op::fnmadd: case Op::fnmsub: {
            const bool sub = in.op == Op::fmsub || in.op == Op::fnmsub, neg = in.op == Op::fnmadd || in.op == Op::fnmsub;
            const std::string v = std::format("fp::flush(fp::madd({}, {}, {}, {}))", F(a), F(in.rc_reg()), F(b), sub);
            line(std::format("{} = {};", F(d), neg ? "fp::neg_unless_nan(" + v + ")" : v));
            return true;
        }
        case Op::fmadds: case Op::fmsubs: case Op::fnmadds: case Op::fnmsubs: {
            const bool sub = in.op == Op::fmsubs || in.op == Op::fnmsubs, neg = in.op == Op::fnmadds || in.op == Op::fnmsubs;
            const std::string v = std::format("fp::single(fp::madd_single({}, {}, {}, {}))", F(a), F(in.rc_reg()), F(b), sub);
            return fill(out, d, neg ? "fp::neg_unless_nan(" + v + ")" : v);
        }
        case Op::frsp: return fill(out, d, std::format("fp::single({})", F(b)));
        case Op::fres: return fill(out, d, std::format("fp::estimate_reciprocal({})", F(b)));
        case Op::frsqrte: line(std::format("{} = fp::estimate_rsqrt({});", F(d), F(b))); return true;
        case Op::fctiw: line(std::format("{} = fp::to_int({}, false);", F(d), F(b))); return true;
        case Op::fctiwz: line(std::format("{} = fp::to_int({}, true);", F(d), F(b))); return true;
        case Op::fmr: line(d == b ? std::string("/* fmr to itself */") : std::format("{} = {};", F(d), F(b))); return true;
        case Op::fneg: line(std::format("{} = fp::from_bits(fp::bits({}) ^ fp::kSign);", F(d), F(b))); return true;
        case Op::fabs: line(std::format("{} = fp::from_bits(fp::bits({}) & ~fp::kSign);", F(d), F(b))); return true;
        case Op::fnabs: line(std::format("{} = fp::from_bits(fp::bits({}) | fp::kSign);", F(d), F(b))); return true;
        case Op::fsel: line(std::format("{} = {} >= -0.0 ? {} : {};", F(d), F(a), F(in.rc_reg()), F(b))); return true;
        case Op::fcmpu: case Op::fcmpo:
            line(std::format("{} = fp::{}(c.fpscr, {}, {}, {});", CR(in.crfd()), compare_fn(), F(a), F(b), ordered(in.op)));
            return true;
        // FP loads and stores: lfs fills both halves (the manual's bit conversion), lfd only ps0.
        case Op::lfs: return fill(out, d, std::format("fp::load_single(read32(m, {}))", ea_d()));
        case Op::lfsx: return fill(out, d, std::format("fp::load_single(read32(m, {}))", ea_x()));
        case Op::lfd:
            if (const std::string words = forwarded(); !words.empty()) line(std::format("{} = {};", F(d), words));
            else line(std::format("{} = fp::from_bits(read64(m, {}));", F(d), ea_d()));
            return true;
        case Op::lfdx: line(std::format("{} = fp::from_bits(read64(m, {}));", F(d), ea_x())); return true;
        case Op::lfsu: case Op::lfsux: case Op::lfdu: case Op::lfdux: {
            const bool x = in.op == Op::lfsux || in.op == Op::lfdux, s1 = in.op == Op::lfsu || in.op == Op::lfsux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            if (s1)
                line(std::format("{{ const uint32_t ea = {}; const double t = fp::load_single(read32(m, ea)); {} = t; {} = t; {} = ea; }}", ea, F(d), P(d), R(a)));
            else
                line(std::format("{{ const uint32_t ea = {}; {} = fp::from_bits(read64(m, ea)); {} = ea; }}", ea, F(d), R(a)));
            return true;
        }
        case Op::stfs: line(std::format("write32(m, {}, fp::store_single({}));", ea_d(), F(d))); return true;
        case Op::stfsx: line(std::format("write32(m, {}, fp::store_single({}));", ea_x(), F(d))); return true;
        case Op::stfd: line(std::format("write64(m, {}, fp::bits({}));", ea_d(), F(d))); return true;
        case Op::stfdx: line(std::format("write64(m, {}, fp::bits({}));", ea_x(), F(d))); return true;
        case Op::stfiwx: line(std::format("write32(m, {}, static_cast<uint32_t>(fp::bits({})));", ea_x(), F(d))); return true;
        case Op::stfsu: case Op::stfsux: case Op::stfdu: case Op::stfdux: {
            const bool x = in.op == Op::stfsux || in.op == Op::stfdux, s1 = in.op == Op::stfsu || in.op == Op::stfsux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            line(std::format("{{ const uint32_t ea = {}; {}; {} = ea; }}", ea,
                             s1 ? std::format("write32(m, ea, fp::store_single({}))", F(d)) : std::format("write64(m, ea, fp::bits({}))", F(d)), R(a)));
            return true;
        }
        // ---------------------------------------------------------------- paired singles
        case Op::psq_l: case Op::psq_lu: case Op::psq_lx: case Op::psq_lux:
        case Op::psq_st: case Op::psq_stu: case Op::psq_stx: case Op::psq_stux: {
            const bool x = in.op == Op::psq_lx || in.op == Op::psq_lux || in.op == Op::psq_stx || in.op == Op::psq_stux;
            const bool u = in.op == Op::psq_lu || in.op == Op::psq_lux || in.op == Op::psq_stu || in.op == Op::psq_stux;
            const bool load = in.op == Op::psq_l || in.op == Op::psq_lu || in.op == Op::psq_lx || in.op == Op::psq_lux;
            const unsigned i = x ? in.psqx_i() : in.psq_i(), w = x ? in.psqx_w() : in.psq_w();
            const std::string base = u ? R(a) : RA0(a);
            const std::string ea = x ? (base == "0u" ? R(b) : std::format("{} + {}", base, R(b)))
                                     : (base == "0u" ? std::format("{}u", static_cast<uint32_t>(in.psq_d())) : base + plus(in.psq_d()));
            std::string s = std::format("{{ const uint32_t ea = {}; ", ea);
            s += psq(load ? "psq_load" : "psq_store", i, w != 0, std::format("{}, {}", F(d), P(d))) + ";";
            if (load) defs_[cur_].f |= uint64_t{1} << d | uint64_t{1} << (32 + d);  // (out-parameters: not assignments in the text)
            if (u) s += std::format(" {} = ea;", R(a));
            line(s + " }");
            return true;
        }
        case Op::ps_add: return pair(out, d, std::format("fp::single(fp::add({}, {}))", F(a), F(b)), std::format("fp::single(fp::add({}, {}))", P(a), P(b)));
        case Op::ps_sub: return pair(out, d, std::format("fp::single(fp::sub({}, {}))", F(a), F(b)), std::format("fp::single(fp::sub({}, {}))", P(a), P(b)));
        case Op::ps_div: return pair(out, d, std::format("fp::single(fp::div({}, {}))", F(a), F(b)), std::format("fp::single(fp::div({}, {}))", P(a), P(b)));
        case Op::ps_mul: {
            const unsigned cr = in.rc_reg();
            return pair(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), F(cr)),
                        std::format("fp::single(fp::mul({}, fp::round25({})))", P(a), P(cr)));
        }
        case Op::ps_muls0: case Op::ps_muls1: {
            const std::string cv = in.op == Op::ps_muls0 ? F(in.rc_reg()) : P(in.rc_reg());
            return pair(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), cv),
                        std::format("fp::single(fp::mul({}, fp::round25({})))", P(a), cv));
        }
        case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub:
        case Op::ps_madds0: case Op::ps_madds1: {
            const bool sub = in.op == Op::ps_msub || in.op == Op::ps_nmsub, neg = in.op == Op::ps_nmadd || in.op == Op::ps_nmsub;
            const unsigned cr = in.rc_reg();
            const std::string c0 = in.op == Op::ps_madds1 ? P(cr) : F(cr), c1 = in.op == Op::ps_madds0 ? F(cr) : P(cr);
            auto one = [&](const std::string& x, const std::string& cv, const std::string& y) {
                const std::string v = std::format("fp::single(fp::madd_single({}, {}, {}, {}))", x, cv, y, sub);
                return neg ? "fp::neg_unless_nan(" + v + ")" : v;
            };
            return pair(out, d, one(F(a), c0, F(b)), one(P(a), c1, P(b)));
        }
        case Op::ps_sum0:
            return pair(out, d, std::format("fp::single(fp::add({}, {}))", F(a), P(b)), std::format("fp::single({})", P(in.rc_reg())));
        case Op::ps_sum1:
            return pair(out, d, std::format("fp::single({})", F(in.rc_reg())), std::format("fp::single(fp::add({}, {}))", F(a), P(b)));
        case Op::ps_merge00: return pair(out, d, F(a), F(b));
        case Op::ps_merge01: return pair(out, d, F(a), P(b));
        case Op::ps_merge10: return pair(out, d, P(a), F(b));
        case Op::ps_merge11: return pair(out, d, P(a), P(b));
        case Op::ps_mr: return pair(out, d, F(b), P(b));
        case Op::ps_neg: return pair(out, d, std::format("fp::from_bits(fp::bits({}) ^ fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) ^ fp::kSign)", P(b)));
        case Op::ps_abs: return pair(out, d, std::format("fp::from_bits(fp::bits({}) & ~fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) & ~fp::kSign)", P(b)));
        case Op::ps_nabs: return pair(out, d, std::format("fp::from_bits(fp::bits({}) | fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) | fp::kSign)", P(b)));
        case Op::ps_sel: {
            const unsigned cr = in.rc_reg();
            return pair(out, d, std::format("{} >= -0.0 ? {} : {}", F(a), F(cr), F(b)), std::format("{} >= -0.0 ? {} : {}", P(a), P(cr), P(b)));
        }
        case Op::ps_res: return pair(out, d, std::format("fp::estimate_reciprocal({})", F(b)), std::format("fp::estimate_reciprocal({})", P(b)));
        case Op::ps_rsqrte:
            return pair(out, d, std::format("fp::single(fp::estimate_rsqrt({}))", F(b)), std::format("fp::single(fp::estimate_rsqrt({}))", P(b)));
        case Op::ps_cmpu0: case Op::ps_cmpo0:
            line(std::format("{} = fp::{}(c.fpscr, {}, {}, {});", CR(in.crfd()), compare_fn(), F(a), F(b), ordered(in.op)));
            return true;
        case Op::ps_cmpu1: case Op::ps_cmpo1:
            line(std::format("{} = fp::{}(c.fpscr, {}, {}, {});", CR(in.crfd()), compare_fn(), P(a), P(b), ordered(in.op)));
            return true;
        default:
            error_ = std::format("{} isn't handled by the lifter", ppc::spec(in.op).name);
            return false;
        }
    }

    const LiftInput& f_;
    const SingleInfo* single_;  // single mode, with its analysis; else null
    const SingleInfo* resume_;  // the double version of a single-mode function with resume points; else null
    bool twin_;
    bool vec_;  // vector mode (single mode's FPRs as ps::V)
    // A function that reads the FPSCR back: its arithmetic sets the FPSCR as Broadway's does (the
    // exception bits, FR, FI, FPRF: fp::record, CR1 left alone) and its compares FPCC. Elsewhere
    // nothing could see them before an instruction that sets them again, or one that doesn't
    // look (lifted arithmetic leaves them alone for speed: cpu.hpp, fp).
    bool fpscr_live_ = false;
    bool in_record_ = false;  // float_record's own lifting of the plain instruction
    std::string name_;
    size_t cur_ = 0;  // the instruction being emitted (an index into f_.insns)
    std::set<uint32_t> present_, labels_, callees_;
    std::map<uint32_t, const JumpTable*> tables_;
    std::set<unsigned> gprs_, crs_, fprs_, ps1s_;
    std::set<std::string> specials_;
    std::set<unsigned> gqrs_;
    bool writes_gqr_ = false;  // an mtspr to a GQR
    uint64_t flags_read_ = 0;
    struct Piece {  // an instruction's text: its label, itself, and what follows it (a resume point, a fall into the next function)
        std::string label, text, after;
    };
    std::vector<Piece> pieces_;
    static constexpr unsigned kPipeRunMost = 128;  // bytes in one run (cpu.hpp, kPipeRun)
    bool uses_pipe_ = false;
    bool uses_memory_ = false;  // a load or store: the function takes the guest's base (Mem) on entry
    std::vector<Regs> defs_, din_;   // per instruction: the locals it assigns; those dirty before it
    std::vector<Kind> kind_;
    std::vector<uint32_t> callee_;   // per kCall instruction
    std::string polls_;  // the safe points' blocks, after the body
    std::string error_;
    std::map<size_t, unsigned> kept_;  // find_forwards: a stw (by index) whose value stkN keeps
    unsigned kept_count_ = 0;
    std::map<size_t, std::pair<int, int>> forwards_;  // an lfd (by index): its high and low words' stkN (-1: read)
    std::map<size_t, uint32_t> high_const_;  // an lfd (by index) whose high word is this constant (constant_word)
    std::vector<std::vector<size_t>> succ_, pred_;  // constant_word: the function's ways, made at its first use
};

}  // namespace

bool changes_rounding(const Insn& in) {
    switch (in.op) {
    case Op::mtfsf: return (in.fm() & 1u) != 0;  // (FM's low bit: field 7, RN and NI)
    case Op::mtfsfi: return in.crfd() == 7;
    case Op::mtfsb0: case Op::mtfsb1: return in.rd() >= 30;
    default: return false;
    }
}

std::string strict_fp_preamble() {
    return "// The program changes FPSCR[RN], which the host's rounding direction follows: the compiler\n"
           "// must not fold or move floating-point arithmetic as if it were always round to nearest.\n"
           "#if defined(_MSC_VER) && !defined(__clang__)\n"
           "#pragma fenv_access(on)\n"
           "#elif defined(__clang__)\n"
           "#pragma clang diagnostic ignored \"-Wunknown-pragmas\"\n"
           "#pragma clang diagnostic ignored \"-Wignored-pragmas\"\n"
           "#pragma STDC FENV_ACCESS ON\n"
           "#elif defined(__GNUC__)\n"
           "#pragma GCC optimize(\"rounding-math\")\n"
           "#endif\n";
}

CallSummary summarize(const LiftInput& f) {
    Emitter e(f);
    const Lifted l = e.run();
    CallSummary s = e.summary();
    // A stub, a call through a pointer (the dispatcher's: anything may run) or a floating-point
    // enabled exception's way to the guest's handler: everything.
    if (!l.ok || l.code.contains("c.hooks->call") || l.code.contains("fp::enabled_exception")) s.own.all = true;
    return s;
}

std::map<uint32_t, RegSet> close_over_calls(const std::map<uint32_t, CallSummary>& summaries) {
    std::map<uint32_t, RegSet> sets;
    for (const auto& [a, s] : summaries) sets[a] = s.own;
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& [a, s] : summaries) {
            RegSet r = sets[a];
            for (uint32_t callee : s.callees) {
                const auto it = sets.find(callee);
                if (it == sets.end()) r.all = true;
                else r.add(it->second);
            }
            if (!(r == sets[a])) sets[a] = r, changed = true;
        }
    }
    return sets;
}

// Vector mode is for paired-single work: arithmetic, merges, psq_l and psq_st other than a
// prologue's and epilogue's through the stack pointer. Scalar single-precision code keeps its
// floats (a vector would only add the moves of each result into both halves).
bool paired_work(const LiftInput& f) {
    for (const auto& [a, in] : f.insns) {
        if ((ppc::spec(in.op).flags & (ppc::kPaired | ppc::kFloat)) != (ppc::kPaired | ppc::kFloat)) continue;  // (not dcbz_l)
        const bool psq = in.op == Op::psq_l || in.op == Op::psq_lu || in.op == Op::psq_st || in.op == Op::psq_stu;
        if (!(psq && in.ra() == 1)) return true;
    }
    return false;
}

Lifted lift(const LiftInput& f) {
    Emitter e(f);
    Lifted out = e.run();
    if (!out.ok) return out;
    out.code = e.expand(out.code);
    // Single mode, where the function's floating point allows it (and nothing in it waits for
    // interrupts: that reads the registers back). With halves read before they're written, the
    // double version stays, for when they don't hold single-precision values.
    SingleInfo info = analyse_single(f);
    if (!info.ok) return out;
    const bool vectors = f.paired_vectors && paired_work(f);
    uint64_t read = 0;
    {
        Emitter first(f, &info, nullptr, false, vectors);  // finds which "written" flags the ways out (and stfd) read
        if (!first.run().ok) return out;
        read = first.flags_read();
    }
    info.flags = read;
    Emitter s(f, &info, nullptr, false, vectors);
    Lifted single = s.run();
    if (!single.ok || single.code.contains("c.hooks->idle")) return out;  // (a poll loop reads the registers back)
    single.code = s.expand(single.code);
    if (info.live_in || info.resumes) {
        Emitter d(f, nullptr, &info, true);
        Lifted twin = d.run();
        if (!twin.ok) return out;
        single.code = d.expand(twin.code) + single.code;
    }
    return single;
}

LiftInput lift_input(const Cfg& cfg, const Function& f) {
    LiftInput in;
    in.start = f.start;
    for (uint32_t a : f.insns) {
        const Insn i = cfg.insn(a);
        in.insns.emplace_back(a, i);
        if (i.op == Op::b && i.lk() && i.branch_target(a) == a + 4) in.not_calls.insert(a);
    }
    in.jtabs = f.jtabs;
    in.falls_into = f.falls_into;
    const auto& fs = cfg.functions();
    in.is_function = [&fs](uint32_t a) { return fs.contains(a); };
    in.outside_image = [&cfg](uint32_t a) { return cfg.outside_image(a); };
    in.pure_call = [&cfg](uint32_t target, RegEffects& e) {
        const FunctionInsns code = [&cfg](uint32_t start) {
            std::vector<std::pair<uint32_t, Insn>> v;
            const auto it = cfg.functions().find(start);
            if (it != cfg.functions().end())
                for (uint32_t a : it->second.insns) v.emplace_back(a, cfg.insn(a));
            return v;
        };
        return pure_function(target, code, e);
    };
    return in;
}

}  // namespace qilin
