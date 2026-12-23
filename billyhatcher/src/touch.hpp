// The Android touch controller's pad put together with the first port's own
// (android_touch.cpp), apart so that it is checked without Android
// (tests/touch_test.cpp). Each control of either is the game's: buttons from
// both, each stick whole (both of its axes) from whichever is tilted further,
// so that a touch stick held a little up beside a controller's stick pushed
// right doesn't turn the controller's direction into a diagonal, and L or R
// touched pressed all the way (with their click, as a full press is).
//
// The touch sticks' -100..100 (how far the finger is from the stick's centre, within a circle) are
// read as a controller's stick is (input_map.hpp's map_gc_pad): a finger resting within 5% of the
// centre is the centre, and past that the stick starts where the SDK's own dead zone (15) ends and
// reaches 100 at the edge (the C-stick 85, as a controller's). Given to the game as they were, the
// first 15% of the touch stick's travel did nothing (inside the SDK's dead zone), and a small push
// moved less than the same on a controller.
#pragma once
#include <algorithm>
#include <cmath>
#include "input.hpp"
namespace billy {
inline void touch_stick(int8_t& x, int8_t& y, float full = 100.0f /* kGcStickFull; the C-stick's kGcCStickFull, 85 */) {
    constexpr float kRest = 0.05f, kDead = 15.0f;  // (kGcStickDead)
    const float fx = float(x) / 100.0f, fy = float(y) / 100.0f, m = std::sqrt(fx * fx + fy * fy);
    if (m <= kRest) {
        x = y = 0;
        return;
    }
    const float reach = kDead + std::min((m - kRest) / (1.0f - kRest), 1.0f) * (full - kDead);
    x = int8_t(std::lround(fx / m * reach));
    y = int8_t(std::lround(fy / m * reach));
}
inline GcPad compose_touch(GcPad physical, GcPad touch) {
    touch_stick(touch.stick_x, touch.stick_y);
    touch_stick(touch.c_x, touch.c_y, 85.0f);
    const auto further = [](int8_t& to_x, int8_t& to_y, int8_t from_x, int8_t from_y) {
        const int to = int(to_x) * to_x + int(to_y) * to_y, from = int(from_x) * from_x + int(from_y) * from_y;
        if (from > to) {
            to_x = from_x;
            to_y = from_y;
        }
    };
    physical.connected = true;
    physical.buttons |= touch.buttons;
    further(physical.stick_x, physical.stick_y, touch.stick_x, touch.stick_y);
    further(physical.c_x, physical.c_y, touch.c_x, touch.c_y);
    if (touch.buttons & kGcL) physical.l = 255;
    if (touch.buttons & kGcR) physical.r = 255;
    return physical;
}
}  // namespace billy
