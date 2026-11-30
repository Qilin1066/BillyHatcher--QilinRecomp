#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace qilin {

// As in Mario Kart, each guest thread keeps a host stack. Only the thread
// holding the guest CPU executes lifted code or accesses guest memory.
class BootHandoff {
    struct Shutdown {};
    struct Slot {
        std::condition_variable wake;
        std::thread worker;
        Slot* previous = nullptr;
        bool running = false;
        bool handoff_failed = false;
        bool finished = false;
    };

    std::mutex lock_;
    std::map<uint32_t, Slot> slots_;
    bool stopping_ = false;

public:
    ~BootHandoff() {
        {
            std::scoped_lock lock(lock_);
            stopping_ = true;
            for (auto& [address, slot] : slots_) slot.wake.notify_one();
        }
        for (auto& [address, slot] : slots_)
            if (slot.worker.joinable()) slot.worker.join();
    }

    // The root thread already has a host stack. A newly selected thread gets
    // one on its first handoff. Subsequent handoffs resume the parked stack.
    bool switch_to(uint32_t from, uint32_t to, std::function<void()> entry) {
        if (from == to) return true;
        std::unique_lock lock(lock_);
        auto& current = slots_[from];
        auto [it, fresh] = slots_.try_emplace(to);
        auto& next = it->second;
        if (next.finished) return false;
        if (fresh) {
            next.worker = std::thread([this, &next, entry = std::move(entry)] {
                try {
                    {
                        std::unique_lock wait_lock(lock_);
                        next.wake.wait(wait_lock, [&] { return next.running || stopping_; });
                        if (stopping_) return;
                    }
                    entry();
                } catch (const Shutdown&) {
                    return;
                }
                std::scoped_lock done_lock(lock_);
                next.finished = true;
                next.previous->handoff_failed = true;
                next.previous->running = true;
                next.previous->wake.notify_one();
            });
        }

        current.running = false;
        current.handoff_failed = false;
        next.previous = &current;
        next.running = true;
        next.wake.notify_one();
        current.wake.wait(lock, [&] { return current.running || stopping_; });
        if (stopping_) throw Shutdown{};
        return !current.handoff_failed;
    }
};

} // namespace qilin
