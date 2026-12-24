// Threads started while a game runs that it can do without. std::thread throws std::system_error
// where the system has no thread to give; the caller catches it and goes on another way. start_thread
// starts one, or refuses as the system would where a test asks for that. try_thread is the same for
// a caller that only wants to know. needed_thread is for one the game can't do without: it asks
// again for a while (a PC short of memory often has some a moment later), then ends the program
// with the reason.
#pragma once

#include <atomic>
#include <chrono>
#include <system_error>
#include <thread>
#include <utility>

#include "qilin/rt/system.hpp"

namespace qilin::rt {

inline std::atomic<int> g_refuse_threads{0};  // (tests) so many of the next starts are refused

template <class F, class... Args>
std::thread start_thread(F&& f, Args&&... args) {
    if (g_refuse_threads.load(std::memory_order_relaxed) > 0 && g_refuse_threads.fetch_sub(1, std::memory_order_relaxed) > 0)
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), "start_thread");
    return std::thread(std::forward<F>(f), std::forward<Args>(args)...);
}

// The thread started into `to`, or false: the caller does the work itself, or leaves it.
template <class F>
bool try_thread(std::thread& to, const F& f) {
    try {
        to = start_thread(f);
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}

template <class F>
std::thread needed_thread(const char* what, const F& f) {
    std::thread t;
    for (int tries = 0; tries < 100; ++tries) {  // (five seconds)
        if (try_thread(t, f)) return t;
        if (tries == 0) log("the system has no thread to give for %s: asked again", what);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    fatal(nullptr, "the system can't start a thread the game needs (%s), usually for want of memory: close other programs, then start the game again", what);
}

}  // namespace qilin::rt
