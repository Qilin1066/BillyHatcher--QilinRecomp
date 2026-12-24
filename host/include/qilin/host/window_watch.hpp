// What the window's side decides from time alone, without the system or a GPU, so that it is tested on its
// own (window_watch_test.cpp): how long a lost surface is tried again (SurfaceLoss), what the log says when
// no picture reaches the window (ShowWatch), and whether a window's remembered place can still be reached
// (place_reachable).
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

namespace qilin::host {

// The window's surface lost again and again: the display driver starting again, a display switched off or
// the computer going to sleep takes it for seconds, and a new one can be lost as soon as it is made. Tried
// for half a minute, and more slowly after the fifth; only then is it given up. Time in which nothing was
// tried (the computer asleep, the window minimised) doesn't count.
class SurfaceLoss {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr std::chrono::seconds kPause{5}, kMost{30};
    enum class Next { again, wait, give_up };
    // One was lost: make it again now, or after a tenth of a second, or no more.
    Next lost(Time now) {
        if (losses_ == 0 || now - last_ > kPause) losses_ = 0, since_ = now;
        last_ = now;
        if (++losses_ <= 5) return Next::again;
        return now - since_ > kMost ? Next::give_up : Next::wait;
    }
    // How many in a row, this one with them.
    unsigned losses() const { return losses_; }

private:
    unsigned losses_ = 0;
    Time since_{}, last_{};
};

// Pictures that don't get as far as the window, for the log: each miss costs one picture and is nothing by
// itself, but a window that stayed empty because every one missed left no word of why.
class ShowWatch {
public:
    using Time = std::chrono::steady_clock::time_point;
    // A picture was handed to the display. Returns a line for the log, or "".
    std::string shown(Time now) {
        const bool told = std::exchange(told_, false);
        const double s = std::chrono::duration<double>(now - since_).count();
        missing_ = false, wait_ = kFirstWait;
        if (!told) return {};
        char line[96];
        std::snprintf(line, sizeof line, "pictures reach the window again, after %.1f s", s);
        return line;
    }
    // One wasn't, and why. Said once it has lasted three seconds, five times a run.
    std::string missed(Time now, const std::string& why) {
        if (!std::exchange(missing_, true)) since_ = now, remake_at_ = now + wait_;
        if (told_ || said_ >= 5 || now - since_ < std::chrono::seconds(3)) return {};
        told_ = true, ++said_;
        return "no picture has reached the window for 3 s: " + why;
    }
    // Nothing is to be shown (minimised, in the background): no miss.
    void idle() { missing_ = told_ = false, wait_ = kFirstWait; }
    // The display hands no image back: after two seconds the swapchain is worth making again, then after
    // twice as long each time, a minute at most.
    bool remake(Time now) {
        if (!missing_ || now < remake_at_) return false;
        wait_ = std::min<std::chrono::seconds>(2 * wait_, std::chrono::seconds(60));
        remake_at_ = now + wait_;
        return true;
    }
    // A swapchain was made again at the size it had. Twenty within five seconds: the display refuses each as
    // soon as it's made (said once).
    std::string made_again(Time now, const std::string& why) {
        if (now - made_since_ > std::chrono::seconds(5)) made_since_ = now, made_ = 0;
        if (++made_ != 20 || std::exchange(made_said_, true)) return {};
        return "the window's images were made again 20 times in 5 s at the same size (last answer: " + why + ")";
    }

private:
    static constexpr std::chrono::seconds kFirstWait{2};
    bool missing_ = false, told_ = false, made_said_ = false;
    Time since_{}, remake_at_{}, made_since_{};
    std::chrono::seconds wait_ = kFirstWait;
    uint32_t said_ = 0, made_ = 0;
};

struct Area {
    int x = 0, y = 0, w = 0, h = 0;
};
// Whether a window put back at `x`, `y` (its own top left corner, below the title bar) can still be reached on
// a display whose usable area is `usable`: enough of its top edge there to take hold of its title bar.
constexpr bool place_reachable(int x, int y, int width, const Area& usable) {
    const int left = std::max(x, usable.x), right = std::min(x + width, usable.x + usable.w);
    return right - left >= std::min(width, 100) && y >= usable.y && y <= usable.y + usable.h - 50;
}

}  // namespace qilin::host
