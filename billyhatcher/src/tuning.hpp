// What holds the picture back, for the F3 readout: said in words, with what helps, so a player needn't
// read it out of the milliseconds.
#pragma once

namespace billy {

enum class Limit { none, graphics, processor };

// From a second's figures: the game's frames drawn, its own rate, and the milliseconds a frame took the
// graphics (with the pictures after it), the game's thread and the drawing thread. Fewer frames than the
// game's rate alone say nothing (a game may draw every second one by itself): one of the three must have
// been at work nearly all the second.
constexpr Limit what_limits(unsigned frames, double field_hz, double gpu_ms, double game_ms, double draw_ms) {
    constexpr double busy = 850;
    if (frames == 0 || double(frames) >= 0.95 * field_hz) return Limit::none;
    if (gpu_ms * frames > busy) return Limit::graphics;
    return (game_ms > draw_ms ? game_ms : draw_ms) * frames > busy ? Limit::processor : Limit::none;
}
constexpr const char* limit_text(Limit l) {
    return l == Limit::graphics    ? "The graphics are the limit: a lower render resolution or less anti-aliasing helps"
           : l == Limit::processor ? "The processor is the limit: a lower resolution won't help; close other programs"
                                   : "";
}

}  // namespace billy
