// A controller reaches the game: a virtual Xbox-layout gamepad (SDL's own
// virtual joystick), connected before the window opens as a player's usually
// is, and one connected later. Each press must show in Display::buttons(),
// and each controller at its own place (Display::pad_state); a press, or a trigger's squeeze, let go
// again before the poll still counts for one poll.
// Runs headless by default: SDL's offscreen video driver (a window that is never shown, on a
// Vulkan headless surface), with the keyboard focus given to it as a video driver gives it, so a
// plain ctest needs no desktop and steals no focus. QILIN_WINDOW_TESTS=1 (or QILIN_REQUIRE_GRAPHICS,
// CI under a virtual display) uses a real window instead. Skips (exit 77) without Vulkan 1.3.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"  // (the Vulkan types, for the extension check)

// This test links the pinned SDL static library: focus is given at the point its video drivers
// give it, for the offscreen window, which no window manager activates. Display still applies its
// own focus rule.
extern "C" bool SDL_SetKeyboardFocus(SDL_Window* window);

namespace {
// Whether the Vulkan loader SDL loaded offers an instance extension.
bool has_instance_extension(const char* name) {
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    const auto list = get ? reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(get(nullptr, "vkEnumerateInstanceExtensionProperties")) : nullptr;
    uint32_t n = 0;
    if (!list || list(nullptr, &n, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> extensions(n);
    if (list(nullptr, &n, extensions.data()) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::strcmp(extensions[i].extensionName, name) == 0) return true;
    return false;
}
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

// A display made anew in another's place, as after a lost graphics device: the controllers stay open,
// each with its id, and the players keep them in the order they joined.
void another_display() {
    qilin::host::Display::Options o;
    o.width = 320, o.height = 180;
    auto d = std::make_unique<qilin::host::Display>(o);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);  // (main's own start: only the display's is left, as in the game)
    const SDL_JoystickID one = attach_pad("Kept controller one", 0x1209, 0x7101), two = attach_pad("Kept controller two", 0x1209, 0x7102);
    if (!one || !two) return (void)SDL_InitSubSystem(SDL_INIT_GAMEPAD);  // (no virtual joysticks here: main says so)
    const auto has = [&](SDL_JoystickID id) {
        for (const auto& pad : d->controllers())
            if (pad.id == id) return true;
        return false;
    };
    SDL_Joystick *j1 = SDL_OpenJoystick(one), *j2 = SDL_OpenJoystick(two);
    SDL_RaiseWindow(static_cast<SDL_Window*>(d->sdl_window()));
    for (int i = 0; i < 100 && !d->focused(); ++i) {
        d->poll();
        SDL_Delay(10);
    }
    if (d->focused()) {
        for (SDL_Joystick* j : {j2, j1}) {  // the second joins first
            SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, true);
            check(reaches(*d, qilin::host::kPadB), "a controller joins");
            SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, false);
            check(reaches(*d, 0), "and lets go");
        }
        const auto same = [&](const char* when) {
            check(has(one) && has(two), when);
            check(d->player_controller_name(0) == "Kept controller two" && d->player_controller_name(1) == "Kept controller one", when);
            check(d->joined_pads() == 2, when);
        };
        same("two controllers, the second as player one");
        for (int k = 0; k < 2; ++k) {
            // The wait for a graphics card between the two: the window answers, and its close button ends the wait.
            if (k == 1) {
                SDL_Event close{};
                close.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&close);
                check(d->wait_for_card([](unsigned) { return true; }) == qilin::host::Display::CardWait::Closed, "closed while waiting for a card");
            }
            d->leave_pads();
            d.reset();
            check(SDL_JoystickConnected(j1) && SDL_JoystickConnected(j2), "the controllers go on without a display");
            d = std::make_unique<qilin::host::Display>(o);
            d->poll();
            same("the next display has them with their ids and places");
        }
        SDL_RaiseWindow(static_cast<SDL_Window*>(d->sdl_window()));
        for (int i = 0; i < 100 && !d->focused(); ++i) {
            d->poll();
            SDL_Delay(10);
        }
        SDL_SetJoystickVirtualButton(j1, SDL_GAMEPAD_BUTTON_EAST, true);
        check(reaches(*d, qilin::host::kPadB) && d->pad_state(1).buttons == qilin::host::kPadB && d->pad_state(0).buttons == 0,
              "and a press is that of the same player");
        SDL_SetJoystickVirtualButton(j1, SDL_GAMEPAD_BUTTON_EAST, false);
    }
    check(SDL_InitSubSystem(SDL_INIT_GAMEPAD), "SDL's gamepads for the rest of the test");
    SDL_CloseJoystick(j1), SDL_CloseJoystick(j2);
    SDL_DetachVirtualJoystick(one), SDL_DetachVirtualJoystick(two);
    d->poll();
    check(!has(one) && !has(two), "unplugged after it, they are gone");
}
}  // namespace

int main() {
    // A real window only where that is asked for: QILIN_WINDOW_TESTS=1, or QILIN_REQUIRE_GRAPHICS=1
    // (CI under a virtual display). Otherwise the offscreen driver: nothing is shown on somebody's desktop.
    const bool headless = !std::getenv("QILIN_WINDOW_TESTS") && !std::getenv("QILIN_REQUIRE_GRAPHICS");
    if (headless) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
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
    // The offscreen window's surface is VK_EXT_headless_surface, which Mesa's drivers have and
    // most Windows drivers don't: without it the window couldn't be made and the test failed (a
    // fatal stop in Display) rather than being skipped. QILIN_WINDOW_TESTS=1 runs it in a window.
    if (headless && !has_instance_extension("VK_EXT_headless_surface")) {
        std::puts("padtest: this Vulkan has no headless surface (VK_EXT_headless_surface): skipped (QILIN_WINDOW_TESTS=1 uses a window)");
        SDL_Vulkan_UnloadLibrary();
        return 77;
    }
    SDL_Vulkan_UnloadLibrary();
    another_display();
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
    if (headless) SDL_SetKeyboardFocus(static_cast<SDL_Window*>(d.sdl_window()));
    const int focus_steps = std::getenv("QILIN_TEST_WAIT_FOCUS") ? 6000 : 100;
    for (int i = 0; i < focus_steps && !d.focused(); ++i) {
        d.poll();
        SDL_Delay(10);
    }
    if (!d.focused()) {
        // A session that can't give a window the focus (another program in front, a desktop that
        // isn't shown): given as the offscreen window's is, so the controller checks still run.
        SDL_SetKeyboardFocus(static_cast<SDL_Window*>(d.sdl_window()));
        for (int i = 0; i < 20 && !d.focused(); ++i) {
            d.poll();
            SDL_Delay(10);
        }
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

    // A press and its release both before the poll (a quick tap): SDL's held state is up again by
    // then; the press still counts, for that poll only. (It was lost.)
    {
        SDL_Event tap{};
        tap.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        tap.gbutton.which = first;
        tap.gbutton.button = SDL_GAMEPAD_BUTTON_NORTH;
        tap.gbutton.down = true;
        check(SDL_PushEvent(&tap), "queue a press");
        tap.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
        tap.gbutton.down = false;
        check(SDL_PushEvent(&tap) && d.poll(), "and its release, before the poll");
        check((d.buttons() & h::kPadY) && (d.pad_state(0).buttons & h::kPadY), "a quick tap reaches the game and the controller's place");
        check(d.poll() && !(d.buttons() & h::kPadY) && !(d.pad_state(0).buttons & h::kPadY), "and is gone at the next poll");
        SDL_Event squeeze{};
        squeeze.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        squeeze.gaxis.which = first;
        squeeze.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
        squeeze.gaxis.value = 30000;
        check(SDL_PushEvent(&squeeze), "queue a trigger squeezed");
        squeeze.gaxis.value = 0;
        check(SDL_PushEvent(&squeeze) && d.poll(), "and let go, before the poll");
        check((d.buttons() & h::kPadLT) && d.pad_state(0).lt > 0.8f && d.pad_state(0).rt == 0.0f,
              "a quick squeeze reaches the game as the button and as its travel");
        check(d.poll() && !(d.buttons() & h::kPadLT) && d.pad_state(0).lt == 0.0f, "and is gone at the next poll");
    }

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

    {
        // A phone's or tablet's app sent to the background and back: SDL tells only its event watches, which may be all the
        // app still runs. (Those calls are its own, on every system.)
        int kept = 0;
        d.set_background_step([&] { ++kept; });
        SDL_OnApplicationWillEnterBackground();
        SDL_OnApplicationDidEnterBackground();
        check(d.in_background() && kept == 1, "leaving the front: what is only in memory is kept at once, and once");
        d.poll();
        check(d.in_background(), "... and it is still away after the next poll");
        SDL_OnApplicationWillEnterForeground();
        SDL_OnApplicationDidEnterForeground();
        check(!d.in_background(), "in front again");
        d.poll();
        check(!d.in_background() && kept == 1, "... and after the next poll");
        d.set_background_step({});
    }

    std::printf("padtest: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
