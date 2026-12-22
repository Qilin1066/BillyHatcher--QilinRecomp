// Frame times: the intervals between frames shown, over a rolling window of
// the last 20 s (by their times, whatever the rate: at 144 or 240 Hz a window
// of a count of frames was 8 or 5 s), and what players compare (average fps,
// 1% and 0.1% lows, the worst frame).
//
// A "low" here is the frame rate of the average of the slowest 1% (or 0.1%)
// of frame times in the window: stricter than the 99th percentile, so one
// bad frame in a thousand shows. Header-only, no locks: one thread adds,
// the same thread asks (the main loop).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <vector>

namespace qilin::host {

class FrameTimes {
public:
    static constexpr size_t kWindow = 8192;      // the most kept: 20 s at up to 400 fps
    static constexpr double kSpanMs = 20000.0;  // the window: the newest frames adding up to this

    struct Summary {
        size_t frames = 0;      // in the window
        double average_ms = 0;  // mean frame time
        double fps = 0;         // 1000 / average_ms
        double low1_fps = 0;    // 1000 / mean of the slowest 1% of frame times
        double low01_fps = 0;   // the same for the slowest 0.1% (at least one frame)
        double worst_ms = 0;    // the slowest frame
    };

    void add(double ms) {
        if (!std::isfinite(ms) || ms <= 0 || ms > std::numeric_limits<float>::max()) return;
        const auto sample = static_cast<float>(ms);
        if (sample == 0) return;  // a positive double can still underflow the stored float
        ring_[next_] = sample;
        next_ = (next_ + 1) % kWindow;
        if (count_ < kWindow) ++count_;
    }
    void clear() { count_ = next_ = 0; }
    size_t size() const { return count_; }

    // The most recent n frame times, oldest first (for a graph).
    std::vector<float> recent(size_t n) const {
        n = std::min(n, count_);
        std::vector<float> out(n);
        for (size_t i = 0; i < n; ++i) out[i] = ring_[(next_ + kWindow - n + i) % kWindow];
        return out;
    }

    Summary summary() const {
        Summary s;
        if (count_ == 0) return s;
        // The newest frames within the span (at least one), newest first.
        std::array<float, kWindow> t;
        size_t n = 0;
        double sum = 0;
        for (; n < count_; ++n) {
            const float ms = ring_[(next_ + kWindow - 1 - n) % kWindow];
            if (n > 0 && sum + ms > kSpanMs) break;
            t[n] = ms, sum += ms;
        }
        const auto end = t.begin() + static_cast<std::ptrdiff_t>(n);
        s.frames = n;
        s.average_ms = sum / double(n);
        s.fps = s.average_ms > 0 ? 1000.0 / s.average_ms : 0;
        const size_t slowest = std::max<size_t>(1, n / 100);
        std::partial_sort(t.begin(), t.begin() + slowest, end, std::greater<float>());
        s.worst_ms = t[0];
        const auto low = [&](size_t per_thousand) {
            const size_t worst = std::max<size_t>(1, n * per_thousand / 1000);
            double w = 0;
            for (size_t i = 0; i < worst; ++i) w += t[i];
            w /= double(worst);
            return w > 0 ? 1000.0 / w : 0.0;
        };
        s.low1_fps = low(10);
        s.low01_fps = low(1);
        return s;
    }

private:
    std::array<float, kWindow> ring_{};
    size_t next_ = 0, count_ = 0;
};

}  // namespace qilin::host
