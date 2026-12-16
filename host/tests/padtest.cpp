// A controller reaches the game: a virtual Xbox-layout gamepad (SDL's own
// virtual joystick), connected before the window opens as a player's usually
// is, and one connected later. Each press must show in Display::buttons(),
// and each controller at its own place (Display::pad_state).
// Needs a window: skips (exit 77) where there's no display or no Vulkan 1.3.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "qilin/host/display.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

SDL_JoystickID attach_pad(const char* name, Uint16 vendor = 0x045e /* Microsoft */, Uint16 product = 0x0b12 /* Xbox Series controller */) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.vendor_id = vendor;
    desc.product_id = product;
    desc.name = name;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    if (SDL_Joystick* joystick = SDL_OpenJoystick(id)) {
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
        SDL_CloseJoystick(joystick);
    }
    return id;
}

// Poll until the buttons are `want` (events take a pass or two to arrive).
bool reaches(qilin::host::Display& d, uint32_t want) {
    for (int i = 0; i < 50; ++i) {
        d.poll();
        if ((d.buttons() & ~uint32_t(qilin::host::kPadClick)) == want) return true;
        SDL_Delay(5);
    }
    return false;
}
}  // namespace

int main() {
    // It opens a real window, so it runs only where that is asked for: QILIN_WINDOW_TESTS=1, or
    // QILIN_REQUIRE_GRAPHICS=1 (CI under a virtual display). A plain ctest on somebody's desktop skips it.
    if (!std::getenv("QILIN_WINDOW_TESTS") && !std::getenv("QILIN_REQUIRE_GRAPHICS")) {
        std::printf("padtest: opens a window: skipped (set QILIN_WINDOW_TESTS=1 to run it)\n");
        return 77;
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::printf("padtest: no display here (%s): skipped\n", SDL_GetError());
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    // The window is Vulkan: skip where there's no Vulkan loader (a macOS
    // runner without MoltenVK), as vktest does, rather than fail to open it.
    if (!SDL_Vulkan_LoadLibrary(nullptr)) {
        std::printf("padtest: no Vulkan here (%s): skipped\n", SDL_GetError());
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    SDL_Vulkan_UnloadLibrary();
    const SDL_JoystickID first = attach_pad("Virtual Xbox controller");
    if (!first) {
        std::printf("padtest: SDL has no virtual joysticks here: skipped\n");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    SDL_Joystick* j = SDL_OpenJoystick(first);
    qilin::host::Display::Options o;
    o.width = 320, o.height = 180;
    qilin::host::Display d(o);  // SDL_Init again: counted, harmless
    // Controllers are read only while the window has the focus (display.cpp): wait for it, and
    // skip where this session can't give it (another program in front, no window manager), as
    // Punch-Out!!'s and Wii Play's tests do. QILIN_TEST_WAIT_FOCUS waits a minute rather than a second.
    SDL_RaiseWindow(static_cast<SDL_Window*>(d.sdl_window()));
    const int focus_steps = std::getenv("QILIN_TEST_WAIT_FOCUS") ? 6000 : 100;
    for (int i = 0; i < focus_steps && !d.focused(); ++i) {
        d.poll();
        SDL_Delay(10);
    }
    if (!d.focused()) {
        std::puts("padtest: the test window cannot receive focus here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }

    namespace h = qilin::host;
    check(reaches(d, 0), "connected before the window: nothing held");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA), "A (south) reaches the game: the pad was opened at start-up");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, true);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    check(reaches(d, h::kPadB | h::kPadRB), "B and RB together");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, -32767);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 32767);
    check(reaches(d, h::kPadLSLeft | h::kPadRT), "the left stick's direction and the trigger as buttons");
    check(d.pad_state(0).lx < -0.99f && d.pad_state(0).rt > 0.99f && d.pad_state(0).ly == 0.0f, "and as they are: the stick and the trigger all the way");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    check(reaches(d, 0), "let go");

    // Join a second controller while the first remains attached.
    const SDL_JoystickID second = attach_pad("Second virtual controller");
    SDL_Joystick* j2 = SDL_OpenJoystick(second);
    SDL_SetJoystickVirtualButton(j2, SDL_GAMEPAD_BUTTON_EAST, true);
    check(reaches(d, h::kPadB), "second controller joins");
    check(d.pad_state(0).buttons == 0 && d.pad_state(1).buttons == h::kPadB, "independent player inputs");
    const auto info = d.controllers();
    const auto key_for = [&](SDL_JoystickID id) { for (const auto& pad : info) if (pad.id == id) return pad.key; return std::string{}; };
    const auto key1 = key_for(first), key2 = key_for(second);
    check(!key1.empty() && !key2.empty() && key1 != key2, "distinct device identities");
    d.set_player_controllers({key2, key1, "", ""});
    check(d.pad_state(0).buttons == h::kPadB && d.pad_state(1).buttons == 0, "explicit assignments swap players");
    d.set_player_controllers({});
    SDL_CloseJoystick(j); SDL_DetachVirtualJoystick(first);
    check(reaches(d, h::kPadB) && !d.pad_connected(0) && d.pad_state(1).buttons == h::kPadB,
          "unplugging player one does not promote player two");
    const SDL_JoystickID returned = attach_pad("Virtual Xbox controller");
    j = SDL_OpenJoystick(returned);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA | h::kPadB) && d.pad_state(0).buttons == h::kPadA && d.pad_state(1).buttons == h::kPadB,
          "reconnected controller reclaims its original slot");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(j2, SDL_GAMEPAD_BUTTON_EAST, false);
    d.set_input_thresholds(25, 25);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 10000);
    check(reaches(d, h::kPadLSRight), "custom press threshold");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 7500);
    check(reaches(d, h::kPadLSRight), "hysteresis holds through jitter");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    check(reaches(d, 0), "hysteresis releases at centre");
    SDL_CloseJoystick(j); SDL_DetachVirtualJoystick(returned);
    SDL_CloseJoystick(j2); SDL_DetachVirtualJoystick(second);

    // A Switch Pro controller: SDL labels its south button B and its east A (pad.hpp, face_buttons),
    // and each lettered button is the GameCube's of that letter.
    d.set_player_controllers({});
    const SDL_JoystickID nintendo = attach_pad("Virtual Switch Pro controller", 0x057e, 0x2009);
    SDL_Joystick* jn = SDL_OpenJoystick(nintendo);
    SDL_Gamepad* labels = SDL_OpenGamepad(nintendo);
    const bool bayx = labels && SDL_GetGamepadButtonLabel(labels, SDL_GAMEPAD_BUTTON_SOUTH) == SDL_GAMEPAD_BUTTON_LABEL_B &&
                      SDL_GetGamepadButtonLabel(labels, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A;
    if (labels) SDL_CloseGamepad(labels);
    if (!bayx) {
        std::printf("padtest: SDL doesn't label this virtual controller as a Switch one: its check skipped\n");
    } else {
        SDL_SetJoystickVirtualButton(jn, SDL_GAMEPAD_BUTTON_EAST, true);
        check(reaches(d, h::kPadA), "a Switch controller's A (east) is the GameCube's A");
        SDL_SetJoystickVirtualButton(jn, SDL_GAMEPAD_BUTTON_EAST, false);
        SDL_SetJoystickVirtualButton(jn, SDL_GAMEPAD_BUTTON_SOUTH, true);
        check(reaches(d, h::kPadX), "its B (south) is the input the GameCube's B is by default (pad X)");
        SDL_SetJoystickVirtualButton(jn, SDL_GAMEPAD_BUTTON_SOUTH, false);
        check(reaches(d, 0), "and let go");
    }
    SDL_CloseJoystick(jn); SDL_DetachVirtualJoystick(nintendo);

    std::printf("padtest: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
