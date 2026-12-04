// What the picture and frame-rate options need from inside the game.
//
// The picture's shape. Every camera's projection comes from one function,
// 8020CD80 (the game's perspective setter, Sega's library; no symbols): given
// a field of view in r3 (65536ths of a turn, times 3/4 for the vertical), the
// aspect in f1 and the near and far planes in f2 and f3, it calls
// C_MTXPerspective into the projection block at 802A4F20 (aspect kept at
// +0x4C), gives it to GXSetProjection, and from the same aspect derives the
// screen terms at 802A59D8 (+0x1C is aspect / (4/3)) that the game projects
// and culls with. Its three callers pass 4/3 (8000F8B0, 801BDCDC) or a
// camera's own aspect at +0x4C (80007D7C, the cameras' per-frame setup). The
// only other perspective is a 128x128 frustum for shadows (80041F70), drawn
// into a corner of the EFB and copied away. So Hor+ is the setter's aspect
// times how much wider the picture is shown: the vertical field of view, the
// EFB and everything drawn flat stay as they are; the display stretches the
// frame, as a widescreen TV does an anamorphic picture, and hud.cpp puts the
// flat parts back in proportion. Most of the game's 2D (the HUD, the title's
// logo, menus, the movies) is drawn through the perspective projection with a
// screen-space matrix (80217248) that undoes the aspect, so it lands on the
// same EFB pixels at any aspect: hud.cpp treats those draws as flat
// (screen_space below, by the tag of that matrix's load).
//
// What the game draws is decided before that, against the camera's own 4:3 view: the cameras'
// visibility test (800070E0, through 80007070 from 107 places: the stage's objects, enemies,
// eggs, fruit, effects) takes a point and a radius into the current camera's view and calls it
// out of sight where |x| - r is more than the camera's tangent (+0x48, its half field of view
// across, from 80007C88) times the depth, or (|y| - r) times its aspect (+0x4C) more than that.
// So while the picture is wider, the wrapper below (in_view) has the test see the tangent and the
// aspect both widened as much: the bound across follows the picture, the one up and down stays.
// The camera's own numbers are put back as the test returns; nothing else reads them changed
// (the screen markers' placing, 8004C128, and the camera's own framing keep the 4:3 tangent).
//
// Which frames are shown wide is decided per frame from what it holds
// (hud.cpp): a frame with a perspective scene across the screen is; one
// without (menus, loading screens, movies) is shown 4:3, with any camera the
// setter widened in it narrowed back. So no game state says "in play".
//
// Threads: the settings arrive on the main thread (set_aspect); the game's
// thread reads the widening as it sets a camera up; the recorder (the GPU
// thread) tells each frame's shape by its serial (frame_shown), and the main
// thread looks it up as it takes the frame to draw (frame_taken). A change of
// setting may meet a frame whose cameras were set up before it: that one
// frame is shown at the new shape.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>

#include "enhance.hpp"
#include "hud.hpp"

namespace billy::enhance {

namespace rt = qilin::rt;
using rt::Cpu;

namespace {

constexpr uint32_t kSetPerspective = 0x8020CD80u;  // (fov r3, aspect f1, near f2, far f3)
constexpr uint32_t kInView = 0x800070E0u;          // (cameras r3, point r4, view point out r5, depth f1, radius f2)
constexpr float kOriginal = 4.0f / 3.0f;           // the shape the unwidened frame is shown at

std::atomic<float> g_wanted{1.0f};  // the settings' widening (main thread)
std::atomic<float> g_shown{1.0f};   // the widening of the newest frame taken (main thread)

// Each recorded frame's widening, by serial (written by the recorder, read by the main thread,
// which takes frames at most a few behind).
constexpr unsigned kRing = 16;
struct Shown {
    std::atomic<uint64_t> serial{~0ull};
    std::atomic<float> widening{1.0f};
};
Shown g_ring[kRing];

void frame_shown(uint64_t serial, float widening) {
    Shown& s = g_ring[serial % kRing];
    s.serial.store(~0ull, std::memory_order_relaxed);
    s.widening.store(widening, std::memory_order_relaxed);
    s.serial.store(serial, std::memory_order_release);
}
float wanted() { return g_wanted.load(std::memory_order_relaxed); }

void set_perspective(Cpu& c) {
    // Every caller loads f1 with lfs, which fills both halves; the setter reads ps0. At 4:3
    // nothing is touched.
    if (wanted() != 1.0f) c.ps0[1] = c.ps1[1] = widened(float(c.ps0[1]));
    rt::wrapped(kSetPerspective)(c);
}

void in_view(Cpu& c) {
    const float w = wanted();
    const uint32_t cam = w == 1.0f ? 0 : current_camera(c.r[3]);
    if (cam == 0) return rt::wrapped(kInView)(c);
    const uint32_t tangent = rt::peek32(cam + kCameraTangent), aspect = rt::peek32(cam + kCameraAspect);
    rt::poke32(cam + kCameraTangent, std::bit_cast<uint32_t>(widened_tangent(std::bit_cast<float>(tangent), w)));
    rt::poke32(cam + kCameraAspect, std::bit_cast<uint32_t>(std::bit_cast<float>(aspect) * w));
    rt::wrapped(kInView)(c);
    rt::poke32(cam + kCameraTangent, tangent);
    rt::poke32(cam + kCameraAspect, aspect);
}

// The game's 2D: 80217248 loads (8021730C) a matrix that takes screen pixels to the camera's view at a
// fixed depth, its scale from the same aspect (+0x4C) and the render mode's size, so that through the
// perspective projection they land on the same pixels at any aspect. Its draws carry that call's tag
// (mtxtag.cpp: the return address with bit 1 set).
bool screen_space(const gx::Draw& d) { return mtxtag::on_screen(gx::draw_tag(d)); }

const rt::Provided kWrappers[] = {
    {0x8020CD80u, "the perspective setter (the cameras' aspect)", set_perspective},
    {kInView, "the cameras' visibility test (what is drawn at the sides)", in_view},
};

}  // namespace

uint32_t current_camera(uint32_t cameras) {
    if (cameras < 0x80000000u || cameras > 0x81800000u - 0x400) return 0;
    const uint32_t n = rt::peek32(cameras + 0x3E4);
    return n < 4 ? cameras + 0x20 + 0x98 * n : 0;
}

float widened_tangent(float tangent, float widening) { return tangent * widening; }

float widened(float aspect) {
    const float w = wanted();
    return w == 1.0f ? aspect : aspect * w;
}

void set_aspect(float aspect, Hud hud) {
    g_wanted.store(std::clamp(aspect / kOriginal, 1.0f, 3.0f), std::memory_order_relaxed);  // 4:1 over 4:3 is 3
    hud::set_place(hud == Hud::edges ? hud::Place::edges : hud == Hud::middle ? hud::Place::middle : hud::Place::stretched);
    hud::set_widening_source(wanted);
    hud::set_shown_sink(frame_shown);
    hud::set_screen_space(screen_space);
}

void frame_taken(uint64_t serial) {
    const Shown& s = g_ring[serial % kRing];
    if (s.serial.load(std::memory_order_acquire) != serial) return;  // (not placed: the shape before stands)
    g_shown.store(s.widening.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

float shown_aspect() { return kOriginal * g_shown.load(std::memory_order_relaxed); }
float widening() { return wanted(); }

std::span<const rt::Provided> replacements() { return kWrappers; }

}  // namespace billy::enhance
