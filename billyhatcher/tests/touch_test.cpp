// The Android touch controller's bridge (android_touch.cpp) without Android: what
// the first port's PADRead gets from the touch controls and a physical
// controller together, and when the touch controls give the game nothing.
#include <cstdio>

#include "android_touch.hpp"
#include "touch.hpp"

namespace touch = billy::android_touch;
using namespace billy;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) ++failures;
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
}
GcPad sample(GcPad pad = {true, 0, 0, 0, 0, 0, 0, 0}) {
    touch::apply(pad);
    return pad;
}
}  // namespace

int main() {
    check(sample().buttons == 0, "nothing reaches the game before the activity has configured and resumed it");
    touch::configure(true);
    touch::set_resumed(true);
    touch::update_ui(false, false);
    check(sample().buttons == 0 && !touch::manual_held(), "no finger down: the pad is left as it is");

    touch::set_input(kGcA | kGcStart, 60, -40, 0, 0);
    GcPad p = sample();
    check(p.buttons == (kGcA | kGcStart) && p.stick_x == 60 && p.stick_y == -40 && touch::manual_held(),
          "the buttons and the stick touched reach the first port");
    touch::set_input(kGcB, 0, 0, -100, 75);
    p = sample();
    check(p.buttons == kGcB && p.c_x == -100 && p.c_y == 75 && p.stick_x == 0, "a camera drag is the C-stick, with a button held");
    touch::set_input(kGcL | kGcR | kGcZ, 0, 0, 0, 0);
    p = sample();
    check(p.buttons == (kGcL | kGcR | kGcZ) && p.l == 255 && p.r == 255, "L and R touched are pressed all the way, with their click");
    touch::set_input(0, 500, -500, -500, 500);
    p = sample();
    check(p.stick_x == 100 && p.stick_y == -100 && p.c_x == -100 && p.c_y == 100, "both sticks are clamped to the desktop pad's full tilt");

    touch::set_input(kGcA, 20, 0, 0, -10);
    p = sample({true, kGcX, -70, 5, 30, 0, 0, 128});
    check(p.buttons == (kGcA | kGcX) && p.stick_x == -70 && p.stick_y == 5 && p.c_x == 30 && p.c_y == -10 && p.r == 128,
          "with a controller too: the buttons of both, each axis from the one tilted further, its trigger as it is");
    check(compose_touch({false, 0, 0, 0, 0, 0, 0, 0}, {true, 0, 0, 0, 0, 0, 0, 0}).connected, "the first port stays connected");

    touch::request_menu();
    touch::update_ui(false, false);
    check(sample().buttons == 0 && !touch::manual_held(), "Settings touched: the controls let go at once, and stay blocked until the menu is handled");
    check(touch::take_menu_request() && !touch::take_menu_request(), "Settings touched once asks for the menu once");
    touch::set_input(kGcA, 0, 0, 0, 0);
    touch::update_ui(true, true);
    check(touch::settings_open() && sample().buttons == 0 && !touch::manual_held(), "the settings menu open: the game gets nothing");
    touch::update_ui(false, true);
    touch::set_input(kGcA, 0, 0, 0, 0);
    check(!touch::settings_open() && sample().buttons == 0, "closed: nothing until everything has been let go");
    touch::update_ui(false, false);
    check(sample().buttons == kGcA, "then the controls work again");

    touch::set_resumed(false);
    check(!touch::manual_held() && sample().buttons == 0, "in the background: everything let go");
    touch::set_resumed(true);
    check(sample().buttons == 0, "in front again: nothing held from before");

    touch::configure(false);
    touch::set_input(kGcB, 100, 100, 100, 100);
    p = sample({true, kGcX, 12, 34, 0, 0, 0, 0});
    check(p.buttons == kGcX && p.stick_x == 12 && p.stick_y == 34 && p.c_x == 0 && !touch::manual_held(),
          "touch controls switched off: a controller's pad is left as it is");
    touch::request_menu();
    check(touch::take_menu_request(), "Settings works with the touch controls switched off");
    return failures ? 1 : 0;
}
