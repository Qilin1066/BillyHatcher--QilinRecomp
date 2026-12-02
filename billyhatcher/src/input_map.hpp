// From a player's inputs to a GameCube controller (input.hpp's GcPad): the
// settings' bindings applied to one controller, the keyboard and the mouse,
// and the scripts that play a port in runs without a player. No SDL, no
// window: the main loop hands in what the display read (input_test.cpp).
//
// What the game is given is a controller as the console's serial interface
// reports it, before the SDK's PADClamp: a stick at rest reads 0, and past the
// player's dead zone it starts where the SDK's own dead zone (15) ends and
// reaches 100 at the edge, a little past the SDK's limit (72 + 15), so a worn
// stick still reaches full lock. A trigger runs from the SDK's dead zone (30)
// to 220, with its click (the L or R button) past the settings' threshold.
// A key or a button on an analogue control is the whole way.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "input.hpp"
#include "qilin/host/pad.hpp"
#include "settings.hpp"

namespace billy {

inline constexpr int kGcStickFull = 100, kGcStickDead = 15, kGcTriggerDead = 30, kGcTriggerFull = 220;

// A binding with its key looked up (the display's key code; -1: no such key).
struct BoundInput {
    Binding::Kind kind = Binding::kPad;
    uint32_t pad = 0;
    int key = -1;
};
struct BoundControls {
    std::vector<BoundInput> controls[kControlCount];
    bool has_keys = false;  // a key or the mouse plays this port: it is always connected
};

// What a port's pad isn't: the keyboard and the mouse, as of the last poll.
struct KeySource {
    std::function<bool(int)> key_down;  // by key code; null: no keyboard
    bool mouse = false;                 // the left button
};

// One port's controller from its bindings. `clicks` keeps the triggers'
// clicks between calls (bit 0 L, bit 1 R), for their release 5 points below
// the press. `connected` is the caller's to set.
GcPad map_gc_pad(const BoundControls& bound, const qilin::host::PadState& pad, const KeySource& keys, unsigned stick_deadzone,
                 unsigned trigger_threshold, uint8_t& clicks);

// The console's reset button (the settings' [controls] reset): held while any
// of its inputs is, a pad's input on any connected controller of `pads`.
bool reset_held(const std::vector<BoundInput>& bound, const qilin::host::PadState* pads, unsigned count, const KeySource& keys);

// A script for one port (BILLY_INPUT for the first, BILLY_INPUT2 to BILLY_INPUT4):
// items separated by commas, each `what@seconds` or `what@seconds+duration`
// (0.2 s without one), in seconds of game time, either followed by *count/gap
// for that many presses `gap` seconds apart:
//   A B X Y Z L R Start Up Down Left Right   a button (L and R: the trigger all the way, with its click)
//   Stick:x:y   C:x:y                        a stick held there, -128 to 127 each way (y up)
//   LT:n   RT:n                              a trigger at n, 0 to 255, without its click
//   Walk:deg[:n]                             the stick held toward a direction in the game's world,
//                                            degrees from +z toward +x, whatever the camera's
//                                            heading (n: how far, 100 without one); untouched
//                                            while the game has no camera
//   Reset                                    the console's reset button (script_reset), whichever port's script
// "Start@12,A@14.5,Stick:-100:0@20+3,R@20+3,B@30*5/1.5".
struct ScriptStep {
    double at = 0, duration = 0.2;
    uint16_t buttons = 0;
    bool stick = false, c = false, lt = false, rt = false, reset = false, walk = false;
    int8_t x = 0, y = 0;
    float yaw = 0;  // Walk: radians from +z toward +x; x is how far
    uint8_t trigger = 0;
};
// False, with `error`, for an item that doesn't read.
bool parse_input_script(const std::string& text, std::vector<ScriptStep>& out, std::string& error);
// The steps due at `now`, onto `pad`. `heading`: the camera's on the ground (x, z,
// normalised; mtxtag::camera_heading), for Walk; null: none.
void apply_input_script(const std::vector<ScriptStep>& script, double now, GcPad& pad, const float* heading = nullptr);
// Whether the script holds the reset button at `now`.
bool script_reset(const std::vector<ScriptStep>& script, double now);

}  // namespace billy
