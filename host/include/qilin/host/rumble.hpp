// A controller's rumble as SDL is asked for it (display.cpp's rumble_pad), apart so that it is
// checked without a controller (host/tests/frame_times_test.cpp).
//
// SDL's rumble runs for a set time: while it's on, it is asked for again every 100 ms, so a
// program that stops stops the rumble. What the controller last took is kept: a controller that
// refuses (one without motors, a Bluetooth link that drops the write) was asked again at every
// call, each game frame, and some answer only after a wait on their link. A refused start is
// asked again 100 ms later; a refused stop sooner (20 ms), and a refused start never delays a
// stop. After a refusal what the controller does isn't known (a start whose answer was lost can have
// started it): a stop is sent then too, for half a second at the most, as one without motors refuses
// every stop as well. (As Toy Commander's and Mario Kart QilinRecomp's hosts.)
#pragma once

#include <cstdint>

namespace qilin::host {

class RumbleOutput {
public:
    // `now` in milliseconds; `send(low, high)` asks the controller, true if it took it.
    template <class Send>
    void update(uint64_t now, uint16_t low, uint16_t high, Send send) {
        const bool active = low || high;
        if (!uncertain_ && low == low_ && high == high_ && (!active || now < renew_at_)) return;
        uint64_t& retry_at = active ? retry_start_at_ : retry_stop_at_;
        if (now < retry_at) return;
        if (send(low, high)) {
            low_ = low, high_ = high;
            renew_at_ = now + 100;
            retry_start_at_ = retry_stop_at_ = 0;
            uncertain_ = false;
        } else {
            retry_at = now + (active ? 100 : 20);
            if (active) uncertain_ = true, stops_left_ = 25;
            else if (uncertain_ && !low_ && !high_ && --stops_left_ == 0) uncertain_ = false;
        }
    }
    // The controller was last told to rumble (and took it, or may have).
    bool on() const { return uncertain_ || low_ || high_; }

private:
    bool uncertain_ = false;
    unsigned stops_left_ = 0;
    uint16_t low_ = 0, high_ = 0;
    uint64_t renew_at_ = 0, retry_start_at_ = 0, retry_stop_at_ = 0;
};

}  // namespace qilin::host
