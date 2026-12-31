// The GPU's front end: the hardware registers GX drives (command processor,
// pixel engine, the processor interface's FIFO) and the command stream that
// GX, and the engine's own mesh drawers, write to the write-gather pipe at
// 0xCC008000.
//
// The pipe writes each 32-byte burst to the CPU's FIFO in guest memory, as the
// hardware does. While the command processor is linked to that FIFO (normal
// drawing), it decodes the burst at once, so the CP reads as idle, its read
// pointer is always its write pointer, and the CPU never waits on it. Unlinked
// (GXBeginDisplayList), the bursts only build the display list in memory. Draw-done and token
// commands raise the pixel engine's interrupts, as the hardware does when the
// GPU reaches them. What the commands mean for drawing is the renderer's job
// (renderer.cpp): the decoder keeps the registers and hands primitives, state
// changes and EFB copies to the recorder (recorder.cpp), which reads what
// they need from guest memory as it is at that command.
//
// The command formats and register layouts are the hardware's, as documented
// by YAGCD and Dolphin (VideoCommon: OpcodeDecoding.h, CPMemory.h,
// VertexLoader_*.h, PixelEngine.h; GPL-2.0-or-later; facts only, our code).
#include "command_scan.hpp"
#include "gpu.hpp"
#include "hw.hpp"
#include "priority.hpp"
#include "profile.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#include "os.hpp"
#include "gx.hpp"
#include "recorder.hpp"
#include "texture.hpp"
#include "video.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

// ---- registers
uint16_t g_cp[0x40] = {};  // command processor, 16-bit, at 0xCC000000
uint16_t g_pe[0x40] = {};  // pixel engine, at 0xCC001000
uint32_t g_pi[0x40] = {};  // processor interface, 32-bit, at 0xCC003000
uint16_t g_token = 0;
bool g_finish_pending = false, g_token_pending = false;
// An interrupt raised for each and not yet acknowledged (poll_pe).
bool g_finish_raised = false, g_token_raised = false;
bool g_cp_written[0x40] = {}, g_pe_written[0x40] = {};  // by the guest (read_reg: one read first reads 0)

constexpr unsigned kPeCtrl = 0x0A / 2, kPeToken = 0x0E / 2;
constexpr unsigned kPiFifoBase = 0x0C / 4, kPiFifoEnd = 0x10 / 4, kPiFifoWrite = 0x14 / 4, kPiFifoReset = 0x18 / 4;
// The PI's FIFO pointers are physical addresses in MEM1, 32-byte aligned (the
// GameCube's GXSetCPUFifo masks the write pointer to bits 5-25); bit 26 of the
// write pointer is its wrap flag, never an address bit.
constexpr uint32_t kFifoAddress = 0x03FFFFE0u;

// ---- the decoder's state
std::array<uint32_t, 256> g_cpmem{};  // CP registers set by LOAD_CP_REG (VCD at 0x50/0x60, VAT at 0x70/0x80/0x90 + n)
std::array<uint32_t, 256> g_bp{};     // BP registers (24-bit)
bool g_bp_masked = false;             // BP 0xFE written since the last BP write: the next one is masked
std::vector<uint32_t> g_xf(0x1058);   // XF memory and registers
Stats g_stats;

gx::Registers regs() { return {g_cpmem.data(), g_xf.data(), g_bp.data()}; }
bool g_xfb_copied = false;  // set by the XFB copy just decoded (BILLY_DFF)
bool g_dff_recording = false;  // BILLY_DFF is recording a frame
std::atomic<uint32_t> g_gp_fifo_base{0}, g_gp_fifo_end{0};  // the CPU's FIFO while linked to the GPU (for BILLY_DFF)
uint32_t g_primitive_serial = 0;  // every primitive decoded
uint32_t g_dl_address = 0;        // the display list being decoded (physical), or 0
uint32_t g_bp_from[256] = {};     // where each BP register was last written: a place in a display list (physical), or 0 for the FIFO
const char* bp_source(uint32_t reg, char* text, size_t room) {
    if (g_bp_from[reg & 255]) std::snprintf(text, room, "a display list, at %08X; the register holds %06X", 0x80000000u | g_bp_from[reg & 255], g_bp[reg & 255]);
    else std::snprintf(text, room, "the FIFO; the register holds %06X", g_bp[reg & 255]);
    return text;
}
size_t g_dl_call_at = 0;          // BILLY_DFF: where in the commands the call to it is

// Display lists copied as the guest sent the calls to them (ListScan, below): those called from
// the FIFO in the batch being decoded, each with its call's stream offset (the GPU thread's).
struct ListCopy {
    uint64_t at;             // the call's offset in the stream
    uint32_t address, size;  // physical and 32-byte aligned, as the decoder takes them
    size_t offset;           // of its bytes in the copies' bytes
};
std::vector<ListCopy> g_list_copies;
std::vector<uint8_t> g_list_copy_bytes;
size_t g_list_copy_next = 0;
bool g_dl_copied = false;  // the display list being decoded is a copy
// The copy of the list called at stream offset `at`, or null (those of calls passed are dropped).
const uint8_t* copied_list(uint64_t at, uint32_t address, uint32_t size) {
    while (g_list_copy_next < g_list_copies.size() && g_list_copies[g_list_copy_next].at < at) ++g_list_copy_next;
    if (g_list_copy_next == g_list_copies.size()) return nullptr;
    const ListCopy& l = g_list_copies[g_list_copy_next];
    if (l.at != at || l.address != address || l.size != size) return nullptr;
    ++g_list_copy_next;
    return g_list_copy_bytes.data() + l.offset;
}

std::vector<uint8_t> g_fifo;  // bytes written to the pipe, not yet a whole command
size_t g_fifo_at = 0;

// Tags for position-matrix loads (gpu.hpp's load_position_matrix, tag_matrix_at):
// the guest's side says where in the stream of bytes sent to the decoder a load
// begins, who makes it and under which view matrix; the decoder, reaching an XF
// load at that place, hands them to the recorder with it. A ring between the two
// threads (one writer, one reader); when it is full a load goes untagged, which
// only means its draws aren't blended between frames.
struct MatrixTag {
    uint64_t at;  // the load command's offset in the stream
    uint32_t tag, id;
    uint8_t context;
    float view[12];
};
constexpr size_t kTagRing = 1u << 14;
MatrixTag g_tag_ring[kTagRing];
std::atomic<uint64_t> g_tags_written{0}, g_tags_read{0};
std::atomic<uint64_t> g_forwarded{0};  // bytes sent on to the decoder (the guest's side; whole bursts)
uint64_t g_stream_base = 0;           // the stream offset of g_fifo's first byte (the decoder's side)

// What the guest is drawing under (gx.hpp's kContext...): set and cleared by mtxtag.cpp's wrappers
// on the game's drawing thread, the only one that loads matrices.
uint8_t g_matrix_context = 0;
void push_tag(uint64_t at, uint32_t tag, const float* view, uint32_t id = 0, uint8_t context = 0) {
    const uint64_t w = g_tags_written.load(std::memory_order_relaxed);
    if (w - g_tags_read.load(std::memory_order_acquire) >= kTagRing) return;
    MatrixTag& t = g_tag_ring[w % kTagRing];
    t.at = at, t.tag = tag, t.id = id, t.context = context;
    std::memcpy(t.view, view, sizeof t.view);
    g_tags_written.store(w + 1, std::memory_order_release);
}
// The tag for the load at stream offset `at`, if there is one (tags for places already passed are dropped).
// Copied out before the entries are handed back: with the ring full, the writer's next push_tag
// reuses the found entry at once.
bool take_tag(uint64_t at, MatrixTag& out) {
    uint64_t r = g_tags_read.load(std::memory_order_relaxed);
    const uint64_t w = g_tags_written.load(std::memory_order_acquire);
    bool found = false;
    while (r != w && g_tag_ring[r % kTagRing].at <= at) {
        if (g_tag_ring[r % kTagRing].at == at) out = g_tag_ring[r % kTagRing], found = true;
        ++r;
    }
    g_tags_read.store(r, std::memory_order_release);
    return found;
}

unsigned component_size(unsigned fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }  // u8/s8, u16/s16, float
unsigned index_size(unsigned how) { return how == 2 ? 1 : 2; }                  // 2 index8, 3 index16

// The size of one vertex in format `vat`, from the vertex descriptor and the
// attribute table (VertexLoaderBase::GetVertexSize's rules).
unsigned vertex_size_of(const std::array<uint32_t, 256>& cp, unsigned vat) {
    const uint32_t lo = cp[0x50], hi = cp[0x60];
    const uint32_t a = cp[0x70 + vat], b = cp[0x80 + vat], c = cp[0x90 + vat];
    unsigned size = std::popcount(lo & 0x1FFu);  // position and texture matrix indices
    auto part = [&](unsigned how, unsigned direct) { return how == 0 ? 0u : how == 1 ? direct : index_size(how); };
    size += part((lo >> 9) & 3, ((a & 1) ? 3 : 2) * component_size((a >> 1) & 7));  // position: xy or xyz
    {
        const unsigned how = (lo >> 11) & 3, nbt = (a >> 9) & 1, index3 = (a >> 31) & 1;
        if (how == 1) size += (nbt ? 9 : 3) * component_size((a >> 10) & 7);
        else if (how) size += index_size(how) * (nbt && index3 ? 3 : 1);
    }
    // 565, 888, 888x, 4444, 6666, 8888; 6 and 7, undefined, as the recorder reads them (color_size: as 8888).
    static constexpr unsigned kColor[8] = {2, 3, 4, 2, 3, 4, 4, 4};
    size += part((lo >> 13) & 3, kColor[(a >> 14) & 7]);
    size += part((lo >> 15) & 3, kColor[(a >> 18) & 7]);
    // Texture coordinates: count bit and format for each of the eight.
    const unsigned tc_count[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    const unsigned tc_fmt[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    for (unsigned i = 0; i < 8; ++i) size += part((hi >> (2 * i)) & 3, (tc_count[i] ? 2 : 1) * component_size(tc_fmt[i]));
    return size;
}
// Kept for each format until a CP register changes (cp_written): a display
// list is hundreds of short primitives in one format.
uint16_t g_vertex_size[8];
uint8_t g_vertex_size_known = 0;  // a bit a format
unsigned vertex_size(unsigned vat) {
    if (!(g_vertex_size_known & (1u << vat))) g_vertex_size[vat] = uint16_t(vertex_size_of(g_cpmem, vat)), g_vertex_size_known |= uint8_t(1u << vat);
    return g_vertex_size[vat];
}
void cp_written() {
    g_vertex_size_known = 0;
    gx::cp_changed();
}
// The register a LOAD_CP_REG writes. The CP decodes only part of the address: 0x30-0x3F all write the
// matrix indices A, 0x40-0x4F B, 0x50-0x5F and 0x60-0x6F the two vertex descriptor words, and in each
// attribute table (0x70, 0x80, 0x90) the low three bits pick the format, so 0x7B writes format 3's 0x73.
// Stored at the raw address, a write through such an alias was never read: the vertex size it set was
// lost, and the decoder (and the display-list scan) read the next primitive's vertices by the old one.
constexpr uint8_t cp_register(uint8_t reg) {
    switch (reg & 0xF0u) {
    case 0x30: case 0x40: case 0x50: case 0x60: return static_cast<uint8_t>(reg & 0xF0u);
    case 0x70: case 0x80: case 0x90: return static_cast<uint8_t>(reg & 0xF7u);
    default: return reg;
    }
}
static_assert(cp_register(0x58) == 0x50 && cp_register(0x7B) == 0x73 && cp_register(0x9F) == 0x97 && cp_register(0x3C) == 0x30 &&
              cp_register(0xA5) == 0xA5 && cp_register(0xB3) == 0xB3);
// One CP register changed: only what reads it is made again. The vertex sizes read the descriptors and
// the attribute tables (0x50-0x9F); the recorder's format and plan those, the matrix indices (0x30, 0x40)
// and vertex arrays 0-11 (0xA0-0xAB, 0xB0-0xBB). Arrays 12-15 hold the indexed loads' matrices, read by
// the loads themselves: a Mario Kart race frame changed array 12's base 600 times, between shapes of one format.
void cp_register_written(uint32_t reg) {
    if (reg >= 0x50 && reg < 0xA0) g_vertex_size_known = 0;
    if (reg == 0x30 || reg == 0x40 || (reg >= 0x50 && reg < 0xA0)) gx::cp_changed();
    else if ((reg & 0xEF) - 0xA0 < 12) gx::cp_arrays_changed();
}
static_assert((0xACu & 0xEF) - 0xA0 >= 12 && (0xBBu & 0xEF) - 0xA0 < 12 && (0xBCu & 0xEF) - 0xA0 >= 12 && (0xA0u & 0xEF) - 0xA0 == 0);

const bool g_trace = [] {
    const char* t = std::getenv("BILLY_TRACE");
    return t && *t && *t != '0';
}();

// The GPU reaches a draw-done or token command only after the work queued
// before it, and games rely on that: GX writes draw-done, then installs the
// callback for it. So the pixel engine's interrupts come a short GPU latency
// after the command is decoded, as timed events (Dolphin likewise schedules
// them at least 500 CPU cycles out).
constexpr uint64_t kGpuLatency = kTimerHz / 20000;  // 50 us
struct PeEvent {
    uint64_t at;
    bool finish;  // or a token
    uint16_t token;
    bool interrupt;
};
std::vector<PeEvent> g_pe_events;  // the GPU thread adds, the guest's timer polls them
std::mutex g_pe_lock;

// The interrupts whose status and enable bits are both up, each once until GX acknowledges it: as one
// arrives, and as its enable bit is written while it is pending already (it is a level: enabled only
// then, it was never raised, and a game that waits for it stood still).
void raise_pending_pe_interrupts() {
    if (g_token_pending && (g_pe[kPeCtrl] & 1) && !g_token_raised) g_token_raised = true, raise_interrupt(18);    // __OS_INTERRUPT_PI_PE_TOKEN
    if (g_finish_pending && (g_pe[kPeCtrl] & 2) && !g_finish_raised) g_finish_raised = true, raise_interrupt(19);  // __OS_INTERRUPT_PI_PE_FINISH
}

void hand_over();
void poll_pe() {
    hand_over();  // what the guest has written reaches the GPU before the guest can wait on it
    const uint64_t now = time_base();
    std::lock_guard l(g_pe_lock);
    for (size_t i = 0; i < g_pe_events.size();) {
        const PeEvent e = g_pe_events[i];
        if (e.at > now) {
            ++i;
            continue;
        }
        g_pe_events.erase(g_pe_events.begin() + static_cast<long>(i));
        // Each interrupt is a level (its status bit) until GX acknowledges it, as on the console:
        // draw-dones or tokens that arrive before then make one interrupt, whose handler reads the
        // last token, not one each that all read it and call the game's callback again.
        if (e.finish) {
            g_finish_pending = true;
        } else {
            g_token = e.token;
            if (e.interrupt) g_token_pending = true;
        }
        raise_pending_pe_interrupts();
    }
}
uint64_t pe_deadline() {
    std::lock_guard l(g_pe_lock);
    uint64_t t = UINT64_MAX;
    for (const auto& e : g_pe_events) t = std::min(t, e.at);
    return t;
}

void pe_finish() {
    if (g_trace) rt::log("GPU: draw done");
    {
        std::lock_guard l(g_pe_lock);
        g_pe_events.push_back({time_base() + kGpuLatency, true, 0, false});
    }
    wake_idle();  // a guest thread may be asleep waiting for it
}
void pe_token(uint16_t token, bool interrupt) {
    if (g_trace) rt::log("GPU: token %04X%s", token, interrupt ? " with interrupt" : "");
    {
        std::lock_guard l(g_pe_lock);
        g_pe_events.push_back({time_base() + kGpuLatency, false, token, interrupt});
    }
    wake_idle();
}

// The CPU a decoding error is reported with. On the GPU thread, none: the guest's thread runs on
// beside it, so its registers can't be read from here (and would say nothing of where the
// commands came from); the report names the GPU thread instead (rt::set_thread_role).
thread_local bool tl_gpu_thread = false;
Cpu* reported(Cpu& c) { return tl_gpu_thread ? nullptr : &c; }

void on_bp(Cpu& c, uint32_t reg, uint32_t value) {
    // A BP write is masked by the mask register (0xFE), which then resets to every bit. A mask of 0
    // writes nothing (it was taken for no mask at all, and wrote every bit).
    const uint32_t before = g_bp[reg];
    if (reg != 0xFE) {
        const uint32_t mask = g_bp_masked ? g_bp[0xFE] : 0xFFFFFFu;
        g_bp[reg] = (g_bp[reg] & ~mask) | (value & mask);
        g_bp[0xFE] = 0, g_bp_masked = false;
    } else {
        g_bp[0xFE] = value, g_bp_masked = true;
        return;
    }
    gx::bp_written(reg, g_bp[reg], g_bp[reg] != before);
    switch (reg) {
    case 0x43:                                                      // the EFB's pixel format
        if ((before & 7) != (g_bp[reg] & 7)) gx::record_pixel_format(before & 7, g_bp[reg] & 7);
        break;
    case 0x45: pe_finish(); break;                                  // draw done
    case 0x47:                                                      // token
    case 0x48:                                                      // token with interrupt
        pe_token(static_cast<uint16_t>(value), reg == 0x48);
        gx::record_draw_sync();
        break;
    case 0x52:                                                      // EFB copy
        if (value & (1u << 14)) {
            ++g_stats.xfb_copies, g_xfb_copied = true;
            if (g_dff_recording) gx::mark_captured_frame();  // this copy ends the captured frame
        }
        else ++g_stats.texture_copies;
        gx::record_copy(regs(), value);
        break;
    case 0x63:                                                      // TMEM preload (GXPreLoadEntireTexture)
        if (value & 0x7FFF) gx::record_tmem_preload(regs(), value);
        break;
    case 0x65: gx::record_tlut_load(regs(), value); break;          // palette load
    default: break;
    }
    (void)c;
}

void decode(Cpu& c, const uint8_t* data, size_t size, size_t& used, bool in_display_list);

void call_display_list(Cpu& c, uint32_t address, uint32_t size, const uint8_t* copy) {
    // A physical address in MEM1, cached at +0x80000000. The GPU ignores the
    // top three bits, so a virtual address (GXCallDisplayList passes the
    // caller's pointer) reaches the same memory.
    const uint32_t physical = address & 0x03FFFFE0u;
    size &= ~31u;
    // One outside memory (a pointer the game never set) draws nothing: skipped, said once.
    if (!gx::in_memory(physical, size)) {
        static bool said = false;
        if (!std::exchange(said, true)) rt::log("GX display list at %08X (%u bytes) is outside MEM1: skipped (said once)", address, size);
        return;
    }
    ++g_stats.display_lists;
    size_t used = 0;
    g_dl_address = physical, g_dl_copied = copy != nullptr;
    if (copy) ++g_stats.display_lists_copied;
    decode(c, copy ? copy : rt::guest_ptr(0x80000000u | physical), size, used, true);
    g_dl_address = 0, g_dl_copied = false;
}

// The last primitive decoded, for bad_command: a wrong vertex size is the
// usual way the decoder loses its place.
struct LastPrimitive {
    uint8_t op = 0;
    uint32_t count = 0, size = 0, vcd_lo = 0, vcd_hi = 0, vat[3] = {};
} g_last_primitive;
// And the last CP register writes, oldest first, for the same report.
struct CpWrite {
    uint8_t reg;
    uint32_t value;
    bool in_display_list;
};
CpWrite g_cp_writes[8] = {};
unsigned g_cp_write_count = 0;

[[noreturn]] void bad_command(Cpu& c, const uint8_t* base, size_t used, size_t left, bool in_display_list) {
    const uint8_t* at = base + used;
    char before[3 * 48 + 1] = {}, bytes[3 * 16 + 1] = {};
    const size_t back = used < 48 ? used : 48;
    for (size_t i = 0; i < back; ++i) std::snprintf(before + 3 * i, 4, "%02X ", base[used - back + i]);
    for (size_t i = 0; i < left && i < 16; ++i) std::snprintf(bytes + 3 * i, 4, "%02X ", at[i]);
    const LastPrimitive& l = g_last_primitive;
    char cp[8 * 24 + 1] = {};
    for (unsigned i = 0, n = 0; i < 8 && i < g_cp_write_count; ++i) {
        const CpWrite& w = g_cp_writes[(g_cp_write_count - std::min(g_cp_write_count, 8u) + i) % 8];
        n += static_cast<unsigned>(std::snprintf(cp + n, sizeof cp - n, "%02X=%08X%s ", w.reg, w.value, w.in_display_list ? "(DL)" : ""));
    }
    const char* where = !in_display_list ? ""
                        : !g_dl_copied ? "in a display list "
                        : std::memcmp(base, rt::guest_ptr(0x80000000u | g_dl_address), size_t{used} + left) == 0
                            ? "in a display list (copied as it was called; its memory is still the same) "
                            : "in a display list (copied as it was called; its memory has changed since) ";
    rt::fatal(reported(c),
              "GX command stream: unknown command %02X %s(before: %s| from it: %s); the decoder has lost its place. "
              "The last primitive: %02X, %u vertices of %u bytes (VCD %08X %08X, VAT %08X %08X %08X); the last CP writes: %s",
              at[0], where, before, bytes, l.op, l.count, l.size, l.vcd_lo, l.vcd_hi,
              l.vat[0], l.vat[1], l.vat[2], cp);
}

uint32_t be32(const uint8_t* p) {  // (a load and a byte swap, which MSVC doesn't find in shifts and ors)
    uint32_t v;
    std::memcpy(&v, p, 4);
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}

// Decode whole commands from data[used..size); stop at one that isn't complete.
// ---- BILLY_DFF=<file>@<seconds>: the first whole frame after that much
// game time (or @<address>=<hex>+<seconds>: that long after the word at the address first
// holds the value, say a scene's start), as a Dolphin FIFO log (.dff, version 6), for Dolphin's FIFO
// player to render as the hardware would: a reference to compare our
// renderer's picture with. It holds the registers at the frame's start, the
// frame's commands from one XFB copy to the next, the console's RAM (MEM1)
// as the frame starts, and, as Dolphin's recorder does, each piece of
// memory the GPU reads (vertex arrays, textures, palettes, display lists,
// indexed loads) that changed since, at the place in the commands where it
// was read. With <file>.prims, tools/analysis/dff_cut.py cuts the frame short
// after any primitive, to see the EFB part way through.
void dff_note_memory(uint32_t physical, uint32_t size);
struct DffCapture {
    std::string path;
    double at = 0;
    // @<address>=<hex>+<seconds> instead: that long after the word at the address first holds the value (a scene's start).
    uint32_t when_address = 0, when_value = 0;
    double when_seen = -1;
    int state = 0;  // 0 waiting, 1 recording the frame, 2 written
    std::vector<uint8_t> bytes;
    std::array<uint32_t, 256> bp{}, cp{};
    std::vector<uint32_t> xf;
    std::vector<uint8_t> mem1;   // MEM1 as the frame starts
    std::vector<uint8_t> seen1;  // as the GPU last read it (the updates applied)
    struct Update {
        uint32_t at, address;  // where in the commands; physical
        std::vector<uint8_t> bytes;
    };
    std::vector<Update> updates;
    std::string prims;  // <file>.prims: each primitive's serial and where it is, for tools/analysis/dff_cut.py
};
DffCapture* g_dff = [] () -> DffCapture* {
    const std::string spec = qilin::utf8_path(rt::environment_path("BILLY_DFF"));
    if (spec.empty()) return nullptr;
    const auto invalid = []() -> DffCapture* {
        std::fprintf(stderr, "BILLY_DFF: invalid capture path or schedule\n");
        return nullptr;
    };
    const size_t atsign = spec.rfind('@');
    if (atsign == 0) return invalid();
    auto d = std::make_unique<DffCapture>();
    d->path = spec.substr(0, atsign);
    if (atsign == spec.npos) return d.release();
    const std::string_view schedule = std::string_view(spec).substr(atsign + 1);
    const auto equal = schedule.find('=');
    if (equal != schedule.npos) {
        const auto address = rt::parse_integer<uint32_t>(schedule.substr(0, equal), 16);
        const auto value_and_delay = schedule.substr(equal + 1);
        const auto plus = value_and_delay.find('+');
        const auto value = rt::parse_integer<uint32_t>(value_and_delay.substr(0, plus), 16);
        const auto delay = plus == value_and_delay.npos ? std::optional<double>(0.0)
                                                       : rt::parse_finite_real(value_and_delay.substr(plus + 1));
        if (!address || !*address || !value || !delay || *delay < 0.0) return invalid();
        d->when_address = *address;
        d->when_value = *value;
        d->at = *delay;
    } else {
        const auto seconds = rt::parse_finite_real(schedule);
        if (!seconds || *seconds < 0.0) return invalid();
        d->at = *seconds;
    }
    return d.release();
}();

}  // namespace

namespace {
// A FIFO log's frame, loaded: its memory and registers put in place, its commands returned
// with where the BP and CP registers are (they're set again before each replay).
struct LoadedDff {
    std::vector<uint8_t> file, commands;
    uint64_t bp_at = 0, cp_at = 0;
    uint32_t u32(uint64_t at) const { uint32_t v = 0; if (at <= file.size() && file.size() - at >= 4) std::memcpy(&v, file.data() + at, 4); return v; }
    void registers() const {
        for (int b = 0; b < 256; ++b) g_bp[size_t(b)] = u32(bp_at + 4ull * b), g_cpmem[size_t(b)] = u32(cp_at + 4ull * b);
        g_bp_masked = g_bp[0xFE] != 0;
        cp_written();
    }
};
LoadedDff load_dff(const char* dff_path) {
    LoadedDff out;
    std::vector<uint8_t>& file = out.file;
    FILE* f = qilin::rt::open_file(qilin::native_path(dff_path), "rb");
    if (!f) rt::fatal(nullptr, "cannot open FIFO log %s", dff_path);
    uint8_t buf[1 << 16];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) file.insert(file.end(), buf, buf + n);
    const bool complete = std::feof(f) && !std::ferror(f);
    if (std::fclose(f) != 0 || !complete) rt::fatal(nullptr, "cannot finish reading FIFO log %s", dff_path);
    // Whether `size` bytes at `at` lie in the file: the log's own offsets and sizes are taken as
    // they come, and a sum of two (a damaged file's) could wrap past 2^64 to a small one.
    const auto inside = [&](uint64_t at, uint64_t size) { return at <= file.size() && size <= file.size() - at; };
    const auto u32 = [&](uint64_t at) { uint32_t v = 0; if (inside(at, 4)) std::memcpy(&v, file.data() + at, 4); return v; };
    const auto u64 = [&](uint64_t at) { uint64_t v = 0; if (inside(at, 8)) std::memcpy(&v, file.data() + at, 8); return v; };
    if (file.size() < 128 || u32(0) != 0x0d01f1f0u) rt::fatal(nullptr, "%s isn't a FIFO log", dff_path);
    const uint64_t bp_at = u64(12), cp_at = u64(24), xfm_at = u64(36), xfr_at = u64(48), frame_at = u64(60);
    out.bp_at = bp_at, out.cp_at = cp_at;
    const uint64_t fifo_at = u64(frame_at), upd_at = u64(frame_at + 20);
    const uint32_t fifo_size = u32(frame_at + 8), updates = u32(frame_at + 28);
    if (!inside(fifo_at, fifo_size) || !inside(upd_at, 24ull * updates)) rt::fatal(nullptr, "%s is cut short", dff_path);
    // The memory as the frame starts, then the later updates (their order in
    // the frame doesn't matter for timing).
    for (uint32_t i = 0; i < updates; ++i) {
        const uint64_t e = upd_at + 24ull * i;
        const uint32_t address = u32(e + 4), size = u32(e + 16);
        const uint64_t data = u64(e + 8);
        if (!inside(data, size)) rt::fatal(nullptr, "%s is cut short", dff_path);
        if (gx::in_memory(address, size)) std::memcpy(rt::guest_ptr(0x80000000u | address), file.data() + data, size);
    }
    out.registers();
    for (int i = 0; i < 4096; ++i) g_xf[size_t(i)] = u32(xfm_at + 4ull * i);
    for (int i = 0; i < 88; ++i) g_xf[0x1000 + size_t(i)] = u32(xfr_at + 4ull * i);
    out.commands.assign(file.begin() + long(fifo_at), file.begin() + long(fifo_at + fifo_size));
    return out;
}
}  // namespace

// --render-dff: the log's frame decoded and recorded `loops` times, each frame it makes given
// to `draw` (the last loop's is the picture). It starts as Dolphin's FIFO player starts, so
// that the two pictures compare loop for loop: an empty EFB (no colour, no alpha, the far
// depth), then one clearing copy of the whole EFB under the log's own registers. The first
// loop is then a frame drawn after nothing; from the second on, a loop begins with what the
// one before left (the depth too, where the frame's last copy doesn't clear it), as the
// game's frames do.
void replay_dff(const char* dff_path, unsigned loops, const std::function<void(gx::Frame&)>& draw) {
    const LoadedDff dff = load_dff(dff_path);
    Cpu c = rt::new_cpu();
    gx::set_rendering(true, true);
    {
        std::vector<uint8_t> start;
        const auto bp = [&](uint32_t reg, uint32_t value) {
            const uint32_t w = (reg << 24) | (value & 0xFFFFFF);
            start.insert(start.end(), {0x61, uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w)});
        };
        const auto whole_efb_clear = [&] {
            bp(0x49, 0), bp(0x4A, (527u << 10) | 639u), bp(0x4D, 0x140), bp(0x4B, 0);
            bp(0x52, (12u << 3) | (1u << 11));  // to a texture (RGBA8, at address 0), clearing
        };
        dff.registers();
        gx::state_changed();
        bp(0x41, 0x18), bp(0x40, 0x1F);                    // colour, alpha and depth all written
        bp(0x4F, 0), bp(0x50, 0), bp(0x51, 0xFFFFFF);      // with nothing, and the far depth
        whole_efb_clear();
        size_t used = 0;
        decode(c, start.data(), start.size(), used, false);
        start.clear();
        dff.registers();
        gx::state_changed();
        whole_efb_clear();
        used = 0;
        decode(c, start.data(), start.size(), used, false);
    }
    for (unsigned i = 0; i < loops; ++i) {
        dff.registers();
        gx::state_changed();
        size_t used = 0;
        decode(c, dff.commands.data(), dff.commands.size(), used, false);
        while (auto f = gx::next_frame(0)) {
            draw(*f);
            gx::recycle_frame(std::move(f));
        }
    }
}

int bench_recording(const char* dff_path, unsigned times) {
    const LoadedDff dff = load_dff(dff_path);
    const std::vector<uint8_t>& commands = dff.commands;
    Cpu c = rt::new_cpu();
    gx::set_rendering(true, true);  // frames are queued (and taken back below), as when drawing
    std::vector<double> ms;
    std::vector<uint64_t> ticks;  // this thread's CPU time (thread_cpu_ticks), which other programs' load moves less
    uint64_t draws = 0, vertices = 0, states = 0, state_bytes = 0, hashed_before = 0, hash_ns_before = 0, frames = 0;
    for (unsigned i = 0; i < times + 5; ++i) {
        if (i == 5)  // five to warm the caches up, not counted
            hashed_before = gx::recorder_stats().hashed_bytes.load(), hash_ns_before = gx::recorder_stats().hash_ns.load();
        dff.registers();
        gx::state_changed();
        const uint64_t c0 = billy::thread_cpu_ticks(), t0 = gx::now_ns();
        size_t used = 0;
        decode(c, commands.data(), commands.size(), used, false);
        const uint64_t t1 = gx::now_ns(), c1 = billy::thread_cpu_ticks();
        while (auto f = gx::next_frame(0)) {
            if (i >= 5) ++frames, draws += f->draws.size(), vertices += f->vertices.size() + f->small.size() + f->tiny.size() + f->ground.size() + f->lit.size(), states += f->states.size(), state_bytes += f->states.blocks() * gx::States::kBlock;
            gx::recycle_frame(std::move(f));
        }
        if (i >= 5) ms.push_back(double(t1 - t0) / 1e6), ticks.push_back(c1 - c0);
    }
    // (A log of several frames: the times too are one frame's.)
    if (const uint64_t n = frames / times; n > 1) {
        std::printf("%llu frames in the log\n", static_cast<unsigned long long>(n));
        for (double& v : ms) v /= double(n);
        for (uint64_t& v : ticks) v /= n;
    }
    frames = std::max<uint64_t>(1, frames);
    std::sort(ms.begin(), ms.end());
    std::sort(ticks.begin(), ticks.end());
    double sum = 0;
    for (double v : ms) sum += v;
    std::printf("recording %s, %u times: median %.3f ms, fastest %.3f, slowest %.3f, mean %.3f; "
                "%llu draws, %llu vertices and %llu states (%llu KB) a frame, %llu KB of textures checked (%.3f ms)\n",
                dff_path, times, ms[ms.size() / 2], ms.front(), ms.back(), sum / double(ms.size()),
                static_cast<unsigned long long>(draws / frames), static_cast<unsigned long long>(vertices / frames),
                static_cast<unsigned long long>(states / frames), static_cast<unsigned long long>(state_bytes / frames / 1024),
                static_cast<unsigned long long>((gx::recorder_stats().hashed_bytes.load() - hashed_before) / frames / 1024),
                double(gx::recorder_stats().hash_ns.load() - hash_ns_before) / 1e6 / double(frames));
    // (The quarter and median of the CPU time: on a busy machine the clock's times spread with others' load.)
    std::printf("recording thread's CPU time: median %.3f M%s, lower quarter %.3f M, fastest %.3f M\n", double(ticks[ticks.size() / 2]) / 1e6,
                billy::thread_cpu_unit(), double(ticks[ticks.size() / 4]) / 1e6, double(ticks.front()) / 1e6);
    return 0;
}

namespace {

void dff_write(const DffCapture& d) {
    FILE* f = rt::open_file(qilin::native_path(d.path), "wb");
    if (!f) rt::fatal(nullptr, "BILLY_DFF: can't write %s", d.path.c_str());
    auto u32le = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u64le = [&](uint64_t v) { std::fwrite(&v, 8, 1, f); };
    auto u8s = [&](uint8_t v, int n) { for (int i = 0; i < n; ++i) std::fputc(v, f); };
    constexpr uint32_t kMem1 = gx::kMem1Size, kTex = 1u << 20;
    // Layout: header (128), the frame (64), BP, CP, XF memory, XF registers,
    // TMEM, the commands, the updates (24 each, MEM1 first), MEM1.
    const uint64_t frame_at = 128, bp_at = frame_at + 64, cp_at = bp_at + 1024, xfm_at = cp_at + 1024,
                   xfr_at = xfm_at + 4096 * 4, tex_at = xfr_at + 88 * 4, fifo_at = tex_at + kTex,
                   upd_at = fifo_at + d.bytes.size(), mem1_at = upd_at + 24 * (1 + d.updates.size());
    u32le(0x0d01f1f0), u32le(6), u32le(1);                    // id, version, loader version
    u64le(bp_at), u32le(256), u64le(cp_at), u32le(256);
    u64le(xfm_at), u32le(4096), u64le(xfr_at), u32le(88);
    u64le(frame_at), u32le(1), u32le(0);                      // one frame; flags: a GameCube's (bit 0 would say Wii)
    u64le(tex_at), u32le(kTex), u32le(kMem1), u32le(0);       // no MEM2
    std::fwrite("GEZE8P\0\0", 1, 8, f);
    u8s(0, 24);
    // The FIFO the player streams the commands through: the game's own, as it was when a burst
    // last went to the GPU. (Not the PI's registers as they are now: while the game builds a
    // display list they point the pipe at the list's buffer, base 0, and a player given that
    // has no FIFO to stream through; one capture in a few caught the game there.)
    const uint32_t fifo_base = g_gp_fifo_base.load(std::memory_order_relaxed), fifo_end = g_gp_fifo_end.load(std::memory_order_relaxed);
    u64le(fifo_at), u32le(uint32_t(d.bytes.size())), u32le(fifo_base), u32le(fifo_end), u64le(upd_at),
        u32le(uint32_t(1 + d.updates.size())), u8s(0, 32);
    for (uint32_t v : d.bp) u32le(v);
    for (uint32_t v : d.cp) u32le(v);
    for (int i = 0; i < 4096; ++i) u32le(d.xf[size_t(i)]);
    for (int i = 0; i < 88; ++i) u32le(d.xf[0x1000 + size_t(i)]);
    u8s(0, int(kTex));
    std::fwrite(d.bytes.data(), 1, d.bytes.size(), f);
    u32le(0), u32le(0x00000000u), u64le(mem1_at), u32le(kMem1), std::fputc(4, f), u8s(0, 3);  // MEM1, at the first command
    uint64_t data_at = mem1_at + kMem1;
    for (const auto& u : d.updates) {  // what the GPU read that had changed: type 4, "vertex array"
        u32le(u.at), u32le(u.address), u64le(data_at), u32le(uint32_t(u.bytes.size())), std::fputc(4, f), u8s(0, 3);
        data_at += u.bytes.size();
    }
    std::fwrite(d.mem1.data(), 1, kMem1, f);
    for (const auto& u : d.updates) std::fwrite(u.bytes.data(), 1, u.bytes.size(), f);
    const bool complete = !std::ferror(f);
    if (std::fclose(f) != 0 || !complete) rt::fatal(nullptr, "BILLY_DFF: can't finish writing %s", d.path.c_str());
    size_t updated = 0;
    for (const auto& u : d.updates) updated += u.bytes.size();
    rt::log("BILLY_DFF: wrote %s (%llu bytes of commands; %llu memory updates, %llu bytes)", d.path.c_str(),
            static_cast<unsigned long long>(d.bytes.size()), static_cast<unsigned long long>(d.updates.size()),
            static_cast<unsigned long long>(updated));
    // The primitives' places, and the frame's last XFB copy (the registers a cut log ends with).
    // (As a path, as the capture itself: one outside the ANSI code page opens on Windows too.)
    if (FILE* pf = rt::open_file(qilin::native_path(d.path + ".prims"), "w")) {
        std::fprintf(pf, "# serial kind(fifo: offset in the commands; dl: physical address) location size\n%s", d.prims.c_str());
        std::fprintf(pf, "xfb %06X %06X %06X %06X %06X %06X\n", g_bp[0x49], g_bp[0x4A], g_bp[0x4B], g_bp[0x4D], g_bp[0x4E], g_bp[0x52]);
        std::fclose(pf);
    }
}

// After each top-level command: record it while the frame is being captured;
// at an XFB copy, start or finish.
void dff_after(const uint8_t* p, size_t n) {
    DffCapture& d = *g_dff;
    if (d.state == 1) d.bytes.insert(d.bytes.end(), p, p + n);
    if (!g_xfb_copied) return;
    g_xfb_copied = false;
    if (d.when_address && d.when_seen < 0 && rt::peek32(d.when_address) == d.when_value) d.when_seen = frame_count() / 60.0;
    if (d.state == 0 && (!d.when_address || d.when_seen >= 0) && frame_count() / 60.0 >= d.at + std::max(d.when_seen, 0.0)) {
        d.bp = g_bp, d.cp = g_cpmem, d.xf = g_xf;
        const auto* m1 = static_cast<const uint8_t*>(rt::guest_ptr(0x80000000u));
        d.mem1.assign(m1, m1 + gx::kMem1Size);
        d.seen1 = d.mem1;
        // The commands begin with the TEV colour registers and konstants, both kinds (BP memory
        // holds one per address): a replay then has every one the frame's draws may read.
        uint32_t tev[16];
        gx::tev_register_writes(regs(), tev);
        for (uint32_t w : tev) {
            const uint8_t cmd[5] = {0x61, uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w)};
            d.bytes.insert(d.bytes.end(), cmd, cmd + 5);
        }
        d.state = 1;
        g_dff_recording = gx::g_dff_use = true;
        gx::g_dff_use_hook = dff_note_memory;
    } else if (d.state == 1) {
        dff_write(d);
        d.state = 2;
        g_dff_recording = gx::g_dff_use = false;
        gx::g_dff_use_hook = nullptr;
        d.mem1 = d.seen1 = {};
    }
}

// What each opcode is (decode's dispatch: one load and a dense switch; the opcodes that share a
// kind's top five bits without being it are kBad, so no case checks them again).
enum Command : uint8_t { kBad, kNop, kCp, kXf, kIndexed, kCall, kMetrics, kInvalidate, kBp, kPrimitive };
constexpr std::array<uint8_t, 256> kCommands = [] {
    std::array<uint8_t, 256> t{};  // (kBad)
    t[0x00] = kNop, t[0x08] = kCp, t[0x10] = kXf;
    t[0x20] = t[0x28] = t[0x30] = t[0x38] = kIndexed;
    t[0x40] = kCall, t[0x44] = kMetrics, t[0x48] = kInvalidate, t[0x61] = kBp;
    for (unsigned op = 0x80; op < 0xC0; ++op) t[op] = kPrimitive;
    return t;
}();

// The BP registers whose writes count though the value is there already: the copies, the draw done and its
// tokens, the TMEM loads, the textures' invalidation, what a frame's end is foretold from, and the write mask.
constexpr std::array<bool, 256> kBpActs = [] {
    std::array<bool, 256> t{};
    for (unsigned reg = 0x43; reg < 0x70; ++reg) t[reg] = true;
    t[0xFE] = true;
    return t;
}();

// `count` words of a load into XF memory: whether one of them changed.
bool write_xf(uint32_t addr, const uint8_t* source, unsigned count) {
    if (addr >= g_xf.size()) return false;
    const size_t words = std::min<size_t>(count, g_xf.size() - addr);
    uint32_t* dst = g_xf.data() + addr;
    size_t i = 0;
    bool different = false;
    // (Four words at a time: most loads are matrices, by the dozen.)
#if defined(__x86_64__) || defined(_M_X64)
    __m128i differ = _mm_setzero_si128();
    for (; i + 4 <= words; i += 4) {
        const __m128i in = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source + 4 * i));
        const __m128i halves = _mm_or_si128(_mm_slli_epi16(in, 8), _mm_srli_epi16(in, 8));  // (each half's bytes, then the halves)
        const __m128i v = _mm_shufflehi_epi16(_mm_shufflelo_epi16(halves, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1));
        auto* const to = reinterpret_cast<__m128i*>(dst + i);
        differ = _mm_or_si128(differ, _mm_xor_si128(v, _mm_loadu_si128(to)));
        _mm_storeu_si128(to, v);
    }
    different = _mm_movemask_epi8(_mm_cmpeq_epi8(differ, _mm_setzero_si128())) != 0xFFFF;
#elif defined(__aarch64__) || defined(_M_ARM64)
    uint32x4_t differ = vdupq_n_u32(0);
    for (; i + 4 <= words; i += 4) {
        const uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(source + 4 * i)));
        differ = vorrq_u32(differ, veorq_u32(v, vld1q_u32(dst + i)));
        vst1q_u32(dst + i, v);
    }
    different = vmaxvq_u32(differ) != 0;
#endif
    uint32_t changed = 0;
    for (; i < words; ++i) {
        const uint32_t word = be32(source + 4 * i);
        changed |= dst[i] ^ word;
        dst[i] = word;
    }
    return different || changed != 0;
}

// An XF load reaching past XF's registers (0x1057): the words there are dropped. Said once.
void xf_past_end(uint32_t address, uint32_t words) {
    static bool said = false;
    if (!said) said = true, rt::log("gpu: an XF load of %u words at %04X reaches past XF's registers: those past 1057 are dropped", words, address);
}

void decode(Cpu& c, const uint8_t* data, size_t size, size_t& used, bool in_display_list) {
    // (Where it has got to, in a register: `used` is written when it stops.)
    size_t at = used;
    const auto stop = [&] { used = at; };
    // BILLY_DFF: each top-level command is seen by dff_after until the capture is written.
    const bool dff = g_dff && !in_display_list;
    unsigned run_of = 8;  // a display list's: the format of the primitives being passed one by one, 8 after any other command
    while (at < size) {
        const uint8_t* p = data + at;
        const size_t left = size - at;
        const uint8_t op = p[0];
        size_t n;
        // A race frame (Mario Kart's): 34,000 BP writes, 28,000 primitives, 21,000 CP writes, 9,000 XF loads,
        // 2,000 NOP runs. BP and CP writes come in runs, each run one trip through the dispatch.
        // Primitives, the most common, before the table: a branch, not two loads and a jump through a register.
        if (uint8_t(op - 0x80u) < 0x40u) [[likely]] goto primitive;
        switch (kCommands[op]) {
        case kNop:  // NOPs, in a run (display lists are padded to 32 bytes with them)
            n = 1;
            for (uint64_t w; n + 8 <= left && (std::memcpy(&w, p + n, 8), w == 0);) n += 8;  // (padding: eight at a time)
            while (n < left && p[n] == 0x00) ++n;
            break;
        case kCp:  // LOAD_CP_REG: register, value
            n = 0;
            do {
                if (left - n < 6) {
                    if (n == 0) return stop();
                    break;
                }
                const uint8_t reg = cp_register(p[n + 1]);
                const uint32_t v = be32(p + n + 2);
                // Vertex formats and arrays: read by each primitive, not part of a draw's state. (The game writes
                // the same values again nine times in ten.)
                if (g_cpmem[reg] != v) g_cpmem[reg] = v, cp_register_written(reg);
                // (Member by member: a whole CpWrite made on the stack and copied in was read back
                // before its byte stores had landed, a stall each write.)
                CpWrite& w = g_cp_writes[g_cp_write_count++ % 8];
                w.reg = p[n + 1], w.value = v, w.in_display_list = in_display_list;
                n += 6;
            } while (!dff && n < left && p[n] == 0x08);
            break;
        case kXf: {  // LOAD_XF_REG: (count - 1) << 16 | address, then the values
            if (left < 5) return stop();
            const uint32_t h = be32(p + 1), count = ((h >> 16) & 0xF) + 1, addr = h & 0xFFFF;
            if (left < 5 + 4 * count) return stop();
            const bool changed = write_xf(addr, p + 5, count);
            if (addr + count > g_xf.size()) [[unlikely]] xf_past_end(addr, count);
            // The matrix indices, XF's 0x1018 and 0x1019, are the CP's 0x30 and 0x40 as well: a vertex
            // without indices of its own takes the last written of either (as Dolphin's XF state has it).
            for (uint32_t i = 0; addr >= 0x1009 && i < count; ++i)
                if (addr + i == 0x1018 || addr + i == 0x1019) {
                    const uint32_t reg = addr + i == 0x1018 ? 0x30 : 0x40;
                    if (g_cpmem[reg] != g_xf[addr + i]) g_cpmem[reg] = g_xf[addr + i], cp_register_written(reg);
                }
            // (The same values again change nothing, but for a position matrix's: whose they are changes.)
            if (changed || addr < 120) gx::xf_changed(addr, count);
            if (addr < 120 && count == 12) {  // a position matrix: with its tag, if the loader gave one
                MatrixTag tag;
                const MatrixTag* t = !in_display_list && data == g_fifo.data() && take_tag(g_stream_base + at, tag) ? &tag : nullptr;
                gx::matrix_loaded(addr, &g_xf[addr], t ? t->tag : 0, t ? t->view : nullptr, t ? t->id : 0, t ? t->context : uint8_t(0));
            }
            n = 5 + 4 * count;
            break;
        }
        case kIndexed: {  // LOAD_INDX_A-D
            if (left < 5) return stop();
            ++g_stats.indexed_loads;
            // Matrices from CP arrays 12-15 into XF memory: index, then size - 1 and the address.
            const uint32_t v = be32(p + 1), index = v >> 16, words = ((v >> 12) & 15) + 1, addr = v & 0xFFF;
            const unsigned array = 12 + (op - 0x20) / 8;
            const uint32_t src = (g_cpmem[0xA0 + array] + index * g_cpmem[0xB0 + array]) & 0x03FFFFFFu;
            if (!gx::in_memory(src, 4 * words)) {
                // An array left over from a freed scene: the console's GPU reads what is there and goes on.
                // The load is left out and said once; it ended the game.
                static std::atomic<bool> said{false};
                if (!said.exchange(true))
                    rt::log("gpu: an indexed load of %u words from %08X (array %u, element %u, frame %u), outside MEM1: left out", words, src, array, index, frame_count());
                n = 5;
                break;
            }
            if (g_dff_recording) gx::dff_use_memory(src, 4 * words);
            const bool changed = write_xf(addr, rt::guest_ptr(0x80000000u | src), words);
            if (addr + words > g_xf.size()) [[unlikely]] xf_past_end(addr, words);
            if (changed || addr < 120) gx::xf_changed(addr, words);
            if (addr < 120 && words == 12) gx::matrix_loaded(addr, &g_xf[addr], src | 1u, nullptr);  // tagged by where it comes from
            n = 5;
            break;
        }
        case kCall:  // CALL_DL: address, size
            if (left < 9) return stop();
            if (in_display_list) {  // (the command processor doesn't nest display lists: the call is passed over, not the game stopped)
                static bool said = false;
                if (!said) said = true, rt::log("gpu: a display list calls another display list (at %08X): the call is passed over", unsigned(be32(p + 1)));
                n = 9;
                break;
            }
            if (g_dff_recording) {
                char line[96];
                g_dl_call_at = g_dff->bytes.size();
                std::snprintf(line, sizeof line, "call fifo %llu %08X %u\n", static_cast<unsigned long long>(g_dff->bytes.size()),
                              unsigned(be32(p + 1) & 0x03FFFFE0u), unsigned(be32(p + 5) & ~31u));
                g_dff->prims += line;
                gx::dff_use_memory(be32(p + 1) & 0x03FFFFE0u, be32(p + 5) & ~31u);
            }
            {
                const uint32_t list = be32(p + 1), list_size = be32(p + 5);
                const uint8_t* copy = data == g_fifo.data() ? copied_list(g_stream_base + at, list & 0x03FFFFE0u, list_size & ~31u) : nullptr;
                call_display_list(c, list, list_size, copy);
            }
            n = 9;
            break;
        case kMetrics:     // 0x44
        case kInvalidate:  // 0x48: the vertex cache
            n = 1;
            break;
        case kBp:  // LOAD_BP_REG: register in the top byte, 24-bit value
            n = 0;
            do {
                if (left - n < 5) {
                    if (n == 0) return stop();
                    break;
                }
                const uint32_t w = be32(p + n + 1), reg = w >> 24, value = w & 0xFFFFFFu;
                g_bp_from[reg] = in_display_list ? g_dl_address + uint32_t(at + n) : 0;
                // (What a game's material code writes is mostly there already: nothing to do, then.)
                if (g_bp[reg] != value || g_bp_masked || kBpActs[reg]) on_bp(c, reg, value);
                n += 5;
            } while (!dff && n < left && p[n] == 0x61);
            break;
        case kPrimitive:
        primitive: {  // count, then the vertices
            if (left < 3) return stop();
            const uint32_t count = uint32_t{p[1]} << 8 | p[2];
            const unsigned vertex = vertex_size(op & 7);
            const size_t bytes = size_t{count} * vertex;
            if (g_trace && !in_display_list && at == 0) [[unlikely]]
                rt::log("GPU: primitive %02X, %u vertices of %u bytes (VCD %08X %08X, VAT %08X %08X %08X)", op, count,
                        vertex, g_cpmem[0x50], g_cpmem[0x60], g_cpmem[0x70 + (op & 7)], g_cpmem[0x80 + (op & 7)],
                        g_cpmem[0x90 + (op & 7)]);
            if (left < 3 + bytes) return stop();
            if (in_display_list && run_of != (op & 7u)) {  // where a run of primitives begins: whole, if the recorder kept it
                gx::RunDrawn run;
                if (!g_dff_recording && gx::record_kept_run(regs(), p, left, uint32_t(g_dl_address + at), g_primitive_serial + 1, run)) {
                    LastPrimitive& l = g_last_primitive;
                    l.op = run.last_op, l.count = run.last_count, l.size = vertex, l.vcd_lo = g_cpmem[0x50], l.vcd_hi = g_cpmem[0x60];
                    l.vat[0] = g_cpmem[0x70 + (op & 7)], l.vat[1] = g_cpmem[0x80 + (op & 7)], l.vat[2] = g_cpmem[0x90 + (op & 7)];
                    g_primitive_serial += run.primitives;
                    g_stats.draws += run.primitives;
                    g_stats.vertices += run.vertices;
                    at += run.bytes;
                    run_of = 8;
                    continue;
                }
                run_of = op & 7u;
            }
            {  // (member by member, as CpWrite: a whole one made on the stack and copied in stalled on its byte store)
                LastPrimitive& l = g_last_primitive;
                l.op = op, l.count = count, l.size = vertex, l.vcd_lo = g_cpmem[0x50], l.vcd_hi = g_cpmem[0x60];
                l.vat[0] = g_cpmem[0x70 + (op & 7)], l.vat[1] = g_cpmem[0x80 + (op & 7)], l.vat[2] = g_cpmem[0x90 + (op & 7)];
            }
            ++g_primitive_serial;
            if (g_dff_recording) [[unlikely]] {
                char line[96];
                if (in_display_list)
                    std::snprintf(line, sizeof line, "%u dl %08X %llu %llu\n", g_primitive_serial, unsigned(g_dl_address + at),
                                  static_cast<unsigned long long>(3 + bytes), static_cast<unsigned long long>(g_dl_call_at));
                else
                    std::snprintf(line, sizeof line, "%u fifo %llu %llu\n", g_primitive_serial,
                                  static_cast<unsigned long long>(g_dff->bytes.size()), static_cast<unsigned long long>(3 + bytes));
                g_dff->prims += line;
            }
            gx::record_primitive(regs(), op, p + 3, count, g_primitive_serial);
            ++g_stats.draws;
            g_stats.vertices += count;
            n = 3 + bytes;
            break;
        }
        default: bad_command(c, data, at, left, in_display_list);
        }
        at += n;
        if (op < 0x80) run_of = 8;
        if (dff && g_dff->state < 2) dff_after(p, n);
    }
    used = at;
}

// The write-gather pipe collects 32 bytes before it sends them on, so the GPU
// sees a command only once a burst is full. Timing depends on that: GX writes
// a draw-done command, installs the callback for it and only then flushes
// (GXFlush pads the pipe with 32 bytes of NOPs).
// (The bytes gathered so far are rt::g_pipe_bytes, cpu.hpp: lifted code writes there itself.)
// Whole bursts on their way to the GPU thread (the guest's side: only one guest thread runs at a time).
uint8_t g_outgoing[256];
size_t g_outgoing_size = 0;

unsigned send_run(Cpu& c, const uint8_t* bursts, unsigned n);
void hand_over();
void consume(Cpu& c, const uint8_t* bytes, size_t n);

// The GPU thread (v0.17.0): the guest's thread only queues the pipe's bursts;
// this one decodes and records them, as the console's GPU works beside its
// CPU. It reaches draw-done and token commands when it gets to them, and the
// guest learns of them then, as on the hardware. Memory it reads (display
// lists, vertex arrays, textures) is read when it gets there too, which games
// allow for: they sync with the GPU before reusing it. BILLY_GPU_THREAD=0
// decodes on the guest's thread.
const bool g_gpu_threaded = [] {
    // (BILLY_DETERMINISTIC too: a decoder that trails the game by a varying number of draws reads
    // memory the game may have rewritten meanwhile, differently each run.)
    const char* e = std::getenv("BILLY_GPU_THREAD");
    return !(e && *e == '0') && !std::getenv("BILLY_DETERMINISTIC");
}();
// Bytes queued before the guest waits. Small, as the hardware's lag is: with
// 1 MB the decoder fell whole draws behind and read vertex arrays and
// matrices the game had already rewritten (corrupt fights); at 16 KB it trails
// by a few draws, which the game allows for. Measured since (2026-11-21, 7,800
// frames, fights among them): when the decoder reaches a frame's draw-done the
// game has written at most 359 bytes past it, state and no draws, so it waits
// there every frame before sending the next one's; and no captured frame reads
// any memory twice with different contents. Within a frame the lag is then
// harmless, and the bound stays as the margin it was chosen for.
constexpr size_t kMaxIncoming = 16u << 10;
// Never destroyed: the GPU thread is detached and may still be waiting on them
// when static destructors run at exit, and glibc's pthread_cond_destroy blocks
// while a thread waits (CI's Linux runs hung there; Windows doesn't block).
std::mutex& g_gpu_lock = *new std::mutex;
std::condition_variable& g_gpu_cv = *new std::condition_variable;
bool g_gpu_busy = false;  // the GPU thread is decoding a batch (under g_gpu_lock)
std::atomic<uint64_t> g_fifo_wait_ns{0}, g_fifo_waits{0};
std::vector<uint8_t> g_incoming;  // bursts not yet decoded
// The guest's CPU the bursts come from, which the GPU thread passes on without reading it (reported).
std::atomic<Cpu*> g_guest_cpu{nullptr};
std::mutex g_stats_lock;
Stats g_stats_seen;  // g_stats as of the last batch, for other threads

// ---- display lists copied as they're called (the guest's side)
// The GPU thread reads a display list when it reaches the call to it: up to the queue's 16 KB
// after the game sent it, more while it waits for the main thread to take a frame. A list the
// game frees, clears or builds again meanwhile would be decoded as it is then, not as it was
// called (cleared, it stops the game with "unknown command"; Wii Fit QilinRecomp's runtime hit
// this at a scene change). The console's GPU reads a list a few commands after the call. So the
// guest's side follows the commands it sends, only as far as their lengths (the vertex formats,
// as the FIFO and the lists set them), and copies each list called as the call goes; the decoder
// reads the copy. BILLY_GPU_COPY_LISTS=0 reads them from memory as before.
// (The lengths as command_scan.hpp has them; `at` counts as g_forwarded does. The scan takes a
// command from the burst where it lies, and gathers only one cut off at a burst's end.)
struct ListScan : CommandScan<ListScan> {
    std::array<uint32_t, 256> cp{};  // the CP registers as the commands sent so far set them
    void set_cp(uint8_t written, uint32_t value) { cp[cp_register(written)] = value; }  // (as the decoder's LOAD_CP_REG)
    struct Known {
        uint32_t lo, hi, a, b, c;
        unsigned size;
        bool valid;
    } known[8] = {};
    unsigned vertex(unsigned vat) {  // (as vertex_size, from this one's registers)
        Known& k = known[vat];
        const uint32_t lo = cp[0x50], hi = cp[0x60], a = cp[0x70 + vat], b = cp[0x80 + vat], c = cp[0x90 + vat];
        if (!(k.valid && k.lo == lo && k.hi == hi && k.a == a && k.b == b && k.c == c)) k = {lo, hi, a, b, c, vertex_size_of(cp, vat), true};
        return k.size;
    }
    void walk_list(const uint8_t* d, size_t size);
    void called(uint64_t call_at, uint32_t address, uint32_t size);
};
ListScan g_scan;
const bool g_copy_lists = [] {
    const char* e = std::getenv("BILLY_GPU_COPY_LISTS");
    return !(e && *e == '0');
}();
constexpr uint32_t kMaxListCopy = 4u << 20;  // a larger list is read from memory when decoded
std::vector<ListCopy> g_lists_out;  // copies made since the last hand_over
std::vector<uint8_t> g_list_bytes_out;
std::vector<ListCopy> g_lists_in;   // handed over with the bursts, not yet taken (under g_gpu_lock)
std::vector<uint8_t> g_list_bytes_in;

// A list's commands, as the decoder takes them: a command cut off at its end ends it, and a call
// in it is passed over. (Nearly all are primitives, short strips in one format: these first, and a
// format's vertex size asked for once until a CP register is written. Comparing the list with the one
// kept from the last time, to pass over an unchanged one whole, took as long as this.)
void ListScan::walk_list(const uint8_t* d, size_t size) {
    unsigned sizes[8] = {};  // (0: not asked for)
    for (size_t used = 0; used < size;) {
        const uint8_t op = d[used];
        const size_t left = size - used, h = head_size(op);
        if (h == 0) {
            lost = true;
            return;
        }
        if (left < h) return;
        size_t n = h;
        if (op >= 0x80) {
            unsigned& each = sizes[op & 7];
            if (each == 0) each = vertex(op & 7);
            n += size_t{static_cast<uint32_t>(d[used + 1] << 8 | d[used + 2])} * each;
        } else if (op == 0x00) {  // (padding: eight at a time)
            for (uint64_t w; n + 8 <= left && (std::memcpy(&w, d + used + n, 8), w == 0);) n += 8;
        } else if (op == 0x10) {
            n += 4u * ((d[used + 2] & 0xFu) + 1);
        }
        if (left < n) return;
        if (op == 0x08) set_cp(d[used + 1], be32(d + used + 2)), std::memset(sizes, 0, sizeof sizes);
        used += n;
    }
}

void ListScan::called(uint64_t call_at, uint32_t address, uint32_t size) {
    const uint32_t physical = address & 0x03FFFFE0u;
    size &= ~31u;
    if (!gx::in_memory(physical, size)) {
        lost = true;  // the decoder stops at it
        return;
    }
    const uint8_t* list = rt::guest_ptr(0x80000000u | physical);
    if (size <= kMaxListCopy) {
        g_lists_out.push_back({call_at, physical, size, g_list_bytes_out.size()});
        g_list_bytes_out.insert(g_list_bytes_out.end(), list, list + size);
    }
    walk_list(list, size);
}

// (Measured 2026-12-02, a word store loop: taking the word into the burst in cpu.hpp's write_slow,
// without this call through rt::g_pipe_write, saved nothing; in write32 itself, at each of the
// lifted code's 45,600 stores, 0.6 ns a word, some 17 us a stage frame, for 3.4 MB more code.)
void pipe_write(Cpu& c, uint32_t value, unsigned size) {
    uint8_t* pipe = rt::pipe_at();
    if (size == 4) [[likely]] rt::pipe_put32(pipe, value);
    else if (size == 2) rt::pipe_put16(pipe, value);
    else rt::pipe_put8(pipe, value);
    rt::pipe_end(c, pipe);
}
// The whole bursts gathered go, those that lie in a row in memory together; the rest stays (cpu.hpp,
// g_pipe_bytes: a write, or a run of them, can end past a burst's end). Nothing under send_run
// writes to the pipe: it queues the bytes, or decodes them, and neither runs the game's code.
void send_bursts(Cpu& c) {
    const unsigned n = rt::g_pipe_fill & ~31u, rest = rt::g_pipe_fill & 31u;
    if (n == 0) return;
    rt::g_pipe_fill = 0;  // (what a report made under send_run finds)
    for (unsigned at = 0; at < n;) at += send_run(c, rt::g_pipe_bytes + at, n - at);
    // (32 bytes whatever the rest is, a few bytes as a rule: a size known here takes no call. They
    // are in the buffer, and past the first 32, which they go to.)
    static_assert((sizeof rt::g_pipe_bytes - 1) / 32 * 32 + 32 <= sizeof rt::g_pipe_bytes);
    std::memcpy(rt::g_pipe_bytes, rt::g_pipe_bytes + n, 32);
    rt::g_pipe_fill = rest;
}

// Bit 26 of the PI's write pointer is its wrap flag (GXSetCPUFifo clears it,
// __GXSaveCPUFifoAux masks it off), never an address bit.
constexpr uint32_t kFifoWrapped = 0x04000000u;  // (kFifoAddress is with the PI's registers)
constexpr unsigned kCpControl = 0x02 / 2, kCpWriteLo = 0x34 / 2, kCpWriteHi = 0x36 / 2;

// The CPU FIFO's write pointer after a burst at `pointer`: it wraps after the
// block at the end pointer, and only there (as Dolphin's GPFifo).
constexpr uint32_t next_write_pointer(uint32_t pointer, uint32_t base, uint32_t end) {
    const uint32_t w = pointer & kFifoAddress;
    return w == end ? base | kFifoWrapped : (w + 32) | (pointer & kFifoWrapped);
}
static_assert(next_write_pointer(0x00100000u, 0x00100000u, 0x00100FE0u) == 0x00100020u);
static_assert(next_write_pointer(0x00100FC0u | kFifoWrapped, 0x00100000u, 0x00100FE0u) == (0x00100FE0u | kFifoWrapped));
static_assert(next_write_pointer(0x00100FE0u, 0x00100000u, 0x00100FE0u) == (0x00100000u | kFifoWrapped));  // the end block, then wrap

// Of `n` bytes of whole bursts at `pointer`, those that go to memory in a row: up to the block at the
// end pointer, that one included, after which the pointer wraps.
constexpr uint32_t burst_run(uint32_t pointer, uint32_t end, uint32_t n) {
    const uint32_t w = pointer & kFifoAddress;
    return w <= end ? std::min(n, end - w + 32) : n;
}
// (a run's pointer, from its last burst's, is what its bursts one by one come to)
static_assert([] {
    constexpr uint32_t kBase = 0x00100000u, kEnd = kBase + 5 * 32;
    for (const uint32_t wrapped : {0u, kFifoWrapped})
        for (uint32_t first = 0; first < 8; ++first)  // (from past the end too, where it never wraps)
            for (uint32_t n = 32; n <= 128; n += 32) {
                uint32_t each = (kBase + first * 32) | wrapped, run = each;
                for (uint32_t i = 0; i < n; i += 32) each = next_write_pointer(each, kBase, kEnd);
                for (uint32_t at = 0; at < n;) {
                    const uint32_t m = burst_run(run, kEnd, n - at);
                    run = next_write_pointer(run + m - 32, kBase, kEnd), at += m;
                }
                if (each != run) return false;
            }
    return true;
}());

// CP control bit 4 links the command processor to the CPU's FIFO: then the
// GPU reads what the pipe writes. Unlinked (a CPU FIFO that isn't the GP's:
// this game's SDK has no GXBeginDisplayList, and the game makes no lists of
// its own through the pipe, but GXSetCPUFifo allows it), the bursts go to memory only.
bool linked() { return (g_cp[kCpControl] & 0x10) != 0; }

// (One burst, as nearly every time, without a call: a plain loop over them became one to memcpy again.)
inline void copy_bursts(uint8_t* to, const uint8_t* bursts, unsigned n) {
    std::memcpy(to, bursts, 32);
    if (n > 32) std::memcpy(to + 32, bursts + 32, n - 32);
}

// Sends the first of `n` bytes of whole bursts, and says how many.
unsigned send_run(Cpu& c, const uint8_t* bursts, unsigned n) {
    if (!g_gpu_threaded) n = 32;  // (the decoder beside each burst, as it takes one)
    // The bursts go to memory at the PI's write pointer, which wraps at the end.
    const uint32_t base = g_pi[kPiFifoBase] & kFifoAddress, end = g_pi[kPiFifoEnd] & kFifoAddress;
    if (end > base) {
        const uint32_t pointer = g_pi[kPiFifoWrite], w = pointer & kFifoAddress;
        n = burst_run(pointer, end, n);
        if (!gx::in_memory(w, n)) [[unlikely]] {
            n = 32;  // (up to memory's end, a burst at a time)
            if (!gx::in_memory(w, 32)) rt::fatal(&c, "the CPU's FIFO writes to %08X, outside MEM1", w);
        }
        copy_bursts(rt::guest_ptr(0x80000000u | w), bursts, n);
        g_pi[kPiFifoWrite] = next_write_pointer(pointer + n - 32, base, end);
    }
    if (!linked()) return n;  // building a display list: the GPU doesn't see it
    // Linked, the GP FIFO's write pointer follows the CPU's.
    const uint32_t cp_write = g_pi[kPiFifoWrite] & kFifoAddress;
    g_cp[kCpWriteLo] = static_cast<uint16_t>(cp_write);
    g_cp[kCpWriteHi] = static_cast<uint16_t>(cp_write >> 16);
    g_gp_fifo_base.store(base, std::memory_order_relaxed), g_gp_fifo_end.store(end, std::memory_order_relaxed);
    g_forwarded.store(g_forwarded.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    if (!g_gpu_threaded) {
        consume(c, bursts, 32);
        return n;
    }
    // To the GPU thread, a few bursts at a time: a fight's frame is 13,000 of
    // them, and each trip takes the queue's lock and may wake the thread.
    g_guest_cpu.store(&c, std::memory_order_relaxed);
    for (unsigned at = 0; at < n;) {
        const unsigned m = std::min(n - at, static_cast<unsigned>(sizeof g_outgoing - g_outgoing_size));  // (both whole bursts)
        if (g_copy_lists) g_scan.feed(bursts + at, m);
        copy_bursts(g_outgoing + g_outgoing_size, bursts + at, m);
        at += m;
        if ((g_outgoing_size += m) == sizeof g_outgoing) hand_over();
    }
    return n;
}

// The guest's bursts not yet in the GPU thread's queue go there now: when
// the batch is full, and before the guest could wait for the GPU or read its
// registers (every timer poll: poll_pe).
void hand_over() {
    if (g_outgoing_size == 0) return;
    std::unique_lock l(g_gpu_lock);
    // A bounded queue, as the hardware's FIFO is: the CPU waits when it's full.
    if (g_incoming.size() >= kMaxIncoming) {  // (timed for the report: the guest held up by the GPU thread)
        const auto t0 = std::chrono::steady_clock::now();
        g_gpu_cv.wait(l, [] { return g_incoming.size() < kMaxIncoming; });
        g_fifo_waits.fetch_add(1, std::memory_order_relaxed);
        g_fifo_wait_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                                 std::memory_order_relaxed);
    }
    const bool was_empty = g_incoming.empty();
    for (ListCopy copy : g_lists_out) {  // (their bytes' offsets, past those already waiting)
        copy.offset += g_list_bytes_in.size();
        g_lists_in.push_back(copy);
    }
    g_list_bytes_in.insert(g_list_bytes_in.end(), g_list_bytes_out.begin(), g_list_bytes_out.end());
    g_lists_out.clear(), g_list_bytes_out.clear();
    g_incoming.insert(g_incoming.end(), g_outgoing, g_outgoing + g_outgoing_size);
    g_outgoing_size = 0;
    if (was_empty) g_gpu_cv.notify_all();
}

// The GPU's side of the FIFO: decode what has arrived (the GPU thread, or the
// guest's own with BILLY_GPU_THREAD=0).
void consume(Cpu& c, const uint8_t* bytes, size_t n) {
    g_fifo.insert(g_fifo.end(), bytes, bytes + n);
    g_stats.fifo_bytes += n;
    gx::g_bp_source = bp_source, gx::g_decoding_cpu = reported(c);
    {  // (timed here, a batch at a time, less any wait for the main thread inside)
        auto& st = gx::recorder_stats();
        const uint64_t t0 = gx::now_ns(), w0 = st.wait_ns.load(std::memory_order_relaxed);
        decode(c, g_fifo.data(), g_fifo.size(), g_fifo_at, false);
        st.record_ns.fetch_add(gx::now_ns() - t0 - (st.wait_ns.load(std::memory_order_relaxed) - w0), std::memory_order_relaxed);
    }
    if (g_fifo_at == g_fifo.size()) {
        g_stream_base += g_fifo.size();
        g_fifo.clear();
        g_fifo_at = 0;
    } else if (g_fifo_at > 65536) {
        g_stream_base += g_fifo_at;
        g_fifo.erase(g_fifo.begin(), g_fifo.begin() + static_cast<long>(g_fifo_at));
        g_fifo_at = 0;
    }
    std::lock_guard l(g_stats_lock);
    g_stats_seen = g_stats;
}

void gpu_thread() {
    set_this_thread_priority(Priority::high);  // a frame's draws wait on it
    rt::set_thread_role("the GPU thread (decoding the game's commands)");
    tl_gpu_thread = true;
    std::vector<uint8_t> batch;
    for (;;) {
        Cpu* c;
        {
            std::unique_lock l(g_gpu_lock);
            if (g_gpu_busy) g_gpu_busy = false, g_gpu_cv.notify_all();  // (abort_fifo may be waiting for it)
            g_gpu_cv.wait(l, [] { return !g_incoming.empty(); });
            batch.swap(g_incoming);
            g_list_copies.clear(), g_list_copy_bytes.clear();  // (the last batch's: its calls are all decoded)
            g_list_copies.swap(g_lists_in), g_list_copy_bytes.swap(g_list_bytes_in);
            g_list_copy_next = 0;
            g_gpu_busy = true;
            c = g_guest_cpu.load(std::memory_order_relaxed);
        }
        g_gpu_cv.notify_all();  // room again
        consume(*c, batch.data(), batch.size());
        batch.clear();
    }
}

// The PI's FIFO reset (0xCC003018, bit 0): __GXAbort and GXAbortFrame write 1,
// wait 50 timer ticks and write 0. It resets the GPU's side: what the command
// processor hasn't read yet is dropped, a command it was part way through
// too, and the SDK then points both FIFOs at their base again
// (__GXCleanGPFifo). What was drawn stays drawn, as in the EFB. The gather
// pipe is the CPU's and keeps its bytes (only a WPAR write empties it).
void abort_fifo() {
    g_outgoing_size = 0;
    g_lists_out.clear(), g_list_bytes_out.clear();
    size_t dropped = 0;
    if (g_gpu_threaded) {
        std::unique_lock l(g_gpu_lock);
        dropped = g_incoming.size();
        g_incoming.clear();
        g_lists_in.clear(), g_list_bytes_in.clear();
        g_gpu_cv.wait(l, [] { return !g_gpu_busy; });  // the batch it has is decoded: the GPU had read it
    }
    dropped += g_fifo.size() - g_fifo_at;
    g_fifo.clear(), g_fifo_at = 0;
    g_stream_base = g_forwarded.load(std::memory_order_relaxed);  // what was sent is decoded or dropped
    // The guest's scan starts again there too, at a command's start, with the vertex formats it has.
    g_scan.have = 0, g_scan.skip = 0, g_scan.lost = false, g_scan.at = g_stream_base;
    rt::log("GPU: the FIFO is reset (GXAbortFrame), %llu bytes of commands dropped", static_cast<unsigned long long>(dropped));
}

// A CP or PE register the game reads without having written it, other than those answered
// above (the performance counters, say): it reads 0 here, which the hardware's may not. Said
// once a register.
void unwritten_read(uint32_t a) {
    static bool said[0x80] = {};
    bool& s = said[((a >> 12) & 1) * 0x40 + (a & 0x7F) / 2];
    if (!s) s = true, rt::log("gpu: the game reads register %08X, never written: 0 (not modelled)", a);
}

uint32_t read_reg(Cpu& c, uint32_t a, unsigned size) {
    hand_over();
    const uint32_t off = a & 0xFFFF;
    if (a >= 0xCC000000u && a < 0xCC000080u && size == 2) {  // command processor
        const unsigned i = (off & 0x7F) / 2;
        if (i == 0) return 0x000C;  // status: read and command idle, no overflow
        if (off >= 0x30 && off <= 0x3A) {  // RW distance 0; the read pointer is the write pointer
            if (off == 0x30 || off == 0x32) return 0;
            return g_cp[(off & 2) ? kCpWriteHi : kCpWriteLo];
        }
        if (!g_cp_written[i]) unwritten_read(a);
        return g_cp[i];
    }
    if (a >= 0xCC001000u && a < 0xCC001080u && size == 2) {  // pixel engine
        const unsigned i = (off & 0x7F) / 2;
        if (i == kPeToken) return g_token;
        if (i == kPeCtrl) return (g_pe[i] & 3u) | (g_token_pending ? 4u : 0u) | (g_finish_pending ? 8u : 0u);
        // 0x00-0x08 configure the CPU's own access to the EFB (z mode, colour/alpha update and
        // blending, destination alpha, alpha test and read): registers apart from the BP's, which
        // read back what was written. GXPokeColorUpdate, GXPokeAlphaUpdate, GXPokeDither and
        // GXPokeBlendMode change 0x02 a field at a time (read, change, write); __GXInitGX calls all
        // four, which between them set its 16 bits, before anything touches the EFB, so the reset
        // value the first one reads (0 here) never shows.
        if (i <= 4) return g_pe[i];
        if (!g_pe_written[i]) unwritten_read(a);
        return g_pe[i];
    }
    if (a >= 0xCC003000u && a < 0xCC003100u && size == 4) return g_pi[(off & 0xFF) / 4];
    rt::fatal(&c, "load of %u bytes from hardware register %08X: not handled", size, a);
}

void write_reg(Cpu& c, uint32_t a, uint32_t v, unsigned size) {
    if ((a & ~31u) == 0xCC008000u) return pipe_write(c, v, size);  // the gather block: any address in it
    const uint32_t off = a & 0xFFFF;
    if (a >= 0xCC000000u && a < 0xCC000080u && size == 2) {
        g_cp[(off & 0x7F) / 2] = static_cast<uint16_t>(v);
        g_cp_written[(off & 0x7F) / 2] = true;
        return;
    }
    if (a >= 0xCC001000u && a < 0xCC001080u && size == 2) {
        const unsigned i = (off & 0x7F) / 2;
        g_pe_written[i] = true;
        if (i == kPeCtrl) {  // bits 2 and 3 acknowledge the token and finish interrupts
            if (v & 4) g_token_pending = g_token_raised = false;
            if (v & 8) g_finish_pending = g_finish_raised = false;
            g_pe[i] = static_cast<uint16_t>(v & 3);
            raise_pending_pe_interrupts();
            return;
        }
        g_pe[i] = static_cast<uint16_t>(v);
        return;
    }
    if (a >= 0xCC003000u && a < 0xCC003100u && size == 4) {
        if ((off & 0xFF) / 4 == kPiFifoReset && (v & 1)) abort_fifo();
        g_pi[(off & 0xFF) / 4] = v;
        return;
    }
    rt::fatal(&c, "store of %u bytes (%08X) to hardware register %08X: not handled", size, v, a);
}

}  // namespace

namespace {
// Save the bytes of [physical, +size) that changed since the GPU last read them,
// to be written to memory before the command being decoded (a display list's
// primitive: before the call to the list).
void dff_note_memory(uint32_t physical, uint32_t size) {
    if (!g_dff || g_dff->state != 1 || size == 0) return;
    DffCapture& d = *g_dff;
    uint32_t a = physical & 0x03FFFFFFu;
    if (a >= gx::kMem1Size) return;
    size = std::min(size, gx::kMem1Size - a);
    const uint8_t* now = rt::guest_ptr(0x80000000u | a);
    uint8_t* old = d.seen1.data() + a;
    if (std::memcmp(now, old, size) == 0) return;
    uint32_t lo = 0, hi = size;
    while (now[lo] == old[lo]) ++lo;
    while (now[hi - 1] == old[hi - 1]) --hi;
    std::memcpy(old + lo, now + lo, hi - lo);
    const uint32_t at = uint32_t(g_dl_address != 0 ? g_dl_call_at : d.bytes.size());
    d.updates.push_back({at, a + lo, std::vector<uint8_t>(now + lo, now + hi)});
}
// CPU reads of the EFB's depth (GXPeekZ: 0xC8400000 | y << 12 | x << 2, console pixels).
// Billy Hatcher tests the sun's flare against the depth this way (800D3708: after a draw
// sync, the Z at the sun's projected point; far, at least 0xFFEC77, shows the flare). The
// answer is the depth of a frame the renderer has kept, a frame or two old (texture.hpp's
// peek_z). Until one is kept (the first peek starts the keeping), or with nothing rendering
// (--headless), "far": nothing in front (logged).
uint32_t peek_z_read(Cpu& c, uint32_t a, unsigned size) {
    if (size != 4) rt::fatal(&c, "a %u-byte read of the EFB's depth at %08X", size, a);
    const uint32_t x = (a >> 2) & 0x3FFu, y = (a >> 12) & 0x3FFu;
    uint32_t z = 0;
    if (gx::peek_z(x, y, z)) return z;
    static unsigned said = 0;
    if (said++ == 0) rt::log("gpu: the game reads the EFB's depth (first at %u,%u): far until the renderer keeps a frame's depth", x, y);
    return 0x00FFFFFFu;
}
void peek_z_write(Cpu& c, uint32_t a, uint32_t v, unsigned size) {
    // GXPokeZ: the EFB is the renderer's, not the CPU's to write: let go, and said once. It ended the game.
    if (size != 4) rt::fatal(&c, "a %u-byte write (%08X) to the EFB's depth at %08X", size, v, a);
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) rt::log("gpu: the game writes the EFB's depth (GXPokeZ, first at %u,%u): let go", (a >> 2) & 0x3FFu, (a >> 12) & 0x3FFu);
}
// The EFB's colour (GXPeekARGB and GXPokeARGB: 0xC8000000 | y << 12 | x << 2): a peek reads opaque
// black and a poke is let go, each said once. Nothing was mapped there: either ended the game.
uint32_t peek_color_read(Cpu& c, uint32_t a, unsigned size) {
    if (size != 4) rt::fatal(&c, "a %u-byte read of the EFB's colour at %08X", size, a);
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) rt::log("gpu: the game reads the EFB's colour (GXPeekARGB, first at %u,%u): opaque black", (a >> 2) & 0x3FFu, (a >> 12) & 0x3FFu);
    return 0xFF000000u;
}
void peek_color_write(Cpu& c, uint32_t a, uint32_t v, unsigned size) {
    if (size != 4) rt::fatal(&c, "a %u-byte write (%08X) to the EFB's colour at %08X", size, v, a);
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) rt::log("gpu: the game writes the EFB's colour (GXPokeARGB, first at %u,%u): let go", (a >> 2) & 0x3FFu, (a >> 12) & 0x3FFu);
}
}  // namespace

void init_gpu() {
    // Writing WPAR resets the pipe: bytes not yet sent as a burst are dropped.
    // GX does it after switching the CPU's FIFO (GXBeginDisplayList), so
    // GXFlush's padding stays out of the new FIFO.
    on_wpar_write([] { rt::g_pipe_fill = 0; });
    map_mmio({0xCC000000u, 0xCC000080u, "the command processor", read_reg, write_reg});
    map_mmio({0xCC001000u, 0xCC001080u, "the pixel engine", read_reg, write_reg});
    map_mmio({0xCC003000u, 0xCC003100u, "the processor interface", read_reg, write_reg});
    map_mmio({0xCC008000u, 0xCC008020u, "the write-gather pipe", read_reg, write_reg});
    map_mmio({0xC8000000u, 0xC8400000u, "the EFB's colour (GXPeekARGB)", peek_color_read, peek_color_write});
    map_mmio({0xC8400000u, 0xC8800000u, "the EFB's depth (GXPeekZ)", peek_z_read, peek_z_write});
    rt::g_pipe_write = pipe_write, rt::g_pipe_send = send_bursts;  // the stores' direct route (cpu.hpp)
    add_timer_source(poll_pe, pe_deadline);
    set_between_polls(hand_over);  // (as poll_pe does first)
    if (g_gpu_threaded) rt::needed_thread("the GPU's work", gpu_thread).detach();  // runs until the process exits
}
uint64_t fifo_wait_ns() { return g_fifo_wait_ns.load(std::memory_order_relaxed); }
uint64_t fifo_waits() { return g_fifo_waits.load(std::memory_order_relaxed); }

void sync_decoder() {
    static uint64_t synced = ~0ull;  // the bytes forwarded when it last returned (the guest's thread only)
    const uint64_t forwarded = g_forwarded.load(std::memory_order_relaxed);
    if (!g_gpu_threaded || (forwarded == synced && g_outgoing_size == 0)) return;
    hand_over();
    std::unique_lock l(g_gpu_lock);
    g_gpu_cv.wait(l, [] { return g_incoming.empty() && !g_gpu_busy; });
    synced = forwarded;
}

void load_position_matrix(Cpu& c, uint32_t matrix, uint32_t xf_address, uint32_t tag, uint32_t view, uint32_t id) {
    float v[12];
    for (unsigned i = 0; i < 12; ++i) v[i] = std::bit_cast<float>(rt::peek32(view + 4 * i));
    load_position_matrix(c, matrix, xf_address, tag, v, id);
}
void load_position_matrix(Cpu& c, uint32_t matrix, uint32_t xf_address, uint32_t tag, const float view[12], uint32_t id) {
    // Where the command will start in the decoder's stream: the bursts sent on so far and the
    // bytes gathered since. (Unlinked, nothing reaches the decoder and there is nothing to tag.)
    if (linked()) push_tag(g_forwarded.load(std::memory_order_relaxed) + rt::g_pipe_fill, tag, view, id, g_matrix_context);
    uint8_t* pipe = rt::pipe_at();
    rt::pipe_put8(pipe, 0x10);
    rt::pipe_put32(pipe, (11u << 16) | (xf_address & 0xFFFFu));
    for (unsigned i = 0; i < 12; ++i) {
        rt::pipe_before(c, pipe);
        rt::pipe_put32(pipe, rt::peek32(matrix + 4 * i));
    }
    rt::pipe_end(c, pipe);
}

void tag_matrix_at(uint64_t stream_offset, uint32_t tag, const float view[12], uint32_t id, uint8_t context) {
    push_tag(stream_offset, tag, view, id, context);
}
uint8_t set_matrix_context(uint8_t context) {
    const uint8_t before = g_matrix_context;
    g_matrix_context = context;
    return before;
}

void decode_commands(const uint8_t* bytes, size_t size) {
    static Cpu c = rt::new_cpu();
    consume(c, bytes, size);
}

Stats gpu_stats() {
    std::lock_guard l(g_stats_lock);
    return g_gpu_threaded ? g_stats_seen : g_stats;
}

int bench_handover(const char* dff_path, unsigned times) {
    if (!g_gpu_threaded) rt::fatal(nullptr, "--bench-pipe: the GPU thread is off (BILLY_GPU_THREAD=0)");
    const LoadedDff dff = load_dff(dff_path);
    const std::vector<uint8_t>& commands = dff.commands;
    Cpu c = rt::new_cpu();
    gx::set_rendering(true);
    // The game's own FIFO, as the log has it, linked to the GPU.
    const uint64_t frame_at = [&] { uint64_t v = 0; std::memcpy(&v, dff.file.data() + 60, 8); return v; }();
    const uint32_t base = dff.u32(frame_at + 12) & kFifoAddress, end = dff.u32(frame_at + 16) & kFifoAddress;
    if (!(end > base) || !gx::in_memory(base, end - base + 32)) rt::fatal(nullptr, "--bench-pipe: %s has no FIFO", dff_path);
    g_pi[kPiFifoBase] = base, g_pi[kPiFifoEnd] = end, g_pi[kPiFifoWrite] = base;
    g_cp[kCpControl] |= 0x10;
    // Until the GPU thread has decoded everything handed over (taking the frames it makes).
    const auto drained = [] {
        for (;;) {
            while (auto f = gx::next_frame(0)) gx::recycle_frame(std::move(f));
            std::unique_lock l(g_gpu_lock);
            if (g_incoming.empty() && !g_gpu_busy) return;
            l.unlock();
            std::this_thread::yield();
        }
    };
    std::vector<double> guest_ms, all_ms, decode_ms;
    for (unsigned i = 0; i < times + 5; ++i) {
        drained();
        dff.registers();
        gx::state_changed();
        const uint64_t t0 = gx::now_ns(), r0 = gx::recorder_stats().record_ns.load();
        size_t k = 0;
        for (; k + 4 <= commands.size(); k += 4) pipe_write(c, be32(commands.data() + k), 4);
        for (; k < commands.size(); ++k) pipe_write(c, commands[k], 1);
        while (rt::g_pipe_fill) pipe_write(c, 0, 1);  // (the last burst out, as GXFlush pads it)
        hand_over();
        const uint64_t t1 = gx::now_ns();
        drained();
        const uint64_t t2 = gx::now_ns();
        if (i >= 5) guest_ms.push_back(double(t1 - t0) / 1e6), all_ms.push_back(double(t2 - t0) / 1e6), decode_ms.push_back(double(gx::recorder_stats().record_ns.load() - r0) / 1e6);
    }
    std::sort(guest_ms.begin(), guest_ms.end()), std::sort(all_ms.begin(), all_ms.end()), std::sort(decode_ms.begin(), decode_ms.end());
    std::printf("pipe %s, %u times, %llu bytes: the guest's stores and hand-over median %.3f ms (fastest %.3f); "
                "until decoded median %.3f ms (fastest %.3f); the GPU thread decoding median %.3f ms\n",
                dff_path, times, static_cast<unsigned long long>(commands.size()), guest_ms[guest_ms.size() / 2], guest_ms.front(),
                all_ms[all_ms.size() / 2], all_ms.front(), decode_ms[decode_ms.size() / 2]);
    return 0;
}

}  // namespace billy
