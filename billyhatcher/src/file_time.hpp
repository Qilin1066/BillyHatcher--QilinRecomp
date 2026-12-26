// When a file was last written, by the calendar's clock.
//
// The file clock begins at another moment in each C++ library, and clock_cast isn't in every one. Going by a
// file's age instead ("now" on both clocks, each read and rounded on its own) gives the same file another second
// from one look to the next. The two beginnings are whole minutes apart in every library, so their distance is
// taken once, to the minute: a file then has the same time at every look.
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <system_error>

namespace qilin {

inline std::chrono::microseconds unix_time(std::filesystem::file_time_type time) {
    using namespace std::chrono;
    using FileClock = std::filesystem::file_time_type::clock;
    static const minutes between =
        round<minutes>(system_clock::now().time_since_epoch() - duration_cast<system_clock::duration>(FileClock::now().time_since_epoch()));
    return floor<microseconds>(time.time_since_epoch()) + between;
}

// When a copy in a saves' history was made, in microseconds since 1970: by its name (`named`), but by the file
// when the name says a time to come. The clock was set back since; the copies made after that are named later
// than the ones before them all the same, to keep their order, and only the file has the true time.
inline int64_t kept_at(const std::filesystem::path& copy, int64_t named) {
    using namespace std::chrono;
    if (named <= duration_cast<microseconds>(system_clock::now().time_since_epoch()).count() + 60'000'000) return named;
    std::error_code error;
    const auto written = std::filesystem::last_write_time(copy, error);
    return error ? named : std::clamp<int64_t>(unix_time(written).count(), 0, named);
}

}  // namespace qilin
