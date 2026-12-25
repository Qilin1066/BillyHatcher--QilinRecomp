#include "idle.hpp"

#include <set>
#include <string_view>

namespace qilin {
using ppc::Insn;
using ppc::Op;
using ppc::Opnd;

namespace {
uint64_t bit(unsigned r) { return uint64_t{1} << r; }

bool decrements_ctr(const Insn& in) { return !(in.rd() & 4); }  // BO bit 2 clear: CTR is decremented
// The CR field a conditional branch tests (none where BO says branch whatever CR holds).
uint64_t tested_field(const Insn& in) { return (in.rd() & 0x10) ? 0 : RegEffects::cr(in.ra() >> 2); }
}  // namespace

bool simple_effects(const Insn& in, RegEffects& e) {
    const ppc::Spec& s = ppc::spec(in.op);
    if (s.flags & (ppc::kBranch | ppc::kFloat | ppc::kPaired | ppc::kPrivileged | ppc::kCache | ppc::kSync)) return false;
    const std::string_view n = s.name;
    switch (in.op) {
        case Op::mftb: e.clock = true; break;
        case Op::sc: case Op::tw: case Op::twi: case Op::mtspr: case Op::mfspr: case Op::mtcrf: case Op::mcrxr:
        case Op::lmw: case Op::stmw: case Op::lswi: case Op::lswx: case Op::stswi: case Op::stswx:
        case Op::eciwx: case Op::ecowx:
            return false;
        default: break;
    }
    // The overflow-enable forms set XER's sticky SO, which every later record form and compare
    // copies: a value carried between passes like the carry.
    if ((s.flags & ppc::kOe) && in.oe()) return false;
    if (n.starts_with("adde") || n.starts_with("addze") || n.starts_with("addme") || n.starts_with("subfe") ||
        n.starts_with("subfze") || n.starts_with("subfme"))
        e.reads |= RegEffects::kCarry, e.writes |= RegEffects::kCarry;
    if (n.starts_with("addc") || n.starts_with("addic") || n.starts_with("subfc") || n.starts_with("subfic") || n.starts_with("sraw"))
        e.writes |= RegEffects::kCarry;
    const auto gpr = [&](Opnd o, unsigned& r) {
        switch (o) {
            case Opnd::rD: r = in.rd(); return true;
            case Opnd::rA: r = in.ra(); return true;
            case Opnd::rB: r = in.rb(); return true;
            case Opnd::rA0: case Opnd::d_rA0: r = in.ra(); return r != 0;
            default: return false;
        }
    };
    const bool store = s.flags & ppc::kStore;
    if (store && (in.ra() != 1 || n.ends_with("u") || n.ends_with("ux"))) return false;  // only into its own frame
    if ((store || (s.flags & ppc::kLoad)) && in.ra() == 1) {  // a stack slot: by displacement only
        if (s.operands[1] != Opnd::d_rA0) return false;
        (store ? e.stack_store : e.stack_load) = in.simm();
    }
    bool first = true;
    for (Opnd o : s.operands) {
        if (o == Opnd::none) break;
        unsigned r;
        const bool is_reg = gpr(o, r);
        if (is_reg) {
            if (first && !store && o != Opnd::rA0 && o != Opnd::d_rA0) e.writes |= bit(r);
            else e.reads |= bit(r);
        }
        first = false;
    }
    // The CR fields: compares and record forms write one; the CR logical instructions merge a bit
    // into one (reading it too); mcrf copies one; mfcr reads them all.
    switch (in.op) {
        case Op::cmp: case Op::cmpi: case Op::cmpl: case Op::cmpli: e.writes |= RegEffects::cr(in.crfd()); break;
        case Op::mcrf:
            e.reads |= RegEffects::cr(in.crfs());
            e.writes |= RegEffects::cr(in.crfd());
            break;
        case Op::mfcr: e.reads |= RegEffects::kCrAll; break;
        case Op::crand: case Op::crandc: case Op::creqv: case Op::crnand:
        case Op::crnor: case Op::cror: case Op::crorc: case Op::crxor:
            e.reads |= RegEffects::cr(in.rd() >> 2) | RegEffects::cr(in.ra() >> 2) | RegEffects::cr(in.rb() >> 2);
            e.writes |= RegEffects::cr(in.rd() >> 2);
            break;
        default:
            if (((s.flags & ppc::kRc) && in.rc()) || n.ends_with(".")) e.writes |= RegEffects::cr(0);
    }
    if (in.op == Op::rlwimi) e.reads |= bit(in.ra());  // (merges into rA)
    if ((s.flags & ppc::kLoad) && (n.ends_with("u") || n.ends_with("ux"))) {  // update forms write the base
        e.reads |= bit(in.ra());
        e.writes |= bit(in.ra());
    }
    return true;
}

bool pure_function(uint32_t start, const FunctionInsns& insns, RegEffects& e, int depth) {
    if (depth > 3) return false;
    const auto code = insns(start);
    if (code.empty()) return false;
    std::set<uint32_t> own;  // (a set: blocks shared with other functions lie anywhere)
    for (const auto& [a, in] : code) own.insert(a);
    // What is written on every path so far, whose later reads are the function's own: only up to its first
    // branch within itself (past it a write may be skipped: bc over; li r3,0; over: use r3 reads the
    // caller's r3), and only where its first instruction is its lowest.
    uint64_t written = 0;
    bool branched = code.front().first != start;
    for (const auto& [a, in] : code) {
        RegEffects x;
        switch (in.op) {
            case Op::bclr:
                if (in.lk()) return false;
                e.reads |= tested_field(in) & ~written;
                continue;  // (what follows runs only where it wasn't taken, after the same writes)
            case Op::b: case Op::bc: {
                if (in.lk() || (in.op == Op::bc && decrements_ctr(in))) return false;
                if (in.op == Op::bc) e.reads |= tested_field(in) & ~written;
                const uint32_t t = in.branch_target(a);
                if (own.contains(t)) {
                    branched = true;
                    continue;
                }
                if (in.op == Op::bc) return false;
                if (!pure_function(t, insns, x, depth + 1)) return false;  // a tail call
                break;
            }
            default:
                if (!simple_effects(in, x)) return false;
                // (Without a frame of its own, which simple_effects doesn't allow, a function's r1 slots
                // are its caller's: a load there may read what the caller's last pass left.)
                if (x.stack_load != RegEffects::kNone || x.stack_store != RegEffects::kNone) return false;
        }
        e.reads |= x.reads & ~written;
        e.writes |= x.writes;
        if (!branched) written |= x.writes;
        e.clock |= x.clock;
    }
    return true;
}

bool poll_loop(std::span<const std::pair<uint32_t, Insn>> insns, uint32_t target, uint32_t pc,
               const std::function<bool(uint32_t, RegEffects&)>& pure_call) {
    if (target > pc || pc - target > 64 * 4) return false;
    struct Step {
        uint32_t a;
        const Insn* in;
        RegEffects fx;
        bool reached = false, returns = false;  // from the loop's head; to its foot
    };
    std::vector<Step> body;
    uint32_t expect = target;
    for (const auto& [a, in] : insns) {
        if (a < target || a > pc) continue;
        if (a != expect) return false;  // not one straight run
        expect = a + 4;
        body.push_back({a, &in, {}});
    }
    if (body.empty() || expect != pc + 4) return false;
    const auto index = [&](uint32_t a) { return static_cast<size_t>((a - target) / 4); };
    const auto falls_through = [](const Insn& in) {
        if (in.op == Op::b) return in.lk();
        return !((in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr) && !in.lk() && (in.rd() & 0x14) == 0x14);  // branch always
    };
    const auto jumps = [](const Insn& in) { return (in.op == Op::b || in.op == Op::bc) && !in.lk(); };
    // What a pass runs: the instructions between the head and the foot that lead from one to the
    // other. Branches back to anywhere but the head are refused below, so forward ones suffice.
    body.front().reached = body.back().returns = true;
    for (size_t i = 0; i < body.size(); ++i) {
        if (!body[i].reached) continue;
        if (falls_through(*body[i].in) && i + 1 < body.size()) body[i + 1].reached = true;
        if (const uint32_t t = body[i].in->branch_target(body[i].a); jumps(*body[i].in) && t > body[i].a && t <= pc) body[index(t)].reached = true;
    }
    for (size_t i = body.size(); i-- > 0;) {
        if (falls_through(*body[i].in) && i + 1 < body.size() && body[i + 1].returns) body[i].returns = true;
        if (jumps(*body[i].in)) {
            const uint32_t t = body[i].in->branch_target(body[i].a);
            if ((t > body[i].a && t <= pc && body[index(t)].returns) || (t >= target && t <= body[i].a)) body[i].returns = true;
        }
    }

    uint64_t all_writes = 0;
    std::set<int32_t> slots_stored;
    bool reads_memory = false, reads_state = false, clock = false;
    for (Step& st : body) {
        if (!st.reached || !st.returns) continue;
        const uint32_t a = st.a;
        const Insn& in = *st.in;
        RegEffects& x = st.fx;
        switch (in.op) {
            case Op::bclr:
                if (in.lk()) return false;
                x.reads = tested_field(in);
                break;  // a return: leaves the loop
            case Op::b: case Op::bc: {
                if (in.op == Op::bc && decrements_ctr(in)) return false;
                if (in.op == Op::bc) x.reads = tested_field(in);
                if (in.lk()) {
                    if (!pure_call(in.branch_target(a), x)) return false;
                    reads_memory = true;
                    reads_state |= !x.clock;
                    break;
                }
                const uint32_t t = in.branch_target(a);
                if (t <= a && t != target) return false;  // an inner loop
                break;
            }
            default:
                if (!simple_effects(in, x)) return false;
                if (ppc::spec(in.op).flags & ppc::kLoad) {
                    reads_memory = true;
                    // (800000F8 holds the bus clock, which turns ticks into seconds; a slot on its own
                    // stack is as likely the time to wait for: neither tells a wait from a delay.)
                    if (in.ra() != 1 && (in.simm() != 0xF8 || in.ra() == 13)) reads_state = true;
                }
        }
        clock |= x.clock;
        all_writes |= x.writes;
        if (x.stack_store != RegEffects::kNone) slots_stored.insert(x.stack_store);
    }
    if (!reads_memory || (clock && !reads_state)) return false;

    // Nothing read in a pass may come from the pass before: what's defined on
    // every path from the loop's head to an instruction (registers and stack
    // slots), against what it reads. The body branches only forward, so one
    // walk in address order is the whole dataflow.
    struct Defined {
        bool reached = false;
        uint64_t regs = 0;
        std::set<int32_t> slots;
    };
    std::vector<Defined> in_state(body.size());
    in_state[0].reached = true;
    const auto merge = [&](size_t i, const Defined& d) {
        Defined& s = in_state[i];
        if (!s.reached) {
            s = d;
            s.reached = true;
            return;
        }
        s.regs &= d.regs;
        std::set<int32_t> both;
        for (int32_t k : s.slots)
            if (d.slots.contains(k)) both.insert(k);
        s.slots = std::move(both);
    };
    for (size_t i = 0; i < body.size(); ++i) {
        const Step& st = body[i];
        if (!in_state[i].reached || !st.returns) continue;
        Defined d = in_state[i];
        if (st.fx.reads & all_writes & ~d.regs) return false;
        if (st.fx.stack_load != RegEffects::kNone && slots_stored.contains(st.fx.stack_load) && !d.slots.contains(st.fx.stack_load))
            return false;
        // A load overlapping a slot stored at another displacement (a halfword of a stored word): the
        // slots are known by displacement alone, so any such overlap is taken as carried.
        if (st.fx.stack_load != RegEffects::kNone)
            for (const int32_t stored : slots_stored)
                if (stored != st.fx.stack_load && st.fx.stack_load > stored - 4 && st.fx.stack_load < stored + 4) return false;
        d.regs |= st.fx.writes;
        if (st.fx.stack_store != RegEffects::kNone) d.slots.insert(st.fx.stack_store);
        const Insn& in = *st.in;
        if (jumps(in)) {
            const uint32_t t = in.branch_target(st.a);
            if (t > st.a && t <= pc) merge(index(t), d);  // forward, inside; others leave or go round
        }
        if (falls_through(in) && i + 1 < body.size()) merge(i + 1, d);
    }
    return true;
}

}  // namespace qilin
