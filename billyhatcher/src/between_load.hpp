// What the GPU can't keep up with of the pictures between the game's frames (main.cpp), given up a step at a time
// and taken back when there is room. They are extra work and nothing of the game's.
//
// Once a second: how many of the game's frames were drawn, and how long the GPU took. A GPU at work nearly all the
// time while the game shows fewer frames than it should, for ten seconds in all, or the game on time and many
// of the pictures between missing for four: they are shown at every second refresh, every third or so, by what they
// cost, or not at all. Taken back after thirty seconds in which the GPU, by its times now, would do the fuller rate
// with a quarter to spare; once each, so that a scene at the edge doesn't switch to and fro. The player's settings
// stay as they are; choosing a frame rate starts afresh (reset).
#pragma once

#include <algorithm>

namespace billy::interp {

class BetweenLoad {
public:
    struct Second {
        unsigned frames = 0;     // the game's frames drawn in it
        double gpu_ms = 0;       // the GPU's time for one, with the pictures after it (0: not timed)
        double tick_hz = 60;     // the game's own rate
        double picture_hz = 60;  // pictures shown a second with those between frames, all of them
        unsigned pictures = 0;   // pictures shown in it, those between frames too
        double picture_ms = 0;   // the GPU's time for one picture between (0: not known)
        bool between = false;    // they are asked for
    };
    // True where share() or off() has changed.
    bool second(const Second& s) {
        if (!s.between) return slow_ = roomy_ = ragged_ = 0, false;
        const double period = 1000.0 / (s.tick_hz > 0 ? s.tick_hz : 60.0);
        const bool timed = s.gpu_ms > 0 && s.frames > 0;
        // (Scenes the game itself draws at half its rate aren't late by the GPU: it isn't busy then.)
        const bool late = double(s.frames) < 0.95 * s.tick_hz, busy = timed && s.gpu_ms * s.frames > kBusyMs;
        // (A second or two of loading in between only takes a little off the count.)
        slow_ = busy && late ? slow_ + 1 : slow_ > 2 ? slow_ - 2 : 0;
        ragged_ = busy && !late && !off_ && s.picture_ms > 0 && s.pictures > 0 && s.pictures < 0.9 * s.picture_hz / share_ ? ragged_ + 1 : 0;
        const auto rate = [&s](unsigned n) { return s.picture_hz / double(std::max(n, 1u)); };
        if (!off_ && (slow_ >= kSlowSeconds || ragged_ >= kRaggedSeconds)) {
            slow_ = roomy_ = ragged_ = 0;
            // The frame itself, less the pictures drawn beside it.
            const double drawn = std::max(0.0, double(s.pictures) / double(std::max(s.frames, 1u)) - 1), own = std::max(0.0, s.gpu_ms - drawn * s.picture_ms);
            unsigned share = share_ + 1;
            while (share < 16 && rate(share) > 1.2 * s.tick_hz && own + (rate(share) / s.tick_hz - 1) * s.picture_ms > 0.8 * period) ++share;
            if (share_ == raised_) kept_ = true;  // (tried again and too much again)
            if (s.picture_ms > 0 && rate(share) > 1.2 * s.tick_hz) share_ = share;
            else off_ = true;
            return true;
        }
        double times = 0;  // the fuller rate's time for the GPU, of what it takes now
        if (off_ && !back_) times = std::max(1.0, rate(share_) / s.tick_hz);  // (a picture between is at most another frame)
        else if (!off_ && share_ > 1 && !kept_ && s.picture_ms > 0 && s.gpu_ms > 0) times = 1.0 + (rate(share_ - 1) - rate(share_)) / s.tick_hz * s.picture_ms / s.gpu_ms;
        roomy_ = times > 0 && timed && !late && s.gpu_ms * times < 0.75 * period ? roomy_ + 1 : 0;
        if (roomy_ < kRoomySeconds) return false;
        roomy_ = slow_ = 0;
        if (off_) off_ = false, back_ = true;
        else raised_ = --share_;
        return true;
    }
    void reset() { *this = BetweenLoad{}; }
    // The pictures come at every so many-th of the refreshes (or of the player's own number).
    unsigned share() const { return share_; }
    bool off() const { return off_; }

private:
    static constexpr unsigned kSlowSeconds = 10, kRoomySeconds = 30, kRaggedSeconds = 4;
    static constexpr double kBusyMs = 850;  // of a second (the rest: waits for the processor's side between frames)
    unsigned slow_ = 0, roomy_ = 0, ragged_ = 0;
    unsigned share_ = 1, raised_ = 0;  // one in so many, and that last tried again
    bool kept_ = false;                // it was too much again: not tried any more
    bool off_ = false, back_ = false;  // taken back once already: not again
};

}  // namespace billy::interp
