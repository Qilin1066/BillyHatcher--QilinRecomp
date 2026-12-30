// An Android phone's own motor, for touch play without a controller. On the thread SDL's events are read on, each pass;
// `strength` 0-100. It runs out by itself 0.3 s after the last call. Display::rumble_off stops it with the
// controllers'. Elsewhere, and on a device without one, there is none.
#pragma once

#if defined(__ANDROID__)
#include <SDL3/SDL.h>
#endif

namespace qilin::host {

#if defined(__ANDROID__)
inline SDL_Haptic* phone_motor() {  // null: none (opened when first asked for, as long as the program runs)
    static SDL_Haptic* motor = nullptr;
    static bool asked = false;
    if (!asked) {
        asked = true;
        int count = 0;
        SDL_HapticID* ids = SDL_InitSubSystem(SDL_INIT_HAPTIC) ? SDL_GetHaptics(&count) : nullptr;
        for (int i = 0; ids && i < count && !motor; ++i) {
            motor = SDL_OpenHaptic(ids[i]);
            if (motor && !SDL_InitHapticRumble(motor)) SDL_CloseHaptic(motor), motor = nullptr;
        }
        SDL_free(ids);
    }
    return motor;
}
inline bool phone_has_motor() { return phone_motor() != nullptr; }
inline void rumble_phone(bool on, unsigned strength) {
    static bool playing = false;
    static Uint64 again = 0;
    if (!on && !playing) return;
    SDL_Haptic* const motor = phone_motor();
    if (!motor) return;
    const Uint64 now = SDL_GetTicks();
    if (!on || strength == 0) {
        if (playing) SDL_StopHapticRumble(motor);
        playing = false;
    } else if (!playing || now >= again) {  // (each call reaches the system's vibrator service: five a second while it goes on)
        SDL_PlayHapticRumble(motor, float(strength) / 100.0f, 300);
        playing = true, again = now + 200;
    }
}
#else
inline bool phone_has_motor() { return false; }
inline void rumble_phone(bool, unsigned) {}
#endif

}  // namespace qilin::host
