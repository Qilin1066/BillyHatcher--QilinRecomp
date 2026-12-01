// The game's position-matrix loader, natively: the same bytes to the
// write-gather pipe as the original, and for the recorder who is loading and
// under which view matrix, so a matrix can be found again in the next frame
// and pictures drawn between the two (interp.hpp).
//
// Every position matrix this game loads goes through GXLoadPosMtxImm
// (801F7A6C, 0x50 bytes, 28 call sites): nothing else in the program writes an
// XF load of rows 0-29 to the pipe (the only other writers of command 0x10
// are GX's own register setters), and no indexed loads are linked. It is a
// leaf: stb 0x10; stw (id * 4) | 0x000B0000; then six psq_l/psq_st pairs of
// the matrix through GQR0 (floats as they are). What the original leaves in
// r0, r4, r5 and f0-f5 is not reproduced: volatile, and no caller reads them
// after the call. The paired-single copy would quieten a signalling NaN where
// this copies the bits; a matrix holds none.
//
// The view. Sega's matrix library keeps a stack of 3x4 matrices: the current
// one at [802C6200] (r13-0x5700), the stack's bottom at [802C61FC]; push
// (802104C0) copies the current one up a level, pop (8021050C) goes back down
// but never below the bottom. A camera (80007D28) builds its look-at matrix
// into the current level (8020CC6C) and leaves it there, at the bottom, for
// everything drawn under it: each model pushes, multiplies its own matrix in
// and loads the current one (802132DC and its kin). So the bottom of the
// stack, when a matrix is loaded, is the view it was loaded under.
//
// The tags also tell the game's screen-space 2D apart (enhance.cpp), which the
// wider picture needs; so this is always in.
//
// Not enough yet for pictures between frames (interp::supported() is false
// unless BILLY_INTERP_TRY=1). Measured offscreen in stage 1 at 120 Hz
// (BILLY_INTERP_LOG, 2026-12-01): a frame records 180-310 position-matrix loads
// (for 8,000 draws) from only four tags, and 100-255 of them arrive untagged:
// they don't come through GXLoadPosMtxImm (nothing else in the CPU's code
// writes one, so presumably XF loads inside the models' display lists, to be
// confirmed with a capture). And the stack's bottom is not one view: a frame
// finds about 50-64 different ones (models are seemingly drawn with their
// matrix set at the bottom level, not pushed), so views never pair. Next: find
// where the untagged loads come from, and take the view from the camera
// (80007D28 keeps it at camera +0x68) through whichever pointer names the
// camera being drawn.
#include <atomic>
#include <cstdint>
#include <span>

#include "gpu.hpp"
#include "interp.hpp"
#include "qilin/rt/system.hpp"

namespace billy::mtxtag {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

constexpr uint32_t kStackBottom = 0x802C61FCu;  // the matrix stack's bottom level (its address): the view

std::atomic<bool> g_installed{false};

// Call sites of GXLoadPosMtxImm that draw many things of a kind, one call each: which thing it
// is stands in a register the caller keeps across the call (read from each function's code: set
// once, from an argument, and not written again before the call). With it a model pairs with
// itself in the frame before; without it only the n-th load of the site with the n-th, which
// fails for all of them when one appears or goes.
struct Site {
    uint32_t lr;  // the return address
    uint8_t reg;  // the register that tells
};
constexpr Site kSites[] = {
    {0x80213304u, 30},  // 802132DC, a model's draw (the current matrix into slot 0): the model, r3 kept in r30
    {0x80211B58u, 29},  // 80211B1C, a skinned model's matrices (one slot each): the model, r3 kept in r29
};

void GXLoadPosMtxImm(Cpu& c) {
    // Who called: one call site is one kind of thing drawn. Bit 1 says so.
    uint32_t id = 0;
    for (const Site& s : kSites)
        if (s.lr == c.lr) id = c.r[s.reg];
    // Before the library has made its stack (GXInit's own loads) the bottom is 0: the matrix itself
    // stands in as its view (an identity model; nothing is drawn then).
    const uint32_t bottom = rt::peek32(kStackBottom);
    const bool in_ram = bottom >= 0x80000000u && bottom <= 0x81800000u - 48;
    load_position_matrix(c, c.r[3], c.r[4] << 2, (c.lr & ~3u) | 2u, in_ram ? bottom : c.r[3], id);
}

const rt::Provided kReplacements[] = {
    {0x801F7A6Cu, "GXLoadPosMtxImm", GXLoadPosMtxImm},
};

}  // namespace

std::span<const rt::Provided> replacements() {
    g_installed.store(true, std::memory_order_relaxed);
    return kReplacements;
}
bool installed() { return g_installed.load(std::memory_order_relaxed); }

// No call site is known to draw marks that follow the 3D scene; a load made under the
// follows-world context (gpu.hpp's set_matrix_context) would say so.
bool follows_world(const gx::Frame&, const gx::Draw& d) { return gx::draw_context(d) == gx::kContextFollowsWorld; }

}  // namespace billy::mtxtag
