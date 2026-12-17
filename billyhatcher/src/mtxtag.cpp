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
// The view: the camera's. Sega's matrix library keeps a stack of 3x4
// matrices, the current one at [802C6200] (r13-0x5700). A camera's per-frame
// setup (80007D28) builds its look-at matrix into the current level (8020CC6C,
// whose only caller it is) and everything drawn under that camera multiplies
// its own matrix into it, so the look-at, as the wrapper below copies it after
// the original, is the view of every load until the next camera. (The stack's
// bottom, [802C61FC], was tried first: models set their matrices at that level
// too, so a frame found 50-64 "views", past the recorder's 64 a frame, and the
// loads beyond went without one: the 100-255 "untagged" loads a stage frame
// seemed to have. All of them do come through this loader; none are in display
// lists, none indexed.) Measured in stage 1 at 120 Hz (BILLY_INTERP_LOG,
// 2026-12-01): one view a frame, 120-210 loads, 93-99% paired.
//
// Drawn under the main camera but not of the scene: the shadows' pass (80041F70
// builds its own view without the look-at; its loads pair like any other, and
// the copy it makes isn't made again between frames), and the game's 2D through
// the perspective (80217248), whose screen-space matrix is not blended
// (interp.hpp's on_screen).
//
// The tags also tell the game's screen-space 2D apart (enhance.cpp), which the
// wider picture needs; so this is always in. So does the context loads are made
// under: the lock-on cursor (800308D4, the camera's TCamLockOnCursor, drawn as
// the game's 2D over what it locks on to) loads under "follows the scene", so a
// wider picture's HUD placing (hud.cpp) puts it on its target.
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "build.hpp"
#include "gpu.hpp"
#include "interp.hpp"
#include "qilin/rt/system.hpp"

namespace billy::mtxtag {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

// The running build's places (builds.cpp), looked up once: the camera's look-at, into the current
// matrix; the lock-on cursor's draw (a virtual function: r3 the cursor); the matrix stack's
// current level (its address).
uint32_t look_at_fn() {
    static const uint32_t a = build::at("game_LookAt");
    return a;
}
uint32_t lock_on_cursor_fn() {
    static const uint32_t a = build::at("game_LockOnCursor");
    return a;
}
uint32_t current_level() {
    static const uint32_t a = build::at("game_MatrixCurrent");
    return a;
}

// The view: the camera's look-at as it last made it (the game's thread). Identity until a camera
// has been set up (GXInit's own loads, the boot's 2D): the matrix loaded is then the model's own.
float g_view[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

std::atomic<bool> g_installed{false};

// Call sites of GXLoadPosMtxImm that draw many things of a kind, one call each: which thing it
// is stands in a register the caller keeps across the call (read from each function's code: set
// once, from an argument, and not written again before the call). With it a model pairs with
// itself in the frame before; loads that share a tag and id (copies of one model, the other
// call sites' many things) pair by where they are (interp.cpp).
struct Site {
    uint32_t lr;  // the return address
    uint8_t reg;  // the register that tells
};
struct Sites {
    Site site[2];
};
const Sites& sites() {
    static const Sites s{{
        {build::at("game_DrawModel") + 0x28, 30},  // a model's draw (the current matrix into slot 0): the model, r3 kept in r30
        {build::at("game_SkinModel") + 0x3C, 29},  // a skinned model's matrices (one slot each): the model, r3 kept in r29
    }};
    return s;
}

void GXLoadPosMtxImm(Cpu& c) {
    // Who called: one call site is one kind of thing drawn. Bit 1 says so.
    uint32_t id = 0;
    for (const Site& s : sites().site)
        if (s.lr == c.lr) id = c.r[s.reg];
    load_position_matrix(c, c.r[3], c.r[4] << 2, (c.lr & ~3u) | 2u, g_view, id);
}

// The camera's look-at (8020CC6C, a camera's per-frame setup at 80007D28 its only caller): the
// view it leaves in the current level is what everything drawn under that camera is loaded with.
void look_at(Cpu& c) {
    rt::wrapped(look_at_fn())(c);
    const uint32_t m = rt::peek32(current_level());
    // The 3x4 matrix inside main memory (cached) or the locked cache, where the game keeps its matrix stack at boot.
    const bool in_main = m >= 0x80000000u && m <= 0x81800000u - 48;
    const bool in_locked_cache = m >= 0xE0000000u && m <= 0xE0004000u - 48;
    if (!in_main && !in_locked_cache)
        rt::fatal(&c, "the camera's look-at left the matrix stack's current level at %08X ([%08X]): not in main memory or the locked cache", m, current_level());
    for (unsigned i = 0; i < 12; ++i) g_view[i] = std::bit_cast<float>(rt::peek32(m + 4 * i));
}

// The lock-on cursor: its marks are placed where what they mark is drawn (at the 4:3 picture's
// pixels about the screen's middle), so its loads carry the follows-the-scene context.
void lock_on_cursor(Cpu& c) {
    const uint8_t before = set_matrix_context(gx::kContextFollowsWorld);
    rt::wrapped(lock_on_cursor_fn())(c);
    set_matrix_context(before);
}

const build::Native kReplacements[] = {
    {"GXLoadPosMtxImm", GXLoadPosMtxImm},
    {"game_LookAt", look_at, "the camera's look-at (the view)"},
    {"game_LockOnCursor", lock_on_cursor, "the lock-on cursor's draw (marks that follow the scene)"},
};

}  // namespace

std::span<const rt::Provided> replacements() {
    g_installed.store(true, std::memory_order_relaxed);
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}
bool installed() { return g_installed.load(std::memory_order_relaxed); }

// The cameras (80006E50-80007D28): a block at [game_Cameras] (802C4B40, r13-0x6DC0) holds them from +0x20,
// 0x98 bytes each, the current one's number at +0x3E4 (80006ED8); each has its eye at +0 and
// what it looks at at +0xC, as 80007D28 hands them to the look-at.
bool camera_heading(float& x, float& z) {
    static const uint32_t cameras = build::at("game_Cameras");
    const uint32_t block = rt::peek32(cameras);
    if (block < 0x80000000u || block >= 0x81800000u - 0x400) return false;
    const uint32_t n = rt::peek32(block + 0x3E4);
    if (n >= 4) return false;
    const uint32_t cam = block + 0x20 + 0x98 * n;
    const auto f = [](uint32_t a) { return std::bit_cast<float>(rt::peek32(a)); };
    const float dx = f(cam + 0xC) - f(cam), dz = f(cam + 0x14) - f(cam + 8);
    const float len = std::sqrt(dx * dx + dz * dz);
    if (!(len > 1e-3f) || !std::isfinite(len)) return false;
    x = dx / len, z = dz / len;
    return true;
}

// The first player's position (x, y, z at game_PlayerPosition, GEZE8P 80279800), as a stage's
// objects and camera follow it.
bool player_position(float& x, float& z) {
    static const uint32_t at = build::at("game_PlayerPosition");
    x = std::bit_cast<float>(rt::peek32(at)), z = std::bit_cast<float>(rt::peek32(at + 8));
    return std::isfinite(x) && std::isfinite(z) && (x != 0 || z != 0);
}

}  // namespace billy::mtxtag
