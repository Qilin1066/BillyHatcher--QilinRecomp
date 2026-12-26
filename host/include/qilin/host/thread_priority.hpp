// The threads a picture waits for, ahead of what else the computer does, without any rights of the player's:
//   Windows  nothing here for the game's threads (the whole program runs above normal); the clock's highest;
//   macOS, iPadOS  the class for what the user waits for (user-interactive);
//   Android  the priority the system gives its own drawing, and a performance hint session, by which the system
//            gives the threads the cores and clocks their work needs;
//   Linux    where the player's limits allow it, directly; otherwise through the desktop (RealtimeKit, or its
//            portal), which grants it to the user at the screen; and for the clock a short time slice (Linux 6.12),
//            with which it comes to its turn sooner and needs nobody's leave.
// QILIN_PRIORITY=normal turns all of it off.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace qilin::host {

enum class ThreadRole {
    game,   // makes the pictures: much work, all of it due at the next one
    clock,  // sleeps but for a moment at each deadline
};

// QILIN_PRIORITY isn't "normal".
bool priorities_raised();

// For the calling thread, once (again: nothing). True if the system took it. A thread of the game's joins the
// performance session too, and leaves it when it ends.
bool raise_this_thread(ThreadRole role);

// Linux: from here on a refused raise is asked of the desktop (SDL's way there). Before the first raise; called by the
// games, and not by the tests, which have no desktop to ask. Elsewhere nothing.
void raise_through_desktop();
void set_desktop_raise(bool (*raise)(int64_t thread, int nice));

// Android: once a vertical blank of the console's, `period_ns` long: what the busiest of the game's threads worked since
// the last is told to the system. Any thread, one at a time. Elsewhere nothing.
void report_game_work(int64_t period_ns);

// How often the desktop is asked. It serves only so many threads of a user, and so many requests in 20 seconds (25 of
// each, where the distribution hasn't changed it), the sound server's among them: half are left alone. And after a
// refusal it isn't asked again: the answer would be the same.
class DesktopBudget {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr int kThreads = 12, kAsks = 12;
    static constexpr std::chrono::seconds kWindow{20};
    bool may_ask(Clock::time_point now) {
        if (refused_ || threads_ >= kThreads) return false;
        if (asks_ == 0 || now - since_ >= kWindow) since_ = now, asks_ = 0;
        if (asks_ >= kAsks) return false;
        ++asks_;
        return true;
    }
    void answered(bool granted) { granted ? void(++threads_) : void(refused_ = true); }
    void ended() { threads_ = std::max(threads_ - 1, 0); }

private:
    Clock::time_point since_{};
    int threads_ = 0, asks_ = 0;
    bool refused_ = false;
};

}  // namespace qilin::host
