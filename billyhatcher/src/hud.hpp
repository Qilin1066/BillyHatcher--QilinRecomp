// A frame on a picture wider than the game drew it for (hud.cpp): whether it is
// shown wide at all (it holds a 3D scene across the screen), and if so its flat
// parts squeezed back to their own proportions about a point that depends on
// where they are; if not, any camera widened in it narrowed back. Only gx.hpp
// is needed, so the recorder's tests link it without the game's wrappers
// (enhance.cpp gives it the widening).
#pragma once

#include <cstdint>

#include "gx.hpp"

namespace billy::hud {

// Where flat parts go: kept at the nearer side of their view (a part in the
// middle third goes with the middle), all in the middle 4:3, or left stretched.
// The settings' Hud, in its order.
enum class Place : uint8_t { edges, middle, stretched };
void set_place(Place p);

// How many times wider than 4:3 the game's cameras are being set up (1:
// nothing to do). Asked once per frame, on the thread that records.
void set_widening_source(float (*source)());
// Told, for each frame placed, how many times wider than 4:3 it is to be shown
// (1 or the widening): with the frame's serial (gx::Frame::serial).
void set_shown_sink(void (*sink)(uint64_t serial, float widening));

// Whether a flat draw follows something in the 3D scene (a mark over an
// object, placed by the game at the 4:3 picture's pixels): such a part is
// squeezed about its view's middle, whatever the place, which puts it where
// what it marks is drawn. The recorder's matrix contexts answer this
// (interp.hpp's mtxtag::follows_world); without a source, nothing does.
void set_follows_world(bool (*source)(const gx::Frame&, const gx::Draw&));
// Whether a perspective draw is flat drawing in disguise: through a matrix that
// takes screen coordinates to the camera's view at a fixed depth (enhance.cpp: the
// game's 2D). Such draws are measured and squeezed as flat ones, and are no scene.
void set_screen_space(bool (*source)(const gx::Draw&));
// Whether a draw whose matrix's load is tagged `tag` is one of those (the recorder keeps no run of them).
bool in_screen_space(uint32_t tag);

// BILLY_HUD_LOG=<seconds>[:<frames>] (development): the frames recorded from that time of the
// game (1 without a count, 8 at most) logged to stderr draw by draw, as place() measures them:
// each draw's view and extent in EFB pixels, flat or not, and what was made of it (left alone
// as filling its view or as an effect's work area, or squeezed about an anchor). `seconds` is
// the game's clock, which only the game side can read: its source is given here.
void set_log_clock(double (*seconds)());

// A finished frame, before it goes to the renderer: shown wide or not, and
// its draws placed for that. Returns the widening it is shown at.
float place(gx::Frame& frame);

// The HUD moved in from the screen's edges (the settings' custom placement):
// parts at a side of their view moved toward its middle by `across` of the
// view's width, and those also in its top or bottom third by `down` of its
// height (fractions, 0 to 0.25; 0, 0: where the game puts them). Only in
// frames holding a scene (play), at any shape (4:3 too).
void set_insets(float across, float down);
// The rule for that, in EFB pixels: the move (dx, dy) of a part spanning
// [x0, x1] and [y0, y1] in a view spanning [left, right] and [top, bottom];
// false if it stays (it fills the view's width, is in the middle third across,
// or reaches the middle from a side, as anchor_of keeps it about the middle).
bool inset_of(float left, float right, float top, float bottom, float x0, float x1, float y0, float y1, float across, float down,
              float& dx, float& dy);

// The rule itself, in EFB pixels: where a part spanning [x0, x1] in a view
// spanning [left, right] is squeezed about; false if it's left as it is (the
// HUD is stretched and it marks nothing in the scene). One that fills its view
// (fills_view) isn't asked about.
bool anchor_of(Place p, float left, float right, float x0, float x1, bool follows_world, float& anchor);

// Whether a part spanning [x0, x1] and [y0, y1] fills its view, which leaves it as the game drew
// it (stretched with the picture): nine tenths of the width or more, and reaching both sides (to
// within a pixel) or half the height (a fade, a letterbox bar, a backdrop). A part as wide but
// short of the sides and the height is a panel (a dialogue box): the HUD's, kept about the middle.
bool fills_view(float left, float right, float top, float bottom, float x0, float x1, float y0, float y1);

// A perspective projection whose x scale is `p00` and y scale `p11`, drawn in a
// viewport `width` by `height`: whether it is a camera the perspective setter
// widened by `widening` (its aspect nearer the viewport's times the widening
// than the viewport's own).
bool was_widened(float p00, float p11, float width, float height, float widening);

}  // namespace billy::hud
