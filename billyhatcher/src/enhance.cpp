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
// The camera's own numbers are put back as the test returns; nothing else reads them changed.
//
// The other readers of a camera's tangent or aspect, each widened as the picture is (the game's
// code read for every load of +0x48 and +0x4C from a camera, of the projection block, of the
// render mode's width beside a point taken into view):
// - An enemy's life bar (TEnemyLifeBar): 8004C128 (from 8004C0C8, each frame) fades it out while
//   its enemy is out of sight by the same test (|x| - 30, |y| - 30), and places it at the enemy,
//   (frame width / 2) / tangent pixels a unit across the depth, kept 20 + a tenth of its width
//   inside the frame's sides (and 34 inside the top and bottom). It is drawn through the
//   perspective at its enemy's depth (80011080: pixels times the projection block's +0x54), so
//   the widened projection itself takes those pixels to where the enemy is drawn. While the
//   picture is wider, life_bar has it see the tangent, the aspect and the render mode's frame
//   width all widened as much: the test's bound across follows the picture, the one up and down
//   and the pixels a unit stay, and the sides it is kept inside are the wider picture's. At 4:3 a
//   bar at the side faded out over a visible enemy, or stood at the 4:3 edge off its enemy.
// - The stage's rooms seen through doorways: 8004FEA8 (from 80057B2C) builds the frustum the
//   doorways are tested against from a camera's field of view and aspect; rooms seen only
//   through a doorway at the side were left out.
// - Texture coordinates from where each vertex is drawn on the screen: C_MTXLightPerspective
//   (801DA638, nine calls, every one with a camera's field of view and aspect), mostly for
//   effects that read the copy of the frame behind them; with the 4:3 aspect they read it
//   further out from the middle than they are drawn, by as much as the picture is widened.
// - The lock-on cursor (800308D4) is the game's 2D, placed at the 4:3 picture's pixels about the
//   screen's middle (its tangent, read from the camera); mtxtag.cpp marks its loads as following
//   the scene and hud.cpp squeezes such parts about the middle, onto what they mark.
// The camera's own framing (8009837C) and the trigger volumes (800A8454) read no field of view.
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
#include <cmath>
#include <cstdint>
#include <string_view>
#include <vector>

#include "enhance.hpp"
#include "build.hpp"
#include "hud.hpp"

namespace billy::enhance {

namespace rt = qilin::rt;
using rt::Cpu;

namespace {

// The wrapped functions, at the running build's places (builds.cpp; looked up once: some run
// for every object drawn).
uint32_t place(std::string_view name, uint32_t& cached) { return cached ? cached : (cached = build::at(name)); }
uint32_t g_set_perspective = 0, g_in_view = 0, g_life_bar = 0, g_doorways = 0, g_screen_texture = 0;
#define kSetPerspective place("game_SetPerspective", g_set_perspective)  // (fov r3, aspect f1, near f2, far f3)
#define kInView place("game_InView", g_in_view)        // (cameras r3, point r4, view point out r5, depth f1, radius f2)
#define kLifeBar place("game_LifeBar", g_life_bar)     // (bar r3, point r4, f1, its width f2): 1 if shown
#define kDoorways place("game_Doorways", g_doorways)   // (frustum out r3, fov r4, aspect f1, near f2, far f3)
#define kScreenTexture place("C_MTXLightPerspective", g_screen_texture)  // (out r3, fov f1, aspect f2, scale and offset f3-f6)
constexpr float kOriginal = 4.0f / 3.0f;           // the shape the unwidened frame is shown at

std::atomic<unsigned> g_distance{1};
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
    std::atomic_thread_fence(std::memory_order_release);  // (the slot marked as being written before its shape changes)
    s.widening.store(widening, std::memory_order_relaxed);
    s.serial.store(serial, std::memory_order_release);
}
float wanted() { return g_wanted.load(std::memory_order_relaxed); }

void extend_depth(Cpu& c, unsigned reg) {
    const unsigned multiplier = g_distance.load(std::memory_order_relaxed);
    const float depth = float(c.ps0[reg]);
    const float extended = depth * float(multiplier);
    if (multiplier > 1 && depth > 0.0f && std::isfinite(extended))
        c.ps0[reg] = c.ps1[reg] = extended;
}

void set_perspective(Cpu& c) {
    extend_depth(c, 3);
    // Every caller loads f1 with lfs, which fills both halves; the setter reads ps0. At 4:3
    // nothing is touched.
    if (wanted() != 1.0f) c.ps0[1] = c.ps1[1] = widened(float(c.ps0[1]));
    rt::wrapped(kSetPerspective)(c);
}

void in_view(Cpu& c) {
    // The test rejects points whose absolute view-space Z exceeds f1.
    extend_depth(c, 1);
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

// An enemy's life bar, its test and its place (8004C128): it reads the current camera's tangent
// (for both the test and the pixels a unit, half the frame width over it) and aspect, and the
// render mode's frame width (for the pixels a unit and the sides it keeps inside). All three
// widened by one factor, the width's own (whole pixels), leave the pixels a unit as they were.
// Nothing it calls reads them; they are put back as it returns.
void life_bar(Cpu& c) {
    const float w = wanted();
    const uint32_t cam = w == 1.0f ? 0 : current_camera(rt::peek32(camera_block()));
    const uint32_t mode = rt::peek32(render_mode());
    const bool in_main = mode >= 0x80000000u && mode <= 0x81800000u - 8;
    const uint16_t width = cam != 0 && in_main ? rt::peek16(mode + 4) : uint16_t(0);
    const uint32_t wide = width != 0 ? widened_width(width, w) : 0;
    if (wide == 0) return rt::wrapped(kLifeBar)(c);
    const float by = float(wide) / float(width);
    const uint32_t tangent = rt::peek32(cam + kCameraTangent), aspect = rt::peek32(cam + kCameraAspect);
    rt::poke32(cam + kCameraTangent, std::bit_cast<uint32_t>(std::bit_cast<float>(tangent) * by));
    rt::poke32(cam + kCameraAspect, std::bit_cast<uint32_t>(std::bit_cast<float>(aspect) * by));
    rt::poke16(mode + 4, uint16_t(wide));
    rt::wrapped(kLifeBar)(c);
    rt::poke16(mode + 4, width);
    rt::poke32(cam + kCameraTangent, tangent);
    rt::poke32(cam + kCameraAspect, aspect);
}

// The frustum the stage's doorways are tested against (8004FEA8; its one caller loads the
// camera's aspect into f1 with lfs) and C_MTXLightPerspective (801DA638; every caller loads a
// camera's aspect into f2 with lfs): the aspect widened as the setter's.
void doorways(Cpu& c) {
    extend_depth(c, 3);
    if (wanted() != 1.0f) c.ps0[1] = c.ps1[1] = widened(float(c.ps0[1]));
    rt::wrapped(kDoorways)(c);
}
void screen_texture(Cpu& c) {
    if (wanted() != 1.0f) c.ps0[2] = c.ps1[2] = widened(float(c.ps0[2]));
    rt::wrapped(kScreenTexture)(c);
}

// The game's 2D: 80217248 loads (8021730C) a matrix that takes screen pixels to the camera's view at a
// fixed depth, its scale from the same aspect (+0x4C) and the render mode's size, so that through the
// perspective projection they land on the same pixels at any aspect. Its draws carry that call's tag
// (mtxtag.cpp: the return address with bit 1 set).
bool screen_space(const gx::Draw& d) { return mtxtag::on_screen(gx::draw_tag(d)); }

const build::Native kWrappers[] = {
    {"game_SetPerspective", set_perspective, "the perspective setter (the cameras' aspect)"},
    {"game_InView", in_view, "the cameras' visibility test (what is drawn at the sides)"},
    {"game_LifeBar", life_bar, "an enemy's life bar (shown and placed at the sides)"},
    {"game_Doorways", doorways, "the frustum the stage's doorways are tested against (rooms at the sides)"},
    {"C_MTXLightPerspective", screen_texture, "C_MTXLightPerspective (texture coordinates from the screen)"},
};

}  // namespace

uint32_t current_camera(uint32_t cameras) {
    if (cameras < 0x80000000u || cameras > 0x81800000u - 0x400) return 0;
    const uint32_t n = rt::peek32(cameras + 0x3E4);
    return n < 4 ? cameras + 0x20 + 0x98 * n : 0;
}

float widened_tangent(float tangent, float widening) { return tangent * widening; }

uint32_t widened_width(uint32_t width, float widening) {
    const long wide = std::lround(double(width) * widening);
    return wide > 0 && wide <= 0xFFFF ? uint32_t(wide) : 0;
}

float widened(float aspect) {
    const float w = wanted();
    return w == 1.0f ? aspect : aspect * w;
}

void set_draw_distance(unsigned multiplier) {
    g_distance.store(std::clamp(multiplier, 1u, 16u), std::memory_order_relaxed);
}

void set_aspect(float aspect, Hud hud) {
    g_wanted.store(std::clamp(aspect / kOriginal, 1.0f, 3.0f), std::memory_order_relaxed);  // 4:1 over 4:3 is 3
    hud::set_place(hud == Hud::edges ? hud::Place::edges : hud == Hud::middle ? hud::Place::middle : hud::Place::stretched);
    hud::set_widening_source(wanted);
    hud::set_shown_sink(frame_shown);
    hud::set_screen_space(screen_space);
    hud::set_follows_world(mtxtag::follows_world);
}

void frame_taken(uint64_t serial) {
    const Shown& s = g_ring[serial % kRing];
    if (s.serial.load(std::memory_order_acquire) != serial) return;  // (not placed: the shape before stands)
    const float widening = s.widening.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    // (Its serial again: the recorder may have begun the slot's next frame, 16 on, in between, and
    // the shape read was that one's.)
    if (s.serial.load(std::memory_order_relaxed) != serial) return;
    g_shown.store(widening, std::memory_order_relaxed);
}

float shown_aspect() { return kOriginal * g_shown.load(std::memory_order_relaxed); }
float widening() { return wanted(); }

std::span<const rt::Provided> replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kWrappers, at);
}

uint32_t camera_block() {
    static const uint32_t a = build::at("game_Cameras");  // (once: any thread may ask)
    return a;
}
uint32_t render_mode() {
    static const uint32_t a = build::at("game_RenderMode");
    return a;
}

}  // namespace billy::enhance
