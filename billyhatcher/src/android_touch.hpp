// Android: the touch controller over the game (tools/player-kit/android:
// GameActivity, TouchControls, TouchLayout) for the first controller port, and
// its Settings button. The Java side writes through JNI (android_touch.cpp's
// end); the guest's PADRead (pad.cpp) and the main loop (main.cpp) read.
#pragma once
#include "input.hpp"
namespace billy::android_touch {
// The guest's thread, at PADRead: the touch controller added to port 0's pad,
// unless it is switched off, the app is in the background, or the settings
// menu is open or was asked for.
void apply(GcPad& pad);
// The main thread, after the menu's tick: whether the menu is open (or
// opening), and whether the game is to get no input (the menu, or the wait
// for everything to be let go after it).
void update_ui(bool settings, bool blocked);
bool take_menu_request();  // the Settings button was touched since the last call
bool enabled();            // the touch controls are switched on
bool manual_held();        // a touch control is held (main.cpp's wait after the menu)
// The Java side's (JNI).
void set_input(int buttons, int x, int y, int c_x, int c_y);  // sticks -100..100
void configure(bool touch);                                    // the launcher's "Use touch controls"
void set_resumed(bool resumed);
bool settings_open();
void request_menu();
}  // namespace billy::android_touch
