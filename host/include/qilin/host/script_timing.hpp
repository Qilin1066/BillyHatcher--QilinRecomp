#pragma once

#include <cmath>

namespace qilin::input {

// Script presses use half-open intervals. A positive duration can still
// round the end down to the start when both are expressed as double seconds.
inline bool valid_press_interval(double start, double duration) {
    const double end = start + duration;
    return start >= 0.0 && duration > 0.0 && std::isfinite(end) && end > start;
}

}  // namespace qilin::input
