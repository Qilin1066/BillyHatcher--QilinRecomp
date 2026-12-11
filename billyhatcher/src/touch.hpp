// The Android touch controller's pad put together with the first port's own
// (android_touch.cpp), apart so that it is checked without Android
// (tests/touch_test.cpp). Each control of either is the game's: buttons from
// both, each stick's axis from whichever is tilted further, and L or R
// touched pressed all the way (with their click, as a full press is).
#pragma once
#include <cstdlib>
#include "input.hpp"
namespace billy {
inline GcPad compose_touch(GcPad physical, const GcPad& touch) {
    const auto further = [](int8_t& to, int8_t from) {
        if (std::abs(int(from)) > std::abs(int(to))) to = from;
    };
    physical.connected = true;
    physical.buttons |= touch.buttons;
    further(physical.stick_x, touch.stick_x);
    further(physical.stick_y, touch.stick_y);
    further(physical.c_x, touch.c_x);
    further(physical.c_y, touch.c_y);
    if (touch.buttons & kGcL) physical.l = 255;
    if (touch.buttons & kGcR) physical.r = 255;
    return physical;
}
}  // namespace billy
