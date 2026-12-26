#include "ref.hpp"

#include <cstdint>

#include "qilin/rt/cpu.hpp"

namespace qilin::ref {

using ppc::Op;

namespace {

// Fields, by IBM bit numbers (0 = most significant).
uint32_t bits(uint32_t w, unsigned from, unsigned to) { return (w >> (31 - to)) & ((1u << (to - from + 1)) - 1); }
int32_t exts16(uint32_t v) { return static_cast<int32_t>(static_cast<int16_t>(static_cast<uint16_t>(v))); }

// Is [a, a + n) memory? (Always, unless the state has bounds: ref.hpp.)
bool backed(State& s, uint32_t a, unsigned n) {
    if (s.hi == 0 || (a >= s.lo && a <= s.hi - n) || (a < s.low && a <= s.low - n)) return true;
    if (a - s.extra < s.extra_size && a - s.extra <= s.extra_size - n) return true;
    s.fault = true;
    s.fault_at = a;
    return false;
}
uint32_t load(State& s, uint32_t a, unsigned n) {
    if (s.device_load && is_device(a)) return s.device_load(s, a, n);
    if (!backed(s, a, n)) return 0;
    uint32_t v = 0;
    for (unsigned k = 0; k < n; ++k) v = (v << 8) | s.mem[a + k];
    return v;
}
void store(State& s, uint32_t a, uint32_t v, unsigned n) {
    if (s.device_store && is_device(a)) return s.device_store(s, a, n == 4 ? v : v & ((1u << 8 * n) - 1), n);
    if (!backed(s, a, n)) return;
    for (unsigned k = 0; k < n; ++k) s.mem[a + k] = static_cast<uint8_t>(v >> (8 * (n - 1 - k)));
    if (s.dirty && a - s.extra >= s.extra_size) {
        const uint32_t first = a < s.low ? ((s.hi - s.lo) >> 12) + (a >> 12) : (a - s.lo) >> 12;
        s.dirty[first] = s.dirty[first + (((a & 4095) + n - 1) >> 12)] = 1;
    }
}

uint32_t so(const State& s) { return s.xer >> 31; }
uint32_t ca(const State& s) { return (s.xer >> 29) & 1; }
void set_ca(State& s, bool c) { s.xer = c ? (s.xer | 0x20000000u) : (s.xer & ~0x20000000u); }

// CR field n (0..7) set to a 4-bit value.
void set_crf(State& s, unsigned n, uint32_t v) {
    const unsigned shift = 28 - 4 * n;
    s.cr = (s.cr & ~(15u << shift)) | ((v & 15) << shift);
}
uint32_t crbit(const State& s, unsigned n) { return (s.cr >> (31 - n)) & 1; }
void set_crbit(State& s, unsigned n, uint32_t v) { s.cr = (s.cr & ~(1u << (31 - n))) | ((v & 1) << (31 - n)); }

void cr0_from(State& s, uint32_t r) {
    const int64_t v = static_cast<int32_t>(r);
    set_crf(s, 0, (v < 0 ? 8 : v > 0 ? 4 : 2) | so(s));
}

// ROTL32 and MASK(mb, me) as the manual defines them.
uint32_t rotl(uint32_t x, unsigned n) {
    n &= 31;
    return n ? (x << n) | (x >> (32 - n)) : x;
}
uint32_t mask(unsigned mb, unsigned me) {
    uint32_t m = 0;
    for (unsigned i = mb;; i = (i + 1) & 31) {  // bits mb..me, wrapping
        m |= 0x80000000u >> i;
        if (i == me) break;
    }
    return m;
}

}  // namespace

// Paired singles (Broadway's extension): both halves, each a single-precision
// operation; psq_l/psq_st read and write memory byte by byte here, with the
// element conversions of rt::fp.
bool step_paired(State& s, const ppc::Insn& in) {
    namespace fp = ::qilin::rt::fp;
    const uint32_t w = in.word;
    const unsigned D = bits(w, 6, 10), A = bits(w, 11, 15), B = bits(w, 16, 20), C = bits(w, 21, 25);
    const auto v0 = [&](unsigned n) { return fp::from_bits(s.ps0[n]); };
    const auto v1 = [&](unsigned n) { return fp::from_bits(s.ps1[n]); };
    const auto set = [&](double x, double y) { s.ps0[D] = fp::bits(x); s.ps1[D] = fp::bits(y); };
    uint32_t* r = s.gpr;
    switch (in.op) {
    case Op::psq_l: case Op::psq_lu: case Op::psq_lx: case Op::psq_lux:
    case Op::psq_st: case Op::psq_stu: case Op::psq_stx: case Op::psq_stux: {
        const bool x = in.op == Op::psq_lx || in.op == Op::psq_lux || in.op == Op::psq_stx || in.op == Op::psq_stux;
        const bool u = in.op == Op::psq_lu || in.op == Op::psq_lux || in.op == Op::psq_stu || in.op == Op::psq_stux;
        const bool ld = in.op == Op::psq_l || in.op == Op::psq_lu || in.op == Op::psq_lx || in.op == Op::psq_lux;
        // d-form: d(12) in bits 20-31, W bit 16, I bits 17-19; indexed: W bit 21, I bits 22-24.
        const uint32_t d12 = static_cast<uint32_t>(static_cast<int32_t>(bits(w, 20, 31) << 20) >> 20);
        const unsigned W = x ? bits(w, 21, 21) : bits(w, 16, 16), I = x ? bits(w, 22, 24) : bits(w, 17, 19);
        const uint32_t ea = (u ? r[A] : (A ? r[A] : 0)) + (x ? r[B] : d12);
        const uint32_t g = s.gqr[I];
        const unsigned type = ld ? (g >> 16) & 7 : g & 7, scale = ld ? (g >> 24) & 63 : (g >> 8) & 63;
        if (type >= 1 && type <= 3) {  // invalid: the runtime traps
            s.trapped = true;
            return true;
        }
        const unsigned n = type == 0 ? 4 : (type == 4 || type == 6) ? 1 : 2;
        if (ld) {
            const double a0 = fp::dequantize(type, scale, load(s, ea, n));
            const double a1 = W ? 1.0 : fp::dequantize(type, scale, load(s, ea + n, n));
            set(a0, a1);
        } else {
            store(s, ea, fp::quantize(type, scale, v0(D)), n);
            if (!W) store(s, ea + n, fp::quantize(type, scale, v1(D)), n);
        }
        if (u) r[A] = ea;
        return true;
    }
    case Op::ps_add: set(fp::single(fp::add(v0(A), v0(B))), fp::single(fp::add(v1(A), v1(B)))); return true;
    case Op::ps_sub: set(fp::single(fp::sub(v0(A), v0(B))), fp::single(fp::sub(v1(A), v1(B)))); return true;
    case Op::ps_div: set(fp::single(fp::div(v0(A), v0(B))), fp::single(fp::div(v1(A), v1(B)))); return true;
    case Op::ps_mul: set(fp::single(fp::mul(v0(A), fp::round25(v0(C)))), fp::single(fp::mul(v1(A), fp::round25(v1(C))))); return true;
    case Op::ps_muls0: set(fp::single(fp::mul(v0(A), fp::round25(v0(C)))), fp::single(fp::mul(v1(A), fp::round25(v0(C))))); return true;
    case Op::ps_muls1: set(fp::single(fp::mul(v0(A), fp::round25(v1(C)))), fp::single(fp::mul(v1(A), fp::round25(v1(C))))); return true;
    case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub: case Op::ps_madds0: case Op::ps_madds1: {
        const bool sub = in.op == Op::ps_msub || in.op == Op::ps_nmsub, neg = in.op == Op::ps_nmadd || in.op == Op::ps_nmsub;
        const double c0 = in.op == Op::ps_madds1 ? v1(C) : v0(C), c1 = in.op == Op::ps_madds0 ? v0(C) : v1(C);
        double x = fp::single(fp::madd_single(v0(A), c0, v0(B), sub)), y = fp::single(fp::madd_single(v1(A), c1, v1(B), sub));
        if (neg) {
            x = fp::neg_unless_nan(x);
            y = fp::neg_unless_nan(y);
        }
        set(x, y);
        return true;
    }
    case Op::ps_sum0: set(fp::single(fp::add(v0(A), v1(B))), fp::single(v1(C))); return true;
    case Op::ps_sum1: set(fp::single(v0(C)), fp::single(fp::add(v0(A), v1(B)))); return true;
    case Op::ps_merge00: { const uint64_t x = s.ps0[A], y = s.ps0[B]; s.ps0[D] = x; s.ps1[D] = y; return true; }
    case Op::ps_merge01: { const uint64_t x = s.ps0[A], y = s.ps1[B]; s.ps0[D] = x; s.ps1[D] = y; return true; }
    case Op::ps_merge10: { const uint64_t x = s.ps1[A], y = s.ps0[B]; s.ps0[D] = x; s.ps1[D] = y; return true; }
    case Op::ps_merge11: { const uint64_t x = s.ps1[A], y = s.ps1[B]; s.ps0[D] = x; s.ps1[D] = y; return true; }
    case Op::ps_mr: s.ps0[D] = s.ps0[B]; s.ps1[D] = s.ps1[B]; return true;
    case Op::ps_neg: s.ps0[D] = s.ps0[B] ^ 0x8000000000000000ull; s.ps1[D] = s.ps1[B] ^ 0x8000000000000000ull; return true;
    case Op::ps_abs: s.ps0[D] = s.ps0[B] & ~0x8000000000000000ull; s.ps1[D] = s.ps1[B] & ~0x8000000000000000ull; return true;
    case Op::ps_nabs: s.ps0[D] = s.ps0[B] | 0x8000000000000000ull; s.ps1[D] = s.ps1[B] | 0x8000000000000000ull; return true;
    case Op::ps_sel: {
        const uint64_t x = v0(A) >= -0.0 ? s.ps0[C] : s.ps0[B], y = v1(A) >= -0.0 ? s.ps1[C] : s.ps1[B];
        s.ps0[D] = x;
        s.ps1[D] = y;
        return true;
    }
    case Op::ps_res: set(fp::estimate_reciprocal(v0(B)), fp::estimate_reciprocal(v1(B))); return true;
    case Op::ps_rsqrte: set(fp::single(fp::estimate_rsqrt(v0(B))), fp::single(fp::estimate_rsqrt(v1(B)))); return true;
    case Op::ps_cmpu0: case Op::ps_cmpo0: set_crf(s, bits(w, 6, 8), s.fpscr_live ? fp::compare_fpcc(s.fpscr, v0(A), v0(B), in.op == Op::ps_cmpo0) : fp::compare(s.fpscr, v0(A), v0(B), in.op == Op::ps_cmpo0)); return true;
    case Op::ps_cmpu1: case Op::ps_cmpo1: set_crf(s, bits(w, 6, 8), s.fpscr_live ? fp::compare_fpcc(s.fpscr, v1(A), v1(B), in.op == Op::ps_cmpo1) : fp::compare(s.fpscr, v1(A), v1(B), in.op == Op::ps_cmpo1)); return true;
    default: return false;
    }
}

// Floating point, by the manual's operand fields. FPRs are bit patterns here;
// values go through rt::fp's primitives (see ref.hpp).
bool step_float(State& s, const ppc::Insn& in) {
    namespace fp = ::qilin::rt::fp;
    const uint32_t w = in.word;
    const unsigned D = bits(w, 6, 10), A = bits(w, 11, 15), B = bits(w, 16, 20), C = bits(w, 21, 25);
    const auto val = [&](unsigned n) { return fp::from_bits(s.ps0[n]); };
    const auto ps0 = [&](unsigned n, double v) { s.ps0[n] = fp::bits(v); };
    const auto both = [&](unsigned n, double v) { s.ps0[n] = s.ps1[n] = fp::bits(v); };
    const double a = val(A), b = val(B), c = val(C);
    uint32_t* r = s.gpr;
    const uint32_t simm = static_cast<uint32_t>(exts16(bits(w, 16, 31)));
    const uint32_t base = A ? r[A] : 0;
    switch (in.op) {
    case Op::fadd: ps0(D, fp::flush(fp::add(a, b))); return true;
    case Op::fsub: ps0(D, fp::flush(fp::sub(a, b))); return true;
    case Op::fmul: ps0(D, fp::flush(fp::mul(a, c))); return true;
    case Op::fdiv: ps0(D, fp::flush(fp::div(a, b))); return true;
    case Op::fadds: both(D, fp::single(fp::add(a, b))); return true;
    case Op::fsubs: both(D, fp::single(fp::sub(a, b))); return true;
    case Op::fmuls: both(D, fp::single(fp::mul(a, fp::round25(c)))); return true;
    case Op::fdivs: both(D, fp::single(fp::div(a, b))); return true;
    case Op::fmadd: ps0(D, fp::flush(fp::madd(a, c, b, false))); return true;
    case Op::fmsub: ps0(D, fp::flush(fp::madd(a, c, b, true))); return true;
    case Op::fnmadd: ps0(D, fp::neg_unless_nan(fp::flush(fp::madd(a, c, b, false)))); return true;
    case Op::fnmsub: ps0(D, fp::neg_unless_nan(fp::flush(fp::madd(a, c, b, true)))); return true;
    case Op::fmadds: both(D, fp::single(fp::madd_single(a, c, b, false))); return true;
    case Op::fmsubs: both(D, fp::single(fp::madd_single(a, c, b, true))); return true;
    case Op::fnmadds: both(D, fp::neg_unless_nan(fp::single(fp::madd_single(a, c, b, false)))); return true;
    case Op::fnmsubs: both(D, fp::neg_unless_nan(fp::single(fp::madd_single(a, c, b, true)))); return true;
    case Op::frsp: both(D, fp::single(b)); return true;
    case Op::fres: both(D, fp::estimate_reciprocal(b)); return true;
    case Op::frsqrte: ps0(D, fp::estimate_rsqrt(b)); return true;
    case Op::fctiw: ps0(D, fp::to_int_any(b, false)); return true;
    case Op::fctiwz: ps0(D, fp::to_int_any(b, true)); return true;
    case Op::fmr: s.ps0[D] = s.ps0[B]; return true;
    case Op::fneg: s.ps0[D] = s.ps0[B] ^ 0x8000000000000000ull; return true;
    case Op::fabs: s.ps0[D] = s.ps0[B] & 0x7FFFFFFFFFFFFFFFull; return true;
    case Op::fnabs: s.ps0[D] = s.ps0[B] | 0x8000000000000000ull; return true;
    case Op::fsel: s.ps0[D] = (a >= -0.0) ? s.ps0[C] : s.ps0[B]; return true;
    case Op::fcmpu: case Op::fcmpo: set_crf(s, bits(w, 6, 8), s.fpscr_live ? fp::compare_fpcc(s.fpscr, a, b, in.op == Op::fcmpo) : fp::compare(s.fpscr, a, b, in.op == Op::fcmpo)); return true;
    case Op::lfs: case Op::lfsx: case Op::lfsu: case Op::lfsux: {
        const bool x = in.op == Op::lfsx || in.op == Op::lfsux, u = in.op == Op::lfsu || in.op == Op::lfsux;
        const uint32_t ea = (u ? r[A] : base) + (x ? r[B] : simm);
        both(D, fp::load_single(load(s, ea, 4)));
        if (u) r[A] = ea;
        return true;
    }
    case Op::lfd: case Op::lfdx: case Op::lfdu: case Op::lfdux: {
        const bool x = in.op == Op::lfdx || in.op == Op::lfdux, u = in.op == Op::lfdu || in.op == Op::lfdux;
        const uint32_t ea = (u ? r[A] : base) + (x ? r[B] : simm);
        s.ps0[D] = uint64_t{load(s, ea, 4)} << 32 | load(s, ea + 4, 4);
        if (u) r[A] = ea;
        return true;
    }
    case Op::stfs: case Op::stfsx: case Op::stfsu: case Op::stfsux: {
        const bool x = in.op == Op::stfsx || in.op == Op::stfsux, u = in.op == Op::stfsu || in.op == Op::stfsux;
        const uint32_t ea = (u ? r[A] : base) + (x ? r[B] : simm);
        store(s, ea, fp::store_single(val(D)), 4);
        if (u) r[A] = ea;
        return true;
    }
    case Op::stfd: case Op::stfdx: case Op::stfdu: case Op::stfdux: {
        const bool x = in.op == Op::stfdx || in.op == Op::stfdux, u = in.op == Op::stfdu || in.op == Op::stfdux;
        const uint32_t ea = (u ? r[A] : base) + (x ? r[B] : simm);
        store(s, ea, static_cast<uint32_t>(s.ps0[D] >> 32), 4);
        store(s, ea + 4, static_cast<uint32_t>(s.ps0[D]), 4);
        if (u) r[A] = ea;
        return true;
    }
    case Op::stfiwx: store(s, base + r[B], static_cast<uint32_t>(s.ps0[D]), 4); return true;
    default: return step_paired(s, in);
    }
}

// The instructions whose lifted form sets the FPSCR in a function that keeps it (lift.cpp's
// Emitter::sets_fpscr).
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

bool reads_fpscr(uint32_t word) {
    const ppc::Insn in = ppc::decode(word);
    return in.op == Op::mffs || in.op == Op::mcrfs ||
           ((ppc::spec(in.op).flags & (ppc::kFloat | ppc::kRc)) == (ppc::kFloat | ppc::kRc) && in.rc());
}

// A floating-point or paired-single record form (the FPSCR's own instructions are above): the
// instruction as without its record bit, then the FPSCR for what it computed, from the
// operands as they were (rt::fp's record helpers), and CR1 from the FPSCR's top four bits.
bool step_record(State& s, const ppc::Insn& in, bool cr1_too = true) {
    namespace fp = ::qilin::rt::fp;
    using R = fp::Rec;
    const uint32_t w = in.word;
    const unsigned D = bits(w, 6, 10), A = bits(w, 11, 15), B = bits(w, 16, 20), C = bits(w, 21, 25);
    const auto v0 = [&](unsigned n) { return fp::from_bits(s.ps0[n]); };
    const auto v1 = [&](unsigned n) { return fp::from_bits(s.ps1[n]); };
    const double a0 = v0(A), b0 = v0(B), c0 = v0(C), a1 = v1(A), b1 = v1(B), c1 = v1(C);
    ppc::Insn plain = in;
    plain.word &= ~1u;
    if (!step_float(s, plain)) return false;
    if (s.trapped) return true;
    const double r0 = v0(D), r1 = v1(D);
    auto one = [&](R op, bool sgl, double x, double y, double z, bool neg = false) { return fp::record(s.fpscr, op, sgl, x, y, z, r0, neg); };
    auto two = [&](R op, double x0, double y0, double z0, double x1, double y1, double z1, bool neg = false) {
        return fp::record_pair(s.fpscr, op, x0, y0, z0, r0, op, x1, y1, z1, r1, neg);
    };
    uint32_t cr1;
    bool worked_out = true;  // (the FPSCR worked out again)
    switch (in.op) {
    case Op::fadd: cr1 = one(R::kAdd, false, a0, b0, 0.0); break;
    case Op::fadds: cr1 = one(R::kAdd, true, a0, b0, 0.0); break;
    case Op::fsub: cr1 = one(R::kSub, false, a0, b0, 0.0); break;
    case Op::fsubs: cr1 = one(R::kSub, true, a0, b0, 0.0); break;
    case Op::fmul: cr1 = one(R::kMul, false, a0, 0.0, c0); break;
    case Op::fmuls: cr1 = one(R::kMul, true, a0, 0.0, c0); break;
    case Op::fdiv: cr1 = one(R::kDiv, false, a0, b0, 0.0); break;
    case Op::fdivs: cr1 = one(R::kDiv, true, a0, b0, 0.0); break;
    case Op::fmadd: cr1 = one(R::kMadd, false, a0, b0, c0); break;
    case Op::fmadds: cr1 = one(R::kMadd, true, a0, b0, c0); break;
    case Op::fmsub: cr1 = one(R::kMsub, false, a0, b0, c0); break;
    case Op::fmsubs: cr1 = one(R::kMsub, true, a0, b0, c0); break;
    case Op::fnmadd: cr1 = one(R::kMadd, false, a0, b0, c0, true); break;
    case Op::fnmadds: cr1 = one(R::kMadd, true, a0, b0, c0, true); break;
    case Op::fnmsub: cr1 = one(R::kMsub, false, a0, b0, c0, true); break;
    case Op::fnmsubs: cr1 = one(R::kMsub, true, a0, b0, c0, true); break;
    case Op::frsp: cr1 = one(R::kRound, true, 0.0, b0, 0.0); break;
    case Op::fres: cr1 = one(R::kRes, true, 0.0, b0, 0.0); break;
    case Op::frsqrte: cr1 = one(R::kRsqrte, false, 0.0, b0, 0.0); break;
    case Op::fctiw: cr1 = one(R::kToInt, false, 0.0, b0, 0.0); break;
    case Op::fctiwz: cr1 = one(R::kToIntZ, false, 0.0, b0, 0.0); break;
    case Op::ps_add: cr1 = two(R::kAdd, a0, b0, 0.0, a1, b1, 0.0); break;
    case Op::ps_sub: cr1 = two(R::kSub, a0, b0, 0.0, a1, b1, 0.0); break;
    case Op::ps_div: cr1 = two(R::kDiv, a0, b0, 0.0, a1, b1, 0.0); break;
    case Op::ps_mul: cr1 = two(R::kMul, a0, 0.0, c0, a1, 0.0, c1); break;
    case Op::ps_muls0: cr1 = two(R::kMul, a0, 0.0, c0, a1, 0.0, c0); break;
    case Op::ps_muls1: cr1 = two(R::kMul, a0, 0.0, c1, a1, 0.0, c1); break;
    case Op::ps_madd: cr1 = two(R::kMadd, a0, b0, c0, a1, b1, c1); break;
    case Op::ps_msub: cr1 = two(R::kMsub, a0, b0, c0, a1, b1, c1); break;
    case Op::ps_nmadd: cr1 = two(R::kMadd, a0, b0, c0, a1, b1, c1, true); break;
    case Op::ps_nmsub: cr1 = two(R::kMsub, a0, b0, c0, a1, b1, c1, true); break;
    case Op::ps_madds0: cr1 = two(R::kMadd, a0, b0, c0, a1, b1, c0); break;
    case Op::ps_madds1: cr1 = two(R::kMadd, a0, b0, c1, a1, b1, c1); break;
    case Op::ps_sum0: cr1 = fp::record_pair(s.fpscr, R::kAdd, a0, b1, 0.0, r0, R::kRound, 0.0, c1, 0.0, r1); break;
    case Op::ps_sum1: cr1 = fp::record_pair(s.fpscr, R::kRound, 0.0, c0, 0.0, r0, R::kAdd, a0, b1, 0.0, r1); break;
    case Op::ps_res: cr1 = two(R::kRes, 0.0, b0, 0.0, 0.0, b1, 0.0); break;
    case Op::ps_rsqrte: cr1 = two(R::kRsqrte, 0.0, b0, 0.0, 0.0, b1, 0.0); break;
    default: cr1 = s.fpscr >> 28, worked_out = false; break;  // the moves, sign changes and selects change nothing
    }
    if (cr1_too) set_crf(s, 1, cr1);
    // The FPSCR as it worked out, with an enabled exception (FEX) the MSR lets through: the program exception.
    if (worked_out && (s.fpscr & 0x40000000u) && (s.msr & 0x900u)) s.trapped = true;
    return true;
}

bool branch_taken(State& s, uint32_t bo, uint32_t bi) {
    // BO bits, IBM numbering 0..4 (bit 0 is the 16s place).
    const bool b0 = bo & 16, b1 = bo & 8, b2 = bo & 4, b3 = bo & 2;
    if (!b2) s.ctr = s.ctr - 1;
    const bool ctr_ok = b2 || ((s.ctr != 0) != b3);
    const bool cond_ok = b0 || (crbit(s, bi) == static_cast<uint32_t>(b1));
    return ctr_ok && cond_ok;
}

bool step(State& s, const ppc::Insn& in, uint32_t pc) {
    (void)pc;
    const uint32_t w = in.word;
    const unsigned D = bits(w, 6, 10), A = bits(w, 11, 15), B = bits(w, 16, 20);
    const bool Rc = w & 1;
    uint32_t* r = s.gpr;
    const uint32_t a0 = A ? r[A] : 0;  // (rA|0)
    const uint32_t simm = static_cast<uint32_t>(exts16(bits(w, 16, 31)));
    const uint32_t uimm = bits(w, 16, 31);
    const uint32_t ea_d = a0 + simm, ea_x = a0 + r[B];
    const unsigned SH = bits(w, 16, 20), MB = bits(w, 21, 25), ME = bits(w, 26, 30);
    auto rec_d = [&] { if (Rc) cr0_from(s, r[D]); };
    auto rec_a = [&] { if (Rc) cr0_from(s, r[A]); };
    // Carrying add: x + y + c, with the carry out into XER[CA].
    auto adde = [&](uint32_t x, uint32_t y, uint32_t c) {
        const uint64_t t = static_cast<uint64_t>(x) + y + c;
        set_ca(s, t >> 32);
        return static_cast<uint32_t>(t);
    };
    auto cmp_s = [&](int64_t x, int64_t y) { return (x < y ? 8u : x > y ? 4u : 2u) | so(s); };
    // The overflow-enable forms ("o"): XER[OV], and the sticky SO, from the exact result of the
    // operands as signed numbers (taken before the instruction changes them), set first so that
    // a record form copies the new SO.
    if ((ppc::spec(in.op).flags & ppc::kOe) && (w & 0x400u)) {
        const int64_t x = static_cast<int32_t>(r[A]), y = static_cast<int32_t>(r[B]), c = ca(s);
        int64_t v = 0;
        bool ov = false;
        switch (in.op) {
        case Op::add: case Op::addc: v = x + y; break;
        case Op::adde: v = x + y + c; break;
        case Op::addme: v = x - 1 + c; break;
        case Op::addze: v = x + c; break;
        case Op::subf: case Op::subfc: v = y - x; break;
        case Op::subfe: v = y - x - 1 + c; break;  // ~x is -x - 1
        case Op::subfme: v = -x - 2 + c; break;
        case Op::subfze: v = -x - 1 + c; break;
        case Op::neg: v = -x; break;
        case Op::mullw: v = x * y; break;
        default: break;
        }
        if (in.op == Op::divw) ov = y == 0 || (x == INT32_MIN && y == -1);
        else if (in.op == Op::divwu) ov = r[B] == 0;
        else ov = v < INT32_MIN || v > INT32_MAX;
        s.xer = ov ? (s.xer | 0xC0000000u) : (s.xer & ~0x40000000u);
    }
    switch (in.op) {
    case Op::addi: r[D] = a0 + simm; return true;
    case Op::addis: r[D] = a0 + (uimm << 16); return true;
    case Op::add: r[D] = r[A] + r[B]; rec_d(); return true;
    case Op::subf: r[D] = ~r[A] + r[B] + 1; rec_d(); return true;
    case Op::neg: r[D] = ~r[A] + 1; rec_d(); return true;
    case Op::addic: r[D] = adde(r[A], simm, 0); return true;
    case Op::addic_rc: r[D] = adde(r[A], simm, 0); cr0_from(s, r[D]); return true;
    case Op::addc: r[D] = adde(r[A], r[B], 0); rec_d(); return true;
    case Op::adde: r[D] = adde(r[A], r[B], ca(s)); rec_d(); return true;
    case Op::addme: r[D] = adde(r[A], 0xFFFFFFFFu, ca(s)); rec_d(); return true;
    case Op::addze: r[D] = adde(r[A], 0, ca(s)); rec_d(); return true;
    case Op::subfc: r[D] = adde(~r[A], r[B], 1); rec_d(); return true;
    case Op::subfe: r[D] = adde(~r[A], r[B], ca(s)); rec_d(); return true;
    case Op::subfic: r[D] = adde(~r[A], simm, 1); return true;
    case Op::subfme: r[D] = adde(~r[A], 0xFFFFFFFFu, ca(s)); rec_d(); return true;
    case Op::subfze: r[D] = adde(~r[A], 0, ca(s)); rec_d(); return true;
    case Op::mulli: r[D] = static_cast<uint32_t>(static_cast<int64_t>(static_cast<int32_t>(r[A])) * static_cast<int32_t>(simm)); return true;
    case Op::mullw: r[D] = static_cast<uint32_t>(static_cast<int64_t>(static_cast<int32_t>(r[A])) * static_cast<int32_t>(r[B])); rec_d(); return true;
    case Op::mulhw: r[D] = static_cast<uint32_t>((static_cast<int64_t>(static_cast<int32_t>(r[A])) * static_cast<int32_t>(r[B])) >> 32); rec_d(); return true;
    case Op::mulhwu: r[D] = static_cast<uint32_t>((static_cast<uint64_t>(r[A]) * r[B]) >> 32); rec_d(); return true;
    case Op::divw: {
        const int64_t x = static_cast<int32_t>(r[A]), y = static_cast<int32_t>(r[B]);
        const int64_t q = y == 0 ? 0 : x / y;
        // Undefined in the architecture: no quotient, or one that doesn't fit.
        r[D] = (y == 0 || q > INT32_MAX) ? (x < 0 ? 0xFFFFFFFFu : 0u) : static_cast<uint32_t>(q);
        rec_d();
        return true;
    }
    case Op::divwu: r[D] = r[B] ? r[A] / r[B] : 0; rec_d(); return true;
    case Op::cmp: set_crf(s, bits(w, 6, 8), cmp_s(static_cast<int32_t>(r[A]), static_cast<int32_t>(r[B]))); return true;
    case Op::cmpi: set_crf(s, bits(w, 6, 8), cmp_s(static_cast<int32_t>(r[A]), static_cast<int32_t>(simm))); return true;
    case Op::cmpl: set_crf(s, bits(w, 6, 8), cmp_s(r[A], r[B])); return true;
    case Op::cmpli: set_crf(s, bits(w, 6, 8), cmp_s(r[A], uimm)); return true;
    case Op::and_: r[A] = r[D] & r[B]; rec_a(); return true;
    case Op::andc: r[A] = r[D] & ~r[B]; rec_a(); return true;
    case Op::or_: r[A] = r[D] | r[B]; rec_a(); return true;
    case Op::orc: r[A] = r[D] | ~r[B]; rec_a(); return true;
    case Op::xor_: r[A] = r[D] ^ r[B]; rec_a(); return true;
    case Op::nor: r[A] = ~(r[D] | r[B]); rec_a(); return true;
    case Op::nand: r[A] = ~(r[D] & r[B]); rec_a(); return true;
    case Op::eqv: r[A] = ~(r[D] ^ r[B]); rec_a(); return true;
    case Op::andi_rc: r[A] = r[D] & uimm; cr0_from(s, r[A]); return true;
    case Op::andis_rc: r[A] = r[D] & (uimm << 16); cr0_from(s, r[A]); return true;
    case Op::ori: r[A] = r[D] | uimm; return true;
    case Op::oris: r[A] = r[D] | (uimm << 16); return true;
    case Op::xori: r[A] = r[D] ^ uimm; return true;
    case Op::xoris: r[A] = r[D] ^ (uimm << 16); return true;
    case Op::cntlzw: {
        uint32_t n = 0;
        while (n < 32 && !(r[D] & (0x80000000u >> n))) ++n;
        r[A] = n;
        rec_a();
        return true;
    }
    case Op::extsb: r[A] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(r[D] & 0xFF))); rec_a(); return true;
    case Op::extsh: r[A] = static_cast<uint32_t>(exts16(r[D])); rec_a(); return true;
    case Op::rlwinm: r[A] = rotl(r[D], SH) & mask(MB, ME); rec_a(); return true;
    case Op::rlwnm: r[A] = rotl(r[D], r[B] & 31) & mask(MB, ME); rec_a(); return true;
    case Op::rlwimi: {
        const uint32_t m = mask(MB, ME);
        r[A] = (rotl(r[D], SH) & m) | (r[A] & ~m);
        rec_a();
        return true;
    }
    case Op::slw: { const uint32_t n = r[B] & 63; r[A] = n > 31 ? 0 : r[D] << n; rec_a(); return true; }
    case Op::srw: { const uint32_t n = r[B] & 63; r[A] = n > 31 ? 0 : r[D] >> n; rec_a(); return true; }
    case Op::sraw: case Op::srawi: {
        const uint32_t n = in.op == Op::srawi ? SH : (r[B] & 63);
        const int64_t v = static_cast<int32_t>(r[D]);
        const int64_t res = n > 31 ? (v < 0 ? -1 : 0) : (v >> n);
        // CA: negative, and a one shifted out.
        const bool lost = n > 31 ? (r[D] != 0) : (n && (r[D] << (32 - n)) != 0);
        set_ca(s, v < 0 && lost);
        r[A] = static_cast<uint32_t>(res);
        rec_a();
        return true;
    }
    // Loads and stores.
    case Op::lbz: r[D] = load(s, ea_d, 1); return true;
    case Op::lhz: r[D] = load(s, ea_d, 2); return true;
    case Op::lha: r[D] = static_cast<uint32_t>(exts16(load(s, ea_d, 2))); return true;
    case Op::lwz: r[D] = load(s, ea_d, 4); return true;
    case Op::lbzx: r[D] = load(s, ea_x, 1); return true;
    case Op::lhzx: r[D] = load(s, ea_x, 2); return true;
    case Op::lhax: r[D] = static_cast<uint32_t>(exts16(load(s, ea_x, 2))); return true;
    case Op::lwzx: r[D] = load(s, ea_x, 4); return true;
    case Op::lbzu: { const uint32_t ea = r[A] + simm; r[D] = load(s, ea, 1); r[A] = ea; return true; }
    case Op::lhzu: { const uint32_t ea = r[A] + simm; r[D] = load(s, ea, 2); r[A] = ea; return true; }
    case Op::lhau: { const uint32_t ea = r[A] + simm; r[D] = static_cast<uint32_t>(exts16(load(s, ea, 2))); r[A] = ea; return true; }
    case Op::lwzu: { const uint32_t ea = r[A] + simm; r[D] = load(s, ea, 4); r[A] = ea; return true; }
    case Op::lbzux: { const uint32_t ea = r[A] + r[B]; r[D] = load(s, ea, 1); r[A] = ea; return true; }
    case Op::lhzux: { const uint32_t ea = r[A] + r[B]; r[D] = load(s, ea, 2); r[A] = ea; return true; }
    case Op::lhaux: { const uint32_t ea = r[A] + r[B]; r[D] = static_cast<uint32_t>(exts16(load(s, ea, 2))); r[A] = ea; return true; }
    case Op::lwzux: { const uint32_t ea = r[A] + r[B]; r[D] = load(s, ea, 4); r[A] = ea; return true; }
    case Op::lhbrx: { const uint32_t v = load(s, ea_x, 2); r[D] = ((v & 0xFF) << 8) | (v >> 8); return true; }
    case Op::lwbrx: {
        const uint32_t v = load(s, ea_x, 4);
        r[D] = (v << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
        return true;
    }
    case Op::stb: store(s, ea_d, r[D], 1); return true;
    case Op::sth: store(s, ea_d, r[D], 2); return true;
    case Op::stw: store(s, ea_d, r[D], 4); return true;
    case Op::stbx: store(s, ea_x, r[D], 1); return true;
    case Op::sthx: store(s, ea_x, r[D], 2); return true;
    case Op::stwx: store(s, ea_x, r[D], 4); return true;
    case Op::stbu: { const uint32_t ea = r[A] + simm; store(s, ea, r[D], 1); r[A] = ea; return true; }
    case Op::sthu: { const uint32_t ea = r[A] + simm; store(s, ea, r[D], 2); r[A] = ea; return true; }
    case Op::stwu: { const uint32_t ea = r[A] + simm; store(s, ea, r[D], 4); r[A] = ea; return true; }
    case Op::stbux: { const uint32_t ea = r[A] + r[B]; store(s, ea, r[D], 1); r[A] = ea; return true; }
    case Op::sthux: { const uint32_t ea = r[A] + r[B]; store(s, ea, r[D], 2); r[A] = ea; return true; }
    case Op::stwux: { const uint32_t ea = r[A] + r[B]; store(s, ea, r[D], 4); r[A] = ea; return true; }
    case Op::sthbrx: store(s, ea_x, ((r[D] & 0xFF) << 8) | ((r[D] >> 8) & 0xFF), 2); return true;
    case Op::stwbrx: {
        const uint32_t v = r[D];
        store(s, ea_x, (v << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24), 4);
        return true;
    }
    case Op::lmw: for (unsigned k = D, ea = ea_d; k < 32; ++k, ea += 4) r[k] = load(s, ea, 4); return true;
    case Op::stmw: for (unsigned k = D, ea = ea_d; k < 32; ++k, ea += 4) store(s, ea, r[k], 4); return true;
    // The string forms: bytes from the high end of rD on, round past r31; a register's
    // first byte loaded clears the rest of it.
    case Op::lswi: case Op::lswx: case Op::stswi: case Op::stswx: {
        const bool imm = in.op == Op::lswi || in.op == Op::stswi, ld = in.op == Op::lswi || in.op == Op::lswx;
        const uint32_t ea = imm ? a0 : ea_x;
        const unsigned n = imm ? (B ? B : 32) : (s.xer & 0x7Fu);
        for (unsigned k = 0; k < n; ++k) {
            const unsigned reg = (D + k / 4) & 31, shift = 24 - 8 * (k % 4);
            if (!ld) {
                store(s, ea + k, r[reg] >> shift, 1);
                continue;
            }
            if (k % 4 == 0) r[reg] = 0;
            r[reg] |= load(s, ea + k, 1) << shift;
        }
        return true;
    }
    case Op::lwarx: r[D] = load(s, ea_x, 4); s.reserve = true; s.reserve_addr = ea_x; return true;
    case Op::stwcx_rc: {
        const bool ok = s.reserve && s.reserve_addr == ea_x;
        if (ok) store(s, ea_x, r[D], 4);
        set_crf(s, 0, (ok ? 2u : 0u) | so(s));
        s.reserve = false;
        return true;
    }
    case Op::dcbz_l:
        if ((s.hid0 & 0x4000u) == 0 || (s.hid2 & 0x10000000u) == 0) {
            s.trapped = true;
            return true;
        }
        [[fallthrough]];
    case Op::dcbz: { const uint32_t ea = ea_x & ~31u; for (unsigned k = 0; k < 32; k += 4) store(s, ea + k, 0, 4); return true; }
    case Op::dcbi:
        s.trapped = (s.msr & 0x4000u) != 0;
        return true;
    case Op::dcbf: case Op::dcbst: case Op::dcbt: case Op::dcbtst: case Op::icbi:
    case Op::sync: case Op::isync: case Op::eieio: return true;
    // Condition register.
    case Op::crand: set_crbit(s, D, crbit(s, A) & crbit(s, B)); return true;
    case Op::crandc: set_crbit(s, D, crbit(s, A) & !crbit(s, B)); return true;
    case Op::creqv: set_crbit(s, D, crbit(s, A) == crbit(s, B)); return true;
    case Op::crnand: set_crbit(s, D, !(crbit(s, A) & crbit(s, B))); return true;
    case Op::crnor: set_crbit(s, D, !(crbit(s, A) | crbit(s, B))); return true;
    case Op::cror: set_crbit(s, D, crbit(s, A) | crbit(s, B)); return true;
    case Op::crorc: set_crbit(s, D, crbit(s, A) | !crbit(s, B)); return true;
    case Op::crxor: set_crbit(s, D, crbit(s, A) ^ crbit(s, B)); return true;
    case Op::mcrf: set_crf(s, bits(w, 6, 8), (s.cr >> (28 - 4 * bits(w, 11, 13))) & 15); return true;
    case Op::mcrxr: set_crf(s, bits(w, 6, 8), s.xer >> 28); s.xer &= 0x0FFFFFFFu; return true;
    case Op::mfcr: r[D] = s.cr; return true;
    case Op::mtcrf: {
        const unsigned crm = bits(w, 12, 19);
        uint32_t m = 0;
        for (unsigned n = 0; n < 8; ++n)
            if (crm & (0x80u >> n)) m |= 0xF0000000u >> (4 * n);
        s.cr = (r[D] & m) | (s.cr & ~m);
        return true;
    }
    case Op::mffs: case Op::mtfsf: case Op::mtfsfi: case Op::mtfsb0: case Op::mtfsb1: case Op::mcrfs: {
        if (!(s.msr & 0x2000u)) {
            s.trapped = true;
            return true;
        }
        if (in.op == Op::mcrfs) {  // the field to CR; its exception bits (FX, OX ... VXCVI) cleared, VX again
            const unsigned shift = 28 - 4 * bits(w, 11, 13);
            set_crf(s, bits(w, 6, 8), s.fpscr >> shift);
            uint32_t next = s.fpscr & ~((15u << shift) & 0x9FF80700u) & ~0x20000000u;
            if (next & 0x01F80700u) next |= 0x20000000u;
            next &= ~0x40000000u;  // FEX again, from what's left
            for (unsigned k = 0; k < 5; ++k)
                if ((next & (0x20000000u >> k)) && (next & (0x80u >> k))) next |= 0x40000000u;
            s.fpscr = next;
            return true;
        }
        uint32_t next = s.fpscr;
        if (in.op == Op::mffs) {
            s.ps0[D] = 0xFFF8000000000000ull + next;
        } else if (in.op == Op::mtfsf) {
            for (unsigned i = 0; i < 8; ++i) {
                const uint32_t nibble = 0xF0000000u >> (i * 4);
                if (bits(w, 7 + i, 7 + i)) next = (next & ~nibble) | (static_cast<uint32_t>(s.ps0[B]) & nibble);
            }
        } else if (in.op == Op::mtfsfi) {
            const unsigned shift = (7 - bits(w, 6, 8)) * 4;
            next = (next & ~(15u << shift)) | (bits(w, 16, 19) << shift);
        } else {
            const uint32_t bit = 1u << (31 - D);
            if (in.op == Op::mtfsb0) next &= ~bit;
            else {
                if (!(next & bit) && (bit & 0x1FF80700u)) next |= 0x80000000u;
                next |= bit;
            }
        }
        if (in.op != Op::mffs) {
            next &= 0x9FFFF7FFu;  // FEX and VX: summaries, never written
            if (next & 0x01F80700u) next |= 0x20000000u;
            // FEX: an exception (VX, OX, UX, ZX, XX: bits 2-6) whose enable (VE, OE, UE, ZE, XE: bits 24-28) is set.
            for (unsigned k = 0; k < 5; ++k)
                if ((next & (0x20000000u >> k)) && (next & (0x80u >> k))) next |= 0x40000000u;
            s.fpscr = next;
            ::qilin::rt::fp::set_mode(next);  // (the host's rounding direction and NI, as the lifted code's)
        }
        if (bits(w, 31, 31)) set_crf(s, 1, s.fpscr >> 28);
        // An enabled exception pending with MSR[FE0] or [FE1] set: the program exception, after
        // the instruction (the difftest has no handler for it: its trap).
        if ((in.op == Op::mtfsf || in.op == Op::mtfsfi || in.op == Op::mtfsb1) && (s.fpscr & 0x40000000u) && (s.msr & 0x900u))
            s.trapped = true;
        return true;
    }
    case Op::mfmsr: case Op::mtmsr:
        if (s.msr & 0x4000u) s.trapped = true;
        else if (in.op == Op::mfmsr) r[D] = s.msr;
        else s.msr = r[D];
        return true;
    case Op::mftb: case Op::mfspr: case Op::mtspr: {
        const unsigned n = (bits(w, 16, 20) << 5) | bits(w, 11, 15);
        if (in.op != Op::mtspr && (n == 268 || n == 269)) {
            r[D] = n == 268 ? static_cast<uint32_t>(s.time_base) : static_cast<uint32_t>(s.time_base >> 32);
            return true;
        }
        if (n == 22) {
            if (s.msr & 0x4000u) s.trapped = true;
            else if (in.op == Op::mfspr) r[D] = static_cast<uint32_t>(s.dec_written_at + s.dec_value - s.time_base);
            else {
                s.dec_value = r[D];
                s.dec_written_at = s.time_base;
            }
            return true;
        }
        if (n == 287 || n == 922) {  // PVR (read only: Gekko's), the locked cache's DMA_U
            if (s.msr & 0x4000u) s.trapped = true;
            else if (in.op == Op::mfspr) r[D] = n == 287 ? 0x00083214u : s.dmau;
            else if (n == 287) s.trapped = true;
            else s.dmau = r[D];
            return true;
        }
        if (n == 920 || n == 1008 || n == 1017) {
            if (s.msr & 0x4000u) s.trapped = true;
            else if (in.op == Op::mfspr) r[D] = n == 920 ? s.hid2 : n == 1008 ? s.hid0 : s.l2cr;
            else if (n == 920) s.hid2 = (s.hid2 & 0x0F000000u) | (r[D] & 0xF0FF0000u);
            else if (n == 1008) s.hid0 = r[D] & 0xFFFFF7FFu;
            else s.l2cr = r[D] & 0xFFFFFFFEu;
            return true;
        }
        if ((n >= 952 && n <= 954) || (n >= 956 && n <= 958)) {
            if (s.msr & 0x4000u) {
                s.trapped = true;
            } else if (n == 952 || n == 956) {
                if (in.op == Op::mfspr) r[D] = n == 952 ? s.mmcr0 : 0;
                else if (n == 952 && (r[D] == 0 || r[D] == 0x80000000u)) s.mmcr0 = r[D];
                else if (r[D] != 0) s.trapped = true;
            } else {
                auto& counter = s.pmc[n < 956 ? n - 953 : n - 955];
                if (in.op == Op::mfspr) r[D] = counter;
                else counter = r[D];
            }
            return true;
        }
        uint32_t* reg = n == 1 ? &s.xer : n == 8 ? &s.lr : n == 9 ? &s.ctr : (n >= 912 && n < 920) ? &s.gqr[n - 912] : nullptr;
        if (!reg) return false;
        if (in.op == Op::mfspr) r[D] = n == 1 ? (*reg & 0xE000007Fu) : *reg;
        else *reg = n == 1 ? (r[D] & 0xE000007Fu) : r[D];
        return true;
    }
    case Op::tw: case Op::twi: {
        const int32_t x = static_cast<int32_t>(r[A]);
        const int32_t y = static_cast<int32_t>(in.op == Op::tw ? r[B] : simm);
        const unsigned to = D;
        if (((to & 16) && x < y) || ((to & 8) && x > y) || ((to & 4) && x == y) ||
            ((to & 2) && static_cast<uint32_t>(x) < static_cast<uint32_t>(y)) ||
            ((to & 1) && static_cast<uint32_t>(x) > static_cast<uint32_t>(y)))
            s.trapped = true;
        return true;
    }
    default: break;
    }
    if ((ppc::spec(in.op).flags & (ppc::kFloat | ppc::kRc)) == (ppc::kFloat | ppc::kRc) && Rc) return step_record(s, in);
    if (s.fpscr_live && sets_fpscr(in.op)) return step_record(s, in, false);
    return step_float(s, in);
}

}  // namespace qilin::ref
