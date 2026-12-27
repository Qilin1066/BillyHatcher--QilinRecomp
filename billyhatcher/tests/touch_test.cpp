// The Android touch controller's bridge (android_touch.cpp) without Android: what
// the first port's PADRead gets from the touch controls and a physical
// controller together, and when the touch controls give the game nothing.
#include <cstdio>

#include "android_touch.hpp"
#include "touch.hpp"
#include "tuning.hpp"
#include "qilin/host/power_saving.hpp"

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
    check(p.buttons == (kGcA | kGcStart) && p.stick_x == 62 && p.stick_y == -42 && touch::manual_held(),
          "the buttons and the stick touched reach the first port (the stick as a controller's reads)");
    touch::set_input(kGcB, 0, 0, -100, 75);
    p = sample();
    check(p.buttons == kGcB && p.c_x == -68 && p.c_y == 51 && p.stick_x == 0,
          "a camera drag is the C-stick (to 85 at the edge, as a controller's), with a button held");
    touch::set_input(kGcL | kGcR | kGcZ, 0, 0, 0, 0);
    p = sample();
    check(p.buttons == (kGcL | kGcR | kGcZ) && p.l == 255 && p.r == 255, "L and R touched are pressed all the way, with their click");
    touch::set_input(0, 500, -500, -500, 500);
    p = sample();
    check(p.stick_x == 71 && p.stick_y == -71 && p.c_x == -60 && p.c_y == 60, "both sticks at most full tilt, a diagonal no further than straight");
    touch::set_input(0, 10, 0, 3, 0);
    p = sample();
    check(p.stick_x == 19 && p.stick_y == 0 && p.c_x == 0,
          "a slight push goes past the SDK's dead zone (15), as a controller's does; a finger at rest on the centre is the centre");

    touch::set_input(0, 3, -2, 1, 4);
    check(!touch::manual_held(), "a finger resting on a stick's centre isn't held: the game reads the centre");
    touch::set_input(0, 30, 0, 0, 0);
    check(touch::manual_held(), "pushed, it is");
    touch::set_input(kGcA, 20, 0, 0, -10);
    p = sample({true, kGcX, -70, 5, 30, 0, 0, 128});
    check(p.buttons == (kGcA | kGcX) && p.stick_x == -70 && p.stick_y == 5 && p.c_x == 30 && p.c_y == 0 && p.r == 128,
          "with a controller too: the buttons of both, each stick whole from the one tilted further, its trigger as it is");
    touch::set_input(0, 0, 40, 0, 0);
    p = sample({true, 0, 90, 0, 0, 0, 0, 0});
    check(p.stick_x == 90 && p.stick_y == 0, "a touch stick held a little beside a controller's push doesn't make it a diagonal");
    touch::set_input(0, 60, 60, 0, 0);
    p = sample({true, 0, 0, -70, 0, 0, 0, 0});
    check(p.stick_x == 61 && p.stick_y == 61, "the stick tilted further as a whole wins, both its axes together");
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
    // How hot a phone is, and what holds the picture back (power_saving.hpp, tuning.hpp).
    using qilin::host::hot_after;
    check(!hot_after(false, 2) && hot_after(false, 3) && hot_after(true, 2) && !hot_after(true, 1), "hot from severe on, until light again");
    check(what_limits(60, 59.94, 14, 3, 5) == Limit::none && what_limits(45, 59.94, 21, 3, 5) == Limit::graphics &&
              what_limits(40, 59.94, 6, 9, 23) == Limit::processor && what_limits(30, 59.94, 9, 5, 5) == Limit::none && what_limits(0, 59.94, 0, 0, 0) == Limit::none,
          "the readout's word on what is slow");
    return failures ? 1 : 0;
}
