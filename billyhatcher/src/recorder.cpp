// The guest's side of drawing (recorder.hpp).
//
// As the command processor decodes a primitive, its vertices are read here
// (direct or through the CP's arrays, in the vertex attribute table's
// formats), the XF and BP state it draws with is snapshotted, and its
// textures are decoded from guest memory as they are at that command. EFB
// copies are recorded in order with the draws, and the copy to the external
// frame buffer ends a frame, which goes to the renderer.
//
// Formats, scales and the fixed-function rules are the hardware's, as
// Dolphin documents them (VideoCommon: VertexLoader*.cpp, CPMemory.h,
// XFMemory.h, BPMemory.h, RenderState.cpp). Facts only; the code is ours.
// The lights, viewport, scissor, depth range and fog are from YAGCD, libogc and
// Nintendo's patents instead (docs/provenance.md).
#include "recorder.hpp"
#include "os.hpp"
#include "latency.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "gx.hpp"
#include "hud.hpp"
#include "kept_geometry.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/fine_condition.hpp"
#include "qilin/rt/system.hpp"
#include "same_bytes.hpp"
#include "texture.hpp"

namespace billy::gx {
namespace rt = qilin::rt;

namespace {

RecorderStats g_stats;
std::unique_ptr<Frame> g_frame = std::make_unique<Frame>();
// How the picture being recorded holds its bits across the EFB's format changes (record_pixel_format):
// 0 RGB8's, 1 RGBA6's; 0xFF until the frame's first change says (each frame starts from what it has).
uint32_t g_held_format = 0xFFu;

// The switches read for every primitive, read once at start-up (a function's own static is a guard to
// check each time it runs).
bool env_set(const char* name) {
    const char* e = std::getenv(name);
    return e && *e && *e != '0';
}
const bool g_check_decode = env_set("BILLY_CHECK_DECODE");  // the fast decoders and incremental states checked
const bool g_force_full = env_set("BILLY_FULL_VERTICES");   // always the full vertex layout (tests both)
const bool g_join_on = [] { const char* e = std::getenv("BILLY_JOIN"); return !(e && *e == '0'); }();  // BILLY_JOIN=0: a draw a primitive

// Every shape seen, by its words, and by id for the renderer's threads.
struct ShapeHash {
    size_t operator()(const ShapeWords& w) const {
        uint64_t h = 0x9E3779B97F4A7C15ull;
        for (uint32_t x : w) h = (h ^ x) * 0x100000001B3ull;
        return size_t(h ^ (h >> 29));
    }
};
std::unordered_map<ShapeWords, uint32_t, ShapeHash> g_shape_ids;  // the guest thread's
std::mutex g_shapes_lock;
std::deque<ShapeWords> g_shapes;  // by id
bool g_dirty = true;
uint32_t g_state = 0;
int32_t g_tev_regs[4][4] = {}, g_konst[4][4] = {};
float g_last_normal[3] = {0, 0, 1}, g_last_tangent[3] = {}, g_last_binormal[3] = {};

// ---- vertices

float as_float(uint32_t v) { return std::bit_cast<float>(v); }
// (A load and a byte swap: MSVC doesn't see one in shifts and ors, and these read every vertex.)
uint16_t be16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}
uint32_t be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}

// Forced inline: one per vertex attribute (MSVC spells it differently).
#if defined(_MSC_VER) && !defined(__clang__)
#define QILIN_RECORDER_INLINE __forceinline
#else
#define QILIN_RECORDER_INLINE [[gnu::always_inline]] inline
#endif
// Kept out of the per-primitive path (its stack frame, its unwinding set-up, its locals' probes).
#if defined(_MSC_VER) && !defined(__clang__)
#define QILIN_RECORDER_OUT_OF_LINE __declspec(noinline)
#else
#define QILIN_RECORDER_OUT_OF_LINE [[gnu::noinline]]
#endif

// Two short runs of words the same: inline, without a branch a word (MSVC calls memcmp for most sizes,
// and these are compared for nearly every draw).
template <size_t N>
bool same_words(const uint32_t (&a)[N], const uint32_t (&b)[N]) {
    uint32_t d = 0;
    for (size_t i = 0; i < N; ++i) d |= a[i] ^ b[i];
    return d == 0;
}

unsigned component_size(unsigned fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }
QILIN_RECORDER_INLINE float component(const uint8_t* p, unsigned fmt, float scale, bool scale_bytes) {
    switch (fmt) {
        case 0: return scale_bytes ? p[0] * scale : p[0];
        case 1: return scale_bytes ? static_cast<int8_t>(p[0]) * scale : static_cast<int8_t>(p[0]);
        case 2: return be16(p) * scale;
        case 3: return static_cast<int16_t>(be16(p)) * scale;
        default: return as_float(be32(p));
    }
}
QILIN_RECORDER_INLINE float normal_component(const uint8_t* p, unsigned fmt) {
    // Fixed scales: the fraction is the type's. (Times the power of two's inverse: the same float as the
    // division, which MSVC keeps as a division.)
    switch (fmt) {
        case 0: return float(p[0]) * (1.0f / 128.0f);
        case 1: return float(static_cast<int8_t>(p[0])) * (1.0f / 64.0f);
        case 2: return float(be16(p)) * (1.0f / 32768.0f);
        case 3: return float(static_cast<int16_t>(be16(p))) * (1.0f / 16384.0f);
        default: return as_float(be32(p));
    }
}

// BILLY_DFF: the span of each vertex array the primitive being recorded reads.
uint32_t g_use_lo[16], g_use_hi[16];
void note_array(unsigned array, uint32_t offset, uint32_t bytes) {
    g_use_lo[array] = std::min(g_use_lo[array], offset);
    g_use_hi[array] = std::max(g_use_hi[array], offset + bytes);
}

const uint8_t* array_data(const Registers& r, unsigned array, uint32_t index, uint32_t bytes) {
    const uint32_t base = r.cp[0xA0 + array], stride = r.cp[0xB0 + array];
    if (g_dff_use) [[unlikely]] note_array(array, index * stride, bytes);
    const uint32_t a = (base + index * stride) & 0x03FFFFFFu;
    if (in_memory(a, bytes)) return rt::guest_ptr(0x80000000u | a);
    // A stale array, or an index past its end: zeros, said once. It ended the game. (An element is 36
    // bytes at the most: a normal, tangent and binormal of floats.)
    static constexpr uint8_t kZeros[64] = {};
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        rt::log("gx: vertex array %u's element %u (%u bytes at %08X) is outside MEM1: read as zeros", array, index, bytes, base + index * stride);
    return kZeros;
}

void read_color(const uint8_t* p, unsigned fmt, uint8_t* out) {
    switch (fmt) {
        case 0: {  // RGB565
            const unsigned v = be16(p);
            out[0] = uint8_t((((v >> 11) & 31) << 3) | (((v >> 11) & 31) >> 2));
            out[1] = uint8_t((((v >> 5) & 63) << 2) | (((v >> 5) & 63) >> 4));
            out[2] = uint8_t(((v & 31) << 3) | ((v & 31) >> 2));
            out[3] = 255;
            break;
        }
        case 1: case 2: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = 255; break;  // RGB888, RGB888x
        case 3: {  // RGBA4444
            const unsigned v = be16(p);
            for (int i = 0; i < 4; ++i) out[i] = uint8_t(((v >> (12 - 4 * i)) & 15) * 17);
            break;
        }
        case 4: {  // RGBA6666
            const uint32_t v = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
            for (int i = 0; i < 4; ++i) {
                const unsigned c = (v >> (18 - 6 * i)) & 63;
                out[i] = uint8_t((c << 2) | (c >> 4));
            }
            break;
        }
        default: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = p[3]; break;  // RGBA8888
    }
}
unsigned color_size(unsigned fmt) { return fmt == 0 || fmt == 3 ? 2 : fmt == 1 || fmt == 4 ? 3 : 4; }

// An indexed array, resolved once per primitive: a lookup is then a compare
// and a multiply-add (array_data checks and translates every element).
struct Array {
    const uint8_t* host = nullptr;
    uint32_t stride = 0, last = 0;  // the highest index whose element lies in memory
    bool any = false;               // false: no element does (array_data reports it)
    // The indices below this lie in memory (last + 1; 0 for none): an index is at most 16 bits, so one
    // compare does for the two above (the compiled decoders').
    uint32_t limit = 0;
};

struct Format {
    uint32_t vcd_lo, vcd_hi, a, b, c;
    unsigned pos_fmt, pos_n, nrm_fmt, col_fmt[2], tc_fmt[8], tc_n[8];
    float pos_scale, tc_scale[8];
    bool nbt, nbt3, dequant;
    Array arrays[12];  // 0 position, 1 normal, 2-3 colours, 4-11 texture coordinates
};

// The array's elements of `bytes` each, as far as they stay inside MEM1.
Array resolve_array(const Registers& r, unsigned array, uint32_t bytes) {
    Array a;
    const uint32_t base = r.cp[0xA0 + array] & 0x03FFFFFFu, stride = r.cp[0xB0 + array];
    const uint32_t end = kMem1Size;
    if (!in_memory(base, bytes)) return a;
    a.host = rt::guest_ptr(0x80000000u | base);
    a.stride = stride;
    a.last = stride == 0 ? 0xFFFFFFFFu : (end - base - bytes) / stride;
    a.any = true;
    a.limit = std::min(a.last, 0xFFFFu) + 1u;
    return a;
}
Format format_of(const Registers& r, unsigned vat) {
    Format f{};
    f.vcd_lo = r.cp[0x50];
    f.vcd_hi = r.cp[0x60];
    f.a = r.cp[0x70 + vat];
    f.b = r.cp[0x80 + vat];
    f.c = r.cp[0x90 + vat];
    f.pos_n = (f.a & 1) ? 3 : 2;
    f.pos_fmt = (f.a >> 1) & 7;
    f.pos_scale = 1.0f / float(1u << ((f.a >> 4) & 31));
    f.nbt = (f.a >> 9) & 1;
    f.nrm_fmt = (f.a >> 10) & 7;
    f.col_fmt[0] = (f.a >> 14) & 7;
    f.col_fmt[1] = (f.a >> 18) & 7;
    f.dequant = (f.a >> 30) & 1;
    f.nbt3 = (f.a >> 31) & 1;
    const unsigned n[8] = {(f.a >> 21) & 1, f.b & 1, (f.b >> 9) & 1, (f.b >> 18) & 1, (f.b >> 27) & 1, (f.c >> 5) & 1, (f.c >> 14) & 1, (f.c >> 23) & 1};
    const unsigned fm[8] = {(f.a >> 22) & 7, (f.b >> 1) & 7, (f.b >> 10) & 7, (f.b >> 19) & 7, (f.b >> 28) & 7, (f.c >> 6) & 7, (f.c >> 15) & 7, (f.c >> 24) & 7};
    const unsigned fr[8] = {(f.a >> 25) & 31, (f.b >> 4) & 31, (f.b >> 13) & 31, (f.b >> 22) & 31, f.c & 31, (f.c >> 9) & 31, (f.c >> 18) & 31, (f.c >> 27) & 31};
    for (int i = 0; i < 8; ++i) {
        f.tc_n[i] = n[i] ? 2 : 1;
        f.tc_fmt[i] = fm[i];
        f.tc_scale[i] = 1.0f / float(1u << fr[i]);
    }
    return f;
}
// The indexed arrays the format reads, with the bytes an element takes (from the CP's array registers).
void resolve_arrays(const Registers& r, Format& f) {
    const auto indexed = [](unsigned how) { return how >= 2; };
    if (indexed((f.vcd_lo >> 9) & 3)) f.arrays[0] = resolve_array(r, 0, component_size(f.pos_fmt) * f.pos_n);
    if (indexed((f.vcd_lo >> 11) & 3))
        f.arrays[1] = resolve_array(r, 1, component_size(f.nrm_fmt) * (f.nbt && f.nbt3 ? 9 : f.nbt ? 9 : 3));
    for (unsigned c = 0; c < 2; ++c)
        if (indexed((f.vcd_lo >> (13 + 2 * c)) & 3)) f.arrays[2 + c] = resolve_array(r, 2 + c, color_size(f.col_fmt[c]));
    for (unsigned t = 0; t < 8; ++t)
        if (indexed((f.vcd_hi >> (2 * t)) & 3)) f.arrays[4 + t] = resolve_array(r, 4 + t, component_size(f.tc_fmt[t]) * f.tc_n[t]);
}

// Read one vertex; returns the bytes it took.
size_t read_vertex(const Registers& r, const Format& f, const uint8_t* p, Vertex& v, uint32_t& has) {
    const uint8_t* const start = p;
    std::memset(&v, 0, sizeof v);
    has = 0;
    uint8_t mtx[9];
    const uint32_t ia = r.cp[0x30], ib = r.cp[0x40];
    mtx[0] = uint8_t(ia & 63);
    for (int i = 0; i < 4; ++i) mtx[1 + i] = uint8_t((ia >> (6 + 6 * i)) & 63);
    for (int i = 0; i < 4; ++i) mtx[5 + i] = uint8_t((ib >> (6 * i)) & 63);
    if (f.vcd_lo & 1) {
        mtx[0] = *p++ & 63;
        has |= kHasPosMatrix;
    }
    for (int i = 0; i < 8; ++i)
        if (f.vcd_lo & (2u << i)) {
            mtx[1 + i] = *p++ & 63;
            has |= kHasTexMatrix0 << i;
        }
    // Direct data is here; indexed data is in an array.
    const auto source = [&](unsigned how, unsigned array, uint32_t bytes) -> const uint8_t* {
        if (how == 1) {
            const uint8_t* d = p;
            p += bytes;
            return d;
        }
        uint32_t index;
        if (how == 2) index = *p++;
        else index = be16(p), p += 2;
        const Array& a = f.arrays[array];
        if (a.any && index <= a.last) [[likely]] {
            if (g_dff_use) [[unlikely]] note_array(array, index * a.stride, bytes);
            return a.host + size_t(index) * a.stride;
        }
        return array_data(r, array, index, bytes);  // reports it
    };
    // Position.
    {
        const unsigned how = (f.vcd_lo >> 9) & 3;
        if (how == 0) rt::fatal(nullptr, "a vertex format without a position");
        const unsigned cs = component_size(f.pos_fmt);
        const uint8_t* d = source(how, 0, cs * f.pos_n);
        for (unsigned k = 0; k < f.pos_n; ++k) v.pos[k] = component(d + k * cs, f.pos_fmt, f.pos_scale, f.dequant);
    }
    // Normal, and with NBT the tangent and binormal.
    {
        const unsigned how = (f.vcd_lo >> 11) & 3;
        if (how) {
            const unsigned cs = component_size(f.nrm_fmt);
            float* dst[3] = {v.normal, v.tangent, v.binormal};
            const unsigned vectors = f.nbt ? 3 : 1;
            if (how != 1 && f.nbt && f.nbt3) {  // an index for each vector
                for (unsigned k = 0; k < 3; ++k) {
                    const uint8_t* d = source(how, 1, cs * 9);
                    for (unsigned j = 0; j < 3; ++j) dst[k][j] = normal_component(d + (3 * k + j) * cs, f.nrm_fmt);
                }
            } else {
                const uint8_t* d = source(how, 1, cs * 3 * vectors);
                for (unsigned k = 0; k < vectors; ++k)
                    for (unsigned j = 0; j < 3; ++j) dst[k][j] = normal_component(d + (3 * k + j) * cs, f.nrm_fmt);
            }
            has |= kHasNormal | (f.nbt ? kHasTangent | kHasBinormal : 0);
            std::memcpy(g_last_normal, v.normal, 12);
            if (f.nbt) std::memcpy(g_last_tangent, v.tangent, 12), std::memcpy(g_last_binormal, v.binormal, 12);
        }
        if (!(has & kHasNormal)) std::memcpy(v.normal, g_last_normal, 12);
        if (!(has & kHasTangent)) std::memcpy(v.tangent, g_last_tangent, 12), std::memcpy(v.binormal, g_last_binormal, 12);
    }
    // Colours: with only one, both channels get it; with none, white.
    uint8_t col[2][4] = {{255, 255, 255, 255}, {255, 255, 255, 255}};
    for (unsigned c = 0; c < 2; ++c) {
        const unsigned how = (f.vcd_lo >> (13 + 2 * c)) & 3;
        if (!how) continue;
        read_color(source(how, 2 + c, color_size(f.col_fmt[c])), f.col_fmt[c], col[c]);
        has |= kHasColor0 << c;
    }
    if ((has & kHasColor0) && !(has & kHasColor1)) std::memcpy(col[1], col[0], 4);
    if (!(has & kHasColor0) && (has & kHasColor1)) std::memcpy(col[0], col[1], 4);
    std::memcpy(v.color0, col[0], 4);
    std::memcpy(v.color1, col[1], 4);
    // Texture coordinates.
    for (unsigned t = 0; t < 8; ++t) {
        const unsigned how = (f.vcd_hi >> (2 * t)) & 3;
        if (!how) continue;
        const unsigned cs = component_size(f.tc_fmt[t]);
        const uint8_t* d = source(how, 4 + t, cs * f.tc_n[t]);
        for (unsigned k = 0; k < f.tc_n[t]; ++k) v.uv[t][k] = component(d + k * cs, f.tc_fmt[t], f.tc_scale[t], f.dequant);
        has |= kHasUv0 << t;
    }
    v.matrices[0] = mtx[0] | (uint32_t(mtx[1]) << 8) | (uint32_t(mtx[2]) << 16) | (uint32_t(mtx[3]) << 24);
    v.matrices[1] = mtx[4] | (uint32_t(mtx[5]) << 8) | (uint32_t(mtx[6]) << 16) | (uint32_t(mtx[7]) << 24);
    v.matrices[2] = mtx[8];
    return size_t(p - start);
}

// A vertex format compiled to steps, once per primitive: a vertex then runs
// only the attributes its format has, with formats, sizes and the default
// matrix indices worked out (read_vertex's rules; it remains for the one
// layout this doesn't take, NBT with an index per vector).
struct Step {
    enum Kind : uint8_t { kPosMtx, kTexMtx, kPos, kNormal, kColor, kUv } kind;
    uint8_t how, fmt, n, slot, cs;  // n: components (or normal vectors); slot: matrix, colour or UV number
    float scale;
};
struct Fused;
struct Plan {
    Step steps[24];
    unsigned count = 0;
    uint8_t mtx[9];
    uint32_t mtx_words[3];  // the same as a vertex holds them (TinyVertex::matrices)
    uint32_t has = 0;  // what the attributes give
    bool usable = true;
    // A decoder specialised to this layout where it is one of the game's common ones (decode_fused); else null.
    size_t (*fused_small)(const Registers&, const Format&, const Plan&, const uint8_t*, uint32_t, SmallVertex*) = nullptr;
    size_t (*fused_tiny)(const Registers&, const Format&, const Plan&, const uint8_t*, uint32_t, TinyVertex*) = nullptr;
    // (Only for the layouts GroundVertex holds: no other decoder makes those.)
    size_t (*fused_ground)(const Registers&, const Format&, const Plan&, const uint8_t*, uint32_t, GroundVertex*) = nullptr;
    size_t (*fused_lit)(const Registers&, const Format&, const Plan&, const uint8_t*, uint32_t, LitVertex*) = nullptr;  // (likewise LitVertex)
    size_t (*fused_full)(const Registers&, const Format&, const Plan&, const uint8_t*, uint32_t, Vertex*) = nullptr;
    const Fused* layout = nullptr;  // its entry in kFused (its decoders with and without index checks; pick_fused)
};
void choose_fused(Plan& pl);
void pick_fused(Plan& pl, const Format& f);
Plan plan_of(const Registers& r, const Format& f) {
    Plan pl;
    const uint32_t ia = r.cp[0x30], ib = r.cp[0x40];
    pl.mtx[0] = uint8_t(ia & 63);
    for (int i = 0; i < 4; ++i) pl.mtx[1 + i] = uint8_t((ia >> (6 + 6 * i)) & 63);
    for (int i = 0; i < 4; ++i) pl.mtx[5 + i] = uint8_t((ib >> (6 * i)) & 63);
    pl.mtx_words[0] = pl.mtx_words[1] = 0;
    for (int k = 0; k < 4; ++k) pl.mtx_words[0] |= uint32_t(pl.mtx[k]) << (8 * k), pl.mtx_words[1] |= uint32_t(pl.mtx[4 + k]) << (8 * k);
    pl.mtx_words[2] = pl.mtx[8];
    const auto add = [&](Step st) { pl.steps[pl.count++] = st; };
    if (f.vcd_lo & 1) add({Step::kPosMtx, 0, 0, 0, 0, 0, 0}), pl.has |= kHasPosMatrix;
    for (uint8_t i = 0; i < 8; ++i)
        if (f.vcd_lo & (2u << i)) add({Step::kTexMtx, 0, 0, 0, i, 0, 0}), pl.has |= kHasTexMatrix0 << i;
    const unsigned pos_how = (f.vcd_lo >> 9) & 3;
    if (pos_how == 0) rt::fatal(nullptr, "a vertex format without a position");
    add({Step::kPos, uint8_t(pos_how), uint8_t(f.pos_fmt), uint8_t(f.pos_n), 0, uint8_t(component_size(f.pos_fmt)), f.pos_scale});
    if (const unsigned how = (f.vcd_lo >> 11) & 3) {
        if (how != 1 && f.nbt && f.nbt3) pl.usable = false;
        add({Step::kNormal, uint8_t(how), uint8_t(f.nrm_fmt), uint8_t(f.nbt ? 3 : 1), 0, uint8_t(component_size(f.nrm_fmt)), 0});
        pl.has |= kHasNormal | (f.nbt ? kHasTangent | kHasBinormal : 0);
    }
    for (uint8_t c = 0; c < 2; ++c)
        if (const unsigned how = (f.vcd_lo >> (13 + 2 * c)) & 3) {
            add({Step::kColor, uint8_t(how), uint8_t(f.col_fmt[c]), 0, c, uint8_t(color_size(f.col_fmt[c])), 0});
            pl.has |= kHasColor0 << c;
        }
    for (uint8_t t = 0; t < 8; ++t)
        if (const unsigned how = (f.vcd_hi >> (2 * t)) & 3) {
            add({Step::kUv, uint8_t(how), uint8_t(f.tc_fmt[t]), uint8_t(f.tc_n[t]), t, uint8_t(component_size(f.tc_fmt[t])), f.tc_scale[t]});
            pl.has |= kHasUv0 << t;
        }
    choose_fused(pl);
    return pl;
}

// One vertex by its plan, straight into the frame's layout (Vertex, or
// SmallVertex when the format has no tangents and at most four texture
// coordinates); returns the bytes it took.
template <class V>
size_t decode_vertex(const Registers& r, const Format& f, const Plan& pl, const uint8_t* p, V& v) {
    constexpr bool kFull = std::is_same_v<V, Vertex>;
    const uint8_t* const start = p;
    uint8_t mtx[9];
    std::memcpy(mtx, pl.mtx, 9);
    std::memset(v.uv, 0, sizeof v.uv);
    v.pos[2] = 0;
    uint8_t col[2][4] = {{255, 255, 255, 255}, {255, 255, 255, 255}};
    const auto fetch = [&](unsigned how, unsigned array, uint32_t bytes) -> const uint8_t* {
        if (how == 1) {
            const uint8_t* d = p;
            p += bytes;
            return d;
        }
        uint32_t index;
        if (how == 2) index = *p++;
        else index = be16(p), p += 2;
        const Array& a = f.arrays[array];
        if (a.any && index <= a.last) [[likely]] {
            if (g_dff_use) [[unlikely]] note_array(array, index * a.stride, bytes);
            return a.host + size_t(index) * a.stride;
        }
        return array_data(r, array, index, bytes);  // reports it
    };
    bool normal = false;
    for (unsigned i = 0; i < pl.count; ++i) {
        const Step& st = pl.steps[i];
        switch (st.kind) {
            case Step::kPosMtx: mtx[0] = *p++ & 63; break;
            case Step::kTexMtx: mtx[1 + st.slot] = *p++ & 63; break;
            case Step::kPos: {
                const uint8_t* d = fetch(st.how, 0, st.cs * st.n);
                if (st.fmt == 4) {  // float, the common case
                    for (unsigned k = 0; k < st.n; ++k) v.pos[k] = as_float(be32(d + 4 * k));
                } else {
                    for (unsigned k = 0; k < st.n; ++k) v.pos[k] = component(d + k * st.cs, st.fmt, st.scale, f.dequant);
                }
                break;
            }
            case Step::kNormal: {
                const uint8_t* d = fetch(st.how, 1, st.cs * 3 * st.n);
                float nbt[3][3];
                if (st.fmt == 4) {  // float
                    for (unsigned k = 0; k < st.n; ++k)
                        for (unsigned j = 0; j < 3; ++j) nbt[k][j] = as_float(be32(d + 4 * (3 * k + j)));
                } else {
                    for (unsigned k = 0; k < st.n; ++k)
                        for (unsigned j = 0; j < 3; ++j) nbt[k][j] = normal_component(d + (3 * k + j) * st.cs, st.fmt);
                }
                std::memcpy(v.normal, nbt[0], 12);
                normal = true;
                std::memcpy(g_last_normal, nbt[0], 12);
                if (st.n == 3) {
                    std::memcpy(g_last_tangent, nbt[1], 12), std::memcpy(g_last_binormal, nbt[2], 12);
                    if constexpr (kFull) std::memcpy(v.tangent, nbt[1], 12), std::memcpy(v.binormal, nbt[2], 12);
                }
                break;
            }
            case Step::kColor: read_color(fetch(st.how, 2 + st.slot, st.cs), st.fmt, col[st.slot]); break;
            case Step::kUv: {
                const uint8_t* d = fetch(st.how, 4 + st.slot, st.cs * st.n);
                if constexpr (!kFull) {
                    if (st.slot >= std::extent_v<decltype(V::uv)>) [[unlikely]]
                        rt::fatal(nullptr, "texture coordinate %u in the compact vertex layout", unsigned(st.slot));
                }
                if (st.fmt == 4) {  // float
                    for (unsigned k = 0; k < st.n; ++k) v.uv[st.slot][k] = as_float(be32(d + 4 * k));
                } else {
                    for (unsigned k = 0; k < st.n; ++k) v.uv[st.slot][k] = component(d + k * st.cs, st.fmt, st.scale, f.dequant);
                }
                break;
            }
        }
    }
    if (!normal) std::memcpy(v.normal, g_last_normal, 12);
    if constexpr (kFull)
        if (!(pl.has & kHasTangent)) std::memcpy(v.tangent, g_last_tangent, 12), std::memcpy(v.binormal, g_last_binormal, 12);
    if ((pl.has & kHasColor0) && !(pl.has & kHasColor1)) std::memcpy(col[1], col[0], 4);
    if (!(pl.has & kHasColor0) && (pl.has & kHasColor1)) std::memcpy(col[0], col[1], 4);
    std::memcpy(v.color0, col[0], 4);
    std::memcpy(v.color1, col[1], 4);
    v.matrices[0] = mtx[0] | (uint32_t(mtx[1]) << 8) | (uint32_t(mtx[2]) << 16) | (uint32_t(mtx[3]) << 24);
    v.matrices[1] = mtx[4] | (uint32_t(mtx[5]) << 8) | (uint32_t(mtx[6]) << 16) | (uint32_t(mtx[7]) << 24);
    v.matrices[2] = mtx[8];
    return size_t(p - start);
}

// Each of `count` vertices' element of an attribute (`size` bytes a vertex,
// the attribute at `off`): inline (How 1) or by an 8- or 16-bit index (2, 3)
// into array `a`, given to body(i, element). The way of fetching is a template
// argument so each loop has none of the others' branches.
template <unsigned How, class Body>
void each_at(const Registers& r, const Array& a, unsigned array, uint32_t bytes, const uint8_t* data, unsigned size, unsigned off,
             uint32_t count, Body& body) {
    const bool dff = g_dff_use;
    const uint8_t* const host = a.host;
    const uint32_t stride = a.stride, limit = a.limit;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* p = data + size_t(i) * size + off;
        if constexpr (How == 1) {
            body(i, p);
        } else {
            const uint32_t index = How == 2 ? p[0] : be16(p);
            if (index < limit) [[likely]] {
                if (dff) [[unlikely]] note_array(array, index * stride, bytes);
                body(i, host + size_t(index) * stride);
            } else {
                body(i, array_data(r, array, index, bytes));  // reports it
            }
        }
    }
}
template <class Body>
void each_element(unsigned how, const Registers& r, const Array& a, unsigned array, uint32_t bytes, const uint8_t* data, unsigned size,
                  unsigned off, uint32_t count, Body& body) {
    switch (how) {
        case 1: each_at<1>(r, a, array, bytes, data, size, off, count, body); break;
        case 2: each_at<2>(r, a, array, bytes, data, size, off, count, body); break;
        default: each_at<3>(r, a, array, bytes, data, size, off, count, body); break;
    }
}

// A primitive's vertices by its plan, an attribute at a time across all of
// them (decode_vertex's results, the same bytes): each inner loop has one
// format and one way of fetching, rather than a switch per attribute per
// vertex. Every vertex of a primitive has the same size, so each attribute
// sits at the same offset in each. Returns the bytes the vertices took.
template <class V>
size_t decode_columns(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out) {
    constexpr bool kFull = std::is_same_v<V, Vertex>;
    // Each step's offset in a vertex, and the vertex's size.
    unsigned at[24], size = 0;
    for (unsigned i = 0; i < pl.count; ++i) {
        const Step& st = pl.steps[i];
        at[i] = size;
        if (st.kind == Step::kPosMtx || st.kind == Step::kTexMtx) size += 1;
        else if (st.how == 2) size += 1;
        else if (st.how == 3) size += 2;
        else size += st.kind == Step::kPos ? st.cs * st.n : st.kind == Step::kNormal ? st.cs * 3u * st.n
                     : st.kind == Step::kColor ? st.cs : st.cs * st.n;
    }
    // The defaults for what the format doesn't give.
    uint32_t m0 = 0, m1 = 0;
    for (int k = 0; k < 4; ++k) m0 |= uint32_t(pl.mtx[k]) << (8 * k), m1 |= uint32_t(pl.mtx[4 + k]) << (8 * k);
    for (uint32_t i = 0; i < count; ++i) {
        V& v = out[i];
        std::memset(v.uv, 0, sizeof v.uv);
        v.pos[0] = v.pos[1] = v.pos[2] = 0;  // (every byte of a vertex is written: the frame's vectors don't zero them)
        std::memcpy(v.normal, g_last_normal, 12);
        if constexpr (kFull) std::memcpy(v.tangent, g_last_tangent, 12), std::memcpy(v.binormal, g_last_binormal, 12);
        std::memset(v.color0, 255, 4), std::memset(v.color1, 255, 4);
        v.matrices[0] = m0, v.matrices[1] = m1, v.matrices[2] = pl.mtx[8];
    }
    for (unsigned s = 0; s < pl.count; ++s) {
        const Step& st = pl.steps[s];
        const unsigned off = at[s];
        // Each vertex's element of the step's array, inline or by index, given to `body`.
        const auto each = [&](unsigned array, uint32_t bytes, auto&& body) {
            each_element(st.how, r, f.arrays[array], array, bytes, data, size, off, count, body);
        };
        switch (st.kind) {
            case Step::kPosMtx:
                for (uint32_t i = 0; i < count; ++i)
                    out[i].matrices[0] = (out[i].matrices[0] & ~0xFFu) | (data[size_t(i) * size + off] & 63u);
                break;
            case Step::kTexMtx: {
                const unsigned slot = 1u + st.slot, word = slot / 4, shift = 8 * (slot % 4);
                for (uint32_t i = 0; i < count; ++i)
                    out[i].matrices[word] = (out[i].matrices[word] & ~(0xFFu << shift)) | ((data[size_t(i) * size + off] & 63u) << shift);
                break;
            }
            case Step::kPos: {
                const uint32_t bytes = st.cs * st.n;
                if (st.fmt == 4 && st.n == 3) {
                    each(0, bytes, [&](uint32_t i, const uint8_t* d) {
                        out[i].pos[0] = as_float(be32(d)), out[i].pos[1] = as_float(be32(d + 4)), out[i].pos[2] = as_float(be32(d + 8));
                    });
                } else {
                    each(0, bytes, [&](uint32_t i, const uint8_t* d) {
                        for (unsigned k = 0; k < st.n; ++k) out[i].pos[k] = component(d + k * st.cs, st.fmt, st.scale, f.dequant);
                    });
                }
                break;
            }
            case Step::kNormal: {
                const uint32_t bytes = st.cs * 3u * st.n;
                if (st.n == 1) {
                    if (st.fmt == 4) {
                        each(1, bytes, [&](uint32_t i, const uint8_t* d) {
                            for (unsigned j = 0; j < 3; ++j) out[i].normal[j] = as_float(be32(d + 4 * j));
                        });
                    } else {
                        each(1, bytes, [&](uint32_t i, const uint8_t* d) {
                            for (unsigned j = 0; j < 3; ++j) out[i].normal[j] = normal_component(d + j * st.cs, st.fmt);
                        });
                    }
                } else {  // normal, tangent, binormal
                    each(1, bytes, [&](uint32_t i, const uint8_t* d) {
                        float nbt[3][3];
                        for (unsigned k = 0; k < 3; ++k)
                            for (unsigned j = 0; j < 3; ++j) nbt[k][j] = normal_component(d + (3 * k + j) * st.cs, st.fmt);
                        std::memcpy(out[i].normal, nbt[0], 12);
                        if constexpr (kFull) std::memcpy(out[i].tangent, nbt[1], 12), std::memcpy(out[i].binormal, nbt[2], 12);
                        if (i + 1 == count) std::memcpy(g_last_tangent, nbt[1], 12), std::memcpy(g_last_binormal, nbt[2], 12);
                    });
                }
                std::memcpy(g_last_normal, out[count - 1].normal, 12);
                break;
            }
            case Step::kColor:
                each(2u + st.slot, st.cs, [&](uint32_t i, const uint8_t* d) { read_color(d, st.fmt, st.slot ? out[i].color1 : out[i].color0); });
                break;
            case Step::kUv: {
                if constexpr (!kFull) {
                    if (st.slot >= std::extent_v<decltype(V::uv)>) [[unlikely]]
                        rt::fatal(nullptr, "texture coordinate %u in the compact vertex layout", unsigned(st.slot));
                }
                const uint32_t bytes = st.cs * st.n;
                const unsigned a = 4u + st.slot, slot = st.slot;
                const float scale = st.scale;
                if (st.fmt == 4 && st.n == 2) {
                    each(a, bytes, [&](uint32_t i, const uint8_t* d) {
                        out[i].uv[slot][0] = as_float(be32(d)), out[i].uv[slot][1] = as_float(be32(d + 4));
                    });
                } else if (st.fmt == 3 && st.n == 2) {  // signed 16-bit pairs: the game's models
                    each(a, bytes, [&](uint32_t i, const uint8_t* d) {
                        out[i].uv[slot][0] = float(int16_t(be16(d))) * scale;
                        out[i].uv[slot][1] = float(int16_t(be16(d + 2))) * scale;
                    });
                } else {
                    each(a, bytes, [&](uint32_t i, const uint8_t* d) {
                        for (unsigned k = 0; k < st.n; ++k) out[i].uv[slot][k] = component(d + k * st.cs, st.fmt, scale, f.dequant);
                    });
                }
                break;
            }
        }
    }
    // One colour given: both are it (decode_vertex's rule).
    const bool c0 = pl.has & kHasColor0, c1 = pl.has & kHasColor1;
    if (c0 != c1)
        for (uint32_t i = 0; i < count; ++i)
            c0 ? std::memcpy(out[i].color1, out[i].color0, 4) : std::memcpy(out[i].color0, out[i].color1, 4);
    return size_t(size) * count;
}

// The game's models come in a handful of layouts (a stage's frame: 8,800 primitives of 7.4
// vertices, nine in ten in five layouts). For each, a decoder compiled for the layout: one pass
// a vertex, each attribute at a constant offset, fetched (inline, or by an 8- or 16-bit index)
// and converted with constant formats, and every byte of the vertex written once
// (decode_columns' results, the same bytes). The other layouts take decode_columns.
struct Attr {  // a step of a Plan as a template argument: Step's kind, how, fmt, n and slot
    uint8_t kind, how, fmt, n, slot;
    constexpr bool operator==(const Attr&) const = default;
};
constexpr uint8_t kDirect = 1, kI8 = 2, kI16 = 3;                  // how: inline, or by an 8- or 16-bit index
constexpr uint8_t kS16 = 3, kF32 = 4;  // component formats: signed 16-bit, float
constexpr uint8_t kRGBA8 = 5;                                     // a colour format
constexpr Attr PM{Step::kPosMtx, 0, 0, 0, 0};
constexpr Attr P(uint8_t how, uint8_t fmt, uint8_t n) { return {Step::kPos, how, fmt, n, 0}; }
constexpr Attr N(uint8_t how, uint8_t fmt) { return {Step::kNormal, how, fmt, 1, 0}; }
constexpr Attr C(uint8_t slot, uint8_t how, uint8_t fmt) { return {Step::kColor, how, fmt, 0, slot}; }
constexpr Attr U(uint8_t slot, uint8_t how, uint8_t fmt, uint8_t n) { return {Step::kUv, how, fmt, n, slot}; }
// The element's bytes in its array (or inline).
constexpr unsigned attr_data(Attr a) {
    const unsigned cs = a.fmt <= 1 ? 1 : a.fmt <= 3 ? 2 : 4;
    switch (a.kind) {
        case Step::kPos: return cs * a.n;
        case Step::kNormal: return cs * 3u * a.n;
        case Step::kColor: return a.fmt == 0 || a.fmt == 3 ? 2 : a.fmt == 1 || a.fmt == 4 ? 3 : 4;
        case Step::kUv: return cs * a.n;
        default: return 1;
    }
}
// Its bytes in the vertex.
constexpr unsigned attr_bytes(Attr a) {
    if (a.kind == Step::kPosMtx || a.kind == Step::kTexMtx || a.how == kI8) return 1;
    return a.how == kI16 ? 2 : attr_data(a);
}
template <Attr... A>
constexpr std::array<unsigned, sizeof...(A)> attr_offsets() {
    std::array<unsigned, sizeof...(A)> at{};
    unsigned o = 0, i = 0;
    ((at[i++] = o, o += attr_bytes(A)), ...);
    return at;
}
// kWide: every array the layout reads by index holds as many elements as the index can number (pick_fused),
// so no index needs checking.
template <bool kWide>
struct FusedIn {
    const Registers& r;
    const Format& f;
    // The element an attribute of the vertex at `p` gives (array_data reports one outside memory).
    template <Attr A, unsigned At>
    QILIN_RECORDER_INLINE const uint8_t* element(const uint8_t* p) const {
        if constexpr (A.how == kDirect) {
            return p + At;
        } else {
            constexpr unsigned array = A.kind == Step::kPos ? 0u : A.kind == Step::kNormal ? 1u : A.kind == Step::kColor ? 2u + A.slot : 4u + A.slot;
            const Array& a = f.arrays[array];
            const uint32_t index = A.how == kI8 ? p[At] : be16(p + At);
            if constexpr (kWide) return a.host + size_t(index) * a.stride;
            if (index < a.limit) [[likely]] return a.host + size_t(index) * a.stride;
            return array_data(r, array, index, attr_data(A));
        }
    }
};
// (`in` is unused by a matrix index's step: maybe_unused, as GCC may count a use only in a discarded branch as none.)
template <Attr A, unsigned At, class In, class V>
QILIN_RECORDER_INLINE void fused_step([[maybe_unused]] const In& in, const uint8_t* p, V& v) {
    if constexpr (A.kind == Step::kPosMtx) {
        v.matrices[0] = (v.matrices[0] & ~0xFFu) | (p[At] & 63u);
    } else if constexpr (A.kind == Step::kTexMtx) {
        constexpr unsigned word = (1u + A.slot) / 4, shift = 8 * ((1u + A.slot) % 4);
        v.matrices[word] = (v.matrices[word] & ~(0xFFu << shift)) | ((p[At] & 63u) << shift);
    } else if constexpr (A.kind == Step::kPos) {
        const uint8_t* d = in.template element<A, At>(p);
        constexpr unsigned cs = attr_data(A) / A.n;
        for (unsigned k = 0; k < A.n; ++k) v.pos[k] = component(d + k * cs, A.fmt, in.f.pos_scale, in.f.dequant);
    } else if constexpr (A.kind == Step::kNormal) {
        const uint8_t* d = in.template element<A, At>(p);
        constexpr unsigned cs = attr_data(A) / 3;
        for (unsigned j = 0; j < 3; ++j) v.normal[j] = normal_component(d + j * cs, A.fmt);
    } else if constexpr (A.kind == Step::kColor) {
        const uint8_t* d = in.template element<A, At>(p);
        uint8_t* o;
        if constexpr (A.slot) o = v.color1;
        else o = v.color0;
        if constexpr (A.fmt == kRGBA8) std::memcpy(o, d, 4);
        else read_color(d, A.fmt, o);
    } else {
        static_assert(A.slot < std::extent_v<decltype(V::uv)>, "the layout has more texture coordinates than the vertex");
        const uint8_t* d = in.template element<A, At>(p);
        constexpr unsigned cs = attr_data(A) / A.n;
        const float scale = in.f.tc_scale[A.slot];
        for (unsigned k = 0; k < A.n; ++k) v.uv[A.slot][k] = component(d + k * cs, A.fmt, scale, in.f.dequant);
    }
}
template <class V, bool kWide, Attr... A>
size_t decode_fused(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out) {
    constexpr bool kFull = std::is_same_v<V, Vertex>, kGround = std::is_same_v<V, GroundVertex>, kLit = std::is_same_v<V, LitVertex>;
    constexpr unsigned kSize = (attr_bytes(A) + ...);
    static constexpr auto kAt = attr_offsets<A...>();
    constexpr bool kNormal = ((A.kind == Step::kNormal) || ...);
    constexpr bool kColor0 = ((A.kind == Step::kColor && A.slot == 0) || ...), kColor1 = ((A.kind == Step::kColor && A.slot == 1) || ...);
    constexpr bool kPos2 = ((A.kind == Step::kPos && A.n == 2) || ...);
    uint32_t m0 = 0, m1 = 0;
    for (int k = 0; k < 4; ++k) m0 |= uint32_t(pl.mtx[k]) << (8 * k), m1 |= uint32_t(pl.mtx[4 + k]) << (8 * k);
    const uint32_t m2 = pl.mtx[8];
    const FusedIn<kWide> in{r, f};
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* const p = data + size_t(i) * kSize;
        V& v = out[i];
        if constexpr (kPos2) v.pos[2] = 0;
        if constexpr (kGround || kLit) {  // (the rest is the draw's: Draw::constants)
            if constexpr (kLit && !kNormal) std::memcpy(v.normal, g_last_normal, 12);
            if constexpr (!kColor0) std::memset(v.color0, 255, 4);
        } else {
            if constexpr (!kNormal) std::memcpy(v.normal, g_last_normal, 12);
            if constexpr (kFull) std::memcpy(v.tangent, g_last_tangent, 12), std::memcpy(v.binormal, g_last_binormal, 12);
            if constexpr (!kColor0 && !kColor1) std::memset(v.color0, 255, 4), std::memset(v.color1, 255, 4);
            v.matrices[0] = m0, v.matrices[1] = m1, v.matrices[2] = m2;
        }
        std::memset(v.uv, 0, sizeof v.uv);
        [&]<size_t... I>(std::index_sequence<I...>) { (fused_step<A, kAt[I]>(in, p, v), ...); }(std::make_index_sequence<sizeof...(A)>{});
        if constexpr (!kGround && !kLit) {
            if constexpr (kColor0 && !kColor1) std::memcpy(v.color1, v.color0, 4);  // one colour: both channels are it
            if constexpr (kColor1 && !kColor0) std::memcpy(v.color0, v.color1, 4);
        }
    }
    if constexpr (kNormal) std::memcpy(g_last_normal, out[count - 1].normal, 12);
    return size_t(kSize) * count;
}
struct Fused {
    Attr attrs[8];
    unsigned n;
    decltype(Plan::fused_small) small, small_wide;
    decltype(Plan::fused_tiny) tiny, tiny_wide;
    decltype(Plan::fused_ground) ground, ground_wide;
    decltype(Plan::fused_lit) lit, lit_wide;
    decltype(Plan::fused_full) full, full_wide;
};
template <Attr... A>
constexpr Fused fused() {
    constexpr unsigned kUvs = std::max({0u, (A.kind == Step::kUv ? A.slot + 1u : 0u)...});
    Fused k{{A...}, sizeof...(A), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            &decode_fused<Vertex, false, A...>, &decode_fused<Vertex, true, A...>};
    if constexpr (kUvs <= kSmallUvs) k.small = &decode_fused<SmallVertex, false, A...>, k.small_wide = &decode_fused<SmallVertex, true, A...>;
    if constexpr (kUvs <= kTinyUvs) k.tiny = &decode_fused<TinyVertex, false, A...>, k.tiny_wide = &decode_fused<TinyVertex, true, A...>;
    // GroundVertex's: a position, colour 0 and texture coordinate 0 at most (nothing that differs
    // between vertices beyond those: no normal, no matrix index, no colour 1).
    constexpr bool kGround = ((A.kind == Step::kPos || (A.kind == Step::kColor && A.slot == 0) || (A.kind == Step::kUv && A.slot == 0)) && ...);
    if constexpr (kGround) k.ground = &decode_fused<GroundVertex, false, A...>, k.ground_wide = &decode_fused<GroundVertex, true, A...>;
    // LitVertex's: those with a normal besides (the models': no matrix index, no colour 1).
    constexpr bool kLit = ((A.kind == Step::kPos || A.kind == Step::kNormal || (A.kind == Step::kColor && A.slot == 0) ||
                            (A.kind == Step::kUv && A.slot == 0)) && ...) && ((A.kind == Step::kNormal) || ...);
    if constexpr (kLit) k.lit = &decode_fused<LitVertex, false, A...>, k.lit_wide = &decode_fused<LitVertex, true, A...>;
    return k;
}
// Billy Hatcher's layouts, as counted in a stage's frame and the title's and logged in a run to stage 1
// (the log names any other, once).
constexpr Fused kFused[] = {
    fused<P(kI16, kF32, 3), C(0, kI16, kRGBA8), U(0, kI16, kS16, 2)>(),  // the stage's ground: two thirds of its vertices
    fused<P(kI8, kF32, 3), N(kI8, kF32), C(0, kI8, kRGBA8), U(0, kI8, kS16, 2)>(),  // the title's scenery
    fused<P(kI16, kF32, 3), N(kI16, kF32), C(0, kI16, kRGBA8), U(0, kI16, kS16, 2)>(),
    fused<P(kI16, kF32, 3), N(kI16, kF32), C(0, kI16, kRGBA8), U(0, kI8, kS16, 2)>(),
    fused<P(kI16, kF32, 3), N(kI16, kF32), C(0, kI16, kRGBA8)>(),
    fused<P(kI16, kS16, 3), N(kI16, kS16), U(0, kI16, kS16, 2)>(),  // characters
    fused<P(kI16, kS16, 3), N(kI16, kS16), U(0, kI8, kS16, 2)>(),
    fused<P(kI8, kS16, 3), N(kI8, kS16), U(0, kI16, kS16, 2)>(),
    fused<P(kI8, kS16, 3), N(kI8, kS16), U(0, kI8, kS16, 2)>(),
    fused<P(kI8, kF32, 3), N(kI8, kF32), U(0, kI8, kS16, 2)>(),
    fused<P(kI8, kF32, 3), N(kI8, kF32)>(),
    fused<P(kI8, kF32, 3), C(0, kI8, kRGBA8), U(0, kI8, kS16, 2)>(),
    fused<P(kI8, kF32, 3), N(kI8, kF32), C(0, kI8, kRGBA8), U(0, kI16, kS16, 2)>(),  // (the stage's, as it starts)
    fused<P(kI8, kF32, 3), N(kI8, kF32), C(0, kI8, kRGBA8)>(),
    fused<PM, P(kDirect, kF32, 3), N(kDirect, kF32)>(),
    fused<PM, P(kDirect, kF32, 3)>(),
    fused<P(kI16, kF32, 3), U(0, kI16, kS16, 2)>(),
    fused<P(kI16, kF32, 3), N(kI16, kF32), U(0, kI16, kS16, 2)>(),
    fused<P(kDirect, kF32, 3), U(0, kI8, kF32, 2)>(),  // 2D: sprites and text
    fused<P(kDirect, kF32, 3), U(0, kDirect, kF32, 2)>(),
    fused<P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), U(0, kDirect, kS16, 2)>(),
    fused<P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), U(0, kDirect, kF32, 2)>(),
    fused<P(kDirect, kF32, 3), C(0, kDirect, kRGBA8)>(),
    fused<P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), U(0, kI8, kF32, 2)>(),
    fused<PM, P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), U(0, kI8, kF32, 2)>(),
    fused<P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), C(1, kDirect, kRGBA8), U(0, kDirect, kF32, 2)>(),
    // Seen in a run to stage 1 without one (the log's), fewer.
    fused<P(kI8, kF32, 3), C(0, kI8, kRGBA8)>(),
    fused<P(kI8, kF32, 3), N(kI8, kF32), U(0, kI16, kS16, 2)>(),
    fused<P(kI16, kS16, 3), N(kI16, kS16)>(),
    fused<P(kDirect, kF32, 3), N(kDirect, kF32)>(),
    fused<P(kDirect, kF32, 2), C(0, kDirect, kRGBA8), U(0, kDirect, kF32, 2)>(),
    fused<PM, P(kDirect, kF32, 3), C(0, kDirect, kRGBA8), U(0, kDirect, kF32, 2)>(),
};
// The plan's steps as Attrs (the fields that don't apply to a kind zeroed).
void attrs_of(const Plan& pl, Attr* attrs) {
    for (unsigned i = 0; i < pl.count; ++i) {
        const Step& st = pl.steps[i];
        Attr& a = attrs[i];
        a = {uint8_t(st.kind), st.how, st.fmt, st.n, st.slot};
        if (st.kind == Step::kPosMtx || st.kind == Step::kTexMtx) a.how = a.fmt = a.n = 0;
        if (st.kind == Step::kPosMtx || st.kind == Step::kPos || st.kind == Step::kNormal) a.slot = 0;
        if (st.kind == Step::kColor) a.n = 0;
    }
}
void choose_fused(Plan& pl) {
    if (!pl.usable || pl.count > 8) return;
    Attr attrs[8];
    attrs_of(pl, attrs);
    for (const Fused& k : kFused)
        if (k.n == pl.count && std::equal(attrs, attrs + pl.count, k.attrs)) {
            // (The checked decoders until pick_fused sees the arrays.)
            pl.layout = &k;
            pl.fused_small = k.small, pl.fused_tiny = k.tiny, pl.fused_ground = k.ground, pl.fused_lit = k.lit, pl.fused_full = k.full;
            return;
        }
    // Said once a layout (up to 32): one to add to kFused if it's common.
    static unsigned said = 0;
    static std::vector<std::array<Attr, 8>> seen;
    std::array<Attr, 8> key{};
    std::copy(attrs, attrs + pl.count, key.begin());
    if (said >= 32 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(key), ++said;
    char text[256];
    int n = 0;
    static constexpr const char* kKind[] = {"posmtx", "texmtx", "pos", "normal", "colour", "uv"};
    for (unsigned i = 0; i < pl.count && n < 200; ++i)
        n += std::snprintf(text + n, sizeof text - size_t(n), "%s%s(how %u fmt %u n %u slot %u)", i ? " " : "", kKind[attrs[i].kind], attrs[i].how,
                           attrs[i].fmt, attrs[i].n, attrs[i].slot);
    rt::log("gx: a vertex layout without a decoder of its own (the general one decodes it): %s", text);
}
// The layout's decoders without index checks where every array its indices read is that wide (each
// index then lies in memory: array_data is never needed), else the checked ones. Worked out when the
// arrays are resolved, from the CP registers they are kept for (resolve_arrays).
void pick_fused(Plan& pl, const Format& f) {
    const Fused* k = pl.layout;
    if (!k) return;
    bool wide = true;
    for (unsigned i = 0; i < pl.count; ++i) {
        const Step& st = pl.steps[i];
        if (st.kind == Step::kPosMtx || st.kind == Step::kTexMtx || st.how < 2) continue;
        const unsigned array = st.kind == Step::kPos ? 0u : st.kind == Step::kNormal ? 1u : st.kind == Step::kColor ? 2u + st.slot : 4u + st.slot;
        wide = wide && f.arrays[array].limit > (st.how == 2 ? 255u : 65535u);
    }
    pl.fused_small = wide ? k->small_wide : k->small, pl.fused_tiny = wide ? k->tiny_wide : k->tiny;
    pl.fused_ground = wide ? k->ground_wide : k->ground, pl.fused_lit = wide ? k->lit_wide : k->lit;
    pl.fused_full = wide ? k->full_wide : k->full;
}
// What each vertex of a primitive in a GroundVertex layout has besides (TinyVertex's members): the
// normal last sent and the matrix indices the plan gives (decode_fused's), the same for them all.
// A LitVertex layout's: the matrix indices (each vertex has its normal; zero here, so draws join).
Draw::Constants ground_constants(const Plan& pl) {
    Draw::Constants c;
    std::memcpy(c.normal, g_last_normal, 12);
    std::memcpy(c.matrices, pl.mtx_words, 12);
    return c;
}
Draw::Constants lit_constants(const Plan& pl) {
    Draw::Constants c{};
    std::memcpy(c.matrices, pl.mtx_words, 12);
    return c;
}
template <class V>
size_t decode_best(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out) {
    if constexpr (std::is_same_v<V, GroundVertex>) {  // the only decoder for it (chosen only where there is one, and not while BILLY_DFF captures)
        return pl.fused_ground(r, f, pl, data, count, out);
    } else if constexpr (std::is_same_v<V, LitVertex>) {  // (likewise)
        return pl.fused_lit(r, f, pl, data, count, out);
    } else {
        if (!g_dff_use) [[likely]] {  // (the capture notes the elements read: decode_columns does)
            if constexpr (std::is_same_v<V, SmallVertex>) {
                if (pl.fused_small) return pl.fused_small(r, f, pl, data, count, out);
            } else if constexpr (std::is_same_v<V, TinyVertex>) {
                if (pl.fused_tiny) return pl.fused_tiny(r, f, pl, data, count, out);
            } else {
                if (pl.fused_full) return pl.fused_full(r, f, pl, data, count, out);
            }
        }
        return decode_columns(r, f, pl, data, count, out);
    }
}

// decode_best, and with BILLY_CHECK_DECODE=1 checked against
// decode_vertex vertex by vertex (byte for byte, the last normals too): a
// fatal error at the first difference. For tests and after changing either.
template <class V>
QILIN_RECORDER_OUT_OF_LINE size_t decode_and_check(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out);
// (The check out of line: its vector had every primitive's decode set up for unwinding.)
template <class V>
size_t decode_checked(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out) {
    if (!g_check_decode) [[likely]] return decode_best(r, f, pl, data, count, out);
    return decode_and_check(r, f, pl, data, count, out);
}
template <class V>
size_t decode_and_check(const Registers& r, const Format& f, const Plan& pl, const uint8_t* data, uint32_t count, V* out) {
    float last[3][3];
    std::memcpy(last[0], g_last_normal, 12), std::memcpy(last[1], g_last_tangent, 12), std::memcpy(last[2], g_last_binormal, 12);
    const size_t used = decode_best(r, f, pl, data, count, out);
    float after[3][3];
    std::memcpy(after[0], g_last_normal, 12), std::memcpy(after[1], g_last_tangent, 12), std::memcpy(after[2], g_last_binormal, 12);
    std::memcpy(g_last_normal, last[0], 12), std::memcpy(g_last_tangent, last[1], 12), std::memcpy(g_last_binormal, last[2], 12);
    // (A GroundVertex or a LitVertex against TinyVertex's, with what its draw holds: ground_constants, lit_constants.)
    using Ref = std::conditional_t<std::is_same_v<V, GroundVertex> || std::is_same_v<V, LitVertex>, TinyVertex, V>;
    std::vector<Ref> ref(count);
    size_t ref_used = 0;
    for (uint32_t i = 0; i < count; ++i) ref_used += decode_vertex(r, f, pl, data + ref_used, ref[i]);
    if (ref_used != used) rt::fatal(nullptr, "BILLY_CHECK_DECODE: %llu bytes by columns, %llu by vertex",
                                    static_cast<unsigned long long>(used), static_cast<unsigned long long>(ref_used));
    for (uint32_t i = 0; i < count; ++i) {
        if constexpr (std::is_same_v<V, GroundVertex>) {
            const Draw::Constants c = ground_constants(pl);
            const Ref& t = ref[i];
            const GroundVertex& g = out[i];
            static constexpr float kZero2[2] = {};
            if (std::memcmp(t.pos, g.pos, 12) || std::memcmp(t.color0, g.color0, 4) || std::memcmp(t.uv[0], g.uv[0], 8) ||
                std::memcmp(t.color1, g.color0, 4) || std::memcmp(t.uv[1], kZero2, 8) || std::memcmp(t.normal, c.normal, 12) ||
                std::memcmp(t.matrices, c.matrices, 12))
                rt::fatal(nullptr, "BILLY_CHECK_DECODE: ground vertex %u of %u differs", i, count);
        } else if constexpr (std::is_same_v<V, LitVertex>) {
            const Draw::Constants c = lit_constants(pl);
            const Ref& t = ref[i];
            const LitVertex& g = out[i];
            static constexpr float kZero2[2] = {};
            if (std::memcmp(t.pos, g.pos, 12) || std::memcmp(t.normal, g.normal, 12) || std::memcmp(t.color0, g.color0, 4) ||
                std::memcmp(t.uv[0], g.uv[0], 8) || std::memcmp(t.color1, g.color0, 4) || std::memcmp(t.uv[1], kZero2, 8) ||
                std::memcmp(t.matrices, c.matrices, 12))
                rt::fatal(nullptr, "BILLY_CHECK_DECODE: lit vertex %u of %u differs", i, count);
        } else if (std::memcmp(&ref[i], &out[i], sizeof(V)) != 0) {
            rt::fatal(nullptr, "BILLY_CHECK_DECODE: vertex %u of %u differs", i, count);
        }
    }
    if (std::memcmp(after[0], g_last_normal, 12) || std::memcmp(after[1], g_last_tangent, 12) || std::memcmp(after[2], g_last_binormal, 12))
        rt::fatal(nullptr, "BILLY_CHECK_DECODE: the last normals differ");
    return used;
}
// A primitive's vertices decoded onto the end of `vertices`: where they start. (A function, not a
// lambda: the lambda's captures, stored to the stack and read back as one 16-byte copy, stalled
// every primitive.)
// (The layout's own decoder called straight when nothing checks or captures the vertices: `fused`, the
// plan's for this kind of vertex, or null. Through decode_checked and decode_best, whose frame held the
// general decoder's, it was a call and a frame more for every primitive.)
template <class Vec, class Fn>
QILIN_RECORDER_INLINE uint32_t decode_into(Vec& vertices, const Registers& r, const Format& f, const Plan& pl, const uint8_t*& data,
                                           uint32_t count, Fn fused) {
    const uint32_t first = uint32_t(vertices.size());
    vertices.resize(first + count);
    if (fused && !g_check_decode && !g_dff_use) [[likely]] data += fused(r, f, pl, data, count, vertices.data() + first);
    else data += decode_checked(r, f, pl, data, count, vertices.data() + first);
    return first;
}

// ---- state

// The parts of a State, by what they're made from: a new state copies the one
// before and redoes only the parts whose registers changed since (most draws
// change a matrix or two, not 5 KB of state).
enum : uint32_t {
    kPartPos = 1,       // XF 0x000-0x0FF
    kPartNormal = 2,    // XF 0x400-0x45F
    kPartPost = 4,      // XF 0x500-0x5FF
    kPartLights = 8,    // XF 0x600-0x67F
    kPartXfRegs = 16,   // XF 0x1000 on (and the fog, which reads the viewport)
    kPartBp = 32,       // BP, the TEV colour registers and konstants
    kPartAll = 63,
};
uint32_t g_parts = kPartAll;  // changed since the last state was built
// The load each matrix slot holds (the frame's loads), and the view last given.
uint32_t g_slot_load[kMatrixSlots] = {kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad, kNoLoad};
uint16_t g_view = kNoView;
// An indirect matrix's scale (GXSetIndTexMtx: its exponent plus 17), six bits: two at bits 22-23
// of each of its three registers, the low two in the first.
int ind_mtx_scale(uint32_t A, uint32_t B, uint32_t C) {
    return int(((A >> 22) & 3) | (((B >> 22) & 3) << 2) | (((C >> 22) & 3) << 4));
}
// Each indirect stage set-up the run draws with, logged the first time (up to 16): which TEV stage,
// its indirect stage, format, bias, bump alpha, matrix (static 0-2, or S/T dynamic), the matrix's
// scale as a power of two, wrap, add-previous and the LOD from the unmodified coordinate.
void log_indirect(const Registers& r) {
    static uint64_t seen[16];
    static unsigned n_seen = 0;
    const uint32_t gen = r.bp[0x00];
    if (n_seen >= 16 || ((gen >> 16) & 7) == 0) return;
    const unsigned stages = ((gen >> 10) & 15) + 1;
    for (unsigned st = 0; st < stages && n_seen < 16; ++st) {
        const uint32_t ind = r.bp[0x10 + st] & 0x1FFFFF;
        if (ind == 0) continue;
        const unsigned mid = (ind >> 9) & 15, m = mid & 3;
        const int scale = m ? ind_mtx_scale(r.bp[0x03 + 3 * m], r.bp[0x04 + 3 * m], r.bp[0x05 + 3 * m]) : 17;
        const uint64_t key = uint64_t(ind) | uint64_t(st) << 21 | uint64_t(scale) << 25;
        if (std::find(seen, seen + n_seen, key) != seen + n_seen) continue;
        seen[n_seen++] = key;
        static const char* const kMatrices[16] = {"none", "0", "1", "2", "?", "S0", "S1", "S2", "?", "T0", "T1", "T2", "?", "?", "?", "?"};
        rt::log("gx: indirect: TEV stage %u from indirect stage %u: format %u, bias %u, bump alpha %u, matrix %s, scale 2^%d, "
                "wrap %u/%u, add %u, LOD unmodified %u",
                st, ind & 3, (ind >> 2) & 3, (ind >> 4) & 7, (ind >> 7) & 3, kMatrices[mid], scale - 17, (ind >> 13) & 7,
                (ind >> 16) & 7, (ind >> 20) & 1, (ind >> 19) & 1);
    }
}
void build_lights(const uint32_t* xf, State& s);
void build_xf_regs(const uint32_t* xf, State& s);
void build_bp(const Registers& r, State& s);

void build_state(const Registers& r, State& s, uint32_t parts) {
    if (parts == kPartAll) std::memset(&s, 0, sizeof s);
    const uint32_t* xf = r.xf;
    if (parts & kPartPos)
        for (int i = 0; i < 256; ++i) s.posmtx[i / 4][i % 4] = as_float(xf[i]);
    if (parts & kPartNormal)
        for (int i = 0; i < 32; ++i)
            for (int j = 0; j < 3; ++j) s.nrmmtx[i][j] = as_float(xf[0x400 + 3 * i + j]);
    if (parts & kPartPost)
        for (int i = 0; i < 256; ++i) s.postmtx[i / 4][i % 4] = as_float(xf[0x500 + i]);
    if (parts & kPartLights) build_lights(xf, s);
    if (parts & kPartXfRegs) build_xf_regs(xf, s);
    if (parts & (kPartBp | kPartXfRegs)) build_bp(r, s);
}

// The blocks of a State (States::kBlock bytes each) that rebuilding `parts` may change.
static_assert(offsetof(State, posmtx) == 0 && offsetof(State, nrmmtx) < offsetof(State, postmtx) &&
              offsetof(State, postmtx) < offsetof(State, lights) && offsetof(State, lights) < offsetof(State, projection) &&
              offsetof(State, projection) < offsetof(State, pixel_center) && offsetof(State, xf) < offsetof(State, bp) &&
              offsetof(State, bp) < offsetof(State, texdims) && offsetof(State, fog_range) < sizeof(State),
              "blocks_of takes the parts' members to lie in this order");
constexpr uint32_t blocks_in(size_t from, size_t to) {  // the blocks bytes [from, to) lie in
    uint32_t m = 0;
    for (size_t b = from / States::kBlock; b * States::kBlock < to; ++b) m |= 1u << b;
    return m;
}
constexpr uint32_t blocks_of(uint32_t parts) {
    uint32_t m = 0;
    if (parts & kPartPos) m |= blocks_in(offsetof(State, posmtx), offsetof(State, nrmmtx));
    if (parts & kPartNormal) m |= blocks_in(offsetof(State, nrmmtx), offsetof(State, postmtx));
    if (parts & kPartPost) m |= blocks_in(offsetof(State, postmtx), offsetof(State, lights));
    if (parts & kPartLights) m |= blocks_in(offsetof(State, lights), offsetof(State, projection));
    if (parts & kPartXfRegs) m |= blocks_in(offsetof(State, projection), offsetof(State, bp));
    if (parts & (kPartBp | kPartXfRegs)) m |= blocks_in(offsetof(State, bp), sizeof(State));
    return m;
}
static_assert(blocks_of(kPartAll) == (1u << States::kBlocks) - 1 && blocks_of(kPartPos) == 0xFu && blocks_in(0, 0) == 0);
// The state as last built: each new one is made from it, then kept in the frame's blocks.
State g_built{};
// Within the parts, what was written since the last state: XF words [g_pos_lo, g_pos_hi) of the position
// matrices, the normal matrices' rows [g_normal_lo, g_normal_hi), and BP registers by bit. A state then
// copies those alone (most draws load a matrix or two and change a few colours).
uint32_t g_pos_lo = 0, g_pos_hi = 256;
uint32_t g_normal_lo = 0, g_normal_hi = 32;
uint64_t g_bp_dirty[4] = {~0ull, ~0ull, ~0ull, ~0ull};
// The groups of build_bp_derived's results, by the registers they're made from; g_derived: those whose
// registers changed since the last state was built.
enum : uint32_t { kDerTexdims = 1, kDerTev = 2, kDerInd = 4, kDerFog = 8, kDerZtex = 16, kDerAll = 31 };
uint32_t g_derived = kDerAll;
constexpr uint32_t derived_of(unsigned reg) {
    if ((reg >= 0x88 && reg <= 0x8B) || (reg >= 0xA8 && reg <= 0xAB) || (reg >= 0x30 && reg <= 0x3F)) return kDerTexdims;
    if (reg >= 0xE0 && reg <= 0xE7) return kDerTev;
    if (reg >= 0x06 && reg <= 0x0E) return kDerInd;
    if ((reg >= 0xE8 && reg <= 0xF2) || reg == 0x59) return kDerFog;  // (0x59: the scissor's offset, which the range's centre is measured from)
    return reg == 0xF4 ? uint32_t{kDerZtex} : 0u;
}
void build_bp_derived(const Registers& r, State& s, uint32_t groups = ~0u);
void build_whole(const Registers& r, State& s) {
    build_state(r, s, kPartAll);
    g_pos_lo = 256, g_pos_hi = 0;
    g_normal_lo = 32, g_normal_hi = 0;
    std::fill(std::begin(g_bp_dirty), std::end(g_bp_dirty), 0ull);
    g_derived = 0;
}
// The blocks in which `field` of `s` differs from `before` (a copy of it).
template <class F>
uint32_t blocks_if_changed(const State& s, const F& field, const F& before) {
    const auto* now = reinterpret_cast<const uint8_t*>(&field);
    const auto* was = reinterpret_cast<const uint8_t*>(&before);
    const size_t at = size_t(now - reinterpret_cast<const uint8_t*>(&s));
    uint32_t m = 0;
    for (size_t lo = 0; lo < sizeof(F);) {  // (its part in each block it spans)
        const size_t hi = std::min(sizeof(F), ((at + lo) / States::kBlock + 1) * States::kBlock - at);
        if (std::memcmp(now + lo, was + lo, hi - lo) != 0) m |= 1u << ((at + lo) / States::kBlock);
        lo = hi;
    }
    return m;
}
// build_state(r, s, parts) on the state last built, copying only what was written. Returns the blocks
// that may have changed (to be compared) in `maybe`, and those that certainly did in the result.
uint32_t build_changed(const Registers& r, State& s, uint32_t parts, uint32_t& maybe) {
    maybe = blocks_of(parts & (kPartPost | kPartLights | kPartXfRegs));
    uint32_t known = 0;
    if ((parts & kPartPos) && g_pos_lo < g_pos_hi) {  // (floats by their bits, a block's part at a time)
        constexpr uint32_t kWords = States::kBlock / 4;
        static_assert(offsetof(State, posmtx) == 0);
        for (uint32_t lo = g_pos_lo; lo < g_pos_hi;) {
            const uint32_t hi = std::min(g_pos_hi, (lo / kWords + 1) * kWords);
            if (std::memcmp(&s.posmtx[0][0] + lo, r.xf + lo, (hi - lo) * 4) != 0)
                std::memcpy(&s.posmtx[0][0] + lo, r.xf + lo, (hi - lo) * 4), known |= 1u << (lo / kWords);
            lo = hi;
        }
    }
    if (parts & kPartNormal)
        for (uint32_t i = g_normal_lo; i < g_normal_hi; ++i)
            if (std::memcmp(s.nrmmtx[i], r.xf + 0x400 + 3 * i, 12) != 0)
                std::memcpy(s.nrmmtx[i], r.xf + 0x400 + 3 * i, 12), known |= 1u << (offsetof(State, nrmmtx) / States::kBlock + i / (States::kBlock / 16));
    static_assert(offsetof(State, nrmmtx) % States::kBlock == 0);
    build_state(r, s, parts & (kPartPost | kPartLights));
    if (parts & kPartXfRegs) build_xf_regs(r.xf, s);
    if (parts & kPartBp)
        for (unsigned w = 0; w < 4; ++w)
            for (uint64_t m = g_bp_dirty[w]; m; m &= m - 1) {
                const unsigned reg = 64 * w + unsigned(std::countr_zero(m));
                if (s.bp[reg / 4][reg % 4] == r.bp[reg]) continue;
                s.bp[reg / 4][reg % 4] = r.bp[reg];
                known |= blocks_in(offsetof(State, bp) + 4 * reg, offsetof(State, bp) + 4 * reg + 4);
            }
    if (parts & (kPartBp | kPartXfRegs)) {
        // (The write mask, 0xFE, changes without a BP write's notice: set by its own write, cleared by the next.)
        if (s.bp[0xFE / 4][0xFE % 4] != r.bp[0xFE])
            s.bp[0xFE / 4][0xFE % 4] = r.bp[0xFE], known |= blocks_in(offsetof(State, bp) + 4 * 0xFE, offsetof(State, bp) + 4 * 0xFF);
        // The derived values whose registers changed, each compared with what it was. (Only the groups
        // made again: a stage's frame makes the textures' sizes again for a draw in four, and nothing else.)
        if (const uint32_t g = g_derived) {
            int32_t texdims[8][4], tev[4][4], konst[4][4], ind[6][4], misc[4][4];
            float fog[2][4], range[3][4];
            if (g & kDerTexdims) std::memcpy(texdims, s.texdims, sizeof texdims);
            if (g & kDerTev) std::memcpy(tev, s.tev_regs, sizeof tev), std::memcpy(konst, s.konst, sizeof konst);
            if (g & kDerInd) std::memcpy(ind, s.indmtx, sizeof ind);
            if (g & (kDerFog | kDerZtex)) std::memcpy(misc, s.misc, sizeof misc);
            if (g & kDerFog) std::memcpy(fog, s.fog, sizeof fog), std::memcpy(range, s.fog_range, sizeof range);
            build_bp_derived(r, s, g);
            if (g & kDerTexdims) known |= blocks_if_changed(s, s.texdims, texdims);
            if (g & kDerTev) known |= blocks_if_changed(s, s.tev_regs, tev) | blocks_if_changed(s, s.konst, konst);
            if (g & kDerInd) known |= blocks_if_changed(s, s.indmtx, ind);
            if (g & (kDerFog | kDerZtex)) known |= blocks_if_changed(s, s.misc, misc);
            if (g & kDerFog) known |= blocks_if_changed(s, s.fog, fog) | blocks_if_changed(s, s.fog_range, range);
        }
    }
    g_pos_lo = 256, g_pos_hi = 0;
    g_normal_lo = 32, g_normal_hi = 0;
    std::fill(std::begin(g_bp_dirty), std::end(g_bp_dirty), 0ull);
    g_derived = 0;
    return known;
}

// The eight lights (XF 0x600, 16 words each): word 3 the colour, 4-6 the angle's coefficients, 7-9
// the distance's, 10-12 the position, 13-15 the direction, or for specular the half-angle vector.
void build_lights(const uint32_t* xf, State& s) {
    for (unsigned l = 0; l < 8; ++l) {
        const uint32_t* const words = xf + 0x600 + 16 * l;
        State::Light& to = s.lights[l];
        for (unsigned k = 0; k < 4; ++k) to.color[k] = float(uint8_t(words[3] >> (24 - 8 * k)));  // R highest
        for (unsigned k = 0; k < 3; ++k) {
            to.cosatt[k] = as_float(words[4 + k]);
            to.distatt[k] = as_float(words[7 + k]);
            to.pos[k] = as_float(words[10 + k]);
        }
        // The shader divides by k0 + k1 d + k2 d^2: with all three left at 0 that is 0 at every distance.
        // Such a light doesn't fade, so k0 becomes a number too small to dim anything (one 255th over it
        // is past gx.vert's BRIGHTEST), whose square, for where the three are brought to length one,
        // is still well inside a float's range.
        if (to.distatt[0] == 0 && to.distatt[1] == 0 && to.distatt[2] == 0) to.distatt[0] = 0x1p-40f;
        // The direction at length one; what can't be had so (a zero vector's) is 0 (observed).
        const double x = as_float(words[13]), y = as_float(words[14]), z = as_float(words[15]);
        const double length = std::sqrt(x * x + y * y + z * z);
        const double unit[3] = {x / length, y / length, z / length};
        for (unsigned k = 0; k < 3; ++k) to.dir[k] = std::isfinite(unit[k]) ? float(unit[k]) : 0.0f;
    }
}

void build_xf_regs(const uint32_t* xf, State& s) {
    // Projection.
    float p[6];
    std::memcpy(p, xf + 0x1020, sizeof p);  // (by their bits: words read through a float pointer, a compiler may take them for unset)
    float m[16] = {};
    if (xf[0x1026] == 0) {  // perspective
        m[0] = p[0], m[2] = p[1], m[5] = p[2], m[6] = p[3], m[10] = p[4], m[11] = p[5], m[14] = -1.0f;
    } else {
        m[0] = p[0], m[3] = p[1], m[5] = p[2], m[7] = p[3], m[10] = p[4], m[11] = p[5], m[15] = 1.0f;
    }
    std::memcpy(s.projection, m, sizeof m);
    // What the vertex shader does besides the host's viewport, from GXSetViewport's registers (libogc):
    // half the width and height, and the depth range and its far end in 24 bits.
    const float half_width = as_float(xf[0x101A]), half_height = as_float(xf[0x101B]);
    const float range = as_float(xf[0x101C]), far_depth = as_float(xf[0x101F]);
    // The console samples 7/12 into a pixel and the host 6/12, so the picture moves by 1/12, in clip
    // units. (Observed. libogc and US 7,184,059 have the sample in the pixel's middle.) The sign is the
    // half size's, and tells the shader to mirror; the move itself is the same way for either.
    constexpr float kLate = 1.0f / 12.0f;
    s.pixel_center[0] = kLate / half_width;
    s.pixel_center[1] = kLate / half_height;
    // The depth's scale and offset: none where the host's viewport can hold the range. Elsewhere (and
    // for what isn't a number) that viewport is the whole of the depth, turned round for a negative
    // range, and these place the range in it (observed).
    constexpr float kDeepest = 16777215.0f;
    if (range >= 0.0f && range <= far_depth && far_depth <= kDeepest) {
        s.pixel_center[2] = 1.0f;
        s.pixel_center[3] = 0.0f;
    } else {
        const float end = far_depth / kDeepest;
        s.pixel_center[2] = std::fabs(range) / kDeepest;
        s.pixel_center[3] = range < 0.0f ? end : 1.0f - end;
    }
    for (int c = 0; c < 2; ++c)
        for (int k = 0; k < 4; ++k) {
            s.materials[c][k] = int32_t((xf[0x100A + c] >> (24 - 8 * k)) & 255);
            s.materials[2 + c][k] = int32_t((xf[0x100C + c] >> (24 - 8 * k)) & 255);
        }
    s.xf[0][0] = xf[0x1009] & 3;
    s.xf[0][1] = xf[0x100E];
    s.xf[0][2] = xf[0x100F];
    s.xf[0][3] = xf[0x1010];
    s.xf[1][0] = xf[0x1011];
    s.xf[1][1] = xf[0x1012] & 1;
    s.xf[1][2] = xf[0x103F] & 15;
    for (int i = 0; i < 8; ++i) s.xf[2 + i / 4][i % 4] = xf[0x1040 + i];
    for (int i = 0; i < 8; ++i) s.xf[4 + i / 4][i % 4] = xf[0x1050 + i];
}

void build_bp(const Registers& r, State& s) {
    for (int i = 0; i < 256; ++i) s.bp[i / 4][i % 4] = r.bp[i];
    build_bp_derived(r, s);
}
// What the shaders take from BP registers worked out.
void build_bp_derived(const Registers& r, State& s, uint32_t groups) {
    if (groups & kDerTexdims) {
        for (unsigned m2 = 0; m2 < 8; ++m2) {
            const uint32_t image0 = r.bp[(m2 < 4 ? 0x88 : 0xA8) + m2 % 4];
            s.texdims[m2][0] = int32_t((image0 & 0x3FF) + 1);
            s.texdims[m2][1] = int32_t(((image0 >> 10) & 0x3FF) + 1);
            s.texdims[m2][2] = int32_t((r.bp[0x30 + 2 * m2] & 0xFFFF) + 1);
            s.texdims[m2][3] = int32_t((r.bp[0x31 + 2 * m2] & 0xFFFF) + 1);
        }
    }
    if (groups & kDerTev) std::memcpy(s.tev_regs, g_tev_regs, sizeof g_tev_regs), std::memcpy(s.konst, g_konst, sizeof g_konst);
    log_indirect(r);
    // Indirect matrices: 11-bit signed S0.10 entries; the scale is 2^(scale - 17), scale in six bits.
    if (groups & kDerInd) {
        for (int i = 0; i < 3; ++i) {
            const uint32_t A = r.bp[0x06 + 3 * i], B = r.bp[0x07 + 3 * i], C = r.bp[0x08 + 3 * i];
            const auto s11 = [](uint32_t v) { return int32_t(v << 21) >> 21; };
            const int scale = ind_mtx_scale(A, B, C);
            s.indmtx[2 * i][0] = s11(A), s.indmtx[2 * i][1] = s11(B), s.indmtx[2 * i][2] = s11(C);
            s.indmtx[2 * i + 1][0] = s11(A >> 11), s.indmtx[2 * i + 1][1] = s11(B >> 11), s.indmtx[2 * i + 1][2] = s11(C >> 11);
            s.indmtx[2 * i][3] = 17 - scale;
        }
    }
    // Fog (libogc's GX_SetFog and GX_SetFogRangeAdj, US 6,580,430).
    if (groups & kDerFog) {
        // A and C: a sign, 8 bits of exponent and 11 of mantissa, a single's highest 20 bits.
        const auto top20 = [&](uint32_t reg) { return as_float((r.bp[reg] & 0xFFFFF) << 12); };
        s.fog[0][0] = top20(0xEE);
        s.fog[0][1] = top20(0xF1);
        s.misc[0][0] = int32_t(r.bp[0xEF] & 0xFFFFFF);  // B's magnitude
        s.misc[0][1] = int32_t(r.bp[0xF0] & 31);        // and its shift
        const uint32_t color = r.bp[0xF2];
        for (unsigned i = 0; i < 3; ++i) s.misc[1][i] = int32_t((color >> (16 - 8 * i)) & 255);
        // The range adjustment's centre column, in EFB pixels: the register's less the scissor box's
        // offset, which holds half of what it means. (Each is 342 more, and those cancel.)
        s.fog[0][2] = float(int32_t(r.bp[0xE8] & 0x3FF) - 2 * int32_t(r.bp[0x59] & 0x3FF));
        s.fog[0][3] = 0.0f;
        // Its table: ten factors in 4.8 fixed point (GX_InitFogAdjTable), two to a register, the low half first.
        for (unsigned i = 0; i < 10; ++i)
            s.fog_range[i / 4][i % 4] = float((r.bp[0xE9 + i / 2] >> (12 * (i % 2))) & 0xFFF) / 256.0f;
        if (static bool said = false; !said && ((r.bp[0xE8] >> 10) & 1) && ((r.bp[0xF1] >> 21) & 7)) {
            said = true;
            const auto& t = s.fog_range;
            rt::log("gx: range fog on: centre %g, factors %g %g %g %g %g %g %g %g %g %g", double(s.fog[0][2]), double(t[0][0]), double(t[0][1]),
                    double(t[0][2]), double(t[0][3]), double(t[1][0]), double(t[1][1]), double(t[1][2]), double(t[1][3]), double(t[2][0]), double(t[2][1]));
        }
    }
    // Z texture bias.
    if (groups & kDerZtex) s.misc[2][0] = int32_t(r.bp[0xF4] & 0xFFFFFF);
}

// ---- pipeline state

constexpr uint8_t kSrcFactor[8] = {0, 1, 4, 5, 6, 7, 8, 9};  // GX source factors as Vulkan's
constexpr uint8_t kDstFactor[8] = {0, 1, 2, 3, 6, 7, 8, 9};

PipelineKey pipeline_key(const uint32_t* bp, bool& alpha_target) {
    PipelineKey k;
    const uint32_t blend = bp[0x41], pe = bp[0x43], dst_alpha = bp[0x42];
    alpha_target = (pe & 7) == 1;  // RGBA6_Z24
    const bool color_update = (blend >> 3) & 1;
    const bool alpha_update = ((blend >> 4) & 1) && alpha_target;
    const bool constant_alpha = ((dst_alpha >> 8) & 1) && alpha_update;
    uint8_t src = 1, dst = 0, src_a = 1, dst_a = 0;
    // The subtract bit comes first (it blends whether or not the enable bit is set), then
    // blending, then the logic op.
    if ((blend >> 11) & 1) {  // subtract: dst - src, factors one
        k.blend = 1;
        k.op = k.op_alpha = 2;  // VK_BLEND_OP_REVERSE_SUBTRACT
        src = dst = src_a = dst_a = 1;
        if (constant_alpha) k.op_alpha = 0, src_a = 1, dst_a = 0;
    } else if (blend & 1) {
        k.blend = 1;
        unsigned s = (blend >> 8) & 7, d = (blend >> 5) & 7;
        if (!alpha_target) {  // no destination alpha: it reads as 1
            if (s == 6) s = 1;
            else if (s == 7) s = 0;
            if (d == 6) d = 1;
            else if (d == 7) d = 0;
        }
        src = kSrcFactor[s];
        dst = kDstFactor[d];
        const unsigned sa = s == 2 ? 6 : s == 3 ? 7 : s;  // colour factors become alpha factors
        const unsigned da = d == 2 ? 4 : d == 3 ? 5 : d;
        src_a = kSrcFactor[sa];
        dst_a = kDstFactor[da];
        if (constant_alpha) src_a = 1, dst_a = 0;
    } else if ((blend >> 1) & 1) {
        const unsigned op = (blend >> 12) & 15;
        if (op != 3) k.logic = uint8_t(op + 1);  // anything but copy (the renderer says if it has to approximate)
    }
    k.src = src, k.dst = dst, k.src_alpha = src_a, k.dst_alpha = dst_a;
    k.write_mask = uint8_t((color_update ? 7 : 0) | (alpha_update ? 8 : 0));
    return k;
}

// The alpha test (BP 0xF3: two compares and how they combine) can't fail.
constexpr bool alpha_test_passes(uint32_t test) {
    const uint32_t a = (test >> 16) & 7, b = (test >> 19) & 7;  // 7 always, 0 never
    switch ((test >> 22) & 3) {
        case 0: return a == 7 && b == 7;                         // and
        case 1: return a == 7 || b == 7;                         // or
        case 2: return (a == 7 && b == 0) || (a == 0 && b == 7);  // xor
        default: return (a == 7 && b == 7) || (a == 0 && b == 0);  // xnor
    }
}
static_assert(alpha_test_passes((7u << 16) | (7u << 19)) && alpha_test_passes((1u << 22) | (7u << 16) | (4u << 19)) &&
              !alpha_test_passes((6u << 16) | (7u << 19)) && !alpha_test_passes((1u << 22) | (6u << 16) | (3u << 19)));

// One axis of the scissor and viewport, in EFB pixels: the registers' coordinates less the box offset
// (each holds 342 more than it means, and those cancel).
struct Axis {
    int first = 0, last = 0;         // the scissor's part inside the picture, `last` just outside it
    double corner = 0, length = 0;   // the viewport's lower edge, and how far it reaches from there
};
// `from`, `to`: the scissor's first and last pixels; `centre`, `half`: the viewport's registers.
Axis place_axis(int from, int to, int offset, float centre, float half, int picture) {
    Axis a;
    a.length = 2.0 * std::fabs(double(half));
    const double low = double(centre) - std::fabs(double(half));
    int chosen = offset;
    if (from <= to) {
        // Positions repeat every 1024 pixels (observed), so the box can show in the picture at more
        // than one place, a different offset each. The one drawn is that with most of the viewport in
        // it, then the longest, then the lowest offset: the highest place, so they are tried from there.
        const int size = to - from + 1;
        double most = -1;
        for (int at = (from - offset) & 1023; at + size > 0; at -= 1024) {
            const int first = std::max(at, 0), last = std::min(at + size, picture);
            if (first >= last) continue;
            const double view = low - (from - at);
            const double start = view > first ? view : first, stop = view + a.length < last ? view + a.length : last;
            const double shared = stop > start ? stop - start : 0;
            if (shared < most || (shared == most && last - first <= a.last - a.first)) continue;
            most = shared, a.first = first, a.last = last, chosen = from - at;
        }
    }
    a.corner = low - chosen;
    return a;
}
void viewport_and_scissor(const Registers& r, Draw& d) {
    const uint32_t first = r.bp[0x20], last = r.bp[0x21], box = r.bp[0x59];
    const auto low11 = [](uint32_t v) { return int(v & 0x7FF); };
    const auto xf = [&r](unsigned reg) { return as_float(r.xf[reg]); };
    Axis x = place_axis(low11(first >> 12), low11(last >> 12), 2 * int(box & 0x3FF), xf(0x101D), xf(0x101A), 640);
    Axis y = place_axis(low11(first), low11(last), 2 * int((box >> 10) & 0x3FF), xf(0x101E), xf(0x101B), 528);
    if (x.first == x.last || y.first == y.last) {  // nothing to draw in: the viewport by the offset as it is
        x = place_axis(1, 0, 2 * int(box & 0x3FF), xf(0x101D), xf(0x101A), 640);
        y = place_axis(1, 0, 2 * int((box >> 10) & 0x3FF), xf(0x101E), xf(0x101B), 528);
    }
    const int32_t scissor[4] = {x.first, y.first, x.last - x.first, y.last - y.first};
    std::copy_n(scissor, 4, d.scissor);

    // Depth: the registers in 1/2^24ths. A range Vulkan can't have is the vertex shader's to map
    // (pixel_center), over all of the host's; for a negative one the ends change places (observed).
    const float range = xf(0x101C), far_plane = xf(0x101F);
    constexpr float kFull = 16777215.0f, kUnit = 1.0f / 16777216.0f;
    float at_near = far_plane * kUnit, at_far = (far_plane - range) * kUnit;
    if (!(range >= 0 && range <= far_plane && far_plane <= kFull)) {  // (NaN too)
        at_near = kFull * kUnit, at_far = 0;
        if (range < 0) std::swap(at_near, at_far);
    }
    const float viewport[6] = {float(x.corner), float(y.corner), float(x.length), float(y.length), at_near, at_far};
    std::copy_n(viewport, 6, d.viewport);
}

// ---- textures for a draw

void bind_textures(const Registers& r, Draw& d) {
    for (auto& t : d.textures) t = -1;
    const uint32_t gen = r.bp[0x00];
    const unsigned stages = ((gen >> 10) & 15) + 1, ind_stages = (gen >> 16) & 7;
    bool used[8] = {};
    for (unsigned s = 0; s < stages; ++s) {
        const uint32_t order = r.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
        if ((order >> 6) & 1) used[order & 7] = true;
    }
    for (unsigned i = 0; i < ind_stages; ++i) used[(r.bp[0x27] >> (6 * i)) & 7] = true;
    for (unsigned m = 0; m < 8; ++m) {
        if (!used[m]) continue;
        uint32_t w, h;
        d.textures[m] = texture_for(r.bp, m, *g_frame, w, h);
        const uint32_t mode0 = r.bp[(m < 4 ? 0x80 : 0xA0) + m % 4], mode1 = r.bp[(m < 4 ? 0x84 : 0xA4) + m % 4];
        Sampler& s = d.samplers[m];
        s.wrap_s = uint8_t(mode0 & 3);
        s.wrap_t = uint8_t((mode0 >> 2) & 3);
        s.mag_linear = uint8_t((mode0 >> 4) & 1);
        s.mip = uint8_t((mode0 >> 5) & 3);
        s.min_linear = uint8_t((mode0 >> 7) & 1);
        s.lod_bias = int8_t((mode0 >> 9) & 0xFF);
        s.min_lod = uint8_t(mode1 & 0xFF);
        s.max_lod = uint8_t((mode1 >> 8) & 0xFF);
        s.max_aniso = uint8_t(std::min<uint32_t>((mode0 >> 19) & 3, 2));
        if (s.wrap_s == 3) s.wrap_s = 0;
        if (s.wrap_t == 3) s.wrap_t = 0;
    }
}

// ---- the frame queue

// Never destroyed: the GPU thread (detached) may be waiting in submit() at exit,
// where glibc's pthread_cond_destroy would block (see gpu.cpp).
std::mutex& g_queue_lock = *new std::mutex;
qilin::rt::FineCondition& g_queue_cv = *new qilin::rt::FineCondition;
std::deque<std::unique_ptr<Frame>> g_queue;
bool g_rendering = false, g_alone = false;

}  // namespace

void set_rendering(bool on, bool alone) {
    std::lock_guard l(g_queue_lock);
    g_rendering = on, g_alone = alone;
}

void submit(std::unique_ptr<Frame> frame) {
    std::unique_lock l(g_queue_lock);
    if (!g_rendering) {
        kept_geometry().done(frame->kept_number);
        return;
    }
    // Two frames ahead at most: the CPU waits, as it does on a full FIFO.
    const uint64_t t0 = now_ns();
    const DetHostWait queued;
    g_queue_cv.wait(l, [] { return g_queue.size() < 2 || !g_rendering || g_alone; });
    g_stats.wait_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
    g_queue.push_back(std::move(frame));
    cpu_copies_queued(*g_queue.back());  // (the game's read of them waits from now on: texture.hpp)
    g_queue_cv.notify_all();
}

static std::vector<std::unique_ptr<Frame>> g_spare_frames;  // drawn, to reuse (under g_queue_lock)

void recycle_frame(std::unique_ptr<Frame> frame) {
    if (!frame) return;
    kept_geometry().done(frame->kept_number);
    frame->clear();
    std::lock_guard l(g_queue_lock);
    if (g_spare_frames.size() < 3) g_spare_frames.push_back(std::move(frame));
}

static std::unique_ptr<Frame> spare_frame() {
    std::lock_guard l(g_queue_lock);
    if (g_spare_frames.empty()) return std::make_unique<Frame>();
    auto f = std::move(g_spare_frames.back());
    g_spare_frames.pop_back();
    return f;
}

std::unique_ptr<Frame> next_frame(unsigned timeout_ms) { return next_frame_us(uint64_t{timeout_ms} * 1000); }
std::unique_ptr<Frame> next_frame_us(uint64_t timeout_us, bool (*stop)()) {
    std::unique_lock l(g_queue_lock);
    g_queue_cv.wait_for(l, std::chrono::microseconds(timeout_us), [stop] { return !g_queue.empty() || (stop && stop()); });
    if (g_queue.empty()) return nullptr;
    auto f = std::move(g_queue.front());
    g_queue.pop_front();
    g_queue_cv.notify_all();
    return f;
}

void wake_frame_waiter() {
    { std::lock_guard l(g_queue_lock); }  // (a waiter is either before its look at `stop` or waiting: not between)
    g_queue_cv.notify_all();
}

// A draw's look: what it takes from the BP and XF registers and the texture cache, kept while
// none of them changes (bp_written, xf_changed, state_changed and the cache's epoch make it again).
// Made again, its shape and textures are made again only when what they read may have changed: a
// stage's frame makes its look for nearly every draw (the cull mode, blending or a texture map
// changes between them), and its shape (71 registers) and textures stay as they were for most.
enum : uint8_t { kLookRest = 1, kLookShape = 2, kLookTextures = 4 };
static uint8_t g_look_dirty = kLookShape | kLookTextures;  // (kLookRest: the rest is made each time)
static struct {
    bool valid = false;
    uint64_t epoch = 0;
    // What the shape and textures were made from besides the registers bp_written marks:
    // BP 0x00's stage counts (both), 0xF3 bits 16-23, 0xF5 bits 0-3 and out_shape's word (the shape).
    uint32_t shape_from[4];
    uint32_t stages_from;
    PipelineKey pipeline;  // (topology and small_vertices are the draw's own)
    bool alpha_target;
    uint32_t shape;
    uint8_t cull;  // for triangles
    uint8_t depth_test, depth_write, depth_func, line_width, point_size;
    float viewport[6];
    int32_t scissor[4];
    int32_t textures[8];
    Sampler samplers[8];
} g_look;
static void make_look(const Registers& r) {
    Draw d{};
    bool alpha_target;
    d.pipeline = pipeline_key(r.bp, alpha_target);
    d.pipeline.no_clip = uint8_t(r.xf[0x1005] & 1);  // GXSetClipMode(GX_CLIP_DISABLE)
    const uint32_t stages = r.bp[0x00] & 0x73C00u;  // TEV stages (10-13), indirect stages (16-18)
    const uint32_t shape_from[4] = {stages, (r.bp[0xF3] >> 16) & 0xFFu, r.bp[0xF5] & 0xFu, out_shape(r.bp)};
    if ((g_look_dirty & kLookShape) || !same_words(shape_from, g_look.shape_from)) {
        g_look.shape = shape_id(r.bp);
        std::memcpy(g_look.shape_from, shape_from, sizeof shape_from);
    }
    g_look.alpha_target = alpha_target;
    g_look.line_width = uint8_t(r.bp[0x22] & 255);  // in sixths of a pixel
    g_look.point_size = uint8_t((r.bp[0x22] >> 8) & 255);
    static constexpr uint8_t kCull[4] = {0, 2, 1, 3};  // none, back, front, all as Vulkan's
    g_look.cull = kCull[(r.bp[0x00] >> 14) & 3];
    const uint32_t z = r.bp[0x40];
    d.depth_test = z & 1;
    d.depth_func = uint8_t((z >> 1) & 7);  // GX's and Vulkan's compare ops number alike
    d.depth_write = (z >> 4) & 1;
    // No Z in the YUV formats (4-7). Z24 (3), the format a depth copy is made in, keeps its Z for
    // drawing as RGB8_Z24 does (as Dolphin has it): a draw between setting it and copying is tested.
    if ((r.bp[0x43] & 7) >= 4) d.depth_test = 0, d.depth_write = 0;
    // Z textures change the depth written only when Z is compared after texturing
    // (BP 0x43 bit 6 clear); then the shader writes depth.
    if (((r.bp[0xF5] >> 2) & 3) != 0 && d.depth_test && !((r.bp[0x43] >> 6) & 1)) d.pipeline.depth_out = 1;
    // Z compared before texturing: the depth is written whatever the alpha test
    // then says. Only a test that can fail needs the pipeline that orders it so.
    else if (d.depth_test && d.depth_write && ((r.bp[0x43] >> 6) & 1) && !alpha_test_passes(r.bp[0xF3])) d.pipeline.depth_out = 2;
    // An RGB565_Z16 EFB (the antialiased modes' format) holds sixteen bits of depth: the shader
    // narrows what is compared and written to them (gx.frag's ZTEX_DEPTH variant). Only those draws
    // write their depth from the shader; the common formats keep the GPU's own.
    else if (d.depth_test && (r.bp[0x43] & 7) == 2) d.pipeline.depth_out = 1;
    g_look.depth_test = d.depth_test, g_look.depth_func = d.depth_func, g_look.depth_write = d.depth_write;
    g_look.pipeline = d.pipeline;
    // The viewport and scissor, again only when their nine registers change (a frame has a few).
    static uint32_t from[9] = {};
    static bool have = false;
    const uint32_t now[9] = {r.xf[0x101A], r.xf[0x101B], r.xf[0x101C], r.xf[0x101D], r.xf[0x101E], r.xf[0x101F], r.bp[0x20], r.bp[0x21], r.bp[0x59]};
    if (!have || !same_words(from, now)) {
        viewport_and_scissor(r, d);
        std::memcpy(g_look.viewport, d.viewport, sizeof d.viewport), std::memcpy(g_look.scissor, d.scissor, sizeof d.scissor);
        std::memcpy(from, now, sizeof now), have = true;
    }
    if (const uint64_t epoch = textures_epoch(); (g_look_dirty & kLookTextures) || epoch != g_look.epoch || stages != g_look.stages_from) {
        bind_textures(r, d);
        std::memcpy(g_look.textures, d.textures, sizeof d.textures), std::memcpy(g_look.samplers, d.samplers, sizeof d.samplers);
        g_look.epoch = epoch, g_look.stages_from = stages;
    }
    g_look_dirty = 0;
    g_look.valid = true;
}

void state_changed() { g_dirty = true, g_parts = kPartAll, g_look.valid = false, g_look_dirty = kLookShape | kLookTextures, cp_changed(); }
void matrix_loaded(uint32_t address, const uint32_t* words, uint32_t tag, const float* view, uint32_t id, uint8_t context) {
    Frame& f = *g_frame;
    if (view) {
        // The frame's views, each once: a handful (a camera a player, and whatever 2D is drawn under).
        uint16_t found = kNoView;
        if (g_view != kNoView && std::memcmp(f.views[g_view].m, view, 48) == 0) found = g_view;
        for (size_t i = 0; found == kNoView && i < f.views.size(); ++i)
            if (std::memcmp(f.views[i].m, view, 48) == 0) found = uint16_t(i);
        if (found == kNoView && f.views.size() < 64) {
            found = uint16_t(f.views.size());
            View& v = f.views.emplace_back();
            std::memcpy(v.m, view, 48);
            v.has_projection = false;
        }
        g_view = found;
    }
    if (address % 12 != 0 || address / 12 >= kMatrixSlots) return;  // a texture matrix, or not a whole slot
    Load& l = f.loads.emplace_back();
    l.tag = tag, l.id = id, l.context = context, l.slot = uint16_t(address / 12), l.view = g_view;
    std::memcpy(l.mv, words, 48);
    g_slot_load[l.slot] = uint32_t(f.loads.size() - 1);
    g_dirty = true, g_parts |= kPartPos;  // (the same matrix again is still another load: the state's info changes)
}

void xf_changed(uint32_t address, uint32_t count) {
    const uint32_t end = address + count;
    const auto overlaps = [&](uint32_t lo, uint32_t hi) { return address < hi && end > lo; };
    // A position matrix written in part, across two slots or without a tag is no longer the load
    // its slot had (pictures between frames would move it as that load's object moved); a whole
    // load's matrix_loaded follows this call and names the new one.
    for (unsigned slot = address / 12; slot < kMatrixSlots && slot * 12 < end; ++slot) g_slot_load[slot] = kNoLoad;
    uint32_t parts = 0;
    if (overlaps(0x000, 0x100)) parts |= kPartPos, g_pos_lo = std::min(g_pos_lo, address), g_pos_hi = std::max(g_pos_hi, std::min(end, 0x100u));
    if (overlaps(0x400, 0x460))
        parts |= kPartNormal, g_normal_lo = std::min(g_normal_lo, (std::max(address, 0x400u) - 0x400) / 3),
                              g_normal_hi = std::max(g_normal_hi, (std::min(end, 0x460u) - 0x400 + 2) / 3);
    if (overlaps(0x500, 0x600)) parts |= kPartPost;
    if (overlaps(0x600, 0x680)) parts |= kPartLights;
    if (overlaps(0x1000, 0x1060)) parts |= kPartXfRegs;
    if (parts) g_dirty = true, g_parts |= parts;  // the rest of XF memory isn't in the state
    if (parts & kPartXfRegs) g_look.valid = false;
}

// The frame's last packet is a draw of triangles that the next primitive may
// join (record_primitive_timed): its place in the frame's draws, and what the
// vertices of a primitive joining it must be like.
static struct {
    bool valid = false;
    bool kept = false;  // a kept run's (record_kept_run): only another run joins it
    uint32_t draw = 0, has = 0;
    uint8_t small = 0;  // the vertex layout (kLayout...)
} g_join;
// The vertex format last used and its plan, kept while the CP registers
// they're made from stay as they are (cp_changed): a model's display list is
// hundreds of short strips in one format. Its arrays are resolved again when
// only the arrays' registers change (cp_arrays_changed: each model's meshes).
static struct {
    bool valid = false, arrays = false;  // arrays: resolved for the arrays' registers as they are
    unsigned vat = 0;
    Format fmt;
    Plan plan;
} g_kept;
void cp_changed() { g_kept.valid = false; }
void cp_arrays_changed() { g_kept.arrays = false; }
// Every format and plan made, by the registers they're made from (the vertex descriptor, the
// attribute table's three words, the default matrix indices): a frame moves between a few dozen.
struct Layout {
    uint32_t key[7];
    Format fmt;  // (its arrays unresolved)
    Plan plan;
};
static std::vector<Layout> g_layouts;
static bool g_capture_next = false;
void mark_captured_frame() { g_capture_next = true; }
static uint32_t g_primitive_serial = 0;
void set_primitive_serial(uint32_t n) { g_primitive_serial = n; }
const char* (*g_bp_source)(uint32_t, char*, size_t) = nullptr;
void* g_decoding_cpu = nullptr;
bool g_dff_use = false;
void (*g_dff_use_hook)(uint32_t, uint32_t) = nullptr;
static void record_copy_timed(const Registers& r, uint32_t command);

void record_copy(const Registers& r, uint32_t command) { record_copy_timed(r, command); }

// BILLY_CHECK_DECODE: the state last pushed, built from the one before, is the same as built whole.
// (Not inline: its two states on the stack would have every primitive probe 10 KB of stack.)
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
static void check_state_built(const Registers& r, const States& states, uint32_t parts) {
    State whole, kept;
    build_state(r, whole, kPartAll);
    states.resolve(states.size() - 1, kept);
    std::memcpy(whole.zfreeze, kept.zfreeze, sizeof whole.zfreeze);  // (the primitive's, not the registers')
    if (std::memcmp(&whole, &kept, sizeof whole) != 0)
        rt::fatal(nullptr, "BILLY_CHECK_DECODE: a state built from the one before differs (parts %X)", parts);
}

// Lines and points as quads (Draw::expand): the `count` vertices decoded at `first` give way to four
// for each segment of a line list (type 5) or strip (6), or each point (7), copies of the segment's ends
// (or the point) with their corner and the other end in texture coordinates 6 and 7 (gx.hpp's
// kExpandUv), which gx.vert moves to the corners. Returns the quads made.
static uint32_t expand_lines_and_points(PodBuffer<Vertex>& v, uint32_t first, uint32_t count, unsigned type) {
    thread_local std::vector<Vertex> in;
    in.assign(v.data() + first, v.data() + first + count);
    const uint32_t quads = type == 7 ? count : type == 6 ? (count >= 2 ? count - 1 : 0) : count / 2;
    v.resize(first + size_t(quads) * 4);
    for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t a = type == 7 ? q : type == 6 ? q : 2 * q, b = type == 7 ? q : a + 1;
        for (uint32_t c = 0; c < 4; ++c) {
            const Vertex& self = in[(c & 2) ? b : a];
            const Vertex& other = in[(c & 2) ? a : b];
            Vertex& o = v[first + 4 * q + c];
            o = self;
            o.uv[kExpandUv][0] = other.pos[0], o.uv[kExpandUv][1] = other.pos[1];
            o.uv[kExpandUv + 1][0] = other.pos[2];
            o.uv[kExpandUv + 1][1] = float((other.matrices[0] & 63u) + 64u * c);
        }
    }
    return quads;
}

// ---- GXSetCoPlanar's decals (BP 0x00 bit 19, zfreeze)
//
// While the bit is set the setup unit keeps the plane of depth of the last triangle it set up before
// (the reference: a wall, a floor), and the triangles drawn meanwhile (decals: a shadow, a mark) take
// their depth from that plane, so they never fight with it. The reference is noted for every
// triangle primitive drawn with the bit clear: its last triangle's corners in view space (the
// matrices may change before the decals come). A decal's state carries them in the object space of
// its own position matrix (State::zfreeze), where gx.vert places them as it places the decal's
// vertices: through the same projection, and moving with that matrix in pictures between frames.
static struct {
    bool valid = false;
    float view[3][3];
} g_reference;
// Vertex `i` of a draw's: its position and position matrix row.
static void vertex_at(const Frame& f, const Draw& d, uint32_t i, float pos[3], uint32_t& row) {
    with_vertices(f, d, [&](const auto* v) { std::memcpy(pos, v[i].pos, 12), row = vertex_matrices(d, v[i])[0] & 0x3Fu; });
}
// Position matrix row `row` applied to `p` (XF's rows of four).
static void transform(const Registers& r, uint32_t row, const float p[3], float out[3]) {
    for (uint32_t k = 0; k < 3; ++k) {
        const uint32_t* m = r.xf + 4 * (row + k);
        out[k] = as_float(m[0]) * p[0] + as_float(m[1]) * p[1] + as_float(m[2]) * p[2] + as_float(m[3]);
    }
}
// Draw d's last triangle (its vertices, as drawn) is the reference from now on.
static void note_reference(const Registers& r, const Frame& f, const Draw& d) {
    if (d.index_count < 3) return;
    uint32_t ix[3];
    const uint32_t end = d.first_index + d.index_count;
    for (uint32_t k = 0; k < 3; ++k) ix[k] = d.direct ? end - 3 + k : indices_of(f, d)[end - 3 + k];
    for (uint32_t k = 0; k < 3; ++k) {
        float p[3];
        uint32_t row;
        vertex_at(f, d, ix[k], p, row);
        transform(r, row, p, g_reference.view[k]);
    }
    g_reference.valid = true;
}
// A decal's State::zfreeze: the reference's corners under position matrix row `row` (the inverse of
// its 3x4 matrix applied to them), [0].w its row plus one. Zero (not frozen) without a reference or
// with a matrix that has no inverse.
static void frozen_corners(const Registers& r, uint32_t row, float out[3][4]) {
    std::memset(out, 0, sizeof(float[3][4]));
    if (!g_reference.valid) {
        static bool said = false;
        if (!said) said = true, rt::log("gx: decals drawn with GXSetCoPlanar and no triangle before them: drawn at their own depth");
        return;
    }
    double a[3][4];
    for (uint32_t k = 0; k < 3; ++k)
        for (uint32_t j = 0; j < 4; ++j) a[k][j] = as_float(r.xf[4 * (row + k) + j]);
    const double c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1], c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2], c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    const double det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    if (!(std::fabs(det) > 1e-30)) return;
    const double inv[3][3] = {{c00 / det, (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det, (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det},
                              {c01 / det, (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det, (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det},
                              {c02 / det, (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det, (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det}};
    for (uint32_t k = 0; k < 3; ++k) {
        const double q[3] = {g_reference.view[k][0] - a[0][3], g_reference.view[k][1] - a[1][3], g_reference.view[k][2] - a[2][3]};
        for (uint32_t j = 0; j < 3; ++j) out[k][j] = float(inv[j][0] * q[0] + inv[j][1] * q[1] + inv[j][2] * q[2]);
    }
    out[0][3] = float(row + 1);
}

// A compact layout when nothing needs the rest: no tangents or binormals in the format, and
// none sent before (emboss texgen reads the last ones), and no texture coordinates past the
// second (TinyVertex) or the fourth (SmallVertex: the menus' models).
// Decoding can't change the answer: the last tangents only change in a format that has them.
constexpr uint32_t uvs_beyond(unsigned uvs) { return kHasTangent | kHasBinormal | (((1u << (8 - uvs)) - 1) * (kHasUv0 << uvs)); }
constexpr uint32_t kBig = kHasTangent | kHasBinormal | (((1u << (8 - kSmallUvs)) - 1) * (kHasUv0 << kSmallUvs));
static_assert(kBig == (kHasTangent | kHasBinormal | (kHasUv0 << 4) | (kHasUv0 << 5) | (kHasUv0 << 6) | (kHasUv0 << 7)));
QILIN_RECORDER_INLINE uint8_t layout_for(uint32_t what, bool no_nbt, bool force_full) {
    if (force_full || !no_nbt || (what & kBig)) return kLayoutFull;
    return (what & uvs_beyond(kTinyUvs)) ? kLayoutSmall : kLayoutTiny;
}
static constexpr float kZero3[3] = {};

// A primitive of a format the plans can't decode, by the general reader into the frame's vertices of
// its layout (`small`): where they begin. (Out of line, with its thread_local: the usual path pays for neither.)
QILIN_RECORDER_OUT_OF_LINE static uint32_t read_general(const Registers& r, const Format& fmt, const uint8_t* data, uint32_t count,
                                                        Frame& f, uint32_t& has, uint8_t& small, bool force_full) {
    thread_local std::vector<Vertex> decoded;
    decoded.resize(count);
    for (uint32_t i = 0; i < count; ++i) data += read_vertex(r, fmt, data, decoded[i], has);
    small = layout_for(has, std::memcmp(g_last_tangent, kZero3, 12) == 0 && std::memcmp(g_last_binormal, kZero3, 12) == 0, force_full);
    uint32_t first;
    const auto compact = [&](auto& vertices) {
        first = uint32_t(vertices.size());
        vertices.resize(first + count);
        for (uint32_t i = 0; i < count; ++i) {
            const Vertex& v = decoded[i];
            auto& o = vertices[first + i];
            std::memcpy(o.pos, v.pos, 12);
            std::memcpy(o.normal, v.normal, 12);
            std::memcpy(o.color0, v.color0, 4);
            std::memcpy(o.color1, v.color1, 4);
            std::memcpy(o.uv, v.uv, sizeof o.uv);
            std::memcpy(o.matrices, v.matrices, 12);
        }
    };
    if (small == kLayoutTiny) {
        compact(f.tiny);
    } else if (small == kLayoutSmall) {
        compact(f.small);
    } else {
        first = uint32_t(f.vertices.size());
        f.vertices.append(decoded.data(), count);
    }
    return first;
}

// The indices that draw vertices [base, base + n) of triangle type `kind` as a list (0, 1 quads,
// 2 triangles, 3 a strip, 4 a fan): how many, and written at o.
QILIN_RECORDER_INLINE size_t triangle_indices(unsigned kind, uint32_t n) {
    switch (kind) {
        case 0: case 1: return size_t(n / 4) * 6;
        case 2: return size_t(n / 3) * 3;
        default: return n < 3 ? 0 : size_t(n - 2) * 3;
    }
}
QILIN_RECORDER_INLINE void write_triangles(uint32_t* o, unsigned kind, uint32_t base, uint32_t n) {
    switch (kind) {
        case 0: case 1: {  // quads (and the second quad kind)
            for (uint32_t i = 0; i + 3 < n; i += 4, o += 6) {
                const uint32_t v = base + i;
                o[0] = v, o[1] = v + 1, o[2] = v + 2, o[3] = v, o[4] = v + 2, o[5] = v + 3;
            }
            break;
        }
        case 2: {  // triangles
            for (uint32_t i = 0; i < n / 3 * 3; ++i) o[i] = base + i;
            break;
        }
        case 3: {  // strip: every other triangle's base two vertices swapped, so all wind alike
            if (n < 3) break;
            uint32_t i = 0;
            for (; i + 3 < n; i += 2, o += 6) {  // (two at a time: an even triangle, then an odd one)
                const uint32_t v = base + i;
                o[0] = v, o[1] = v + 1, o[2] = v + 2, o[3] = v + 2, o[4] = v + 1, o[5] = v + 3;
            }
            if (i + 2 < n) o[0] = base + i, o[1] = base + i + 1, o[2] = base + i + 2;
            break;
        }
        default: {  // fan
            for (uint32_t i = 1; i + 1 < n; ++i, o += 3) o[0] = base, o[1] = base + i, o[2] = base + i + 1;
            break;
        }
    }
}
// The same, added to the frame's.
static void add_triangles(PodBuffer<uint32_t>& ix, unsigned kind, uint32_t base, uint32_t n) {
    write_triangles(ix.grow(triangle_indices(kind, n)), kind, base, n);
}

QILIN_RECORDER_INLINE static void new_draw(const Registers& r, Frame& f, unsigned type, uint32_t first, uint32_t count, uint32_t has,
                                                uint8_t small, uint8_t expand, uint32_t quads, bool frozen, const float (*zf)[4],
                                                bool zf_changed, const float* constant_normal, const Plan& plan);
constexpr unsigned kRunDraw = 8;  // new_draw's `type` for a kept run: `first` and `count` are its indices in the kept geometry

// Whether the vertices have a position (the vertex descriptor): nothing can be drawn without one.
static bool has_position(const Registers& r) { return ((r.cp[0x50] >> 9) & 3) != 0; }

// g_kept is vertex format `vat`'s, its arrays resolved.
QILIN_RECORDER_INLINE static void use_format(const Registers& r, unsigned vat) {
    if (!g_kept.valid || g_kept.vat != vat) {
        const uint32_t key[7] = {r.cp[0x50], r.cp[0x60], r.cp[0x70 + vat], r.cp[0x80 + vat], r.cp[0x90 + vat], r.cp[0x30], r.cp[0x40]};
        const auto it = std::find_if(g_layouts.begin(), g_layouts.end(), [&](const Layout& l) { return same_words(l.key, key); });
        if (it != g_layouts.end()) {
            g_kept.fmt = it->fmt, g_kept.plan = it->plan;
        } else {
            static size_t next = 0;  // (64 kept at most, the oldest made again first: a search is a few compares)
            Layout& l = g_layouts.size() < 64 ? g_layouts.emplace_back() : g_layouts[next++ % 64];
            std::memcpy(l.key, key, sizeof key);
            l.fmt = g_kept.fmt = format_of(r, vat);
            l.plan = g_kept.plan = plan_of(r, g_kept.fmt);
        }
        g_kept.vat = vat, g_kept.valid = true, g_kept.arrays = false;
    }
    if (!g_kept.arrays) resolve_arrays(r, g_kept.fmt), pick_fused(g_kept.plan, g_kept.fmt), g_kept.arrays = true;
}
// (All 12 bytes zero: -0 isn't zero here.)
QILIN_RECORDER_INLINE static bool zero_bytes(const float* v) {
    uint32_t w[3];
    std::memcpy(w, v, 12);
    return (w[0] | w[1] | w[2]) == 0;
}

// (Kept out of line: forced into record_primitive, recording the captured stage measured slower.)
QILIN_RECORDER_OUT_OF_LINE static void record_primitive_timed(const Registers& r, uint8_t opcode, const uint8_t* data, uint32_t count) {
    if (count == 0) return;
    if (!has_position(r)) [[unlikely]] {  // (the decoder passes over its bytes)
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) rt::log("gx: %u vertices without a position (VCD %08X): not drawn", count, r.cp[0x50]);
        return;
    }
    Frame& f = *g_frame;
    const unsigned type = (opcode >> 3) & 7;
    use_format(r, opcode & 7);
    const Format& fmt = g_kept.fmt;
    uint32_t has = 0;
    const Plan& plan = g_kept.plan;
    if (g_dff_use) [[unlikely]]
        std::fill(std::begin(g_use_lo), std::end(g_use_lo), ~0u), std::fill(std::begin(g_use_hi), std::end(g_use_hi), 0u);
    const bool force_full = g_force_full || type >= 5;  // (lines and points: the full layout has room for their quads' corners)
    const bool no_last_nbt = zero_bytes(g_last_tangent) && zero_bytes(g_last_binormal);
    uint8_t small;
    uint32_t first;
    // kLayoutGround's and kLayoutLit's constants (ground_constants, lit_constants) where they are: the
    // normal last sent (no vertex of a GroundVertex layout sends one) or none, and the plan's matrix
    // indices. (Not a Draw::Constants made for each primitive: read back as wider words than were
    // stored, it stalled every one.)
    const float* constant_normal = kZero3;
    const auto same_constants = [&](const Draw::Constants& c) {  // (as Constants' ==)
        for (int i = 0; i < 3; ++i)
            if (!(c.normal[i] == constant_normal[i]) || c.matrices[i] != plan.mtx_words[i]) return false;
        return true;
    };
    if (plan.usable) {  // straight into the frame's vertices
        has = plan.has;
        small = layout_for(has, no_last_nbt, force_full);
        // (Not while BILLY_DFF captures: decode_columns notes the memory read, and has no GroundVertex.)
        if (small == kLayoutTiny && plan.fused_ground && !g_dff_use) small = kLayoutGround, constant_normal = g_last_normal;
        else if (small == kLayoutTiny && plan.fused_lit && !g_dff_use) small = kLayoutLit;
        if (small == kLayoutGround) first = decode_into(f.ground, r, fmt, plan, data, count, plan.fused_ground);
        else if (small == kLayoutLit) first = decode_into(f.lit, r, fmt, plan, data, count, plan.fused_lit);
        else if (small == kLayoutTiny) first = decode_into(f.tiny, r, fmt, plan, data, count, plan.fused_tiny);
        else if (small == kLayoutSmall) first = decode_into(f.small, r, fmt, plan, data, count, plan.fused_small);
        else first = decode_into(f.vertices, r, fmt, plan, data, count, plan.fused_full);
    } else {  // the general reader (rare formats), then the layout
        first = read_general(r, fmt, data, count, f, has, small, force_full);
    }
    if (g_dff_use) [[unlikely]]
        for (unsigned a = 0; a < 16; ++a)
            if (g_use_lo[a] < g_use_hi[a]) dff_use_memory(r.cp[0xA0 + a] + g_use_lo[a], g_use_hi[a] - g_use_lo[a]);
    // Lines and points as quads, unless the format sends texture coordinates 6 or 7 (where the quads'
    // corners go): those are drawn as Vulkan's lines and points, one pixel wide where the GPU has no
    // wide lines or large points.
    uint8_t expand = 0;
    uint32_t quads = 0;
    if (type >= 5 && small == kLayoutFull && !(has & kExpandHas)) {
        expand = type == 7 ? kExpandPoints : kExpandLines;
        quads = expand_lines_and_points(f.vertices, first, count, type);
    }
    // GXSetCoPlanar: a decal's state carries the reference triangle (State::zfreeze); a change of it
    // is a new state, which no primitive before joins.
    const bool frozen = type <= 4 && ((r.bp[0x00] >> 19) & 1);
    float zf[3][4] = {};
    if (frozen) {
        float p[3];
        uint32_t row;
        Draw probe{};  // (the matrix rows a GroundVertex or LitVertex draw gives its vertices)
        probe.pipeline.small_vertices = small;
        std::memcpy(probe.constants.matrices, plan.mtx_words, sizeof probe.constants.matrices);
        vertex_at(f, probe, first, p, row);  // (the decal's first vertex: its position matrix)
        frozen_corners(r, row, zf);
    }
    const bool zf_changed = std::memcmp(zf, g_built.zfreeze, sizeof zf) != 0;
    if (zf_changed) g_dirty = true;
    auto& ix = f.indices;
    // A primitive drawn with exactly the state of the draw before it joins that
    // draw: no register the state reads was written in between (g_dirty), no
    // copy came between, and its vertices are of the same kind. Mario Kart's
    // models are strips of five vertices on average, 5,000 primitives a course,
    // and a draw each cost more to record and to draw than their triangles.
    // The joined draw is an indexed triangle list, in the primitives' order.
    // (Not while BILLY_DFF captures, which numbers draws by primitive;
    // BILLY_JOIN=0 gives every primitive its own draw.)
    if (g_join_on && type <= 4 && !g_dirty && g_join.valid && !g_join.kept && g_join.has == has && g_join.small == small && !g_dff_use &&
        !f.packets.empty() && f.packets.back().kind == Packet::kDraw && f.packets.back().index == g_join.draw &&
        ((small != kLayoutGround && small != kLayoutLit) || same_constants(f.draws[g_join.draw].constants))) {
        // (The indices written inline, the room made once.)
        Draw& d = f.draws[g_join.draw];
        const size_t added = triangle_indices(type, count);
        if (d.direct) [[unlikely]] {  // the first to join it: its own vertices as indices
            const uint32_t v0 = d.first_index, n = d.index_count;
            const unsigned kind = d.direct == 2 ? 3 : 2;
            const size_t own = triangle_indices(kind, n);
            d.first_index = uint32_t(ix.size());
            uint32_t* o = ix.grow(own + added);
            write_triangles(o, kind, v0, n);
            write_triangles(o + own, type, first, count);
            d.direct = 0;
        } else {
            write_triangles(ix.grow(added), type, first, count);
        }
        d.index_count = uint32_t(ix.size()) - d.first_index;
        if (type <= 4 && !frozen) note_reference(r, f, d);
        return;
    }
    new_draw(r, f, type, first, count, has, small, expand, quads, frozen, zf, zf_changed, constant_normal, plan);
}

// (Timed by the decoder, a batch of commands at a time: two clock readings a
// primitive cost as much as a five-vertex strip.)
void record_primitive(const Registers& r, uint8_t opcode, const uint8_t* data, uint32_t count) {
    record_primitive_timed(r, opcode, data, count);
}
void record_primitive(const Registers& r, uint8_t opcode, const uint8_t* data, uint32_t count, uint32_t serial) {
    g_primitive_serial = serial;
    record_primitive_timed(r, opcode, data, count);
}

// ---- runs of primitives kept decoded
//
// Nearly every vertex the game draws is in a display list made when a model was loaded (a stage's frame:
// 64,400 of 65,400), the same ones each frame. A run (the primitives of one vertex format that follow
// each other in a list) is decoded once, with the triangles its primitives make, and kept with the bytes
// it was made from: the commands, and what they name of the vertex arrays. Drawn again, those bytes are
// checked against memory (a few percent of the decoding they save), and the draw names the vertices where
// they lie, in the geometry kept for all frames (kept_geometry.hpp): nothing is decoded, copied into the
// frame or uploaded again. A run is kept from its second time on; one whose bytes changed is decoded as
// before and waits longer each time to be kept again. The draws' pictures are the same either way.
// BILLY_KEEP_LISTS=0 keeps none. (Mario Kart: Double Dash QilinRecomp's, by way of Wii Party's.)
//
// What a run's vertices hold must hang on nothing but its key and those bytes, whatever came before it:
// - A vertex without a normal takes the last one sent. A GroundVertex doesn't hold it (the draw does:
//   Draw::constants, read as it is drawn), so the stage's ground, two thirds of its vertices, is kept as
//   it is; in the two larger layouts it is part of the key. The matrix indices likewise.
// - One without tangents takes the last ones sent, in the full layout only: none of that is kept (nor
//   anything while such are left over, when every draw is of that layout).
namespace {
const bool g_keep_runs = [] { const char* e = std::getenv("BILLY_KEEP_LISTS"); return !(e && *e == '0') && !g_force_full; }();
constexpr uint32_t kFewestKept = 12;             // vertices; fewer are decoded sooner than looked up
constexpr size_t kMostRunBytes = 32u << 20;      // the bytes runs were made from, in all; past it no more are kept until some go
constexpr size_t kMostRuns = 16384;
constexpr uint64_t kRunFrames = 600;             // kept this long unused
constexpr uint64_t kFullFrames = 120;            // with no room left, asked for again after as many
struct KeptRun {
    // What it was decoded under: its place in memory, the format, base and stride of each array it
    // reads, and the matrix indices and the normal its vertices take where they have none.
    std::array<uint32_t, 36> key{};
    uint32_t keys = 0;
    uint8_t layout = 0;        // kLayout...: its vertices'
    bool kept = false, never = false;
    uint8_t failed = 0;        // times its bytes had changed
    uint64_t retry = 0;        // the frame from which it may be kept (again)
    uint64_t used = 0;         // the last frame it was asked for in
    std::vector<uint8_t> commands, elements;  // the bytes it was made from
    struct Span {
        const uint8_t* at;
        uint32_t bytes;
        uint64_t mark;         // the write watch's (texture.hpp), while `watched`
    } spans[12] = {};          // the arrays' elements, in memory, in `elements`' order
    bool watched = false;
    uint8_t false_alarms = 0;  // times a page of them was written and they weren't: watched again later each time
    uint64_t watch_from = 0;   // (the frame)
    uint64_t writes_seen = 0;  // guest_writes_seen when they were last known unwritten
    unsigned span_count = 0;
    uint32_t first_vertex = 0, vertices = 0;  // where they lie in the kept geometry
    uint32_t first_index = 0, indices = 0;
    float last_normal[3] = {};  // (of a format with normals)
    uint32_t primitives = 0, last_count = 0;
    uint8_t last_op = 0;
};
std::unordered_map<uint64_t, KeptRun>& g_runs = *new std::unordered_map<uint64_t, KeptRun>;  // by the key's hash
uint64_t g_run_frame = 1;
size_t g_run_bytes = 0;

void drop_run(KeptRun& k) {
    g_run_bytes -= k.commands.size() + k.elements.size();
    kept_geometry().release(KeptGeometry::row_of(k.layout), k.first_vertex, k.vertices, g_run_frame);
    kept_geometry().release(KeptGeometry::kIndices, k.first_index, k.indices, g_run_frame);
    k.kept = k.watched = false, k.span_count = 0;
    k.commands = {}, k.elements = {};
}
// The frame before was handed over, and the next one begins.
void runs_next_frame() {
    ++g_run_frame;
    kept_geometry().begin_frame(*g_frame, g_run_frame);
    if (g_run_frame % 128) return;
    for (auto it = g_runs.begin(); it != g_runs.end();) {
        if (it->second.used + kRunFrames >= g_run_frame) {
            ++it;
            continue;
        }
        if (it->second.kept) drop_run(it->second);
        it = g_runs.erase(it);
    }
}
// Whether the run's bytes are still those it was made from. The commands are compared (they are read
// from the copy made as the list was called). The arrays' elements needn't be read while the watch over
// guest memory has seen no write to their pages.
bool run_unchanged(KeptRun& k, const uint8_t* p, size_t left) {
    if (k.commands.size() > left || !same_bytes(p, k.commands.data(), k.commands.size())) return false;
    const uint64_t seen = guest_writes_seen();  // (before the pages are asked for)
    if (k.watched) {
        if (seen == k.writes_seen) return true;
        bool written = false;
        for (unsigned i = 0; i < k.span_count && !written; ++i) written = guest_written_since(k.spans[i].at, k.spans[i].bytes, k.spans[i].mark);
        if (!written) {
            k.writes_seen = seen;
            return true;
        }
        k.watched = false;
        k.false_alarms = uint8_t(std::min(k.false_alarms + 1, 10));
        k.watch_from = g_run_frame + (uint64_t{1} << k.false_alarms);
    }
    const bool watch = g_run_frame >= k.watch_from && texture_watch_on();
    if (watch)  // (before they are compared: a write from now on is seen)
        for (unsigned i = 0; i < k.span_count; ++i) k.spans[i].mark = watch_guest(k.spans[i].at, k.spans[i].bytes);
    const uint8_t* e = k.elements.data();
    for (unsigned i = 0; i < k.span_count; e += k.spans[i++].bytes)
        if (!same_bytes(k.spans[i].at, e, k.spans[i].bytes)) return false;
    k.watched = watch, k.writes_seen = seen;
    return true;
}
// body with a null pointer of the compact layout's vertex.
template <class Body>
auto of_layout(uint8_t layout, Body&& body) {
    switch (layout) {
        case kLayoutGround: return body(static_cast<GroundVertex*>(nullptr));
        case kLayoutLit: return body(static_cast<LitVertex*>(nullptr));
        case kLayoutTiny: return body(static_cast<TinyVertex*>(nullptr));
        default: return body(static_cast<SmallVertex*>(nullptr));
    }
}
// Decode the run at p (its format is g_kept's) and keep it, in vertices of k.layout. False: it stays as
// it was (never: it isn't worth it).
bool keep_run(const Registers& r, KeptRun& k, const uint8_t* p, size_t left) {
    const Format& fmt = g_kept.fmt;
    const Plan& plan = g_kept.plan;
    // Its primitives.
    struct Primitive {
        uint32_t at, first, count;
        uint8_t type;
    };
    std::vector<Primitive> primitives;
    unsigned stride = 0;
    for (unsigned s = 0; s < plan.count; ++s) {
        const Step& st = plan.steps[s];
        const bool matrix = st.kind == Step::kPosMtx || st.kind == Step::kTexMtx;
        const unsigned direct = st.kind == Step::kNormal ? 3u * st.n * st.cs : st.kind == Step::kColor ? st.cs : unsigned{st.n} * st.cs;
        stride += matrix ? 1u : st.how == 1 ? direct : st.how - 1u;
    }
    size_t used = 0, triangles = 0;
    uint32_t vertices = 0;
    const unsigned vat = p[0] & 7;
    while (left - used >= 3) {
        const uint8_t op = p[used];
        if (op < 0x80 || op > 0xA7 || (op & 7u) != vat) break;
        const uint32_t count = be16(p + used + 1);
        if (left - used < 3 + size_t{count} * stride || vertices + count > (1u << 20)) break;
        const uint8_t type = (op >> 3) & 7;
        if (count) primitives.push_back({uint32_t(used + 3), vertices, count, type});
        vertices += count, triangles += triangle_indices(type, count);
        used += 3 + size_t{count} * stride;
        k.last_op = op, k.last_count = count;
    }
    if (vertices < kFewestKept || triangles == 0) {
        k.never = true;
        return false;
    }
    // No room: not asked for again (the run counted through, for nothing) before there may be some. Where the
    // geometry only grows between two frames, that is the next one.
    if (g_run_bytes > kMostRunBytes) {
        k.retry = g_run_frame + kFullFrames;
        return false;
    }
    KeptGeometry& kept = kept_geometry();
    const KeptGeometry::Row row = KeptGeometry::row_of(k.layout);
    const auto no_room = [&] { k.retry = g_run_frame + (kept.take_full() ? kFullFrames : 1); };
    const uint32_t first_vertex = kept.place(row, vertices);
    if (first_vertex == KeptGeometry::kNone) {
        no_room();
        return false;
    }
    const uint32_t first_index = kept.place(KeptGeometry::kIndices, uint32_t(triangles));
    if (first_index == KeptGeometry::kNone) {
        kept.release(row, first_vertex, vertices, 0);
        no_room();
        return false;
    }
    // Once by the general decoder to see which elements it reads (as a capture does), then those copied,
    // then by the layout's own: what is kept is made from what the copy holds if memory still holds it at
    // the end.
    std::fill(std::begin(g_use_lo), std::end(g_use_lo), ~0u), std::fill(std::begin(g_use_hi), std::end(g_use_hi), 0u);
    float before[3];
    std::memcpy(before, g_last_normal, 12);
    static PodBuffer<SmallVertex>& read = *new PodBuffer<SmallVertex>;
    g_dff_use = true;
    for (const Primitive& x : primitives) read.resize(x.count), decode_columns(r, fmt, plan, p + x.at, x.count, read.data());
    g_dff_use = false;
    std::memcpy(g_last_normal, before, 12);
    k.commands.assign(p, p + used);
    k.elements.clear(), k.span_count = 0;
    for (unsigned a = 0; a < 12; ++a) {
        if (g_use_lo[a] >= g_use_hi[a]) continue;
        const uint8_t* at = fmt.arrays[a].host + g_use_lo[a];
        const uint32_t bytes = g_use_hi[a] - g_use_lo[a];
        k.spans[k.span_count++] = {at, bytes, 0};
        k.elements.insert(k.elements.end(), at, at + bytes);
    }
    of_layout(k.layout, [&]<class V>(V*) {
        static PodBuffer<V>& decoded = *new PodBuffer<V>;
        decoded.resize(vertices);
        for (const Primitive& x : primitives) decode_best(r, fmt, plan, p + x.at, x.count, decoded.data() + x.first);
        kept.write(row, first_vertex, decoded.data(), vertices);
    });
    std::memcpy(k.last_normal, g_last_normal, 12);
    std::memcpy(g_last_normal, before, 12);
    static PodBuffer<uint32_t>& indices = *new PodBuffer<uint32_t>;
    indices.resize(triangles);
    uint32_t* o = indices.data();
    for (const Primitive& x : primitives) write_triangles(o, x.type, first_vertex + x.first, x.count), o += triangle_indices(x.type, x.count);
    kept.write(KeptGeometry::kIndices, first_index, indices.data(), uint32_t(triangles));
    k.primitives = 0;
    for (size_t at = 0; at < used; at += 3 + size_t{be16(p + at + 1)} * stride) ++k.primitives;
    k.first_vertex = first_vertex, k.vertices = vertices, k.first_index = first_index, k.indices = uint32_t(triangles);
    g_run_bytes += k.commands.size() + k.elements.size();
    k.kept = true;
    const bool same = run_unchanged(k, p, left);
    if (!same) drop_run(k);  // (written meanwhile)
    return same;
}
// BILLY_CHECK_DECODE: a kept run's vertices are what decoding it now gives.
QILIN_RECORDER_OUT_OF_LINE void check_run(const Registers& r, const KeptRun& k, const uint8_t* p) {
    float before[3];
    std::memcpy(before, g_last_normal, 12);
    of_layout(k.layout, [&]<class V>(V*) {
        const V* const have = reinterpret_cast<const V*>(kept_geometry().at(KeptGeometry::row_of(k.layout), k.first_vertex));
        std::vector<V> now;
        size_t used = 0, first = 0;
        while (used < k.commands.size()) {
            const uint32_t count = be16(p + used + 1);
            now.resize(count);
            used += 3;
            if (count) used += decode_checked(r, g_kept.fmt, g_kept.plan, p + used, count, now.data());
            if (first + count > k.vertices || (count && std::memcmp(now.data(), have + first, count * sizeof(V)) != 0))
                rt::fatal(nullptr, "BILLY_CHECK_DECODE: a kept run of %u primitives differs from its display list", k.primitives);
            first += count;
        }
    });
    if ((g_kept.plan.has & kHasNormal) && std::memcmp(k.last_normal, g_last_normal, 12) != 0)
        rt::fatal(nullptr, "BILLY_CHECK_DECODE: a kept run's last normal differs");
    std::memcpy(g_last_normal, before, 12);
}
}  // namespace

bool record_kept_run(const Registers& r, const uint8_t* p, size_t left, uint32_t address, uint32_t serial, RunDrawn& drawn) {
    // (Nor a decal of GXSetCoPlanar's: each primitive's depth is worked out from the triangle before it. Nor
    // what an orthographic projection draws: hud.cpp places a flat draw by its primitives, joined as they were.)
    if (!g_keep_runs || g_dff_use || ((p[0] >> 3) & 7) > 4 || !has_position(r) || ((r.bp[0x00] >> 19) & 1) || r.xf[0x1026] != 0) return false;
    const unsigned vat = p[0] & 7;
    use_format(r, vat);
    const Format& fmt = g_kept.fmt;
    const Plan& plan = g_kept.plan;
    if (!plan.usable || (plan.has & kBig) || !zero_bytes(g_last_tangent) || !zero_bytes(g_last_binormal)) return false;
    // (Nor what is drawn flat through a screen-space matrix, which hud.cpp places the same way.)
    if (const uint32_t row = r.cp[0x30] & 63; row % 3 == 0 && row / 3 < kMatrixSlots && g_slot_load[row / 3] != kNoLoad)
        if (hud::in_screen_space(g_frame->loads[g_slot_load[row / 3]].tag)) return false;
    uint8_t layout = layout_for(plan.has, true, false);  // (record_primitive_timed's choice)
    if (layout == kLayoutTiny) layout = plan.fused_ground ? kLayoutGround : plan.fused_lit ? kLayoutLit : kLayoutTiny;
    std::array<uint32_t, 36> key{};
    uint32_t keys = 0;
    for (const uint32_t w : {address, uint32_t(vat), fmt.vcd_lo, fmt.vcd_hi, fmt.a, fmt.b, fmt.c}) key[keys++] = w;
    for (unsigned a = 0; a < 12; ++a)
        if (fmt.arrays[a].any) key[keys++] = r.cp[0xA0 + a], key[keys++] = r.cp[0xB0 + a];
    if (layout == kLayoutTiny || layout == kLayoutSmall) {  // (these hold what the other two leave to the draw)
        for (const uint32_t w : plan.mtx_words) key[keys++] = w;
        if (!(plan.has & kHasNormal))
            for (const float n : g_last_normal) key[keys++] = std::bit_cast<uint32_t>(n);
    }
    uint64_t hash = keys;
    for (uint32_t i = 0; i < keys; ++i) hash = (hash ^ key[i]) * 0x9E3779B97F4A7C15ull, hash ^= hash >> 29;
    const auto found = g_runs.find(hash);
    if (found == g_runs.end()) {  // its first time: only remembered
        if (g_runs.size() >= kMostRuns) return false;
        KeptRun& k = g_runs[hash];
        k.key = key, k.keys = keys, k.layout = layout, k.used = g_run_frame;
        return false;
    }
    KeptRun& k = found->second;
    if (k.keys != keys || std::memcmp(k.key.data(), key.data(), keys * sizeof key[0]) != 0) return false;  // (another's hash)
    k.used = g_run_frame;
    if (k.never) return false;
    if (!k.kept) {
        if (g_run_frame < k.retry || !keep_run(r, k, p, left)) return false;
    } else if (!run_unchanged(k, p, left)) {
        drop_run(k);
        k.failed = uint8_t(std::min(k.failed + 1, 9));
        k.retry = g_run_frame + (uint64_t{1} << k.failed);
        return false;
    }
    if (g_check_decode) [[unlikely]] check_run(r, k, p);

    g_primitive_serial = serial;
    static constexpr float kNotFrozen[3][4] = {};
    const bool zf_changed = std::memcmp(kNotFrozen, g_built.zfreeze, sizeof kNotFrozen) != 0;  // (a decal before it)
    if (zf_changed) g_dirty = true;
    Frame& f = *g_frame;
    const float* const normal = layout == kLayoutGround ? g_last_normal : kZero3;
    // Runs drawn one after another under one state join as single primitives do (record_primitive_timed),
    // where their indices lie one after another: as they do when they were kept in the order they are drawn in.
    Draw* const last = g_join_on && !g_dirty && g_join.valid && g_join.kept && g_join.has == plan.has && g_join.small == layout && !f.packets.empty() &&
                               f.packets.back().kind == Packet::kDraw && f.packets.back().index == g_join.draw
                           ? &f.draws[g_join.draw]
                           : nullptr;
    const auto same_constants = [&](const Draw::Constants& c) {
        for (int i = 0; i < 3; ++i)
            if (!(c.normal[i] == normal[i]) || c.matrices[i] != plan.mtx_words[i]) return false;
        return true;
    };
    if (last && last->first_index + last->index_count == k.first_index && ((layout != kLayoutGround && layout != kLayoutLit) || same_constants(last->constants))) {
        last->index_count += k.indices;
        note_reference(r, f, *last);
    } else {
        new_draw(r, f, kRunDraw, k.first_index, k.indices, plan.has, layout, 0, 0, false, kNotFrozen, zf_changed, normal, plan);
    }
    if (plan.has & kHasNormal) std::memcpy(g_last_normal, k.last_normal, 12);
    drawn = {k.commands.size(), k.primitives, k.vertices, k.last_count, k.last_op};
    return true;
}

// A primitive that begins a draw of its own (the state built again first where it changed). (Inlined:
// out of line, as a function of its own, recording the captured stage measured slower.)
QILIN_RECORDER_INLINE static void new_draw(const Registers& r, Frame& f, unsigned type, uint32_t first, uint32_t count, uint32_t has, uint8_t small,
                     uint8_t expand, uint32_t quads, bool frozen, const float (*zf)[4], bool zf_changed, const float* constant_normal,
                     const Plan& plan) {
    auto& ix = f.indices;
    if (g_dirty) {
        // From the frame's last state where there is one, redoing what changed.
        // (Into the state last built, then into the frame: only the blocks that differ are copied.)
        const uint32_t parts = f.states.empty() ? uint32_t(kPartAll) : g_parts;
        if (parts == kPartAll) build_whole(r, g_built), std::memcpy(g_built.zfreeze, zf, sizeof g_built.zfreeze), f.states.push(g_built);
        else {
            uint32_t maybe;
            uint32_t known = build_changed(r, g_built, parts, maybe);
            if (zf_changed) std::memcpy(g_built.zfreeze, zf, sizeof g_built.zfreeze), known |= block_mask(offsetof(State, zfreeze), sizeof g_built.zfreeze);
            f.states.push(g_built, maybe & ~known, known);
        }
        if (g_check_decode && parts != kPartAll) [[unlikely]] check_state_built(r, f.states, parts);
        g_state = uint32_t(f.states.size() - 1);
        g_dirty = false, g_parts = 0;
        // Its info: the slots' loads and the view; the view's projection, if this is the first perspective one under it.
        StateInfo& info = f.state_info.emplace_back();
        std::memcpy(info.load, g_slot_load, sizeof info.load);
        info.view = g_view;
        // (The one that reaches farthest, if several are used under it: the scene's own, not a
        // close-up's; far = p5 / p4.)
        if (g_view != kNoView && r.xf[0x1026] == 0) {
            View& v = f.views[g_view];
            const float p4 = as_float(r.xf[0x1024]), p5 = as_float(r.xf[0x1025]);
            const float far_z = p4 != 0 ? std::fabs(p5 / p4) : 0.0f;
            const float had = v.has_projection && v.projection[4] != 0 ? std::fabs(v.projection[5] / v.projection[4]) : -1.0f;
            if (far_z > had) {
                std::memcpy(v.projection, r.xf + 0x1020, 24);
                v.has_projection = true;
            }
        }
    }
    Draw d{};
    d.state = g_state;
    d.has = has;
    d.first_index = uint32_t(f.indices.size());
    switch (type) {
        case 0: case 1: add_triangles(ix, type, first, count); break;  // quads
        // Lists and strips draw the vertices as they are, in order: no indices.
        // Vulkan's strips wind alternate triangles as GX's do (each odd
        // triangle's vertices are a rotation of GX's), and the shaders have no
        // flat inputs, so the provoking vertex doesn't matter.
        case 2: d.direct = 1, d.first_index = first, d.index_count = count / 3 * 3; break;    // triangles
        case 3: d.direct = 2, d.first_index = first, d.index_count = count >= 3 ? count : 0; break;  // strip
        case 4: add_triangles(ix, type, first, count); break;  // fan
        case 5: case 6: case 7:
            if (expand) {  // two triangles a quad: corners 0, 1, 2 and 2, 1, 3
                uint32_t* o = ix.grow(size_t(quads) * 6);
                for (uint32_t q = 0; q < quads; ++q, o += 6) {
                    const uint32_t v = first + 4 * q;
                    o[0] = v, o[1] = v + 1, o[2] = v + 2, o[3] = v + 2, o[4] = v + 1, o[5] = v + 3;
                }
            } else if (type == 5) {
                d.direct = 1, d.first_index = first, d.index_count = count / 2 * 2;  // lines
            } else if (type == 6) {
                d.direct = 2, d.first_index = first, d.index_count = count >= 2 ? count : 0;  // line strip
            } else {
                d.direct = 1, d.first_index = first, d.index_count = count;  // points
            }
            break;
        case kRunDraw: d.kept = 1, d.first_index = first, d.index_count = count; break;
    }
    if (!d.direct && !d.kept) d.index_count = uint32_t(ix.size()) - d.first_index;
    if (d.index_count == 0) {  // nothing to draw; but the state may be new (g_dirty, above), so nothing joins the draw before it
        g_join.valid = false;
        return;
    }
    // What the BP and XF registers and the texture cache give the draw: made again only when one of
    // them may have changed since (between most draws only matrices are loaded).
    if (!g_look.valid || g_look.epoch != textures_epoch()) make_look(r);
    d.pipeline = g_look.pipeline;
    d.pipeline.small_vertices = small;
    if (small == kLayoutGround || small == kLayoutLit)
        std::memcpy(d.constants.normal, constant_normal, 12), std::memcpy(d.constants.matrices, plan.mtx_words, 12);
    d.pipeline.topology = type <= 4 || expand || d.kept ? 0 : type <= 6 ? 1 : 2;
    d.expand = expand;
    d.shape = g_look.shape;
    f.alpha_target = g_look.alpha_target;
    d.line_width = g_look.line_width, d.point_size = g_look.point_size;
    d.cull = type <= 4 || d.kept ? g_look.cull : 0;  // (GX culls triangles only: not lines or points, nor their quads)
    d.depth_test = g_look.depth_test, d.depth_func = g_look.depth_func, d.depth_write = g_look.depth_write;
    std::memcpy(d.viewport, g_look.viewport, sizeof d.viewport), std::memcpy(d.scissor, g_look.scissor, sizeof d.scissor);
    std::memcpy(d.textures, g_look.textures, sizeof d.textures), std::memcpy(d.samplers, g_look.samplers, sizeof d.samplers);
    d.primitive = g_primitive_serial;
    if (const uint32_t row = r.cp[0x30] & 63; row % 3 == 0 && row / 3 < kMatrixSlots && g_slot_load[row / 3] != kNoLoad)
        d.tag = f.loads[g_slot_load[row / 3]].tag, d.context = f.loads[g_slot_load[row / 3]].context;
    f.packets.push_back({Packet::kDraw, uint32_t(f.draws.size())});
    g_join = {type <= 4 || d.kept, d.kept != 0, uint32_t(f.draws.size()), has, small};
    f.draws.push_back(d);
    if ((type <= 4 || d.kept) && !frozen) note_reference(r, f, f.draws.back());
}

static void draw_done();
static uint32_t g_bp_now[256] = {};  // the BP registers as written since the last copy to the frame buffer (draw_done foretells from them)
// The BP registers a draw's look reads (make_look), and the parts of it each may change: the stage
// and texture orders and indirect stages (0x00, 0x10-0x2F), depth, blending and the pixel format
// (0x40-0x43), the scissor's offset (0x59), the texture maps (0x80-0xBF), the combiners (0xC0-0xDF),
// the fog's range and kind (0xE8, 0xF1: the shape's), the alpha test (0xF3), the Z texture, konstant
// and swap selects (0xF5-0xFD). The shape's registers shape_of reads part of (0x00, 0xF3, 0xF5) and
// out_shape's (0x41-0x43, 0xE8, 0xF1) are compared by make_look instead; so are 0x00's stage counts
// for the textures (bind_textures).
static constexpr std::array<uint8_t, 256> kLookParts = [] {
    std::array<uint8_t, 256> m{};
    const auto set = [&](unsigned lo, unsigned hi, uint8_t parts) {
        for (unsigned r = lo; r <= hi; ++r) m[r] |= kLookRest | parts;
    };
    set(0x00, 0x00, 0), set(0x10, 0x1F, kLookShape), set(0x20, 0x24, 0), set(0x25, 0x26, kLookShape), set(0x27, 0x2F, kLookShape | kLookTextures),
        set(0x40, 0x43, 0), set(0x59, 0x59, 0), set(0x80, 0xBF, kLookTextures), set(0xC0, 0xDF, kLookShape), set(0xE8, 0xE8, 0), set(0xF1, 0xF1, 0),
        set(0xF3, 0xF3, 0), set(0xF5, 0xF5, 0), set(0xF6, 0xFD, kLookShape);
    return m;
}();
void bp_written(uint32_t reg, uint32_t value, bool changed) {
    g_bp_now[reg & 0xFF] = value;
    if (reg == 0x45) draw_done();  // (the early frame end, if asked for)
    if (reg == 0x66) textures_invalidated(), g_join.valid = false;  // (a texture may be new under the same registers)
    if (!changed) return;  // the state is what it was (commands are acted on by gpu.cpp either way)
    g_parts |= kPartBp;
    g_bp_dirty[(reg & 0xFF) / 64] |= 1ull << (reg % 64);
    if (const uint8_t parts = kLookParts[reg & 0xFF]) g_look.valid = false, g_look_dirty |= parts;
    g_derived |= derived_of(reg & 0xFF);
    if (reg >= 0xE0 && reg <= 0xE7) {  // TEV colour registers and konstants: 11-bit signed, the type bit says which
        const unsigned i = (reg - 0xE0) / 2;
        const bool konst = (value >> 23) & 1;
        int32_t(&dst)[4] = konst ? g_konst[i] : g_tev_regs[i];
        const auto s11 = [](uint32_t v) { return int32_t(v << 21) >> 21; };
        if (((reg - 0xE0) & 1) == 0) dst[0] = s11(value), dst[3] = s11(value >> 12);  // red, alpha
        else dst[2] = s11(value), dst[1] = s11(value >> 12);                       // blue, green
    }
    g_dirty = true;
}

// The TEV colour registers and konstants as the BP writes that would set them
// (register, then value with its type bit): one BP address holds either, so a
// snapshot of BP memory keeps only the one written last. A frame capture
// starts with these (gpu.cpp), the snapshot's own kind last.
void tev_register_writes(const Registers& r, uint32_t out[16]) {
    unsigned n = 0;
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned half = 0; half < 2; ++half) {
            const uint32_t reg = 0xE0 + 2 * i + half;
            const bool snapshot_konst = (r.bp[reg] >> 23) & 1;
            for (int pass = 0; pass < 2; ++pass) {
                const bool konst = pass == 0 ? !snapshot_konst : snapshot_konst;
                const int32_t* v = konst ? g_konst[i] : g_tev_regs[i];
                const uint32_t lo = uint32_t(half == 0 ? v[0] : v[2]) & 0x7FFu, hi = uint32_t(half == 0 ? v[3] : v[1]) & 0x7FFu;
                out[n++] = (reg << 24) | (konst ? 0x800000u : 0u) | (hi << 12) | lo;
            }
        }
}

// RGB8 (0) and RGBA6 (1) are two readings of one pixel's 24 bits, and the renderer turns
// its picture from one into the other. RGB565 (2, with 16-bit depth, the antialiased
// modes' format) lays a pixel out differently again, in a way with no source to check
// against: the picture is left as it is there, and said once. Z24 (3, set for a copy of the
// depth) and the YUV formats (4-7) leave the picture held as it was: it is turned when the EFB
// next takes RGB8 or RGBA6, if that reads it the other way (a game in RGB8 that copies depth and
// then draws in RGBA6; one in RGBA6 that copies depth and goes back is left alone, as before).
void record_pixel_format(uint32_t from, uint32_t to) {
    uint32_t& held = g_held_format;
    if (held == 0xFFu) held = from == 1 ? 1u : 0u;
    if ((from == 2 || to == 2) && from <= 2 && to <= 2) {
        static bool said = false;
        if (!said) rt::log("gx: the EFB's pixel format changes to or from RGB565 (%u to %u): what was drawn before is kept as it was (the console would reinterpret its bits)", from, to);
        said = true;
    }
    if (to > 1) return;
    if (from != 2 && held != to) {
        std::vector<Packet>& packets = g_frame->packets;
        // RGB8 read as RGBA6 and back with nothing in between is what it was: neither is made. (Punch-Out's
        // frames start so, for one. Not the other way round: true colour keeps more than RGBA6's bits.)
        // Nor with a depth the CPU reads in between, which is told by its place among the packets.
        const bool unread = g_frame->z_at != int32_t(packets.size());
        if (to == 0 && unread && !packets.empty() && packets.back().kind == Packet::kConvert && packets.back().index == 0) packets.pop_back();
        else packets.push_back({Packet::kConvert, held == 0 ? 0u : 1u});
    }
    held = to;
}

void record_tlut_load(const Registers& r, uint32_t command) {
    const uint32_t source = bp_address(r.bp[0x64]);
    const uint32_t tmem = (command & 0x3FF) << 9, bytes = ((command >> 10) & 0x7FF) * 32;
    load_tlut(source, tmem, bytes);
    g_join.valid = false;  // the same registers, another palette
}
void record_tmem_preload(const Registers& r, uint32_t command) {
    // BP 0x60 the source, 0x61 and 0x62 the even and odd banks' places (in 32-byte lines), the
    // command the lines (bits 0-14) and how they are laid (15-16: 3, RGBA8's halves split).
    preload_tmem(bp_address(r.bp[0x60]), (r.bp[0x61] & 0x7FFFu) << 5, (r.bp[0x62] & 0x7FFFu) << 5, command & 0x7FFFu, (command >> 15) & 3u);
    g_join.valid = false;  // (the same registers may name what is now in TMEM)
}



// ---- BILLY_SURVEY=<file>: where a frame's 3D drawing falls across the picture, and where its
// cameras are. For checking that what the game culls on the CPU follows a widened picture: with
// the cameras widened, the middle 1 / widening of the width is what a 4:3 picture showed, and
// things culled against that would leave the bands beside it thin. Every 600 frames: of the
// perspective draws' vertices (one in four) on screen, how many fall in each eighth of the half
// width from the middle out; and of the draws, how many lie wholly within each eighth's outer
// edge (by their outermost vertex) and wholly beyond each eighth's inner edge (by their
// innermost). And every 20th frame, each view's eye and the direction it looks.
namespace {
struct Survey {
    FILE* out = nullptr;
    uint64_t frames = 0, vertices[8] = {}, within[8] = {}, beyond[8] = {}, draws = 0;
};
Survey* const g_survey = [] () -> Survey* {
    // (As BILLY_INTERP_LOG: a path, so one outside the ANSI code page opens on Windows; and said if it can't.)
    const auto path = qilin::rt::environment_path("BILLY_SURVEY");
    if (path.empty()) return nullptr;
    FILE* f = qilin::rt::open_file(path, "w");
    if (!f) {
        qilin::rt::log("BILLY_SURVEY: can't write %s: no survey", qilin::utf8_path(path).c_str());
        return nullptr;
    }
    auto* s = new Survey;
    s->out = f;
    return s;
}();

void survey(const Frame& f, uint64_t frame_number) {
    Survey& s = *g_survey;
    for (const Draw& d : f.draws) {
        const State st = f.states[d.state];  // (a copy: the frame keeps them as blocks)
        if (st.projection[3][2] != -1.0f || d.pipeline.topology != 0 || d.expand) continue;
        float lo = 2.0f, hi = -1.0f;
        const auto vertex = [&](uint32_t i) {
            const float* p;
            uint32_t row;
            with_vertices(f, d, [&](const auto* v) { p = v[i].pos, row = vertex_matrices(d, v[i])[0] & 0xFFu; });
            if (row > 61) return;
            float v[3];
            for (int k = 0; k < 3; ++k) v[k] = st.posmtx[row + k][0] * p[0] + st.posmtx[row + k][1] * p[1] + st.posmtx[row + k][2] * p[2] + st.posmtx[row + k][3];
            const float w = -v[2];
            if (!(w > 0)) return;
            const float x = std::fabs((st.projection[0][0] * v[0] + st.projection[0][2] * v[2]) / w);
            const float y = std::fabs((st.projection[1][1] * v[1] + st.projection[1][2] * v[2]) / w);
            lo = std::min(lo, x), hi = std::max(hi, x);
            if (x < 1.0f && y < 1.0f) ++s.vertices[unsigned(x * 8.0f)];
        };
        if (d.direct) {
            for (uint32_t i = 0; i < d.index_count; i += 4) vertex(d.first_index + i);
        } else {
            for (uint32_t i = 0; i < d.index_count; i += 4) vertex(indices_of(f, d)[d.first_index + i]);
        }
        if (hi < 0) continue;
        ++s.draws;
        for (unsigned b = 0; b < 8; ++b) {
            if (hi < float(b + 1) / 8.0f) ++s.within[b];
            if (lo >= float(b) / 8.0f && lo < 1.0f) ++s.beyond[b];
        }
    }
    if (frame_number % 20 == 0)
        for (size_t v = 0; v < f.views.size(); ++v) {
            const float* m = f.views[v].m;
            const float eye[3] = {-(m[0] * m[3] + m[4] * m[7] + m[8] * m[11]), -(m[1] * m[3] + m[5] * m[7] + m[9] * m[11]),
                                  -(m[2] * m[3] + m[6] * m[7] + m[10] * m[11])};
            std::fprintf(s.out, "view %llu %u of %u: eye %.0f %.0f %.0f looks %.2f %.2f %.2f\n", static_cast<unsigned long long>(frame_number),
                         unsigned(v), unsigned(f.views.size()), double(eye[0]), double(eye[1]), double(eye[2]), double(-m[8]), double(-m[9]), double(-m[10]));
        }
    if (++s.frames < 600) return;
    std::fprintf(s.out, "survey to frame %llu: %llu draws;", static_cast<unsigned long long>(frame_number), static_cast<unsigned long long>(s.draws));
    const auto row = [&](const char* name, const uint64_t* h) {
        std::fprintf(s.out, " %s", name);
        for (unsigned i = 0; i < 8; ++i) std::fprintf(s.out, " %llu", static_cast<unsigned long long>(h[i]));
        std::fprintf(s.out, ";");
    };
    row("vertices by eighth", s.vertices), row("draws wholly within", s.within), row("draws wholly beyond", s.beyond);
    std::fprintf(s.out, "\n");
    std::fflush(s.out);
    FILE* keep = s.out;
    s = Survey{};
    s.out = keep;
}
}  // namespace

// ---- the frame's end: at its copy to the frame buffer, or early (request_frame_end)
static void end_frame(Frame& f) {
    if (f.z_at < 0 && !f.confirming && z_peeks_wanted()) {  // (no draw sync: before the copy that ends it)
        const bool copy_last = !f.packets.empty() && f.packets.back().kind == Packet::kCopy && f.copies[f.packets.back().index].to_xfb;
        f.z_at = int32_t(f.packets.size()) - (copy_last ? 1 : 0);
        f.z16 = (g_bp_now[0x43] & 7) == 2;
    }
    f.captured = g_capture_next;
    g_capture_next = false;
    f.serial = g_stats.frames.load(std::memory_order_relaxed) + 1;
    if (g_survey) [[unlikely]] survey(f, g_stats.frames.load(std::memory_order_relaxed));
    textures_end_frame(f);
    hud::place(f);  // (a widened picture: the flat parts back in proportion)
    g_stats.frames.fetch_add(1, std::memory_order_relaxed);
    static uint64_t passes = 0;  // (BILLY_LATENCY numbers the passes' frames: a confirming copy isn't one)
    const bool counted = !f.confirming;
    submit(std::move(g_frame));
    if (counted) latency::frame_handed(++passes);
    g_frame = spare_frame();
    runs_next_frame();
    g_held_format = 0xFFu;
    g_dirty = true;
    g_join.valid = false;
    std::fill(std::begin(g_slot_load), std::end(g_slot_load), kNoLoad);  // loads don't outlive their frame
    g_view = kNoView;
}

// The early frame end (docs/enhancements.md, "Latency"; Billy Hatcher has no use for it:
// recorder.hpp): Mario Kart's pass draws, ends its
// drawing in JFWDisplay::endRender (a draw done, BP 0x45), calculates, waits for the
// retrace and only then copies the picture to the frame buffer, in the next pass's
// beginRender. The frame is ended at that draw done instead, with the copy the next pass
// will make foretold: the last one's, to the frame buffer after it in the game's rotation.
// - Kept (set_copy_kept: the game's own frame rate): the foretold copy doesn't clear the
//   EFB, and the real one, when it comes, ends a frame of its own (Frame::confirming), so
//   the picture shown is always the real copy's; the main loop waits for it at the
//   retrace. A wrong foretelling then costs nothing: the confirming copy is the right one.
//   (The copy filter is foretold from the render mode beginRender will use, read in
//   endRender; still wrong where AppMgr::calc, after endRender, switches the render mode,
//   System::changeMovieRenderMode and changeNormalRenderMode at a movie's start and end,
//   or the EFB's format: the log names what differed.)
// - Not kept (pictures between frames, which start from a frame that cleared the EFB):
//   the foretold copy clears, and the real one is left out; a wrong one is counted, the
//   picture it made stays (the EFB is cleared), and after three in a row the early end stops.
namespace {
std::atomic<bool> g_keep_real{false};
bool g_foretold_kept = false;
const bool g_early_on = [] {
    const char* e = std::getenv("BILLY_EARLY_END");
    return !(e && *e == '0') && !std::getenv("BILLY_DFF");  // (a capture ends its frame at the copy)
}();
std::atomic<uint64_t> g_end_requests{0};
std::atomic<int> g_next_filter{-1};  // (request_frame_end's: read by draw_done after the request's acquire)
uint64_t g_end_served = 0;
Copy g_last_xfb{};
uint32_t g_xfb_dests[4] = {};  // the last copies' frame buffers, newest first
unsigned g_xfb_seen = 0, g_wrong_in_a_row = 0;
bool g_foretold = false, g_early_stopped = false;
Copy g_foretold_copy{};
uint64_t g_early_ends = 0, g_wrong = 0, g_drawn_after = 0;

uint32_t g_last_xfb_command = 0;
uint64_t g_foretold_serial = 0;  // the frame the last foretold copy ended (Frame::serial)
std::mutex g_real_lock;
RealCopy g_real;

// What differs between two copies, named (for the log): "" if nothing.
std::string copy_difference(const Copy& real, const Copy& told) {
    std::string s;
    char b[96];
    const auto add = [&](const char* name, auto x, auto y) {
        if (x == y) return;
        std::snprintf(b, sizeof b, "%s%s %lld, foretold %lld", s.empty() ? "" : "; ", name, static_cast<long long>(x), static_cast<long long>(y));
        s += b;
    };
    add("dest", real.dest, told.dest);
    for (int i = 0; i < 4; ++i) add("src", real.src[i], told.src[i]);
    add("width", real.dest_width, told.dest_width), add("height", real.dest_height, told.dest_height);
    add("half scale", real.half_scale, told.half_scale), add("from depth", real.from_depth, told.from_depth);
    add("EFB alpha", real.efb_alpha, told.efb_alpha), add("EFB RGB565", real.efb_rgb565, told.efb_rgb565);
    add("clear", real.clear, told.clear);
    add("clear colour", real.clear_color, told.clear_color), add("clear alpha", real.clear_alpha, told.clear_alpha);
    add("clear depth", real.clear_depth, told.clear_depth), add("clear z", real.clear_z, told.clear_z);
    for (int i = 0; i < 4; ++i) add("clear rgba", real.clear_rgba[i], told.clear_rgba[i]);
    add("gamma x10", std::lround(real.gamma * 10), std::lround(told.gamma * 10));
    for (int i = 0; i < 3; ++i) add("filter", real.filter[i], told.filter[i]);
    add("clamp top", real.clamp_top, told.clamp_top), add("clamp bottom", real.clamp_bottom, told.clamp_bottom);
    return s;
}

bool same_copy(const Copy& a, const Copy& b) {
    return std::memcmp(a.src, b.src, sizeof a.src) == 0 && a.dest == b.dest && a.dest_width == b.dest_width &&
           a.dest_height == b.dest_height && a.half_scale == b.half_scale && a.from_depth == b.from_depth && a.efb_alpha == b.efb_alpha &&
           a.efb_rgb565 == b.efb_rgb565 &&
           a.clear == b.clear && a.clear_color == b.clear_color && a.clear_alpha == b.clear_alpha && a.clear_depth == b.clear_depth &&
           std::memcmp(a.clear_rgba, b.clear_rgba, 4) == 0 && a.clear_z == b.clear_z && a.gamma == b.gamma &&
           std::memcmp(a.filter, b.filter, 3) == 0 && a.clamp_top == b.clamp_top && a.clamp_bottom == b.clamp_bottom;
}
// The frame buffer the next copy goes to: the game's rotation of them (one, two or three).
bool next_dest(uint32_t& dest) {
    if (g_xfb_seen < 4) return false;
    for (unsigned k = 1; k <= 3; ++k)
        if (g_xfb_dests[0] == g_xfb_dests[k]) {  // a cycle of k: the next is the one k-1 before the newest
            dest = g_xfb_dests[k - 1];
            return true;
        }
    return false;
}
}  // namespace

void set_copy_kept(bool on) { g_keep_real.store(on, std::memory_order_relaxed); }
RealCopy real_copy() {
    std::lock_guard l(g_real_lock);
    return g_real;
}
bool early_frame_end() { return g_early_on; }
void request_frame_end(int vfilter) {
    if (!g_early_on) return;
    g_next_filter.store(vfilter, std::memory_order_relaxed);
    g_end_requests.fetch_add(1, std::memory_order_release);
}

static void log_copy(const char* what, const Copy& c) {
    static const bool on = std::getenv("BILLY_EARLY_LOG") != nullptr;
    if (on)
        qilin::rt::log("early: %s %08X src %d,%d %dx%d dest %ux%u clear %d%d%d%d rgba %02X%02X%02X%02X z %06X gamma %.1f filter %u,%u,%u clamp %d%d half %d depth %d alpha %d (frames %llu)",
                       what, c.dest, c.src[0], c.src[1], c.src[2], c.src[3], c.dest_width, c.dest_height, c.clear, c.clear_color, c.clear_alpha,
                       c.clear_depth, c.clear_rgba[0], c.clear_rgba[1], c.clear_rgba[2], c.clear_rgba[3], c.clear_z, c.gamma, c.filter[0],
                       c.filter[1], c.filter[2], c.clamp_top, c.clamp_bottom, c.half_scale, c.from_depth, c.efb_alpha,
                       static_cast<unsigned long long>(g_stats.frames.load()));
}
static void note_xfb_copy(const Copy& c) {
    log_copy("copy", c);
    g_last_xfb = c;
    std::memmove(g_xfb_dests + 1, g_xfb_dests, 3 * sizeof g_xfb_dests[0]);
    g_xfb_dests[0] = c.dest;
    ++g_xfb_seen;
}

static Copy copy_state(const uint32_t* bp, uint32_t command);
// At a draw done: the frame ends here if the game's thread asked (it was in endRender).
static void draw_done() {
    if (g_end_requests.load(std::memory_order_acquire) == g_end_served) return;
    g_end_served = g_end_requests.load(std::memory_order_relaxed);
    g_foretold = false;  // (one foretold and never made: the game cleared instead of copying, a picture dropped; the rotation stays)
    uint32_t dest;
    if (g_early_stopped || !next_dest(dest)) return;
    Frame& f = *g_frame;
    // The last copy's, with the copy filter the next beginRender will set (its render
    // mode's, read in endRender: a movie's start or end and the menus change it), else the
    // one set since. The rest is the last one's: the source, destination, format and clear
    // registers are written again by copies to textures in mid-frame, and GXCopyDisp
    // writes its own before it copies.
    Copy c = g_last_xfb;
    if (const int v = g_next_filter.load(std::memory_order_relaxed); v >= 0)
        c.filter[0] = uint8_t(v), c.filter[1] = uint8_t(v >> 8), c.filter[2] = uint8_t(v >> 16);
    else
        std::memcpy(c.filter, copy_state(g_bp_now, g_last_xfb_command).filter, sizeof c.filter);
    c.dest = dest;
    g_foretold_copy = c, g_foretold = true;
    g_foretold_kept = g_keep_real.load(std::memory_order_relaxed);
    if (g_foretold_kept) c.clear = false;  // (the real copy clears, a frame later)
    f.packets.push_back({Packet::kCopy, uint32_t(f.copies.size())});
    f.copies.push_back(c);
    f.foretold = true;
    g_foretold_serial = g_stats.frames.load(std::memory_order_relaxed) + 1;  // (end_frame gives the frame this serial)
    log_copy("foretold", c);
    if (++g_early_ends == 1 || g_early_ends % 3600 == 0)
        qilin::rt::log("render: early frame ends %llu, foretold wrong %llu, drawing between %llu", static_cast<unsigned long long>(g_early_ends),
                       static_cast<unsigned long long>(g_wrong), static_cast<unsigned long long>(g_drawn_after));
    end_frame(f);
}

// A copy to the frame buffer: true if the early end made it already (it isn't made again).
static bool early_copy_made(const Copy& c, Frame& f) {
    if (!g_foretold) return false;
    log_copy("came", c);
    g_foretold = false;
    bool drawn = false;
    for (const Packet& p : f.packets) drawn = drawn || p.kind != Packet::kCopy;
    if (drawn) {  // (a pass that drew after the frame's end: its copy is its own picture, made as ever)
        ++g_drawn_after;
        return false;
    }
    const bool right = same_copy(c, g_foretold_copy);
    if (!right && ++g_wrong <= 5)
        qilin::rt::log("render: the early frame end foretold the wrong copy to %08X (%s)%s", c.dest, copy_difference(c, g_foretold_copy).c_str(),
                       g_foretold_kept ? ": the real one is shown" : "");
    if (g_foretold_kept) {  // made, ending a frame of its own: the picture shown
        f.confirming = true;
        return false;
    }
    note_xfb_copy(c);
    if (right) {
        g_wrong_in_a_row = 0;
        return true;
    }
    {  // (the renderer shows that frame with it from now on: real_copy)
        std::lock_guard l(g_real_lock);
        g_real = {g_foretold_serial, c};
    }
    if (++g_wrong_in_a_row == 3) {
        g_early_stopped = true;
        qilin::rt::log("render: the early frame end stops: three wrong copies in a row");
    }
    return true;  // (the EFB was cleared by the one made: this one can't be made again)
}

// A copy's state from the BP registers and its command (all but its texture, which
// record_copy_timed looks up): for a real copy, and for a foretold one (draw_done).
static Copy copy_state(const uint32_t* bp, uint32_t command) {
    Copy c{};
    const uint32_t src = bp[0x49], size = bp[0x4A];
    c.src[0] = int32_t(src & 0x3FF);
    c.src[1] = int32_t((src >> 10) & 0x3FF);
    c.src[2] = int32_t((size & 0x3FF) + 1);
    c.src[3] = int32_t(((size >> 10) & 0x3FF) + 1);
    c.dest = bp_address(bp[0x4B]);
    c.to_xfb = (command >> 14) & 1;
    c.half_scale = (command >> 9) & 1;
    c.clear = (command >> 11) & 1;
    c.from_depth = (bp[0x43] & 7) == 3;  // Z24: the EFB copy reads depth
    c.efb_alpha = (bp[0x43] & 7) == 1;   // RGBA6_Z24: the only format that keeps alpha
    c.efb_rgb565 = (bp[0x43] & 7) == 2;  // RGB565_Z16: colour of five, six and five bits
    // Gamma (bits 7-8: 1.0, 1.7, 2.2) is the copy to the frame buffer's alone (GXSetDispCopyGamma):
    // the display's. A texture copy's command has the same bits, and the console's texture copies
    // don't apply them: a copy of the picture drawn again (a blur, a reflection) isn't brightened twice.
    static constexpr float kGamma[4] = {1.0f, 1.7f, 2.2f, 2.2f};
    c.gamma = c.to_xfb ? kGamma[(command >> 7) & 3] : 1.0f;
    // The copy filter, which every EFB copy (to a texture or the frame buffer)
    // applies: GX's vertical filter, used for deflicker and to blend
    // alternate-line patterns. Weights w0-w3 in BP 0x53, w4-w6 in BP 0x54.
    {
        const uint64_t w = uint64_t(bp[0x53] & 0xFFFFFF) | (uint64_t(bp[0x54] & 0xFFFFFF) << 24);
        const auto tap = [&](unsigned i) { return unsigned((w >> (6 * i)) & 63); };
        c.filter[0] = uint8_t(tap(0) + tap(1));
        c.filter[1] = uint8_t(tap(2) + tap(3) + tap(4));
        c.filter[2] = uint8_t(tap(5) + tap(6));
    }
    // Not a copy of depth: its bytes are one number, not three channels to
    // blend with the lines around (Dolphin leaves the filter out of them too).
    // This game keeps its deflicker weights set all frame and copies depth
    // in mid-frame (the heat shimmer, the Z the CPU reads back).
    if (c.from_depth && !c.to_xfb) c.filter[0] = 0, c.filter[1] = 64, c.filter[2] = 0;
    c.clamp_top = command & 1;
    c.clamp_bottom = (command >> 1) & 1;
    const uint32_t blend = bp[0x41];
    const bool alpha_target = (bp[0x43] & 7) == 1;
    c.clear_color = (blend >> 3) & 1;
    c.clear_alpha = ((blend >> 4) & 1) && alpha_target;
    c.clear_depth = (bp[0x40] >> 4) & 1;
    const uint32_t ar = bp[0x4F], gb = bp[0x50];
    c.clear_rgba[0] = uint8_t(ar & 255), c.clear_rgba[3] = uint8_t((ar >> 8) & 255);
    c.clear_rgba[1] = uint8_t((gb >> 8) & 255), c.clear_rgba[2] = uint8_t(gb & 255);
    if (!alpha_target) c.clear_rgba[3] = 255;
    c.clear_z = bp[0x51] & 0xFFFFFF;
    if (c.efb_rgb565) c.clear_z &= 0xFFFF00u;  // (a Z16 EFB keeps the top sixteen bits of the clear's depth, as of its draws')
    if (c.to_xfb) {
        // The frame buffer's height after vertical scaling (BP 0x4E, the step: 256 / scale), as the games' own
        // library counts it (GXGetNumXfbLines): the first line, then one each step / 256 of the rest, whole, and
        // one more where a step between 128 and 256, halved until it is odd, divides the height. At most 1024.
        // (Rounded, 448 lines at a step of 217 became 529 for 528.)
        const uint32_t step = bp[0x4E] & 0x1FF, height = uint32_t(c.src[3]);
        c.dest_width = uint32_t(c.src[2]);
        c.dest_height = height;
        if (((command >> 10) & 1) && step) {
            uint32_t lines = (height - 1) * 256u / step + 1;
            if (step > 128 && step < 256 && height % (step >> std::countr_zero(step)) == 0) ++lines;
            c.dest_height = std::min(lines, 1024u);
        }
        c.texture = -1;
    } else {
        c.format = ((command >> 3) & 15) / 2 + (((command >> 3) & 1) * 8) + (((command >> 15) & 1) ? 0x100 : 0);  // + intensity flag
        c.dest_width = uint32_t(c.half_scale ? c.src[2] / 2 : c.src[2]);
        c.dest_height = uint32_t(c.half_scale ? c.src[3] / 2 : c.src[3]);
    }
    return c;
}

static void record_copy_timed(const Registers& r, uint32_t command) {
    Frame& f = *g_frame;
    Copy c = copy_state(r.bp, command);
    if (c.to_xfb) {
        g_last_xfb_command = command;
        std::memcpy(g_bp_now, r.bp, sizeof g_bp_now);  // (the state the next one is foretold from starts here)
    } else {
        c.texture = texture_from_copy(c.dest, c.dest_width, c.dest_height, c.format, f);
        // A copy of one tile or less in the 32-bit layout (RGBA8, Z24X8) also
        // goes to guest memory, for the CPU (Mario Kart reads its 2x2 depth copies
        // so; Billy Hatcher reads none: texture.hpp). Larger copies stay on the
        // GPU: neither game reads them back.
        c.to_memory = c.dest_width <= 4 && c.dest_height <= 4 && (c.format & 0xFF) == 6 && in_memory(c.dest & 0x03FFFFFFu, 64);
    }
    if (c.to_xfb && early_copy_made(c, f)) return;
    f.packets.push_back({Packet::kCopy, uint32_t(f.copies.size())});
    f.copies.push_back(c);
    if (c.to_xfb) {
        note_xfb_copy(c);
        end_frame(f);
    }
}

void record_draw_sync() {
    if (!z_peeks_wanted()) return;
    g_frame->z_at = int32_t(g_frame->packets.size());
    g_frame->z16 = (g_bp_now[0x43] & 7) == 2;  // (the EFB's format then: a Z16 one's peeks read 16 bits)
    g_join.valid = false;  // (what is drawn after it is not joined to a draw before it)
}

RecorderStats& recorder_stats() { return g_stats; }
uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint32_t shape_id(const uint32_t* bp) {
    // The draw before's, mostly (a material's draws share one): compared before the table is searched.
    static ShapeWords last{};
    static uint32_t last_id = kNoLoad;
    const ShapeWords w = shape_of(bp);
    if (last_id != kNoLoad && w == last) return last_id;
    const auto [it, added] = g_shape_ids.try_emplace(w, uint32_t(g_shape_ids.size()));
    if (added) {
        std::lock_guard lock(g_shapes_lock);
        g_shapes.push_back(w);
    }
    last = w, last_id = it->second;
    return it->second;
}
uint32_t intern_shape(const ShapeWords& w) {
    const auto [it, added] = g_shape_ids.try_emplace(w, uint32_t(g_shape_ids.size()));
    if (added) {
        std::lock_guard lock(g_shapes_lock);
        g_shapes.push_back(w);
    }
    return it->second;
}
ShapeWords shape_words(uint32_t id) {
    std::lock_guard lock(g_shapes_lock);
    if (id >= g_shapes.size()) rt::fatal(nullptr, "the renderer asked for shape %u, which the recorder never made", id);
    return g_shapes[id];
}

}  // namespace billy::gx
