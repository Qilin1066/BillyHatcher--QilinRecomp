// A player's pad, as the host layer reports it (display.hpp).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace qilin::host {

// The pad's inputs as buttons, by an Xbox pad's names (any SDL gamepad maps
// onto them). The triggers and each stick's four directions count as buttons
// too, past a threshold (display.hpp, set_input_thresholds), so the settings
// can bind them like any other. The keyboard is read key by key (key_down).
enum PadButton : uint32_t {
    kPadUp = 1u << 0, kPadDown = 1u << 1, kPadLeft = 1u << 2, kPadRight = 1u << 3,  // the D-pad
    kPadA = 1u << 4, kPadB = 1u << 5, kPadX = 1u << 6, kPadY = 1u << 7,  // by position: south, east, west, north (face_buttons)
    kPadStart = 1u << 8, kPadBack = 1u << 9, kPadGuide = 1u << 10,
    kPadClick = 1u << 11,  // the mouse's left button
    kPadLB = 1u << 12, kPadRB = 1u << 13,  // the shoulder buttons
    kPadLT = 1u << 14, kPadRT = 1u << 15,  // the triggers
    kPadL3 = 1u << 16, kPadR3 = 1u << 17,  // the sticks, pressed in
    kPadLSUp = 1u << 18, kPadLSDown = 1u << 19, kPadLSLeft = 1u << 20, kPadLSRight = 1u << 21,  // the left stick
    kPadRSUp = 1u << 22, kPadRSDown = 1u << 23, kPadRSLeft = 1u << 24, kPadRSRight = 1u << 25,  // the right stick
    // What some controllers have besides: the extra button in the middle (an Xbox Series pad's Share,
    // a Switch controller's Capture, a PlayStation pad's microphone), the paddles at the back (an
    // Elite pad's, a DualSense Edge's, a Steam Deck's back buttons: P1 and P3 on the right, P2 and P4
    // on the left) and a PlayStation pad's touchpad, pressed.
    kPadMisc = 1u << 26, kPadP1 = 1u << 27, kPadP2 = 1u << 28, kPadP3 = 1u << 29, kPadP4 = 1u << 30, kPadTouchpad = 1u << 31,
};

// The letter printed on a face button, as SDL reports it (SDL_GetGamepadButtonLabel): a letter,
// another shape (a PlayStation pad's), or not known.
enum class FaceLabel : uint8_t { unknown, a, b, x, y, other };

// Which of kPadA, kPadB, kPadX and kPadY a controller's face buttons are, given their letters at
// the south, east, west and north positions. SDL's buttons are by position only (an Xbox pad's
// layout), and the defaults put the GameCube's buttons by position on that layout: A south, B west,
// X east, Y north (settings.cpp, default_controls). That is a GameCube controller's own layout, and
// an Xbox or PlayStation pad keeps it. A Nintendo controller with its letters elsewhere (Switch Pro,
// Joy-Cons: B south, A east, Y west, X north) is read as a GameCube controller by its letters
// instead: each lettered button is the input the GameCube's button of that letter is, so its A plays
// A and its B plays B. Anything else (not four distinct letters) stays by position.
constexpr std::array<uint32_t, 4> face_buttons(const std::array<FaceLabel, 4>& labels /* south, east, west, north */) {
    constexpr std::array<uint32_t, 4> kByPosition{kPadA, kPadB, kPadX, kPadY};
    using L = FaceLabel;
    if (labels == std::array<FaceLabel, 4>{L::a, L::b, L::x, L::y}) return kByPosition;  // an Xbox pad's
    std::array<uint32_t, 4> out{};
    uint32_t seen = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        switch (labels[i]) {
        case L::a: out[i] = kPadA; break;  // where the GameCube's A is: south
        case L::b: out[i] = kPadX; break;  // B: west
        case L::x: out[i] = kPadB; break;  // X: east
        case L::y: out[i] = kPadY; break;  // Y: north
        default: return kByPosition;
        }
        if (seen & out[i]) return kByPosition;  // a letter twice
        seen |= out[i];
    }
    return out;
}

// One controller, as of the last poll: the buttons above, and the analogue
// inputs as the device gives them (no dead zone): sticks -1 to 1 (y up),
// triggers 0 to 1.
struct PadState {
    bool connected = false;
    uint32_t buttons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    uint32_t id = 0;  // the controller's own (SDL_JoystickID), from Display::pad_state
};

}  // namespace qilin::host
