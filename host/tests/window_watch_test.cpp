// window_watch.hpp: a lost surface tried for half a minute, the log's word on pictures that don't arrive,
// and a remembered place that no display shows any more.
#include "qilin/host/window_watch.hpp"

#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}
}  // namespace

int main() {
    using namespace qilin::host;
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::now();
    using Next = SurfaceLoss::Next;
    {
        SurfaceLoss s;
        bool again = true;
        for (int i = 0; i < 5; ++i) again = again && s.lost(t0 + i * 1ms) == Next::again;
        check(again, "the first five losses: made again at once");
        bool waits = true;
        for (int i = 0; i < 290; ++i) waits = waits && s.lost(t0 + 1s + i * 100ms) == Next::wait;
        check(waits, "then for half a minute, more slowly");
        check(s.lost(t0 + 31s) == Next::give_up, "and then given up");
    }
    {
        SurfaceLoss s;
        for (int i = 0; i < 6; ++i) s.lost(t0 + i * 1ms);
        check(s.lost(t0 + 1h) == Next::again && s.losses() == 1, "an hour asleep between two losses doesn't count as trying");
        bool kept = true;
        for (int i = 1; i < 100; ++i) kept = kept && s.lost(t0 + 1h + i * 6s) == Next::again;
        check(kept, "single losses far apart never end the game");
    }
    {
        ShowWatch w;
        check(w.missed(t0, "a").empty() && w.missed(t0 + 2s, "a").empty(), "a short gap says nothing");
        check(w.shown(t0 + 2500ms).empty(), "nor its end");
        w.missed(t0 + 10s, "why");
        check(w.missed(t0 + 13s, "why") == "no picture has reached the window for 3 s: why", "three seconds are said, with why");
        check(w.missed(t0 + 14s, "why").empty(), "once");
        check(w.shown(t0 + 15s) == "pictures reach the window again, after 5.0 s", "and the end");
        w.idle();
        check(!w.remake(t0 + 60s), "nothing missing: the images aren't made again");
        w.missed(t0 + 100s, "b");
        check(!w.remake(t0 + 101s) && w.remake(t0 + 102s) && !w.remake(t0 + 105s) && w.remake(t0 + 106s), "made again after 2 s, then 4 s");
        std::string said;
        for (int i = 0; i < 25; ++i) said += w.made_again(t0 + 200s + i * 100ms, "c");
        check(said.find("20 times in 5 s") != std::string::npos && said.find("20 times", said.find("20 times") + 1) == std::string::npos,
              "images refused as soon as they are made: said once");
    }
    constexpr Area screen{0, 0, 1920, 1040};
    check(place_reachable(100, 60, 960, screen) && place_reachable(-800, 60, 960, screen), "on the screen, or partly off it");
    check(!place_reachable(-900, 60, 960, screen) && !place_reachable(2000, 60, 960, screen), "past its side: not reachable");
    check(!place_reachable(100, -5, 960, screen) && !place_reachable(100, 1030, 960, screen), "its title bar above or below the screen: nor that");
    return failures ? 1 : 0;
}
