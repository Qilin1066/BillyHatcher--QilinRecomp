#include "cfg.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <tuple>

namespace qilin {

using ppc::Insn;
using ppc::Op;

namespace {

constexpr unsigned kCtr = 9;            // SPR number of CTR
constexpr uint32_t kTableWindow = 48;   // instructions searched back from a bctr (CodeWarrior schedules the bound
                                        // check up to 38 before it in Wii Sports)
constexpr size_t kMaxHeuristicTable = 1024;

bool branch_always(unsigned bo) { return (bo & 0x14) == 0x14; }

// Does the instruction (possibly) write GPR r? A call may write the
// registers the PowerPC EABI doesn't preserve (r0, r3-r12); the string loads
// may write anything.
bool writes_gpr(const Insn& in, unsigned r) {
    const ppc::Spec& s = ppc::spec(in.op);
    if ((s.flags & ppc::kLk) && in.lk()) return r == 0 || (r >= 3 && r <= 12);
    if (in.op == Op::lswi || in.op == Op::lswx) return true;
    if ((s.flags & (ppc::kLoad | ppc::kStore)) && (s.flags & (ppc::kRaNonZero | ppc::kRaNotZeroOrRd)) &&
        in.ra() == r)
        return true;  // update forms write their base
    if (s.flags & (ppc::kStore | ppc::kFloat)) return false;
    if (in.op == Op::mtmsr || in.op == Op::mtsrin) return false;  // read rS
    if (in.op == Op::lmw) return in.rd() <= r;
    if (s.operands[0] == ppc::Opnd::rD) return in.rd() == r;
    if (s.operands[0] == ppc::Opnd::rA) return in.ra() == r;
    return false;
}

// Does the instruction (possibly) write CR field f? A call may write any (the EABI keeps only
// cr2-cr4, and hand-written code keeps nothing).
bool writes_cr(const Insn& in, unsigned f) {
    const ppc::Spec& s = ppc::spec(in.op);
    if ((s.flags & ppc::kLk) && in.lk()) return true;
    if ((s.flags & ppc::kRc) && in.rc()) return f == ((s.flags & (ppc::kFloat | ppc::kPaired)) ? 1u : 0u);
    switch (in.op) {
    case Op::andi_rc: case Op::andis_rc: case Op::addic_rc: case Op::stwcx_rc: return f == 0;
    case Op::cmp: case Op::cmpi: case Op::cmpl: case Op::cmpli: case Op::fcmpu: case Op::fcmpo:
    case Op::ps_cmpu0: case Op::ps_cmpo0: case Op::ps_cmpu1: case Op::ps_cmpo1:
    case Op::mcrf: case Op::mcrxr: case Op::mcrfs:
        return in.crfd() == f;
    case Op::crand: case Op::crandc: case Op::creqv: case Op::crnand: case Op::crnor: case Op::cror: case Op::crorc: case Op::crxor:
        return (in.rd() >> 2) == f;
    case Op::mtcrf: return (in.crm() & (0x80u >> f)) != 0;
    default: return false;
    }
}

// Code above `in` can reach the instruction after it only by falling through it.
bool ends_straight_line(const Insn& in) { return Cfg::is_terminator(in); }

}  // namespace

const char* origin_name(Origin o) {
    switch (o) {
    case Origin::Entry: return "entry";
    case Origin::Call: return "call";
    case Origin::TailCall: return "tail-call";
    case Origin::ImmPtr: return "imm-ptr";
    case Origin::DataPtr: return "data-ptr";
    case Origin::Gap: return "gap";
    }
    return "?";
}

std::string percent(uint64_t part, uint64_t whole, int decimals) {
    if (whole == 0) return "n/a";
    uint64_t scale = 100;
    for (int i = 0; i < decimals; ++i) scale *= 10;
    const uint64_t v = (part * scale + whole / 2) / whole;
    uint64_t div = 1;
    for (int i = 0; i < decimals; ++i) div *= 10;
    if (decimals == 0) return std::format("{}%", v);
    return std::format("{}.{:0{}}%", v / div, v % div, decimals);
}

struct Cfg::Explored {
    Function f;
    // Tail-call targets at clean boundaries that aren't starts yet: (branch, target).
    std::vector<std::pair<uint32_t, uint32_t>> new_tails;
};

Cfg::Cfg(const Dol& dol) : dol_(dol) {
    for (const DolSection& s : dol.sections)
        if (s.text) text_.push_back(&s);
    if (!text_.empty()) {
        text_lo_ = text_.front()->address;
        text_hi_ = text_.back()->end();
        decoded_.reserve((text_hi_ - text_lo_) / 4);
        for (uint32_t a = text_lo_; a < text_hi_; a += 4)
            decoded_.push_back(dol.text_section_at(a) ? ppc::decode(dol.u32(a)) : Insn{});
        targeted_.assign(decoded_.size(), false);
        for (uint32_t a = text_lo_; a < text_hi_; a += 4) {
            const Insn& in = decoded_[(a - text_lo_) / 4];
            if ((in.op != Op::b && in.op != Op::bc) || in.lk()) continue;
            const uint32_t t = in.branch_target(a);
            if (t >= text_lo_ && t < text_hi_ && t % 4 == 0) targeted_[(t - text_lo_) / 4] = true;
        }
    }
}

bool Cfg::in_text(uint32_t a) const { return a % 4 == 0 && dol_.text_section_at(a) != nullptr; }

Insn Cfg::insn(uint32_t a) const {
    if (!in_text(a)) return {};
    return decoded_[(a - text_lo_) / 4];
}

bool Cfg::is_terminator(const Insn& in) {
    switch (in.op) {
    case Op::b: return !in.lk();
    case Op::bclr:
    case Op::bcctr: return !in.lk() && branch_always(in.rd());
    case Op::rfi: return true;
    case Op::tw:
    case Op::twi: return in.rd() == 31;  // trap unconditionally
    default: return false;
    }
}

bool Cfg::sets_up_frame(uint32_t a) const {
    // stwu r1,-n(r1), possibly after mflr r0 (mfspr r0,LR)
    for (uint32_t p = a; p < a + 8; p += 4) {
        const Insn in = insn(p);
        if (in.op == Op::stwu && in.rd() == 1 && in.ra() == 1 && in.simm() < 0) return true;
        if (!(in.op == Op::mfspr && in.spr() == 8 && in.rd() == 0)) return false;
    }
    return false;
}

// Unreachable code CodeWarrior leaves right after a function's last
// instruction, which belongs to that function: a lone blr (after a final tail
// call, a trap, or another blr), or an epilogue that tears the frame down
// (`addi r1, r1, n` ... `blr`) after a final call through `bctr`. Returns its
// length in words, 0 if `a` isn't such code. Callers check that nothing
// branches to it or points at it: then it's a function of its own.
uint32_t Cfg::leftover_words(uint32_t a) const {
    auto it = funcs_.upper_bound(a - 4);
    if (!in_text(a - 4) || it == funcs_.begin()) return 0;
    --it;
    if (it->second.end != a || !is_terminator(insn(a - 4))) return 0;
    if (insn(a).word == 0x4E800020u) return 1;
    const Insn last = insn(a - 4);
    if (!((last.op == Op::b || last.op == Op::bcctr) && !last.lk())) return 0;
    bool teardown = false;
    for (uint32_t p = a, n = 1; n <= 16 && in_text(p); p += 4, ++n) {
        const Insn in = insn(p);
        if (!in.valid() || (in.op == Op::stwu && in.ra() == 1)) return 0;
        if (in.op == Op::addi && in.rd() == 1 && in.ra() == 1 && in.simm() > 0) teardown = true;
        if (is_terminator(in)) return teardown && in.op == Op::bclr ? n : 0;
    }
    return 0;
}

bool Cfg::clean_boundary(uint32_t a) const {
    const DolSection* s = in_text(a) ? dol_.text_section_at(a) : nullptr;
    if (!s || !insn(a).valid()) return false;
    if (a == s->address) return true;
    const Insn prev = insn(a - 4);
    return prev.word == 0 || is_terminator(prev);
}

uint32_t Cfg::bound_of(uint32_t start) const {
    const DolSection* s = dol_.text_section_at(start);
    auto next = starts_.upper_bound(start);
    if (next != starts_.end() && next->first < s->end()) return next->first;
    return s->end();
}

void Cfg::add_start(uint32_t a, Origin o) {
    if (dropped_.contains(a) || !in_text(a)) return;
    auto [it, inserted] = starts_.try_emplace(a, o);
    if (!inserted && o < it->second) it->second = o;
}

// CodeWarrior's switch:
//     cmplwi  crN, rI, N        (or a bound of N + 1 checked with bge)
//     bgt     crN, default
//     lis     rX, table@ha
//     slwi    rB, rI, 2
//     addi    rA, rX, table@l
//     lwzx    rT, rA, rB
//     mtctr   rT
//     bctr
// in any order the scheduler chose, all on the straight line into the bctr.
// Where the function containing `a` most likely starts, before any analysis
// has found it: the nearest stack-frame set-up (stwu r1, -n(r1)) at a clean
// boundary, the word after the nearest padding or data (a function is one run
// of code), or the section start.
uint32_t Cfg::prologue_before(uint32_t lo, uint32_t a) const {
    for (uint32_t p = a; p > lo;) {
        p -= 4;
        const Insn in = insn(p);
        if (!in.valid()) return p + 4;
        if (in.op == Op::stwu && in.rd() == 1 && in.ra() == 1 && in.simm() < 0 && clean_boundary(p)) return p;
    }
    return lo;
}

// The value of a callee-saved register that the code from `start` to `at`
// sets once, to an address: `lis rX, hi`, possibly followed by
// `addi rX, rX, lo` (or `ori`), as CodeWarrior does for a function's data pool. Calls preserve
// r14-r31 under the EABI, so they don't count as writes.
std::optional<uint32_t> Cfg::constant_reg(uint32_t start, uint32_t at, unsigned r) const {
    if (r == 0 || r == 1 || r == 2 || r == 13) return std::nullopt;
    const bool preserved = r >= 14;  // a volatile register qualifies only with no call after its writer
    std::vector<uint32_t> writers;
    for (uint32_t p = start; p < at; p += 4) {
        const Insn in = insn(p);
        if (!in.valid()) return std::nullopt;
        const bool call = (ppc::spec(in.op).flags & ppc::kLk) && in.lk() && !not_calls_.contains(p);
        if (call && !preserved && !writers.empty()) return std::nullopt;
        if (!call && writes_gpr(in, r)) writers.push_back(p);
    }
    if (writers.size() == 1) {  // lis rX, hi alone: the low half is added where it's used
        const Insn hi = insn(writers[0]);
        if (hi.op == Op::addis && hi.ra() == 0) return hi.uimm() << 16;
        return std::nullopt;
    }
    if (writers.size() != 2) return std::nullopt;
    const Insn hi = insn(writers[0]), lo = insn(writers[1]);
    if (hi.op != Op::addis || hi.ra() != 0) return std::nullopt;
    if (lo.op == Op::addi && lo.ra() == r) return (hi.uimm() << 16) + static_cast<uint32_t>(lo.simm());
    if (lo.op == Op::ori && lo.rd() == r) return (hi.uimm() << 16) | lo.uimm();
    return std::nullopt;
}

// The next stack-frame set-up after `a` at a clean boundary, or `hi`.
uint32_t Cfg::prologue_after(uint32_t a, uint32_t hi) const {
    for (uint32_t p = a + 4; p < hi; p += 4) {
        const Insn in = insn(p);
        if (in.op == Op::stwu && in.rd() == 1 && in.ra() == 1 && in.simm() < 0 && clean_boundary(p)) return p;
    }
    return hi;
}

// Does a direct branch in [start, fend), from outside [lo, hi], land in (lo, hi]?
// Then code in (lo, hi] can be reached without running `lo` first.
bool Cfg::branched_into(uint32_t lo, uint32_t hi, uint32_t start, uint32_t fend) const {
    for (uint32_t q = start; q < fend; q += 4) {
        if (q >= lo && q <= hi) continue;
        const Insn b = insn(q);
        if ((b.op != Op::b && b.op != Op::bc) || b.lk()) continue;
        const uint32_t t = b.branch_target(q);
        if (t > lo && t <= hi) return true;
    }
    return false;
}

// A callee-saved register restored from the stack on the way out
// (`lmw rN, d(r1)` or `lwz rN, d(r1)`, then straight on to `blr`): the
// function's value of the register is dead there.
bool Cfg::epilogue_restore(uint32_t a) const {
    const Insn in = insn(a);
    if (!((in.op == Op::lmw || in.op == Op::lwz) && in.ra() == 1)) return false;
    for (uint32_t p = a + 4, n = 0; n < 12 && in_text(p); p += 4, ++n) {
        const Insn x = insn(p);
        if (x.op == Op::bclr) return !x.lk() && branch_always(x.rd());
        const bool restore = ((x.op == Op::lmw || x.op == Op::lwz) && x.ra() == 1) || (x.op == Op::mtspr && x.spr() == 8) ||
                             (x.op == Op::addi && x.rd() == 1 && x.ra() == 1);
        if (!restore) return false;
    }
    return false;
}

// Is `def` the only write of GPR r that reaches `use`? `def` is above `use`
// on a path the caller walked, which crossed a join (a branch target). The
// region from `def` down to `use` grows to cover every branch back into it;
// if anything enters it from above `def`, or anything in it writes r, another
// value could reach `use`.
bool Cfg::reaches_alone(uint32_t def, uint32_t use, unsigned r, uint32_t start, uint32_t fend) const {
    uint32_t end = use;
    for (bool grew = true; grew;) {
        grew = false;
        for (uint32_t q = start; q < fend; q += 4) {
            const Insn b = insn(q);
            if ((b.op != Op::b && b.op != Op::bc) || b.lk()) continue;
            const uint32_t t = b.branch_target(q);
            if (t <= def || t > end) continue;
            if (q < def) return false;
            if (q > end) {
                end = q;
                grew = true;
            }
        }
    }
    for (uint32_t p = def + 4; p <= end; p += 4) {
        if (p == use) continue;
        const Insn in = insn(p);
        if (!in.valid() || (writes_gpr(in, r) && !epilogue_restore(p))) return false;
    }
    return true;
}

// The value of GPR r at `at` when the function sets it more than once, but
// the last time before `at` is `lis rX, hi` (possibly with `addi`/`ori rX,
// rX, lo` right after, or `addi r, rY, lo` after `lis rY, hi`) at the head of
// a region that can only be entered through that head: a loop set up after
// earlier, unrelated uses of the register. The region [head, end] grows to
// cover every branch back into it; any branch into it from before the head,
// or any other write in it, fails. A volatile register (r3-r12) qualifies
// only if the region makes no call.
std::optional<uint32_t> Cfg::region_constant(uint32_t start, uint32_t fend, uint32_t at, unsigned r,
                                             Regions& regions) const {
    if (r == 0 || r == 1 || r == 2 || r == 13) return std::nullopt;
    std::optional<uint32_t> last;
    for (uint32_t p = start; p < at; p += 4) {
        const Insn in = insn(p);
        if (!in.valid()) return std::nullopt;
        const bool call = (ppc::spec(in.op).flags & ppc::kLk) && in.lk() && !not_calls_.contains(p);
        if (!call && writes_gpr(in, r)) last = p;
    }
    if (!last) return std::nullopt;
    uint32_t head = *last, value = 0;
    const Insn w = insn(*last);
    if (w.op == Op::addis && w.ra() == 0) {
        value = w.uimm() << 16;
    } else if (((w.op == Op::addi && w.ra() != 0) || (w.op == Op::ori && w.ra() == r)) && *last > start) {
        // The `lis` is the previous writer of the high half's register (r
        // itself, or another the low half is added to) on the straight line.
        const unsigned high_reg = w.op == Op::addi ? w.ra() : w.rd();
        std::optional<uint32_t> hi;
        for (uint32_t p = *last; p > start;) {
            p -= 4;
            const Insn x = insn(p);
            if (!x.valid() || ends_straight_line(x)) return std::nullopt;
            if (high_reg < 14 && (ppc::spec(x.op).flags & ppc::kLk) && x.lk()) return std::nullopt;  // a call may change it
            if (writes_gpr(x, high_reg)) {
                hi = p;
                break;
            }
        }
        if (!hi) return std::nullopt;
        const Insn h = insn(*hi);
        if (h.op != Op::addis || h.ra() != 0) return std::nullopt;
        if (branched_into(*hi, *last, start, fend)) return std::nullopt;
        head = *hi;
        value = w.op == Op::addi ? (h.uimm() << 16) + static_cast<uint32_t>(w.simm()) : (h.uimm() << 16) | w.uimm();
    } else {
        return std::nullopt;
    }
    // Grow the region to cover every branch into it.
    uint32_t end = at;
    for (bool grew = true; grew;) {
        grew = false;
        for (uint32_t q = start; q < fend; q += 4) {
            const Insn b = insn(q);
            if ((b.op != Op::b && b.op != Op::bc) || b.lk()) continue;
            const uint32_t t = b.branch_target(q);
            if (t <= head || t > end) continue;
            if (q < head) return std::nullopt;  // enters past the head
            if (q > end) {
                end = q;
                grew = true;
            }
        }
    }
    for (uint32_t p = *last + 4; p <= end; p += 4) {
        const Insn in = insn(p);
        if (!in.valid()) return std::nullopt;
        const bool call = (ppc::spec(in.op).flags & ppc::kLk) && in.lk() && !not_calls_.contains(p);
        if (call && r < 14) return std::nullopt;  // a call may change a volatile register
        if (!call && writes_gpr(in, r) && !epilogue_restore(p)) return std::nullopt;
    }
    regions.emplace_back(head + 4, end);  // (a pointer to the head itself enters through it: the function's start, say)
    return value;
}

// A switch inside a loop whose index the compiler strength-reduced: the
// table is indexed by rB, which steps by 4, and bounds-checked on rI, which
// steps by 1 (both up, or both down). Proven when the last writes of both
// before the switch set them together (nothing can branch in between) to 4k
// and k, or the last write of rB is `slwi rB, rI, 2`, and that heads a region
// holding the switch that can only be entered through it: the region grows to
// cover every branch back into it, a branch into it from before the setting
// fails, and inside it the only writes to either register are one step of
// each, again together. Then rB == 4 * rI (modulo 2^32: the check on rI is
// unsigned) wherever the switch runs. Calls in
// the region are allowed only if both registers survive calls. Returns rI.
std::optional<unsigned> Cfg::scaled_index(uint32_t start, uint32_t fend, uint32_t at, unsigned rb, unsigned ri,
                                          Regions& regions) const {
    if (rb == ri || rb == 0 || ri == 0 || rb == 1 || ri == 1) return std::nullopt;
    auto is_call = [&](uint32_t p, const Insn& in) {
        return (ppc::spec(in.op).flags & ppc::kLk) && in.lk() && !not_calls_.contains(p);
    };
    // The last writes before the switch.
    std::optional<uint32_t> ib, ii;
    for (uint32_t p = start; p < at; p += 4) {
        const Insn in = insn(p);
        if (!in.valid() || is_call(p, in)) continue;
        if (writes_gpr(in, rb)) ib = p;
        if (writes_gpr(in, ri)) ii = p;
    }
    if (!ib) return std::nullopt;
    auto constant = [&](uint32_t p, unsigned r) -> std::optional<int32_t> {  // li r, n
        const Insn x = insn(p);
        if (x.op != Op::addi || x.rd() != r || x.ra() != 0) return std::nullopt;
        return x.simm();
    };
    auto is_step = [&](uint32_t p, unsigned r, int32_t by) {
        const Insn x = insn(p);
        return x.op == Op::addi && x.rd() == r && x.ra() == r && x.simm() == by;
    };
    // Two instructions on one straight line that nothing branches into.
    auto together = [&](uint32_t x, uint32_t y) {
        const uint32_t lo = std::min(x, y), hi = std::max(x, y);
        for (uint32_t p = lo; p < hi; p += 4) {
            const Insn in = insn(p);
            if (!in.valid() || ends_straight_line(in) || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr ||
                is_call(p, in))
                return false;
        }
        return !branched_into(lo, hi, start, fend) && !(at >= lo && at <= hi);
    };
    // Either order: the step written last before the switch, at the loop's
    // foot, would also be a last writer if the loop runs downwards. Only
    // constants qualify here, or `slwi rB, rI, 2` before the loop.
    const Insn from = insn(*ib);
    const bool shifted = from.op == Op::rlwinm && from.ra() == rb && from.rd() == ri && from.rb() == 2 && from.mb() == 0 && from.me() == 29 && !from.rc();
    if (!shifted) {
        if (!ii) return std::nullopt;
        const auto kb = constant(*ib, rb), ki = constant(*ii, ri);
        if (!kb || !ki || *kb != 4 * *ki || !together(*ib, *ii)) return std::nullopt;
    }
    const uint32_t init_lo = shifted ? *ib : std::min(*ib, *ii), head = (shifted ? *ib : std::max(*ib, *ii)) + 4;
    if (head > at) return std::nullopt;
    uint32_t end = at;
    for (bool grew = true; grew;) {
        grew = false;
        for (uint32_t q = start; q < fend; q += 4) {
            const Insn b = insn(q);
            if ((b.op != Op::b && b.op != Op::bc) || b.lk()) continue;
            const uint32_t t = b.branch_target(q);
            if (t < head || t > end) continue;
            if (q < init_lo) return std::nullopt;  // enters without the setting
            if (q > end) {
                end = q;
                grew = true;
            }
        }
    }
    std::vector<uint32_t> sb, si;
    bool calls = false;
    for (uint32_t p = head; p <= end; p += 4) {
        const Insn in = insn(p);
        if (!in.valid()) return std::nullopt;
        if (is_call(p, in)) {
            calls = true;
            continue;
        }
        if (epilogue_restore(p)) continue;
        if (writes_gpr(in, rb)) sb.push_back(p);
        if (writes_gpr(in, ri)) si.push_back(p);
    }
    if (calls && (rb < 14 || ri < 14)) return std::nullopt;
    const auto both_step = [&](int32_t by) { return is_step(sb[0], rb, 4 * by) && is_step(si[0], ri, by); };
    if (sb.size() != 1 || si.size() != 1 || !(both_step(1) || both_step(-1)) || !together(sb[0], si[0]))
        return std::nullopt;
    regions.emplace_back(head, end);
    return ri;
}

// Does a word in data, outside the tables ([lo, hi) each), hold an address in
// one of the regions? A switch elsewhere, or a pointer, could then enter it
// without going through its head.
bool Cfg::pointed_into(const Regions& regions, const Regions& tables) const {
    if (regions.empty()) return false;
    for (const DolSection& s : dol_.sections) {
        if (s.text) continue;
        for (uint32_t a = (s.address + 3) & ~3u; a + 4 <= s.end(); a += 4) {
            if (std::ranges::any_of(tables, [a](const auto& t) { return a >= t.first && a < t.second; })) continue;
            const uint32_t v = dol_.u32(a);
            for (const auto& [head, end] : regions)
                if (v >= head && v <= end) return true;
        }
    }
    return false;
}

bool Cfg::resolve_table(uint32_t start, uint32_t bound, uint32_t fend, uint32_t at, JumpTable& out, bool check_pointers) const {
    Regions regions;
    const uint32_t lo = std::max(start, at >= kTableWindow * 4 ? at - kTableWindow * 4 : 0u);
    // The latest instruction before `before` that writes GPR r, walking back
    // on the straight line. Where the code above can't fall through (an early
    // return, say), the walk continues from the one branch in the function
    // that jumps there, if there is exactly one.
    // Crossing a join (a word some branch lands on) means other paths reach
    // `before` too: then the write found must be the only one that can.
    auto def_of = [&](unsigned r, uint32_t before) -> std::optional<uint32_t> {
        uint32_t p = before;
        bool joined = false;
        for (int steps = 0; steps < 64 && p > start; ++steps) {
            const Insn in = insn(p - 4);
            if (!in.valid()) return std::nullopt;
            if (targeted_[(p - text_lo_) / 4]) joined = true;
            if (ends_straight_line(in)) {
                std::optional<uint32_t> from;
                for (uint32_t q = start; q < at; q += 4) {
                    const Insn b = insn(q);
                    if ((b.op == Op::b || b.op == Op::bc) && !b.lk() && b.branch_target(q) == p) {
                        if (from) return std::nullopt;
                        from = q;
                    }
                }
                if (!from) return std::nullopt;
                p = *from;
                continue;
            }
            p -= 4;
            if (writes_gpr(in, r)) {
                if (joined && !reaches_alone(p, before, r, start, fend)) return std::nullopt;
                return p;
            }
        }
        return std::nullopt;
    };
    // The one instruction whose value GPR r holds at `before` on every path of the function that comes there
    // (a loop's head, say, which its last branch reaches too), or none. A switch's cases, which nothing
    // branches to, come from the bctr above them, and any other switch of the function must have that value
    // too, as its cases may lie on the way; data that points at code passed is looked for with the regions
    // (pointed_into).
    auto reaching = [&](unsigned r, uint32_t before) -> std::optional<uint32_t> {
        std::map<uint32_t, std::vector<uint32_t>> branches_to;
        for (uint32_t q = before; q < at; q += 4)  // (this switch's own cases bring the same value back)
            if (writes_gpr(insn(q), r)) return std::nullopt;
        std::vector<uint32_t> work{before};
        for (uint32_t q = start; q < fend; q += 4) {
            const Insn b = insn(q);
            if (b.op == Op::bcctr && !b.lk() && q != at) work.push_back(q);
            if ((b.op == Op::b || b.op == Op::bc) && !b.lk()) branches_to[b.branch_target(q)].push_back(q);
        }
        std::optional<uint32_t> found;
        std::set<uint32_t> seen;
        while (!work.empty()) {
            const uint32_t p = work.back();
            work.pop_back();
            if (!seen.insert(p).second) continue;
            if (p <= start) return std::nullopt;  // as the caller left it
            // Instruction q ran before p: it wrote the register, or what is before q did.
            const auto from = [&](uint32_t q) {
                const Insn in = insn(q);
                if (!in.valid()) return false;
                if (r < 14 && (ppc::spec(in.op).flags & ppc::kLk) && in.lk() && !not_calls_.contains(q)) return false;
                if (!writes_gpr(in, r)) return work.push_back(q), true;
                if (found && *found != q) return false;
                found = q;
                return true;
            };
            const bool falls = !ends_straight_line(insn(p - 4));
            if (falls && !from(p - 4)) return std::nullopt;
            const auto joined = branches_to.find(p);
            if (joined != branches_to.end()) {
                for (const uint32_t q : joined->second)
                    if (!from(q)) return std::nullopt;
            } else if (!falls) {
                uint32_t q = p - 4;
                while (q > start && !(insn(q).op == Op::bcctr && !insn(q).lk())) q -= 4;
                if (q <= start) {
                    // An unreferenced nop after a return can be alignment padding before a branch target.
                    if (insn(p).word == 0x60000000) continue;
                    return std::nullopt;
                }
                if (!from(q)) return std::nullopt;
            }
        }
        if (found) regions.emplace_back(*seen.begin(), *seen.rbegin());
        return found;
    };
    // mtctr rT, with nothing else writing CTR in between.
    std::optional<uint32_t> mt;
    for (uint32_t p = at; p > lo && !mt;) {
        p -= 4;
        const Insn in = insn(p);
        if (!in.valid() || ends_straight_line(in)) break;
        // A call between: CTR is the callee's to change (volatile), so a mtctr before it isn't the table's.
        if ((in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr) && in.lk()) break;
        if (in.op == Op::mtspr && in.spr() == kCtr) mt = p;
        else if (in.op == Op::bc || in.op == Op::bcctr || in.op == Op::bclr) {
            if (!(in.rd() & 4)) break;  // decrements CTR
        }
    }
    if (!mt) return false;
    const auto lw = def_of(insn(*mt).rd(), *mt);
    if (!lw || insn(*lw).op != Op::lwzx) return false;
    const Insn load = insn(*lw);
    // lwzx adds its two registers, so the compiler may put the table base in
    // either: try the usual order (base in rA), then the swapped one.
    auto attempt = [&](unsigned base_r, unsigned index_r) -> bool {
        regions.clear();
        // The table address: lis rX, hi; addi rA, rX, lo (or ori).
        uint32_t table = 0;
        if (const auto base_def = def_of(base_r, *lw)) {
            const Insn base = insn(*base_def);
            if (!((base.op == Op::addi && base.ra() != 0) || base.op == Op::ori)) return false;
            const unsigned high_reg = base.op == Op::addi ? base.ra() : base.rd();  // ori rA, rS, uimm: rS is in the rD field
            const uint32_t low = base.op == Op::addi ? static_cast<uint32_t>(base.simm()) : base.uimm();
            std::optional<uint32_t> high_value;
            if (const auto hi_def = def_of(high_reg, *base_def)) {
                const Insn high = insn(*hi_def);
                if (high.op != Op::addis || high.ra() != 0) return false;
                high_value = high.uimm() << 16;
            } else {
                high_value = constant_reg(start, at, high_reg);  // a data-pool base set up earlier
                if (!high_value) high_value = region_constant(start, fend, at, high_reg, regions);  // ... or at a loop's head
                if (!high_value) {  // ... or further up, and on all ways here by the same lis
                    const auto def = reaching(high_reg, *base_def);
                    if (def && insn(*def).op == Op::addis && insn(*def).ra() == 0) high_value = insn(*def).uimm() << 16;
                }
            }
            if (!high_value) return false;
            table = base.op == Op::ori ? (*high_value | low) : (*high_value + low);
        } else {
            // The whole address in a register set before a loop that is entered
            // by a jump to its condition at the foot (the SDK's GXSetVtxDescv):
            // nothing on the straight line above the switch defines it.
            const auto whole = region_constant(start, fend, at, base_r, regions);
            if (!whole) return false;
            table = *whole;
        }
        const DolSection* data = dol_.section_at(table);
        if (!data || data->text || table % 4) return false;
        // The index: slwi rB, rI, 2; or rB stepping by 4 alongside rI (scaled_index).
        // The scheduler may put the bound check before the shift or after it.
        std::optional<unsigned> index;
        std::optional<uint32_t> shift_at;
        // clrlslwi rB, rI, n, 2 (rlwinm rB, rI, 2, n - 2, 29) keeps the index below 2^(32 - n) by itself (a switch on a byte).
        bool masked = false;
        std::optional<uint32_t> mask_count;
        if (const auto shift_def = def_of(index_r, *lw)) {
            const Insn shift = insn(*shift_def);
            if (shift.op == Op::rlwinm && shift.rb() == 2 && shift.mb() <= 29 && shift.me() == 29) {
                index = shift.rd();  // rlwinm rA, rS, ...: rS is in the rD field
                shift_at = shift_def;
                masked = shift.mb() > 0;
                if (masked && 30 - shift.mb() <= 10) mask_count = 1u << (30 - shift.mb());
            }
        }

        // The bound: cmplwi crN, rI, N, then a conditional branch out of the
        // straight line: bgt crN (index > N) or bge crN (index >= N). Nothing
        // may branch in between the check and the bctr.
        // The exit must leave the straight line (a bgt over a few instructions above the bctr would
        // take an index past the bound to it all the same), and no instruction between the check and
        // the exit may change the CR field it tests.
        std::optional<uint32_t> count;
        std::optional<std::pair<unsigned, unsigned>> exit;  // CR bit, branch-if-true
        uint32_t exit_at = 0;
        for (uint32_t p = *lw; p > lo && !count;) {
            p -= 4;
            const Insn in = insn(p);
            if (!in.valid() || ends_straight_line(in)) break;
            if ((in.op == Op::bc || in.op == Op::bclr) && !in.lk() && !exit) {  // bgt default, or bgtlr
                const bool leaves = in.op == Op::bclr || in.branch_target(p) <= p || in.branch_target(p) > at;
                exit = std::pair{in.ra(), !leaves ? 2u : (in.rd() & 0x1E) == 12 ? 1u : (in.rd() & 0x1E) == 4 ? 0u : 2u};
                exit_at = p;
                continue;
            }
            // Above the shift, the index must not change on the way down to it
            // (below it, the shifted copy is what's used).
            if (index && p < *shift_at && writes_gpr(in, *index)) break;
            if (!index && writes_gpr(in, index_r)) break;
            if (in.op == Op::cmpli && exit && (!index || in.ra() == *index)) {
                if (index && p > *shift_at) {  // the check after the shift: the index unchanged in between
                    bool changed = false;
                    for (uint32_t q = *shift_at + 4; q < p; q += 4) changed |= writes_gpr(insn(q), *index);
                    if (changed) break;
                }
                if (!index && !scaled_index(start, fend, at, index_r, in.ra(), regions)) break;
                const unsigned crf = in.crfd();
                bool clobbered = false;
                for (uint32_t q = p + 4; q < exit_at; q += 4) clobbered |= writes_cr(insn(q), crf);
                if (clobbered) break;
                if (exit->first == 4 * crf + 1 && exit->second == 1) count = in.uimm() + 1;  // bgt
                else if (exit->first == 4 * crf + 0 && exit->second == 0) count = in.uimm();  // bge
                if (count && branched_into(p, at, start, fend)) count.reset();
                break;
            }
        }
        if (!index && !count) return false;  // a strength-reduced index needs its proof

        JumpTable t;
        t.at = at;
        t.table = table;
        auto plausible = [&](uint32_t target) { return target >= start && target < bound && in_text(target) && insn(target).valid(); };
        // The mask's bound alone proves the table only if every entry it allows is code here (else a
        // compare the search missed bounds it more tightly).
        if (count && mask_count) count = std::min(*count, *mask_count);
        if (!count && mask_count && dol_.mapped(table, 4 * *mask_count)) {
            bool all = true;
            for (uint32_t k = 0; k < *mask_count && all; ++k) all = plausible(dol_.u32(table + 4 * k));
            if (all) count = mask_count;
        }
        if (!count && masked) return false;
        if (count) {
            if (*count == 0 || !dol_.mapped(table, 4 * *count)) return false;
            for (uint32_t k = 0; k < *count; ++k) {
                const uint32_t target = dol_.u32(table + 4 * k);
                if (!plausible(target)) return false;
                t.entries.push_back(target);
            }
            // Besides this switch's own table, the tables of other proven switches
            // inside the regions may point into them: those are entered from
            // inside, after the head (two switches in one loop whose table bases
            // are set before it, as in nw4r::ef::ParticleManager::Calc).
            if (check_pointers) {
                Regions tables{{table, table + 4 * *count}};
                for (const auto& [head, end] : regions)
                    for (uint32_t q = head; q <= end; q += 4) {
                        const Insn b = insn(q);
                        JumpTable other;
                        if (q != at && b.op == Op::bcctr && !b.lk() && branch_always(b.rd()) &&
                            resolve_table(start, bound, fend, q, other, false) && other.proven)
                            tables.emplace_back(other.table, other.end());
                    }
                if (pointed_into(regions, tables)) return false;
            }
            t.proven = true;
        } else {
            if (!regions.empty()) return false;  // a region proof needs its pointer check, which needs the size
            for (uint32_t k = 0; k < kMaxHeuristicTable && dol_.mapped(table + 4 * k, 4); ++k) {
                const uint32_t target = dol_.u32(table + 4 * k);
                if (!plausible(target)) break;
                t.entries.push_back(target);
            }
            if (t.entries.empty()) return false;
        }
        t.targets = t.entries;
        std::ranges::sort(t.targets);
        t.targets.erase(std::ranges::unique(t.targets).begin(), t.targets.end());
        out = std::move(t);
        return true;
    };
    if (load.ra() == 0) return false;  // rA = 0 reads the literal zero, not a register
    return attempt(load.ra(), load.rb()) || (load.rb() != 0 && attempt(load.rb(), load.ra()));
}

Cfg::Explored Cfg::explore(uint32_t start, uint32_t bound, const std::map<uint32_t, std::vector<uint32_t>>* guesses) const {
    Explored r;
    Function& f = r.f;
    f.start = start;
    f.bound = bound;
    f.origin = starts_.at(start);
    std::vector<bool> seen((bound - start) / 4, false);
    std::vector<uint32_t> work{start};
    f.leaders.insert(start);
    const DolSection* section = dol_.text_section_at(start);

    // Where an unconditional or conditional branch goes; returns the address
    // to explore, if it's inside this function.
    auto branch_to = [&](uint32_t from, uint32_t target) -> std::optional<uint32_t> {
        // A stack frame is only ever set up at a function's entry, so a
        // branch to a frame set-up at a clean boundary is a tail call, even
        // into what looked like this function.
        if (target > start && target < bound && sets_up_frame(target) && clean_boundary(target)) {
            f.tails.insert(target);
            r.new_tails.emplace_back(from, target);
            return std::nullopt;
        }
        if (target >= start && target < bound && in_text(target)) {
            f.leaders.insert(target);
            return target;
        }
        if (starts_.contains(target)) f.tails.insert(target);
        else if (clean_boundary(target)) {
            f.tails.insert(target);
            r.new_tails.emplace_back(from, target);
        } else {
            f.escapes.push_back(from);
        }
        return std::nullopt;
    };

    while (!work.empty()) {
        uint32_t a = work.back();
        work.pop_back();
        for (;;) {
            const size_t i = (a - start) / 4;
            if (seen[i]) break;
            seen[i] = true;
            f.insns.push_back(a);
            const Insn in = insn(a);
            if (!in.valid()) {
                f.bad.push_back(a);
                break;
            }
            bool next = true;
            switch (in.op) {
            case Op::b:
            case Op::bc: {
                const uint32_t target = in.branch_target(a);
                const bool always = in.op == Op::b || branch_always(in.rd());
                if (in.lk()) {
                    if (not_calls_.contains(a)) break;  // reads the PC; execution continues
                    if (in_text(target)) f.calls.insert(target);
                    else if (in.aa() && !dol_.mapped(target)) f.absolute.push_back(a);  // low memory: the dispatcher's
                    else f.escapes.push_back(a);
                    break;
                }
                if (auto t = branch_to(a, target)) work.push_back(*t);
                if (always) next = false;
                else f.leaders.insert(a + 4);
                break;
            }
            case Op::bclr:
                if (in.lk()) f.icalls.push_back(a);
                else if (branch_always(in.rd())) next = false;
                else f.leaders.insert(a + 4);
                break;
            case Op::bcctr:
                if (in.lk()) {
                    f.icalls.push_back(a);
                } else if (branch_always(in.rd())) {
                    JumpTable t;
                    if (resolve_table(start, bound, bound, a, t)) {
                        for (uint32_t target : t.targets) {
                            f.leaders.insert(target);
                            work.push_back(target);
                        }
                        f.jtabs.push_back(std::move(t));
                    } else {
                        f.itails.push_back(a);
                        if (guesses && guesses->contains(a)) {
                            t = JumpTable{};
                            t.at = a, t.targets = guesses->at(a), t.guessed = true;
                            for (uint32_t target : t.targets) f.leaders.insert(target), work.push_back(target);
                            f.jtabs.push_back(std::move(t));
                        }
                    }
                    next = false;
                } else {
                    f.itails.push_back(a);  // conditional branch through CTR
                    f.leaders.insert(a + 4);
                }
                break;
            default:
                if (is_terminator(in)) next = false;
                break;
            }
            if (!next) break;
            a += 4;
            if (a >= bound) {
                if (a < section->end() && starts_.contains(a)) f.falls_into = a;
                else f.bad.push_back(a - 4);  // runs off the end of its section
                break;
            }
        }
    }
    std::ranges::sort(f.insns);
    f.end = f.insns.empty() ? start : f.insns.back() + 4;

    // lis/addi (or lis/ori) pairs that build an address in text: callbacks,
    // thread entry points, function pointers stored at run time.
    for (uint32_t a : f.insns) {
        const Insn in = insn(a);
        if (!((in.op == Op::addi && in.ra() != 0) || in.op == Op::ori)) continue;
        const unsigned high_reg = in.op == Op::addi ? in.ra() : in.rd();
        std::optional<Insn> writer;
        for (uint32_t p = a; p > start && a - p < 64;) {
            p -= 4;
            const Insn h = insn(p);
            if (!h.valid() || is_terminator(h)) break;
            if (!writes_gpr(h, high_reg)) continue;
            writer = h;
            break;
        }
        std::optional<uint32_t> base;
        if (writer) {
            if (writer->op == Op::addis && writer->ra() == 0) base = writer->uimm() << 16;
        } else if (in.op == Op::addi) {
            // CodeWarrior can hoist the lis out of a loop that uses the pointer.
            base = constant_reg(start, a, high_reg);
        }
        if (!base) continue;
        const uint32_t v = *base + (in.op == Op::addi ? static_cast<uint32_t>(in.simm()) : in.uimm());
        if (in_text(v)) f.imm_ptrs.push_back(v);
    }
    return r;
}

std::vector<bool> Cfg::owned_words() const {
    std::vector<bool> owned(decoded_.size(), false);
    for (const auto& [start, f] : funcs_)
        for (uint32_t a : f.insns) owned[(a - text_lo_) / 4] = true;
    return owned;
}

bool Cfg::inside_span(uint32_t a) const {
    auto it = funcs_.upper_bound(a);
    if (it == funcs_.begin()) return false;
    --it;
    return a > it->second.start && a < it->second.end;
}

bool Cfg::explore_all() {
    funcs_.clear();
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> tails;  // (function, branch, target)
    std::vector<uint32_t> imms;
    for (const auto& [start, origin] : starts_) {
        Explored e = explore(start, bound_of(start));
        for (const auto& [from, target] : e.new_tails) tails.emplace_back(start, from, target);
        imms.insert(imms.end(), e.f.imm_ptrs.begin(), e.f.imm_ptrs.end());
        funcs_.emplace(start, std::move(e.f));
    }
    // A new start must not fall inside a function's span: CodeWarrior's
    // functions are contiguous, so that would be a label, not a function.
    // A tail call that can't become a start is an escape.
    const size_t before = starts_.size();
    // A tail call to a clean boundary inside another function's span means
    // that span was too long (it was explored before this start was known):
    // CodeWarrior never branches between functions except to an entry. Only
    // weakly seeded functions can't split another this way.
    for (const auto& [start, from, target] : tails) {
        const Function& f = funcs_.at(start);
        if (!inside_span(target) || f.origin == Origin::Entry || f.origin == Origin::Call ||
            f.origin == Origin::TailCall) {
            add_start(target, Origin::TailCall);
        } else {
            Function& g = funcs_.at(start);
            g.tails.erase(target);
            g.escapes.push_back(from);
        }
    }
    for (uint32_t v : imms)
        if (!starts_.contains(v) && clean_boundary(v) && !inside_span(v)) add_start(v, Origin::ImmPtr);
    return starts_.size() != before;
}

void Cfg::seed_data_pointers() {
    // Jump tables are runs of pointers into text too. Exclude the ones found
    // so far, and every one a linear scan of the code can prove: a function
    // reached only through a vtable hasn't been explored yet, and its switch
    // tables' entries must not become function starts.
    std::vector<std::pair<uint32_t, uint32_t>> tables;
    // Case labels of proven switches: never a function entry, even when some
    // other word in data happens to hold the same value (binary data can look
    // like a pointer). Seeding one would end the switch's function there,
    // before its own table could be proven.
    std::set<uint32_t> case_labels;
    for (const auto& [start, f] : funcs_)
        for (const JumpTable& t : f.jtabs) tables.emplace_back(t.table, t.end());
    for (const DolSection* sec : text_)
        for (uint32_t a = sec->address; a < sec->end(); a += 4) {
            const Insn in = insn(a);
            if (in.op != Op::bcctr || in.lk() || !branch_always(in.rd())) continue;
            JumpTable t;
            if (resolve_table(prologue_before(sec->address, a), sec->end(), prologue_after(a, sec->end()), a, t) &&
                t.proven) {
                tables.emplace_back(t.table, t.end());
                case_labels.insert(t.targets.begin(), t.targets.end());
            }
        }
    std::ranges::sort(tables);
    auto in_table = [&](uint32_t a) {
        auto it = std::ranges::upper_bound(tables, std::pair{a, UINT32_MAX});
        return it != tables.begin() && a < std::prev(it)->second;
    };
    for (const DolSection& s : dol_.sections) {
        if (s.text) continue;
        for (uint32_t a = (s.address + 3) & ~3u; a + 4 <= s.end(); a += 4) {
            const uint32_t v = dol_.u32(a);
            if (!in_text(v) || starts_.contains(v) || in_table(a) || case_labels.contains(v)) continue;
            if (clean_boundary(v) && !inside_span(v)) add_start(v, Origin::DataPtr);
        }
    }
}

void Cfg::seed_gaps() {
    const std::vector<bool> owned = owned_words();
    for (const DolSection* s : text_) {
        bool after_boundary = true;  // the section start is a boundary
        for (uint32_t a = s->address; a < s->end(); a += 4) {
            const size_t i = (a - text_lo_) / 4;
            const Insn in = decoded_[i];
            if (owned[i]) {
                after_boundary = is_terminator(in);
                continue;
            }
            if (in.word == 0) {
                after_boundary = true;
                continue;
            }
            // The first word of each run of unreached code, if it starts at
            // a boundary and isn't unreachable code inside a function. The
            // next round sees the new function's extent and seeds the rest.
            if (const uint32_t n = leftover_words(a)) {  // part of the previous function; ends in blr
                a += 4 * (n - 1);
                after_boundary = true;
                continue;
            }
            if (after_boundary && in.valid() && !starts_.contains(a) && !inside_span(a)) add_start(a, Origin::Gap);
            after_boundary = false;
        }
    }
}

// Adjacent assembly helpers can prepare different registers and then share a
// straight-line return block. The later entry must reach that block with its
// own register values, so emit the block as part of both native functions.
void Cfg::recover_shared_returns() {
    if (funcs_.empty()) return;
    for (auto it = std::next(funcs_.begin()); it != funcs_.end(); ++it) {
        auto& f = it->second;
        const auto& prev = std::prev(it)->second;
        if (f.escapes.size() != 1 || !prev.bad.empty() || !f.bad.empty() || !strong(f.origin)) continue;
        const uint32_t from = f.escapes.front();
        const Insn jump = insn(from);
        if (jump.op != Op::b || jump.lk() || jump.aa() || from + 4 != f.end) continue;
        const uint32_t target = jump.branch_target(from);
        if (target <= prev.start || target >= prev.end) continue;
        const auto first = std::ranges::find(prev.insns, target);
        if (first == prev.insns.end()) continue;
        uint32_t address = target;
        for (auto word = first; word != prev.insns.end() && *word == address; ++word, address += 4) {
            const Insn op = insn(address);
            if (op.op == Op::bclr && !op.lk() && branch_always(op.rd())) {
                f.insns.insert(f.insns.end(), first, std::next(word));
                f.leaders.insert(target);
                f.escapes.clear();
                break;
            }
            if (op.op == Op::b || op.op == Op::bc || op.op == Op::bclr || op.op == Op::bcctr ||
                op.op == Op::tw || op.op == Op::twi || op.op == Op::sc || is_terminator(op)) break;
        }
    }
}

void Cfg::validate() {
    for (;;) {
        std::vector<uint32_t> drop;
        for (const auto& [start, f] : funcs_)
            if (!f.bad.empty() && !strong(f.origin)) drop.push_back(start);
        if (drop.empty()) break;
        for (uint32_t a : drop) {
            starts_.erase(a);
            dropped_.insert(a);
            rejected_.push_back(a);
        }
        while (explore_all()) {
        }
    }
    catch_unread_switches();  // (before returns are shared: it explores functions again)
    recover_shared_returns();
    suspects_.clear();
    for (const auto& [start, f] : funcs_) {
        for (uint32_t a : f.bad)
            suspects_.push_back({start, std::format("reaches {:08X}: {}", a,
                                                    insn(a).valid() ? std::string("the end of its section") : std::format("an invalid word ({:08X})", insn(a).word))});
        for (uint32_t a : f.escapes)
            suspects_.push_back({start, std::format("branch at {:08X} to {:08X}, inside another function or not code", a,
                                                    insn(a).branch_target(a))});
        for (const JumpTable& t : f.jtabs)
            if (!t.proven && !t.guessed)
                suspects_.push_back({start, std::format("jump table at {:08X} ({} entries from {:08X}) has no bound check",
                                                        t.at, t.entries.size(), t.table)});
    }
}

void Cfg::run(std::span<const uint32_t> extra_entries) {
    if (text_.empty()) return;
    add_start(dol_.entry, Origin::Entry);
    for (const auto entry : extra_entries)
        if (entry && in_text(entry)) add_start(entry, Origin::Entry);
    for (uint32_t a = text_lo_; a < text_hi_; a += 4) {
        const Insn in = decoded_[(a - text_lo_) / 4];
        if ((in.op != Op::b && in.op != Op::bc) || !in.lk()) continue;
        const uint32_t target = in.branch_target(a);
        if (target == a + 4) not_calls_.insert(a);  // bl to the next instruction: the PC into LR
        else if (in_text(target)) add_start(target, Origin::Call);
    }
    while (explore_all()) {
    }
    for (;;) {
        const size_t before = starts_.size();
        seed_data_pointers();
        while (explore_all()) {
        }
        seed_gaps();
        while (explore_all()) {
        }
        if (starts_.size() == before) break;
    }
    validate();
}

// Whether the bctr at `at` jumps to an address read from memory at a sum of registers (lwzx, or add then
// lwz): a switch does, and a tail call through a table of functions.
bool Cfg::jumps_by_index(uint32_t start, uint32_t at) const {
    if (!branch_always(insn(at).rd())) return false;
    unsigned wanted = 32;  // the register looked for: none yet (mtctr's)
    bool summed = false;   // ... by the add that made a plain load's address
    for (uint32_t p = at; p > start && at - p < 4 * kTableWindow;) {
        p -= 4;
        const Insn in = insn(p);
        if (!in.valid()) return false;
        if (wanted == 32) {
            if (in.op == Op::mtspr && in.spr() == kCtr) wanted = in.rd();
            continue;
        }
        if (!writes_gpr(in, wanted)) continue;
        if (summed) return in.op == Op::add;
        if (in.op == Op::lwzx) return true;
        if (in.op != Op::lwz) return false;
        wanted = in.ra(), summed = true;
    }
    return false;
}

// Whether a stack frame is made in the straight run of code at `a`, wherever the scheduler put it: a
// function's start, never a switch's case.
bool Cfg::opens_frame(uint32_t a) const {
    if (!clean_boundary(a)) return false;
    for (uint32_t p = a; p < a + 8 * 4; p += 4) {
        const Insn in = insn(p);
        if (!in.valid() || (ppc::spec(in.op).flags & ppc::kBranch)) return false;
        if (in.op == Op::stwu && in.rd() == 1 && in.ra() == 1 && in.simm() < 0) return true;
    }
    return false;
}

// A net under resolve_table: a switch whose table it couldn't prove would be lifted as a call through a
// register, and the first case taken would end the game ("which isn't the start of a function"). So every
// word of data that points into the function, up to the next one that is called or makes a frame, may be a
// case, however the code comes to it: that code is lifted into the function too, and the jump goes there,
// or, for any other address, is the call it was. A switch in a case's code is caught the same way. Where all
// of those words lead to functions that can run on their own, the jump is a tail call through a table of
// functions, and stays one. Nothing is taken from any other function (a word may be a method's, in a table
// beside the switch's), so a wrong guess only makes the program larger.
void Cfg::catch_unread_switches() {
    std::map<uint32_t, std::vector<uint32_t>> unread;  // a function's bctrs
    for (const auto& [start, f] : funcs_)
        for (const uint32_t at : f.itails)
            if (jumps_by_index(start, at)) unread[start].push_back(at);
    if (unread.empty()) return;
    std::vector<std::pair<uint32_t, uint32_t>> tables;
    for (const auto& [start, f] : funcs_)
        for (const JumpTable& t : f.jtabs) tables.emplace_back(t.table, t.end());
    std::ranges::sort(tables);
    std::set<uint32_t> pointers;  // the words of data that hold an address of code, but known switches'
    for (const DolSection& s : dol_.sections) {
        if (s.text) continue;
        for (uint32_t a = (s.address + 3) & ~3u; a + 4 <= s.end(); a += 4) {
            const uint32_t v = dol_.u32(a);
            if (v % 4 || !in_text(v) || !insn(v).valid()) continue;
            const auto it = std::ranges::upper_bound(tables, std::pair{a, UINT32_MAX});
            if (it == tables.begin() || a >= std::prev(it)->second) pointers.insert(v);
        }
    }
    // Whether the code at `a` can stand as a function of its own: it runs to its end, and doesn't come back to the
    // jump (a loop around a switch, whose cases would call each other ever deeper; also where the loop's head is a
    // function others call. A method that calls the whole again looks the same: lifted twice, it does the same).
    const auto runs_alone = [&](uint32_t a, const std::vector<uint32_t>& jumps) {
        std::set<uint32_t> seen;
        std::vector<uint32_t> work{a};
        while (!work.empty()) {
            const uint32_t x = work.back();
            work.pop_back();
            const auto it = funcs_.find(x);
            if (it == funcs_.end()) {
                if (x == a) return false;
                continue;
            }
            const Function& f = it->second;
            if (x == a && (!f.bad.empty() || !f.escapes.empty())) return false;
            if (!seen.insert(x).second) continue;
            if (std::ranges::any_of(f.itails, [&](uint32_t at) { return std::ranges::contains(jumps, at); })) return false;
            work.insert(work.end(), f.tails.begin(), f.tails.end());
            if (f.falls_into) work.push_back(f.falls_into);
        }
        return true;
    };
    for (auto& [start, jumps] : unread) {
        uint32_t bound = dol_.text_section_at(start)->end();
        for (auto it = starts_.upper_bound(start); it != starts_.end() && it->first < bound; ++it)
            if (strong(it->second) || opens_frame(it->first)) bound = it->first;
        const std::vector<uint32_t> near(pointers.upper_bound(start), pointers.lower_bound(bound));
        if (std::ranges::all_of(near, [&](uint32_t a) { return runs_alone(a, jumps); })) {  // (or there are none)
            table_calls_.insert(table_calls_.end(), jumps.begin(), jumps.end());
            continue;
        }
        const auto faults = [&](const Explored& e) {
            return e.f.bad.size() + e.f.escapes.size() +
                   static_cast<size_t>(std::ranges::count_if(e.new_tails, [&](const auto& t) { return !funcs_.contains(t.second); }));
        };
        const size_t own = faults(explore(start, bound));  // (its own, whatever is guessed)
        // Every jump may go to each of the places: which one leads there changes nothing about what is reached.
        const auto each_to = [&](const std::vector<uint32_t>& places) {
            std::map<uint32_t, std::vector<uint32_t>> to;
            for (const uint32_t at : jumps) to[at] = places;
            return to;
        };
        std::vector<uint32_t> cases = near;
        auto guesses = each_to(cases);
        if (faults(explore(start, bound, &guesses)) > own)  // one of them, at least, is no code of this function
            std::erase_if(cases, [&](uint32_t v) {
                const auto alone = each_to({v});
                return faults(explore(start, bound, &alone)) > own;
            });
        if (cases.empty()) {
            for (const uint32_t at : jumps)
                unread_.push_back({start, std::format("the switch at {:08X} has a table that wasn't found, nor any place it may go to", at)});
            continue;
        }
        for (size_t known = 0; known < jumps.size();) {  // (`jumps` grows by those in the cases)
            known = jumps.size();
            guesses = each_to(cases);
            for (const uint32_t more : explore(start, bound, &guesses).f.itails)
                if (!std::ranges::contains(jumps, more) && jumps_by_index(start, more)) jumps.push_back(more);
        }
        Function f = explore(start, bound, &guesses).f;
        std::ranges::sort(f.jtabs, {}, &JumpTable::at);
        for (const JumpTable& t : f.jtabs)
            if (t.guessed)
                unread_.push_back({start, std::format("the switch at {:08X} has a table that wasn't found: {} places it may go to are lifted", t.at, t.targets.size())});
        funcs_.at(start) = std::move(f);
    }
}

std::vector<Coverage> Cfg::coverage() const {
    const std::vector<bool> owned = owned_words();
    // Every address reached code or data could transfer control to: direct
    // branch and call targets in reached code, and pointers into text stored
    // in data. (A branch in unreached code can't make its target reachable.)
    std::set<uint32_t> referenced;
    for (uint32_t a = text_lo_; a < text_hi_; a += 4) {
        const Insn in = decoded_[(a - text_lo_) / 4];
        if ((in.op == Op::b || in.op == Op::bc) && owned[(a - text_lo_) / 4]) referenced.insert(in.branch_target(a));
    }
    for (const DolSection& s : dol_.sections) {
        if (s.text) continue;
        for (uint32_t a = (s.address + 3) & ~3u; a + 4 <= s.end(); a += 4)
            if (const uint32_t v = dol_.u32(a); in_text(v)) referenced.insert(v);
    }
    auto padding = [](const Insn& in) { return in.word == 0 || in.word == 0x60000000u; };  // zero, nop
    // Addresses reached code forms with lis/addi: an unreached run that starts
    // at one is data the code reads (a start there was tried, and didn't hold).
    std::set<uint32_t> addressed;
    for (const auto& [start, f] : funcs_) addressed.insert(f.imm_ptrs.begin(), f.imm_ptrs.end());

    std::vector<Coverage> out;
    for (const DolSection* s : text_) {
        Coverage c{s->name(), s->address, s->end(), 0, 0, 0, 0, 0, {}, {}, {}};
        for (uint32_t a = s->address; a < s->end();) {
            const size_t i = (a - text_lo_) / 4;
            if (owned[i]) {
                ++c.code;
                a += 4;
                continue;
            }
            if (padding(decoded_[i])) {
                ++c.padding;
                a += 4;
                continue;
            }
            // A run of unreached, non-padding words.
            uint32_t b = a;
            bool targeted = false;
            while (b < s->end() && !owned[(b - text_lo_) / 4] && !padding(decoded_[(b - text_lo_) / 4])) {
                targeted |= referenced.contains(b);
                b += 4;
            }
            const uint32_t words = (b - a) / 4;
            uint32_t before = a;  // the last word before the run that isn't padding
            while (before > s->address && padding(insn(before - 4))) before -= 4;
            const bool dead = !targeted && ((before > s->address && is_terminator(insn(before - 4)) && inside_span(a)) ||
                                            leftover_words(a) == words);
            if (dead) {
                c.dead += words;
                c.dead_spans.emplace_back(a, b);
            } else if (!targeted && addressed.contains(a) && !funcs_.contains(a)) {
                c.data += words;
                c.data_spans.emplace_back(a, b);
            } else {
                c.unknown += words;
                c.unknown_spans.emplace_back(a, b);
            }
            a = b;
        }
        out.push_back(std::move(c));
    }
    return out;
}

std::string Cfg::summary() const {
    std::map<Origin, size_t> by_origin;
    size_t insns = 0, proven = 0, heuristic = 0, icalls = 0, itails = 0, falls = 0, tails = 0;
    for (const auto& [start, f] : funcs_) {
        ++by_origin[f.origin];
        insns += f.insns.size();
        icalls += f.icalls.size();
        itails += f.itails.size();
        tails += f.tails.size();
        falls += f.falls_into != 0;
        for (const JumpTable& t : f.jtabs)
            if (!t.guessed) ++(t.proven ? proven : heuristic);
    }
    std::string s = std::format("{} functions:", funcs_.size());
    for (const auto& [o, n] : by_origin) s += std::format(" {} {},", n, origin_name(o));
    s.back() = '\n';
    s += std::format("{} reachable instructions; {} jump tables ({} proven, {} heuristic); "
                     "{} indirect calls; {} indirect tail calls; {} tail calls; {} fall into the next function\n",
                     insns, proven + heuristic, proven, heuristic, icalls, itails, tails, falls);
    s += std::format("{} suspects, {} rejected starts\n", suspects_.size(), rejected_.size());
    for (const Coverage& c : coverage()) {
        const uint64_t words = c.code + c.padding + c.dead + c.data + c.unknown;
        s += std::format("{} {:08X}-{:08X}: code {} ({}), padding {}, dead {}, data {}, unknown {} in {} spans\n", c.section, c.lo,
                         c.hi, c.code, percent(c.code, words, 2), c.padding, c.dead, c.data, c.unknown, c.unknown_spans.size());
    }
    return s;
}

std::string Cfg::to_json() const {
    std::string j = "{\n  \"functions\": [\n";
    size_t n = 0;
    for (const auto& [start, f] : funcs_) {
        j += std::format("    {{\"start\": \"0x{:08X}\", \"end\": \"0x{:08X}\", \"origin\": \"{}\", \"instructions\": {}",
                         f.start, f.end, origin_name(f.origin), f.insns.size());
        auto list = [&](const char* name, const auto& v) {
            if (v.empty()) return;
            j += std::format(", \"{}\": [", name);
            bool first = true;
            for (uint32_t a : v) {
                j += std::format("{}\"0x{:08X}\"", first ? "" : ", ", a);
                first = false;
            }
            j += ']';
        };
        list("calls", f.calls);
        list("tails", f.tails);
        list("indirect_calls", f.icalls);
        list("indirect_tails", f.itails);
        if (f.falls_into) j += std::format(", \"falls_into\": \"0x{:08X}\"", f.falls_into);
        if (!f.jtabs.empty()) {
            j += ", \"jump_tables\": [";
            for (size_t k = 0; k < f.jtabs.size(); ++k) {
                const JumpTable& t = f.jtabs[k];
                j += std::format("{}{{\"at\": \"0x{:08X}\", \"table\": \"0x{:08X}\", \"entries\": {}, \"proven\": {}}}",
                                 k ? ", " : "", t.at, t.table, t.entries.size(), t.proven);
            }
            j += ']';
        }
        j += std::format("}}{}\n", ++n < funcs_.size() ? "," : "");
    }
    j += "  ],\n  \"suspects\": [\n";
    for (size_t k = 0; k < suspects_.size(); ++k)
        j += std::format("    {{\"function\": \"0x{:08X}\", \"why\": \"{}\"}}{}\n", suspects_[k].start, suspects_[k].why,
                         k + 1 < suspects_.size() ? "," : "");
    j += "  ]\n}\n";
    return j;
}

}  // namespace qilin
