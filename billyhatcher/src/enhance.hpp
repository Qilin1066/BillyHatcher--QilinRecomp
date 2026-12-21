// Enhancements that need the game itself changed (enhance.cpp): a picture wider
// than 4:3; frame rates above the game's own, which are the renderer's pictures
// between frames (interp.hpp) and need the tagged matrix loader in the build.
// The settings menu shows an option disabled, with why, while its *_supported()
// is false.
#pragma once

#include <cstdint>
#include <span>

#include "interp.hpp"
#include "qilin/rt/system.hpp"
#include "settings.hpp"

namespace billy::enhance {

// A picture `aspect` wide (width over height, 4:3 to 4:1): the game's cameras
// show more at the sides (Hor+: the vertical field of view stays) and the HUD
// is placed as `hud` says (hud.hpp). A frame with no 3D scene across the
// screen (menus, movies, loading) is shown 4:3. From the main thread, at start
// and whenever the settings change; cameras set up from then on take it.
inline bool aspect_supported() { return true; }
void set_aspect(float aspect, Hud hud);
void set_draw_distance(unsigned multiplier);
// The main thread is about to draw recorded frame `serial` (gx::Frame::serial):
// shown_aspect() is that frame's shape from then on.
void frame_taken(uint64_t serial);
// The shape to show the newest frame taken at: the aspect asked for if it
// holds a 3D scene, else 4:3.
float shown_aspect();
// How many times wider than 4:3 the cameras are asked to be (1 to 3): the
// renderer's columns follow it.
float widening();

// Frames a second above the game's own: `rate`, with the rate presents are
// made at in Hz (the display's refresh for FrameRate::display, 0: unknown;
// custom's own number). The game itself always runs at its own 59.94; display,
// custom and unlimited show pictures between its frames (interp.hpp, which
// this forwards to; main.cpp's loop presents them).
inline bool frame_rate_supported() { return interp::supported(); }
inline void set_frame_rate(FrameRate rate, double present_hz) { interp::set_frame_rate(rate, present_hz); }

// The wrappers of the perspective setter (8020CD80), the cameras' visibility test (800070E0),
// the life bars' placing (8004C128), the rooms' view through doorways (8004FEA8) and the
// screen copy's texture coordinates (C_MTXLightPerspective, 801DA638), for rt::provide; the
// plan wraps all five, in this order.
std::span<const qilin::rt::Provided> replacements();

// For the tests: the aspect the setter's wrapper passes on for the game's `aspect`.
float widened(float aspect);
// The current camera in the block of cameras at `cameras` (the visibility test's r3), or 0 if
// that isn't one; its tangent across (half its field of view) and its aspect are at these offsets.
uint32_t current_camera(uint32_t cameras);
constexpr uint32_t kCameraTangent = 0x48, kCameraAspect = 0x4C;
// The tangent the visibility test sees, `widening` times wider than 4:3.
float widened_tangent(float tangent, float widening);
// Where the cameras' block and the render mode (a GXRenderModeObj, its frame buffer's width a
// halfword at +4) are kept: pointers in the small data (the running build's game_Cameras and
// game_RenderMode; GEZE8P: 802C4B40 and 802C61BC).
uint32_t camera_block();
uint32_t render_mode();
// The frame buffer width a life bar is placed in while the picture is `widening` times wider:
// `width` times that, to a whole pixel (0 if that doesn't fit the halfword).
uint32_t widened_width(uint32_t width, float widening);

}  // namespace billy::enhance
