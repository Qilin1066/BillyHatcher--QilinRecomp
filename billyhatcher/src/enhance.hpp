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
// The main thread is about to draw recorded frame `serial` (gx::Frame::serial):
// shown_aspect() is that frame's shape from then on.
void frame_taken(uint64_t serial);
// The shape to show the newest frame taken at: the aspect asked for if it
// holds a 3D scene, else 4:3.
float shown_aspect();
// How many times wider than 4:3 the cameras are asked to be (1 to 3): the
// renderer's columns follow it.
float widening();

// Frames a second above the game's own: `rate`, with the display's refresh
// in Hz for FrameRate::display (0: unknown). The game itself always runs at
// its own 59.94; display and unlimited show pictures between its frames
// (interp.hpp, which this forwards to; main.cpp's loop presents them).
// Not supported yet for this game (interp.cpp's supported(), mtxtag.cpp).
inline bool frame_rate_supported() { return interp::supported(); }
inline void set_frame_rate(FrameRate rate, double display_hz) { interp::set_frame_rate(rate, display_hz); }

// The perspective setter's wrapper (8020CD80), for rt::provide; the plan wraps it.
std::span<const qilin::rt::Provided> replacements();

// For the tests: the aspect the wrapper passes on for the game's `aspect`.
float widened(float aspect);

}  // namespace billy::enhance
