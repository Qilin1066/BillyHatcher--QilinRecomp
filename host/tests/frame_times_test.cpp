// FrameTimes (averages, lows, the rolling window), the sound queue's steering,
// the surround decoder, and the retrace rate chosen for a display.
#include "qilin/host/frame_times.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/pause_rest.hpp"
#include "qilin/host/pacing.hpp"
#include "qilin/host/phone_cores.hpp"
#include "qilin/host/rumble.hpp"

#include <initializer_list>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <vector>

using qilin::host::FrameTimes;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b) { return std::fabs(a - b) < 1e-3; }

int main() {
    FrameTimes t;
    check(t.summary().frames == 0 && t.summary().fps == 0, "empty");
    t.add(std::nan(""));
    t.add(0);
    t.add(-1);
    // (Read at run time: Visual Studio 2026 warns of the overflow where it sees the constants.)
    const volatile double extremes[] = {std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::infinity(),
                                        std::numeric_limits<double>::max()};
    for (const volatile double& ms : extremes) t.add(ms);
    check(t.size() == 0, "invalid frame times cannot poison the summary");

    // 990 frames at 16 ms and 10 at 50 ms: the 1% low is exactly the 50 ms frames.
    for (int i = 0; i < 990; ++i) t.add(16.0);
    for (int i = 0; i < 10; ++i) t.add(50.0);
    auto s = t.summary();
    check(s.frames == 1000, "count");
    check(near(s.average_ms, (990 * 16.0 + 500.0) / 1000.0), "average");
    check(near(s.low1_fps, 20.0), "1% low");
    check(near(s.low01_fps, 20.0), "0.1% low");
    check(near(s.worst_ms, 50.0), "worst");

    // The window rolls: after 20 s more of even frames the slow ones are gone.
    for (int i = 0; i < 2000; ++i) t.add(10.0);
    s = t.summary();
    check(s.frames == 2000, "window: the last 20 s");
    check(near(s.fps, 100.0) && near(s.low01_fps, 100.0) && near(s.worst_ms, 10.0), "rolled out");
    // At 240 Hz the window is still 20 s (it was 1200 frames: 5 s), and a hitch 10 s ago still counts.
    t.clear();
    t.add(100.0);
    for (int i = 0; i < 2400; ++i) t.add(1000.0 / 240.0);
    s = t.summary();
    check(s.frames == 2401 && near(s.worst_ms, 100.0), "240 Hz: 20 s of frames, a hitch 10 s back kept");
    for (int i = 0; i < 4000; ++i) t.add(1000.0 / 240.0);
    check(t.summary().frames == 4800 && near(t.summary().worst_ms, 1000.0 / 240.0), "240 Hz: older than 20 s rolled out");

    // One bad frame in a few: the 0.1% low takes at least one frame.
    t.clear();
    for (int i = 0; i < 9; ++i) t.add(10.0);
    t.add(40.0);
    s = t.summary();
    check(near(s.low01_fps, 25.0) && near(s.low1_fps, 25.0), "small sample lows");

    const auto r = t.recent(3);
    check(r.size() == 3 && r[0] == 10.0f && r[2] == 40.0f, "recent, oldest first");
    check(t.recent(100).size() == 10, "recent clamps");

    // The sound queue's steering: on target plays at 1x; over plays faster,
    // under slower; never beyond 0.5%.
    using qilin::host::audio_rate_ratio;
    check(near(audio_rate_ratio(40, 40), 1.0), "sound on target");
    check(audio_rate_ratio(80, 40) > 1.0 && near(audio_rate_ratio(80, 40), 1.004), "sound over target");
    check(audio_rate_ratio(0, 40) < 1.0 && near(audio_rate_ratio(0, 40), 0.996), "sound under target");
    check(near(audio_rate_ratio(1000, 40), 1.005) && near(audio_rate_ratio(-1000, 40), 0.995), "sound speed bounded");

    // The sound queue itself (frames of left and right; 40 aimed for, 80 the cap).
    {
        using qilin::host::AudioQueue;
        AudioQueue q(40, 80);
        std::vector<int16_t> in(400), out(400);
        for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<int16_t>(i);
        bool dry = false;
        // Nothing plays until the target's worth has gathered.
        check(q.push(in.data(), 30) == 0 && q.pull(out.data(), 10, dry) == 0 && !dry && !q.playing(), "sound waits for its cushion");
        check(q.push(in.data() + 60, 10) == 0 && q.pull(out.data(), 10, dry) == 10 && !dry && q.playing(), "sound starts at the target");
        check(out[0] == 0 && out[1] == 1 && out[19] == 19 && q.size() == 30, "sound comes out oldest first");
        // Steady: 5 in, 5 out, nothing lost and nothing dry.
        size_t dropped = 0, dries = 0;
        for (int i = 0; i < 1000; ++i) {
            dropped += q.push(in.data(), 5);
            q.pull(out.data(), 5, dry);
            dries += dry;
        }
        check(dropped == 0 && dries == 0 && q.size() == 30, "a steady sound queue keeps its length");
        // The device stops for a while (a dropout): the queue passes the cap once and comes back
        // to the target, instead of staying that much longer.
        dropped = 0;
        for (int i = 0; i < 20; ++i) dropped += q.push(in.data(), 5);
        check(dropped == 90 && q.size() == 40, "sound over the cap is dropped to the target");
        // The game stops for a while: the queue runs dry once, plays nothing until the cushion is
        // back, and a burst that catches up is cut to the target.
        size_t got = 0;
        dries = 0;
        for (int i = 0; i < 20; ++i) got += q.pull(out.data(), 5, dry), dries += dry;
        check(dries == 1 && !q.playing() && q.size() == 0, "the sound queue runs dry once");
        check(q.push(in.data(), 20) == 0 && q.pull(out.data(), 5, dry) == 0 && !dry, "after a gap, the cushion first");
        dropped = 0;
        for (int i = 0; i < 20; ++i) dropped += q.push(in.data(), 5);
        check(q.size() <= 80 && dropped > 0 && q.pull(out.data(), 5, dry) == 5, "a catching-up burst is cut to the target");
        (void)got;
    }

    // What a phone's screen is asked for (pacing.hpp), and its cores for background work (phone_cores.hpp).
    {
        using qilin::host::wished_refresh, qilin::host::background_cpus;
        check(wished_refresh(false, 0, 60000.0 / 1001) == 60 && wished_refresh(false, 90, 50) == 50, "the game's own rate: its own, whatever the player's number says");
        check(wished_refresh(true, 0, 59.94) == 0 && wished_refresh(true, 90, 59.94) == 90, "between frames: the player's number, or no wish");
        const auto cpus = [](std::initializer_list<uint32_t> speeds) { return background_cpus(std::span(speeds.begin(), speeds.size())); };
        check(cpus({300, 300, 300, 300, 300, 300, 1024, 1024}) == 0x3F, "two fast cores of eight: the six others");
        check(cpus({250, 250, 250, 250, 800, 800, 800, 1024}) == 0x0F, "one fastest, three fast: the four slow ones");
        check(cpus({500, 500, 1024, 1024, 1024, 1024}) == 0x03, "four fast of six: the two slow ones");
        check(cpus({1000, 1000, 1000, 1000}) == 0 && cpus({500, 1000}) == 0 && cpus({}) == 0, "all alike, or too few: anywhere");
        check(cpus({300, 0, 300, 300, 1024, 1024}) == 0, "a speed not known: anywhere");
    }
    // The retrace rate for a display (pacing.hpp): the console's own 59.94 Hz unless the display's
    // refresh is a whole multiple of it to within half a percent, when the display's is followed.
    {
        using qilin::host::retrace_rate;
        const auto free_running = [](const qilin::host::RetraceRate& x) { return !x.locked && x.num == 60000 && x.den == 1001; };
        check(near(retrace_rate(0, 0, true, false).hz(), 59.94005994), "no display known: 59.94 Hz by the clock");
        check(free_running(retrace_rate(0, 0, true, false)), "and not locked");
        auto rr = retrace_rate(60000, 1001, true, false);
        check(rr.locked && rr.every == 1 && rr.num == 60000 && rr.den == 1001, "a 59.94 Hz display: one frame a refresh");
        rr = retrace_rate(60, 1, true, false);
        check(rr.locked && rr.every == 1 && near(rr.hz(), 60.0), "a 60 Hz display: followed, a thousandth fast");
        rr = retrace_rate(59951, 1000, true, false);
        check(rr.locked && rr.every == 1 && near(rr.hz(), 59.951), "a display a little off its nominal rate is followed exactly");
        rr = retrace_rate(120000, 1001, true, false);
        check(rr.locked && rr.every == 2 && near(rr.hz(), 59.94005994), "119.88 Hz: every second refresh");
        rr = retrace_rate(120, 1, true, false);
        check(rr.locked && rr.every == 2 && near(rr.hz(), 60.0), "120 Hz: every second refresh");
        rr = retrace_rate(180, 1, true, false);
        check(rr.locked && rr.every == 3, "180 Hz: every third");
        rr = retrace_rate(240, 1, true, false);
        check(rr.locked && rr.every == 4 && near(rr.hz(), 60.0), "240 Hz: every fourth");
        rr = retrace_rate(239760, 1000, true, false);
        check(rr.locked && rr.every == 4 && near(rr.hz(), 59.94), "239.76 Hz: every fourth");
        check(retrace_rate(360, 1, true, false).every == 6 && retrace_rate(480, 1, true, false).every == 8, "360 and 480 Hz");
        // Not multiples: the game keeps its own rate (frames land unevenly; fullscreen looks for a mode that is one).
        for (uint32_t hz : {50u, 72u, 75u, 85u, 90u, 100u, 144u, 165u, 170u, 200u, 250u, 500u})
            check(free_running(retrace_rate(hz, 1, true, false)), "a refresh that isn't a multiple of 59.94 Hz: the console's own rate");
        check(free_running(retrace_rate(59500, 1000, true, false)) && free_running(retrace_rate(60400, 1000, true, false)),
              "more than half a percent off isn't followed (the game's speed would show)");
        check(retrace_rate(59700, 1000, true, false).locked && retrace_rate(60250, 1000, true, false).locked, "within it is");
        check(free_running(retrace_rate(60, 1, false, false)) && free_running(retrace_rate(120, 1, false, false)), "without vsync: the console's own rate");
        check(free_running(retrace_rate(144, 1, true, true)) && free_running(retrace_rate(60, 1, true, true)),
              "a variable-refresh display follows the game: the console's own rate");
        check(free_running(retrace_rate(60, 0, true, false)), "a refresh with no denominator is no refresh");
        using qilin::host::even_refresh;
        check(even_refresh(59.94) && even_refresh(60.0) && even_refresh(119.88) && even_refresh(120.0) && even_refresh(240.0) &&
                  !even_refresh(144.0) && !even_refresh(165.0) && !even_refresh(75.0) && !even_refresh(50.0) && !even_refresh(30.0),
              "the modes fullscreen counts as even");
    }

    // When a picture drawn now is seen (pacing.hpp): the first vblank after it.
    {
        using qilin::host::next_vblank;
        const uint64_t p = 8333333;  // 120 Hz
        check(next_vblank(1000, 0, p) == p && next_vblank(p - 1, 0, p) == p && next_vblank(p, 0, p) == 2 * p,
              "the next vblank after now (one at this instant has gone)");
        check(next_vblank(10 * p + 5, 3 * p, p) == 11 * p && next_vblank(100, 3 * p, p) == p, "from any one vblank's time, later or earlier than now");
        check(next_vblank(12345, 999, 0) == 12345, "no period known: now");
        check(next_vblank(p, 3 * p, p) == 2 * p && next_vblank(2 * p, 3 * p, p) == 3 * p && next_vblank(2 * p + 1, 3 * p, p) == 3 * p,
              "a vblank at this instant has gone, from a vblank's time later than now too");
    }

    // The surround decoder (audio.hpp): what is alike in both channels is the centre's, what is
    // opposite the rear's (late and band-limited), and left and right pass as they are.
    {
        qilin::host::SurroundDecoder dec;
        dec.set_rate(32000);
        const size_t n = 3200;  // a tenth of a second
        std::vector<int16_t> in(n * 2), out(n * 6);
        const auto tone = [](size_t i) { return static_cast<int16_t>(std::lround(8000.0 * std::sin(2.0 * 3.14159265358979 * 400.0 * double(i) / 32000.0))); };
        const auto peak = [&](size_t channel, size_t from) {
            int most = 0;
            for (size_t i = from; i < n; ++i) most = std::max(most, std::abs(int(out[i * 6 + channel])));
            return most;
        };
        for (size_t i = 0; i < n; ++i) in[2 * i] = in[2 * i + 1] = tone(i);  // the same in both
        dec.decode(in.data(), n, out.data());
        check(out[6 * 100] == in[2 * 100] && out[6 * 100 + 1] == in[2 * 100 + 1], "surround: left and right pass unchanged");
        check(std::abs(peak(2, 0) - 11314) < 40 && peak(4, 0) == 0 && peak(5, 0) == 0 && peak(3, 0) == 0,
              "surround: a sound alike in both is the centre's alone, 3 dB up on either");
        dec.set_rate(32000);
        for (size_t i = 0; i < n; ++i) in[2 * i] = tone(i), in[2 * i + 1] = static_cast<int16_t>(-tone(i));  // opposite
        dec.decode(in.data(), n, out.data());
        check(peak(2, 0) == 0 && peak(4, 640) > 7000 && peak(4, 640) < 8100 && peak(4, 640) == peak(5, 640),
              "surround: a sound opposite in the two is the rear's, in both rear speakers");
        bool silent = true;
        for (size_t i = 0; i < 320; ++i) silent = silent && out[i * 6 + 4] == 0;
        check(silent && out[(320 + 40) * 6 + 4] != 0, "surround: the rear is 10 ms late");
        for (size_t i = 0; i < n; ++i) in[2 * i] = tone(i), in[2 * i + 1] = 0;  // left only
        dec.set_rate(48000);
        dec.decode(in.data(), n, out.data());
        check(peak(0, 0) == 8000 && peak(1, 0) == 0 && peak(2, 0) > 5000 && peak(4, 960) > 3000, "surround: one side alone leaks to centre and rear, as the matrix does");
    }

    // A rate under 100 Hz gives the surround decoder's 10 ms delay no sample at all: it read past an
    // empty line (a crash) instead of delaying by one.
    {
        qilin::host::SurroundDecoder dec;
        dec.set_rate(50);
        const int16_t in[8] = {1000, -1000, 1000, -1000, 1000, -1000, 1000, -1000};
        int16_t out[24] = {};
        dec.decode(in, 4, out);
        check(out[0] == 1000 && out[1] == -1000 && out[4] == 0 && out[6 + 4] != 0, "surround: a rate under 100 Hz delays the rear by a sample");
    }

    // Rumble (rumble.hpp): renewed every 100 ms while on; a controller that refuses is asked again
    // 100 ms later, not at every call; a refused start doesn't hold up the stop.
    {
        qilin::host::RumbleOutput rumble;
        unsigned sent = 0;
        bool takes = true;
        const auto send = [&](uint16_t, uint16_t) { ++sent; return takes; };
        rumble.update(0, 100, 100, send);
        rumble.update(50, 100, 100, send);
        check(sent == 1 && rumble.on(), "rumble: started once, not again within 100 ms");
        rumble.update(100, 100, 100, send);
        check(sent == 2, "rumble: renewed after 100 ms");
        rumble.update(110, 0, 0, send);
        check(sent == 3 && !rumble.on(), "rumble: stopped at once");
        rumble.update(120, 0, 0, send);
        check(sent == 3, "rumble: a stop isn't sent again");
        takes = false;
        for (uint64_t ms = 200; ms < 300; ms += 16) rumble.update(ms, 100, 100, send);
        check(sent == 4 && rumble.on(), "rumble: a refused start is asked again 100 ms later, not every frame");
        rumble.update(300, 100, 100, send);
        check(sent == 5, "rumble: and is asked again then");
        takes = true;
        rumble.update(400, 100, 100, send);
        check(sent == 6 && rumble.on(), "rumble: taken once the controller takes it");
        takes = false;
        rumble.update(410, 200, 200, send);  // a stronger rumble, refused
        takes = true;
        rumble.update(420, 0, 0, send);
        check(sent == 8 && !rumble.on(), "rumble: a stop goes through while a refused start waits");
    }
    {  // A start refused may have started it all the same (its answer lost).
        qilin::host::RumbleOutput rumble;
        unsigned stops = 0;
        bool takes = false;
        const auto send = [&](uint16_t low, uint16_t) { stops += !low; return takes; };
        rumble.update(0, 100, 100, send);
        takes = true;
        rumble.update(5, 0, 0, send);
        check(stops == 1 && !rumble.on(), "rumble: stopped after a refused start too");
        rumble.update(30, 0, 0, send);
        check(stops == 1, "rumble: once");
        takes = false;
        rumble.update(200, 100, 100, send);
        for (uint64_t ms = 201; ms < 5000; ++ms) rumble.update(ms, 0, 0, send);
        check(stops == 26 && !rumble.on(), "rumble: a controller that refuses everything isn't asked to stop for ever");
    }

    // When the screen may go off while the game waits (pause_rest.hpp).
    {
        using qilin::host::PauseRest;
        constexpr uint64_t kSecond = 1'000'000'000;
        PauseRest rest;
        check(!rest.may(500 * kSecond, 0, false), "never while the game runs");
        check(!rest.may(600 * kSecond, 0, true) && !rest.may(659 * kSecond, 0, true) && rest.may(660 * kSecond, 0, true), "a minute after the pause began");
        check(!rest.may(661 * kSecond, 661 * kSecond, true) && !rest.may(720 * kSecond, 661 * kSecond, true) && rest.may(721 * kSecond, 661 * kSecond, true),
              "touched: a minute after that");
        check(!rest.may(722 * kSecond, 661 * kSecond, false) && !rest.may(723 * kSecond, 661 * kSecond, true), "a new pause begins a new minute");
    }
    // The loop twice round between two vblanks, then not at all: each picture still has a refresh of its own.
    {
        const uint64_t p = 7'000'000;
        qilin::host::SeenAt seen;
        const uint64_t a = seen(100 * p, p), b = seen(100 * p, p), c = seen(102 * p, p), e = seen(102 * p + 9, p), f = seen(120 * p, p);
        check(a == 100 * p && b == 101 * p && c == 102 * p && e == 103 * p && f == 120 * p, "pictures queued for the display are seen one a vblank");
        seen.forget();
        const uint64_t g = seen.at_once(50 * p, p), h = seen.at_once(50 * p + 1000, p), i = seen.at_once(60 * p, p);
        check(g == 50 * p && h == 51 * p && i == 60 * p, "a display that follows the pictures: at once, a refresh apart at the least");
    }
    if (failures) return EXIT_FAILURE;
    std::puts("frame_times_test: ok");
    return EXIT_SUCCESS;
}
