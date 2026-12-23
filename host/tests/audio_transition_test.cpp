// The 2 ms bridge at the edges of a gap in the sound (audio.hpp's AudioTransitions): a start, a
// trim of the queue, running dry and starting again, continuous sound left bit for bit, ramps
// across short callbacks, and silence carrying the surround decoder's delay line on; the queue, the
// ramp and the surround decoder across a change of rate, and exclusive mode's ramped gain. No device.
// (From Mario Kart: Double Dash!! QilinRecomp.)
#include "qilin/host/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
}
int main() {
    using namespace qilin::host;
    for (unsigned rate : {32000u, 48000u}) {
        AudioTransitions t;
        t.set_rate(rate);
        const size_t ramp = rate / 500;
        std::vector<int16_t> data(2 * (ramp + 1), 12000);
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data[0] == 0 && data[2 * ramp] == 12000, "playback starts with a bounded fade from silence");
        std::fill(data.begin(), data.end(), int16_t(-12000));
        t.process(data.data(), ramp + 1, ramp + 1, true);
        check(data[0] == 12000 && data[2 * ramp] == -12000, "a queue trim bridges the old and new samples");
        bool smooth = true;
        for (size_t i = 1; i <= ramp; ++i) smooth &= std::abs(int(data[2 * i]) - data[2 * (i - 1)]) <= 24000 / int(ramp) + 1;
        check(smooth, "the trim does not create a full-amplitude sample jump");
        t.process(data.data(), 0, ramp + 1);
        check(data[0] == -12000 && data[2 * ramp] == 0, "running dry fades the last sample to actual silence");
        std::fill(data.begin(), data.end(), int16_t(8000));
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data[0] == 0 && data[2 * ramp] == 8000, "fresh sound resumes from silence without a click");
        for (size_t i = 0; i <= ramp; ++i) data[2 * i] = int16_t(i * 5), data[2 * i + 1] = int16_t(-int(i) * 7);
        const auto expected = data;
        t.process(data.data(), ramp + 1, ramp + 1);
        check(data == expected, "continuous stereo samples pass through bit for bit");
        // Boundaries and ramps can span callbacks shorter than the ramp.
        t.set_rate(rate);
        int16_t pair[2] = {10000, -10000};
        for (size_t i = 0; i <= ramp; ++i) {
            pair[0] = 10000; pair[1] = -10000;
            t.process(pair, 1, 1);
            check(pair[0] >= 0 && pair[1] == -pair[0], "a split ramp preserves stereo polarity");
        }
        check(pair[0] == 10000 && pair[1] == -10000, "a ramp finishes across short callbacks");

        // Run the same pipeline as the host: silence must flush the rear delay,
        // so a gap cannot replay the old rear signal when new sound arrives.
        SurroundDecoder surround;
        surround.set_rate(rate);
        std::vector<int16_t> lr(rate / 20 * 2), six(rate / 20 * 6);
        for (size_t i = 0; i < lr.size() / 2; ++i) lr[2 * i] = 10000, lr[2 * i + 1] = -10000;
        t.process(lr.data(), lr.size() / 2, lr.size() / 2);
        surround.decode(lr.data(), lr.size() / 2, six.data());
        t.process(lr.data(), 0, lr.size() / 2);
        surround.decode(lr.data(), lr.size() / 2, six.data());
        check(six[six.size() - 2] == 0 && six[six.size() - 1] == 0, "a silent callback drains old surround history");
    }
    // The volume: a change (the mute when another window takes the focus) reaches the samples over
    // 10 ms, not in one step; full volume leaves them bit for bit.
    for (unsigned rate : {32000u, 48000u}) {
        AudioGain g;
        g.set_rate(rate);
        const size_t ramp = rate / 100;
        std::vector<int16_t> data(2 * (ramp + 8), 20000);
        for (size_t i = 0; i < ramp + 8; ++i) data[2 * i + 1] = -20000;
        auto copy = data;
        g.process(copy.data(), ramp + 8);
        check(copy == data, "full volume passes the samples as they are");
        g.set(0.0f);
        copy = data;
        for (size_t at = 0; at < ramp + 8; at += 7) g.process(copy.data() + 2 * at, std::min<size_t>(7, ramp + 8 - at));  // short callbacks
        bool smooth = copy[0] > 19000;
        for (size_t i = 1; i < ramp + 8; ++i)
            smooth &= copy[2 * i] <= copy[2 * (i - 1)] && copy[2 * (i - 1)] - copy[2 * i] <= 20000 / int(ramp) + 2 && copy[2 * i + 1] == -copy[2 * i];
        check(smooth, "muting fades over 10 ms, both channels alike, no step");
        check(copy[2 * ramp] == 0 && copy[2 * (ramp + 7)] == 0 && g.now() == 0.0f, "and is silent after it");
        g.set(0.5f);
        copy = data;
        g.process(copy.data(), ramp + 8);
        check(copy[0] > 0 && copy[0] < 200 && copy[2 * (ramp + 7)] == 10000, "unmuting rises to the volume over 5 ms (half way)");
        g.jump(0.25f);
        copy = data;
        g.process(copy.data(), 1);
        check(copy[0] == 5000 && copy[1] == -5000, "a device opened takes the volume at once");
    }
    // A change of the game's DMA rate (32028 <-> 48043 Hz): the queued sound is made again at the
    // new rate, the same time's worth at the same pitch (it was dropped), playing as it was.
    {
        constexpr double pi = 3.14159265358979323846;
        for (const auto [from, to] : {std::pair{32028u, 48043u}, std::pair{48043u, 32028u}}) {
            const size_t n = from / 25;  // 40 ms
            std::vector<int16_t> tone(2 * n);
            for (size_t i = 0; i < n; ++i)
                tone[2 * i] = int16_t(std::lround(12000.0 * std::sin(2 * pi * 1000.0 * double(i) / from))), tone[2 * i + 1] = int16_t(-tone[2 * i]);
            AudioQueue q(n / 2, 4 * n);
            q.push(tone.data(), n);
            std::vector<int16_t> first(2);
            bool dry = false;
            q.pull(first.data(), 1, dry);  // (playing: the target's worth was there)
            q.resample(from, to);
            const size_t m = q.size(), expected = size_t((uint64_t(n - 1) * to + from / 2) / from);
            check(m + 1 >= expected && m <= expected + 1, "a rate change keeps the queue's length in time");
            check(q.playing(), "and keeps it playing");
            std::vector<int16_t> out(2 * m);
            q.pull(out.data(), m, dry);
            double worst = 0;
            for (size_t j = 2; j + 2 < m; ++j) {  // (from the second frame queued, at the new rate)
                const double want = 12000.0 * std::sin(2 * pi * 1000.0 * (1.0 / from + double(j) / to));
                worst = std::max({worst, std::fabs(out[2 * j] - want), std::fabs(out[2 * j + 1] + want)});
            }
            check(worst < 120.0, "the resampled tone keeps its pitch and its shape (within 1%)");
        }
        AudioQueue empty(10, 20);
        empty.resample(32000, 48000);
        check(empty.size() == 0 && !empty.playing(), "an empty queue stays empty across a rate change");
    }
    // The edges' ramp across a rate change: sound that goes on passes bit for bit (set_rate began
    // again from silence: a 2 ms dip at every change).
    {
        AudioTransitions t;
        t.set_rate(32000);
        std::vector<int16_t> data(2 * 200, 9000);
        t.process(data.data(), 200, 200);  // (the fade in from silence, then steady)
        t.retime(48000);
        std::fill(data.begin(), data.end(), int16_t(9000));
        const auto expected = data;
        t.process(data.data(), 200, 200);
        check(data == expected, "a rate change leaves sound that goes on as it is");
    }
    // The surround decoder across a rate change: the rear's delay made again at the new rate, its
    // sound going on (set_rate emptied it: 10 ms of silence from the rear and a click after).
    {
        constexpr double pi = 3.14159265358979323846;
        SurroundDecoder d;
        d.set_rate(32000);
        std::vector<int16_t> lr(2 * 640), six(6 * 640);
        for (size_t i = 0; i < 640; ++i) lr[2 * i] = int16_t(std::lround(10000.0 * std::sin(2 * pi * 1000.0 * double(i) / 32000))), lr[2 * i + 1] = int16_t(-lr[2 * i]);
        d.decode(lr.data(), 640, six.data());
        d.change_rate(48000);
        check(d.rate() == 48000 && d.delay_frames() == 480, "the rear's delay is 10 ms at the new rate");
        for (size_t i = 0; i < 240; ++i) lr[2 * i] = int16_t(std::lround(10000.0 * std::sin(2 * pi * 1000.0 * double(i) / 48000))), lr[2 * i + 1] = int16_t(-lr[2 * i]);
        d.decode(lr.data(), 240, six.data());
        int loudest = 0;
        for (size_t i = 0; i < 240; ++i) loudest = std::max(loudest, std::abs(int(six[6 * i + 4])));
        check(loudest > 4000, "the rear goes on sounding through a rate change");
    }
    // Exclusive mode's gain on the device's samples (wasapi.hpp): Windows' volume and the fades move
    // over the ramp, never in a step, in each of the device's formats; full gain passes as it is.
    {
        using qilin::host::wasapi::RampedGain;
        RampedGain g;
        g.set_length(480);
        std::vector<float> f(2 * 600, 0.5f);
        g.process(f.data(), 600, 2);
        check(f[0] == 0.5f && f[1199] == 0.5f, "full gain leaves the samples as they are");
        g.set(0.25f);
        g.process(f.data(), 600, 2);
        bool smooth = true;
        for (size_t i = 1; i < 600; ++i) smooth &= f[2 * i] <= f[2 * (i - 1)] && f[2 * (i - 1)] - f[2 * i] <= 0.5f / 480 + 1e-6f && f[2 * i + 1] == f[2 * i];
        check(smooth && std::fabs(f[0] - 0.5f * (1.0f - 1.0f / 480)) < 1e-6f, "a lower volume is reached by a ramp, not a step");
        check(std::fabs(f[1198] - 0.125f) < 1e-6f && g.now() == 0.25f, "and is held");
        std::vector<int16_t> s16(2 * 600, 20000);
        g.set(0.0f);
        g.process(s16.data(), 600, 2);
        smooth = s16[0] < 20000 && s16[0] > 4900;
        for (size_t i = 1; i < 600; ++i) smooth &= s16[2 * i] <= s16[2 * (i - 1)] && s16[2 * (i - 1)] - s16[2 * i] <= 20000 / 480 + 1;
        check(smooth && s16[2 * 599] == 0 && g.now() == 0.0f, "a fade to silence on 16-bit samples");
        std::vector<int32_t> s32(2 * 600, 1 << 30);
        g.set(1.0f);
        g.process(s32.data(), 600, 2);
        check(s32[0] == int32_t(std::llround(double(1 << 30) / 480)) && s32[2 * 599] == (1 << 30), "a fade in on 32-bit samples, to full");
        g.jump(0.5f);
        std::vector<int16_t> one(2, 1000);
        g.process(one.data(), 1, 2);
        check(one[0] == 500 && one[1] == 500, "a device's starting volume taken at once");
    }
    std::printf("audio_transition_test: %d failures\n", failures);
    return failures ? 1 : 0;
}
