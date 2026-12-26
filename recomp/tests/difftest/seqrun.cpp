// qilin_seqtest: every generated program (seqgen.cpp), run lifted and on the reference
// interpreter from the same random states; registers, CR, XER, LR, CTR, GQRs, the
// reservation, traps and memory must all agree at the end.
//
// A program that traps is compared on its memory and the trap alone: the trap hook
// never returns, and a caller's registers that its callee can't touch are still in
// the caller's locals then (what the crash report shows of them may be stale).
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <random>
#include <string>
#include <vector>

#include "decoder.hpp"
#include "qilin/rt/memory.hpp"
#include "ref.hpp"
#include "seq_cases.hpp"

using namespace qilin;
using seqtest::Case;

namespace {

constexpr uint32_t kWin = 0x80100000u, kWinSize = 0x10000u;
constexpr int kTrials = 32;

struct Trapped {};

// ---- the pipe programs' hardware, the same for both sides: a write-gather pipe whose bursts go to
// memory as they fill, where the programs' own loads and stores reach, so that a burst sent early or
// late shows; a register that tells how full the pipe is; one that empties it; and a function called
// through a register that writes to the pipe itself.
struct Pipe {
    uint8_t* mem = nullptr;  // null: not a pipe program
    unsigned bursts = 0, notes = 0;
    void burst(const uint8_t* b) {  // (all through the memory around r29 and r1, so that most loads and stores there meet one)
        for (uint32_t at = 32 * (bursts++ % 2); at < 0x400u; at += 64)
            std::memcpy(mem + kWin + 0x2E00u + at, b, 32), std::memcpy(mem + kWin + 0x7E00u + at, b, 32);
    }
    static uint32_t state(unsigned bursts, unsigned fill, uint32_t a) { return (bursts << 16 | fill << 8) ^ (a * 0x01010101u); }
    void note(uint32_t a, uint32_t v) {
        const uint32_t words[2] = {std::byteswap(a), std::byteswap(v)};
        std::memcpy(mem + kWin + 0xAF00u + 8 * (notes++ % 32), words, 8);
    }
};
bool resets(uint32_t a) { return a - 0xCC003000u < 0x100u; }
Pipe g_lifted, g_ref;
uint8_t g_ref_bytes[40];
unsigned g_ref_fill = 0;

void lifted_send(rt::Cpu&) {
    const unsigned n = rt::g_pipe_fill & ~31u, rest = rt::g_pipe_fill & 31u;
    for (unsigned at = 0; at < n; at += 32) g_lifted.burst(rt::g_pipe_bytes + at);
    std::memmove(rt::g_pipe_bytes, rt::g_pipe_bytes + n, rest), rt::g_pipe_fill = rest;
}
void lifted_write(rt::Cpu& c, uint32_t v, unsigned size) {
    uint8_t* p = rt::pipe_at();
    if (size == 4) rt::pipe_put32(p, v);
    else if (size == 2) rt::pipe_put16(p, v);
    else rt::pipe_put8(p, v);
    rt::pipe_end(c, p);
}
void ref_pipe(uint32_t v, unsigned n) {
    for (unsigned k = 0; k < n; ++k) {
        g_ref_bytes[g_ref_fill++] = static_cast<uint8_t>(v >> (8 * (n - 1 - k)));
        if (g_ref_fill == 32) g_ref.burst(g_ref_bytes), g_ref_fill = 0;
    }
}
uint32_t cut(uint32_t v, unsigned n) { return n == 4 ? v : v & ((1u << 8 * n) - 1); }
uint32_t ref_device_load(ref::State&, uint32_t a, unsigned n) { return cut(Pipe::state(g_ref.bursts, g_ref_fill, a), n); }
void ref_device_store(ref::State&, uint32_t a, uint32_t v, unsigned n) {
    if (rt::is_pipe(a)) return ref_pipe(v, n);
    g_ref.note(a, v);
    if (resets(a)) g_ref_fill = 0;
}
// The other function, on either side's registers (not CTR: the programs' loops count with it).
template <typename Write>
void other(uint32_t* r, uint32_t& cr, uint64_t& f1, uint64_t& p2, uint32_t& gqr3, Write write) {
    write(0x77u, 1), write(r[4], 4);
    r[3] ^= 0x5A5Au, r[12] += r[3], r[0] = 7, cr ^= 0x10000001u, gqr3 ^= 0x0100u;
    f1 = std::bit_cast<uint64_t>(1.0 / 3.0), p2 = std::bit_cast<uint64_t>(-2.5);
}

uint32_t slow_read(rt::Cpu&, uint32_t a, unsigned n) {
    if (g_lifted.mem && ref::is_device(a)) return cut(Pipe::state(g_lifted.bursts, rt::g_pipe_fill, a), n);
    std::println(stderr, "seqtest: unexpected access to {:08X}", a);
    std::abort();
}
void slow_write(rt::Cpu&, uint32_t a, uint32_t v, unsigned) {
    if (g_lifted.mem && ref::is_device(a)) {
        g_lifted.note(a, v);
        if (resets(a)) rt::g_pipe_fill = 0;
        return;
    }
    std::println(stderr, "seqtest: unexpected store to {:08X}", a);
    std::abort();
}
const Case* g_case = nullptr;
void on_call(rt::Cpu& c, uint32_t target) {
    if (g_case->callee_fn && target == g_case->start + seqtest::kCalleeOffset) return g_case->callee_fn(c);
    if (g_lifted.mem) {  // (kOther; or wherever LR led, where a branch passed over the mtlr)
        uint64_t f1 = std::bit_cast<uint64_t>(c.ps0[1]), p2 = std::bit_cast<uint64_t>(c.ps1[2]);
        other(c.r, c.cr, f1, p2, c.gqr[3], [&c](uint32_t v, unsigned n) { lifted_write(c, v, n); });
        c.ps0[1] = std::bit_cast<double>(f1), c.ps1[2] = std::bit_cast<double>(p2);
        return;
    }
    std::println(stderr, "seqtest: unexpected indirect call to {:08X}", target);
    std::abort();
}
void on_trap(rt::Cpu&, uint32_t, const char*) { throw Trapped{}; }
void on_replaced(rt::Cpu&, uint32_t f) {
    std::println(stderr, "seqtest: unexpected call to replaced function {:08X}", f);
    std::abort();
}
unsigned g_polls = 0;
void on_poll(rt::Cpu&) { ++g_polls; }  // (leaves the Cpu as it found it, as the runtime's must)
uint64_t test_time_base() { return 0x89ABCDEF01234567ull; }
const rt::CpuHooks kHooks{slow_read, slow_write, on_call, on_trap, on_replaced, [](rt::Cpu&) {}, on_poll, test_time_base};

// The program on the reference interpreter: branches here, everything else ref::step.
// False if it runs away (a generator bug: the loops are bounded).
bool run_reference(ref::State& s, const Case& t) {
    const uint32_t callee = t.callee_count ? t.start + seqtest::kCalleeOffset : 0;
    std::vector<uint32_t> returns;
    // Each function keeps the FPSCR as its lifted code does (ref::State::fpscr_live).
    const auto keeps = [](const uint32_t* words, unsigned n) {
        for (unsigned i = 0; i < n; ++i)
            if (ref::reads_fpscr(words[i])) return true;
        return false;
    };
    const bool main_keeps = keeps(t.words, t.count), callee_keeps = callee && keeps(t.callee_words, t.callee_count);
    uint32_t pc = t.start;
    for (unsigned steps = 0; steps < 100000; ++steps) {
        uint32_t word;
        if (pc - t.start < 4 * t.count) word = t.words[(pc - t.start) / 4];
        else if (callee && pc - callee < 4 * t.callee_count) word = t.callee_words[(pc - callee) / 4];
        else return false;
        const ppc::Insn in = ppc::decode(word);
        if ((in.op == ppc::Op::bclr || in.op == ppc::Op::bcctr) && in.lk()) {  // a call through a register
            const uint32_t target = (in.op == ppc::Op::bclr ? s.lr : s.ctr) & ~3u;
            const bool taken = ref::branch_taken(s, in.rd(), in.ra());
            s.lr = pc + 4;
            if (taken && callee && target == callee) {
                returns.push_back(pc + 4), pc = callee;
                continue;
            }
            if (taken) other(s.gpr, s.cr, s.ps0[1], s.ps1[2], s.gqr[3], ref_pipe);
            pc += 4;
            continue;
        }
        switch (in.op) {
        case ppc::Op::b:
            if (in.lk()) {
                s.lr = pc + 4;
                returns.push_back(pc + 4);
            }
            pc = in.branch_target(pc);
            continue;
        case ppc::Op::bc: pc = ref::branch_taken(s, in.rd(), in.ra()) ? in.branch_target(pc) : pc + 4; continue;
        case ppc::Op::bclr:
            if (!ref::branch_taken(s, in.rd(), in.ra())) {
                pc += 4;
                continue;
            }
            if (returns.empty()) return true;
            pc = returns.back();
            returns.pop_back();
            continue;
        default:
            s.fpscr_live = pc - t.start < 4 * t.count ? main_keeps : callee_keeps;
            if (!ref::step(s, in, pc)) {
                std::println(stderr, "seqtest: the reference doesn't know {}", ppc::disasm(in, pc));
                std::exit(1);
            }
            if (s.trapped) return true;
            pc += 4;
            continue;
        }
    }
    return false;
}

std::string listing(const Case& t) {
    std::string s;
    for (unsigned i = 0; i < t.count; ++i) s += std::format("      {:08X}  {}\n", t.start + 4 * i, ppc::disasm(ppc::decode(t.words[i]), t.start + 4 * i));
    const uint32_t callee = t.start + seqtest::kCalleeOffset;
    for (unsigned i = 0; i < t.callee_count; ++i)
        s += std::format("      {:08X}  {}\n", callee + 4 * i, ppc::disasm(ppc::decode(t.callee_words[i]), callee + 4 * i));
    return s;
}

}  // namespace

int main() {
    rt::GuestMemory memory;
    if (!memory.reserve() || !memory.commit(kWin, kWinSize)) {
        std::println(stderr, "seqtest: cannot reserve guest memory");
        return 1;
    }
    uint8_t* const win = memory.base() + kWin;
    std::vector<uint8_t> init(kWinSize), after(kWinSize);
    std::mt19937 rng(2122026);
    auto value = [&]() -> uint32_t {
        static const uint32_t special[] = {0, 1, 2, 31, 32, 33, 63, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFEu, 0x8000u, 0xFFFF8000u};
        return rng() % 4 == 0 ? special[rng() % std::size(special)] : static_cast<uint32_t>(rng());
    };
    auto valid_gqr = [&]() {
        static const unsigned types[] = {0, 4, 5, 6, 7};
        return (static_cast<uint32_t>(rng()) & ~0x00070007u) | types[rng() % 5] | (types[rng() % 5] << 16);
    };
    // FPR halves: ordinary doubles, edge cases and raw patterns; or (every other trial) values a
    // single holds, as single-precision code sees them, so that single mode runs.
    auto fvalue = [&]() -> uint64_t {
        static const uint64_t special[] = {0, 0x8000000000000000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull, 0x7FF0000000000000ull,
                                           0x7FF8000000000000ull, 0x7FF0000000000001ull, 1, 0x3810000000000000ull, 0x41E0000000000000ull};
        switch (rng() % 4) {
        case 0: return special[rng() % std::size(special)];
        case 1: return (uint64_t{static_cast<uint32_t>(rng())} << 32) | static_cast<uint32_t>(rng());
        default: {
            const double v = std::ldexp(static_cast<double>(rng()) / 4294967296.0 + 0.5, static_cast<int>(rng() % 40) - 20);
            return std::bit_cast<uint64_t>(rng() % 2 ? -v : v);
        }
        }
    };
    auto svalue = [&]() -> uint64_t {
        static const uint32_t special[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0x7FC00000u, 0x7F800001u, 1, 0x00800000u, 0x7F7FFFFFu,
                                           0xFF800000u, 0xFFC00001u, 0xFFBFFFFFu, 0x807FFFFFu, 0x80800000u, 0x00800001u, 0xFF7FFFFFu};
        uint32_t f;
        switch (rng() % 8) {
        case 0: f = special[rng() % std::size(special)]; break;
        case 1: f = static_cast<uint32_t>(rng()); break;
        case 2: f = (static_cast<uint32_t>(rng()) & 0x807FFFFFu) | ((rng() % 4) << 23); break;        // the bottom: denormals to 2^-124
        case 3: f = (static_cast<uint32_t>(rng()) & 0x807FFFFFu) | ((60 + rng() % 10) << 23); break;  // products land at the bottom
        default: f = (static_cast<uint32_t>(rng()) & 0x807FFFFFu) | ((117 + rng() % 20) << 23); break;
        }
        return rt::fp::bits(rt::fp::load_single(f));
    };

    // The quantised-heavy programs (from kPsqFrom): GQRs of the integer types (now and then the
    // float type) with a few scales each way, and FPR halves around what those scales store at
    // the types' edges: the clamping bounds and the values either side, halves and the floats
    // either side of them, -0, and (one in three) the single-precision values above.
    static const unsigned kQuantScales[] = {0, 1, 7, 8, 31, 32, 57, 63};
    auto quant_gqr = [&]() {
        static const unsigned types[] = {4, 5, 6, 7, 4, 5, 6, 7, 0};
        const auto half = [&] { return types[rng() % std::size(types)] | kQuantScales[rng() % std::size(kQuantScales)] << 8; };
        return half() | half() << 16;
    };
    auto qvalue = [&]() -> uint64_t {
        if (rng() % 3 == 0) return svalue();
        static const float edges[] = {0.0f,   -0.0f,   1.0f,     -1.0f,    0.5f,     -0.5f,    1.5f,     2.5f,     -2.5f,  127.0f,  128.0f,
                                      -128.0f, -129.0f, 255.0f,   256.0f,   254.5f,   255.5f,   -128.5f,  127.5f,   100.5f, -100.5f, 32767.0f,
                                      32768.0f, -32768.0f, -32769.0f, 65535.0f, 65536.0f, 65535.5f, 32767.5f, -32768.5f};
        float e = edges[rng() % std::size(edges)];
        if (rng() % 3 == 0) e = std::nextafter(e, rng() % 2 ? 1e30f : -1e30f);
        const int scale = static_cast<int>(kQuantScales[rng() % std::size(kQuantScales)]);
        const float v = std::ldexp(e, -(scale < 32 ? scale : scale - 64));  // stored as e (multiplied by 2^scale)
        return rt::fp::bits(rt::fp::load_single(std::bit_cast<uint32_t>(v)));
    };

    rt::g_pipe_write = lifted_write, rt::g_pipe_send = lifted_send;
    unsigned failures = 0, runs = 0, trapped_runs = 0, bursts = 0;
    for (unsigned k = 0; k < seqtest::kCaseCount; ++k) {
        const Case& t = seqtest::kCases[k];
        const bool pipe = k >= seqtest::kPipeFrom, quant = k >= seqtest::kPsqFrom && !pipe;
        g_case = &t;
        for (int trial = 0; trial < kTrials; ++trial, ++runs) {
            rt::Cpu c;
            for (uint32_t& r : c.r) r = value();
            c.r[1] = kWin + 0x8000u;
            c.r[25] = 1 + rng() % 3;  // the loop count
            c.r[26] = quant ? quant_gqr() : valid_gqr();  // what mtspr writes to a GQR
            c.r[27] = kWin + 0x6000u;  // the base update forms move
            c.r[28] = rng() % 0x400;   // the index
            if (pipe) {
                c.r[21] = t.callee_fn && rng() % 2 ? t.start + seqtest::kCalleeOffset : seqtest::kOther;
                c.r[22] = 0xCC003000u, c.r[23] = 0xCC008000u, c.r[24] = 0xCC010000u;
            }
            c.r[29] = kWin + 0x3000u, c.r[30] = kWin + 0xB000u, c.r[31] = kWin + 0xE000u;
            c.cr = static_cast<uint32_t>(rng());
            c.msr = static_cast<uint32_t>(rng());
            if (rng() % 4) c.msr &= ~rt::Cpu::kProblemState;
            if (rng() % 4) c.msr |= rt::Cpu::kFloatingPointAvailable;
            c.hid0 = static_cast<uint32_t>(rng());
            c.hid2 = static_cast<uint32_t>(rng());
            // Any rounding direction and NI; the exception enables (VE, OE, UE, ZE, XE) on in a quarter of
            // the trials, where an enabled exception the MSR lets through is a program exception (a trap here).
            c.fpscr = c.cr & (rng() % 4 ? ~0xF8u : ~0u);
            c.l2cr = c.cr & ~1u;
            c.mmcr0 = c.cr & 0x80000000u;
            c.dec_value = c.cr;
            c.dec_written_at = test_time_base() - c.hid0;
            for (auto& counter : c.pmc) counter = value();
            c.set_xer(static_cast<uint32_t>(rng()) & (t.constants ? 0x3FFFFFFFu : 0xFFFFFFFFu));  // (SO and OV clear where the lift knows them so)
            c.r[2] = seqtest::kSmallData2, c.r[13] = seqtest::kSmallData13;
            c.lr = value();
            c.ctr = value();
            for (uint32_t& g : c.gqr) g = quant ? quant_gqr() : valid_gqr();  // (an invalid type traps from inside a helper: not compared here)
            if (t.constants) c.gqr[0] = 0;  // (and GQR0 the SDK's 0: LiftInput::gqr0_float)
            const bool singles = trial % 2 == 1;
            uint64_t f0[32], f1[32];
            for (unsigned n = 0; n < 32; ++n) {
                f0[n] = singles ? (quant ? qvalue() : svalue()) : fvalue();
                f1[n] = singles ? (quant ? qvalue() : svalue()) : fvalue();
                c.ps0[n] = std::bit_cast<double>(f0[n]);
                c.ps1[n] = std::bit_cast<double>(f1[n]);
            }
            c.reserve = rng() % 2;
            c.reserved = kWin + (rng() % 0x400) * 4;
            for (uint8_t& b : init) b = static_cast<uint8_t>(rng());

            ref::State s;
            std::memcpy(s.gpr, c.r, sizeof s.gpr);
            s.cr = c.cr;
            s.msr = c.msr;
            s.hid0 = c.hid0;
            s.hid2 = c.hid2;
            s.fpscr = c.fpscr;
            s.l2cr = c.l2cr;
            s.mmcr0 = c.mmcr0;
            for (unsigned i = 0; i < 4; ++i) s.pmc[i] = c.pmc[i];
            s.time_base = test_time_base();
            s.dec_written_at = c.dec_written_at;
            s.dec_value = c.dec_value;
            s.xer = c.xer();
            s.lr = c.lr;
            s.ctr = c.ctr;
            std::memcpy(s.gqr, c.gqr, sizeof s.gqr);
            std::memcpy(s.ps0, f0, sizeof f0);
            std::memcpy(s.ps1, f1, sizeof f1);
            s.reserve = c.reserve;
            s.reserve_addr = c.reserved;
            s.mem = memory.base();
            s.lo = kWin, s.hi = kWin + kWinSize;  // (anything else is a generator bug: `fault`)

            // Lifted (with the safe points taken every other trial). Both runs start in the
            // rounding direction and NI mode of the FPSCR drawn.
            rt::fp::set_mode(c.fpscr);
            std::memcpy(win, init.data(), kWinSize);
            c.mem = memory.base();
            c.hooks = &kHooks;
            g_lifted = g_ref = Pipe{pipe ? memory.base() : nullptr};
            rt::g_pipe_fill = g_ref_fill = pipe ? rng() % 32 : 0;
            for (unsigned i = 0; i < 32; ++i) rt::g_pipe_bytes[i] = g_ref_bytes[i] = static_cast<uint8_t>(rng());
            if (pipe) s.device_load = ref_device_load, s.device_store = ref_device_store;
            rt::g_poll_due.store(trial % 4 >= 2, std::memory_order_relaxed);
            bool trapped = false;
            try {
                t.fn(c);
            } catch (const Trapped&) {
                trapped = true;
            }
            rt::g_poll_due.store(false, std::memory_order_relaxed);
            std::memcpy(after.data(), win, kWinSize);

            // Reference.
            rt::fp::set_mode(s.fpscr);
            std::memcpy(win, init.data(), kWinSize);
            std::vector<std::string> diffs;
            if (!run_reference(s, t)) diffs.push_back("the reference ran away");
            if (s.fault) diffs.push_back(std::format("the reference reached {:08X}, outside the window", s.fault_at));

            if (trapped != s.trapped) diffs.push_back(std::format("trap {} vs {}", trapped, s.trapped));
            if (!trapped && !s.trapped) {
                for (unsigned r = 0; r < 32; ++r)
                    if (c.r[r] != s.gpr[r]) diffs.push_back(std::format("r{} {:08X} vs {:08X}", r, c.r[r], s.gpr[r]));
                if (c.msr != s.msr) diffs.push_back("msr differs");
                if (c.hid0 != s.hid0) diffs.push_back("hid0 differs");
                if (c.hid2 != s.hid2) diffs.push_back("hid2 differs");
                if (c.fpscr != s.fpscr) diffs.push_back("fpscr differs");
                if (c.l2cr != s.l2cr) diffs.push_back("l2cr differs");
                if (c.mmcr0 != s.mmcr0) diffs.push_back("mmcr0 differs");
                if (c.dec_value != s.dec_value || c.dec_written_at != s.dec_written_at) diffs.push_back("decrementer differs");
                for (unsigned i = 0; i < 4; ++i)
                    if (c.pmc[i] != s.pmc[i]) diffs.push_back(std::format("pmc{} differs", i + 1));
                if (c.cr != s.cr) diffs.push_back(std::format("cr {:08X} vs {:08X}", c.cr, s.cr));
                if (c.xer() != (s.xer & 0xE000007Fu)) diffs.push_back(std::format("xer {:08X} vs {:08X}", c.xer(), s.xer & 0xE000007Fu));
                if (c.lr != s.lr) diffs.push_back(std::format("lr {:08X} vs {:08X}", c.lr, s.lr));
                if (c.ctr != s.ctr) diffs.push_back(std::format("ctr {:08X} vs {:08X}", c.ctr, s.ctr));
                for (unsigned n = 0; n < 32; ++n) {
                    const uint64_t x0 = std::bit_cast<uint64_t>(c.ps0[n]), x1 = std::bit_cast<uint64_t>(c.ps1[n]);
                    if (x0 != s.ps0[n]) diffs.push_back(std::format("f{}.ps0 {:016X} vs {:016X}", n, x0, s.ps0[n]));
                    if (x1 != s.ps1[n]) diffs.push_back(std::format("f{}.ps1 {:016X} vs {:016X}", n, x1, s.ps1[n]));
                }
                for (unsigned g = 0; g < 8; ++g)
                    if (c.gqr[g] != s.gqr[g]) diffs.push_back(std::format("gqr{} differs", g));
                if (static_cast<bool>(c.reserve) != s.reserve || (s.reserve && c.reserved != s.reserve_addr)) diffs.push_back("reservation differs");
            } else {
                ++trapped_runs;
            }
            bursts += g_ref.bursts;
            if (g_lifted.bursts != g_ref.bursts || g_lifted.notes != g_ref.notes || rt::g_pipe_fill != g_ref_fill || std::memcmp(rt::g_pipe_bytes, g_ref_bytes, g_ref_fill) != 0)
                diffs.push_back(std::format("the pipe: {} bursts and {} bytes vs {} and {}", g_lifted.bursts, rt::g_pipe_fill, g_ref.bursts, g_ref_fill));
            if (std::memcmp(after.data(), win, kWinSize) != 0) {
                size_t i = 0;
                while (after[i] == win[i]) ++i;
                diffs.push_back(std::format("memory at {:08X}: {:02X} vs {:02X}", kWin + i, after[i], win[i]));
            }
            if (!diffs.empty()) {
                if (++failures <= 10) {
                    std::println(stderr, "FAIL case {} trial {} ({}):\n{}", k, trial, singles ? "singles" : "doubles", listing(t));
                    for (const std::string& d : diffs) std::println(stderr, "    {} (lifted vs reference)", d);
                }
                break;  // one report per case
            }
        }
    }
    rt::fp::set_mode(rt::fp::kModeNi);
    std::println("seqtest: {} programs, {} runs ({} trapped), {} safe points taken, {} bursts from the pipe, {} failing programs",
                 seqtest::kCaseCount, runs, trapped_runs, g_polls, bursts, failures);
    return failures ? 1 : 0;
}
