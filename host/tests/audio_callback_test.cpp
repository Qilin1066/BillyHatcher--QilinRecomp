// The sound output (audio.hpp) on SDL's dummy driver, which plays to nowhere
// at the real rate: never a sound, whatever the PC has. Actual SDL callbacks
// run concurrently with producers; ctest bounds hangs. Then the latency
// setting: how much sound is queued for each, measured with the game's own
// cadence (5 ms of sound at a time), and that running dry is counted.
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {
// Pushes 5 ms of sound every 5 ms by the clock (as the game's AX frames come) until `stop`,
// leaving out `gap_ms` once after `gap_at` pushes.
void play(qilin::host::AudioOut& out, const std::atomic<bool>& stop, int gap_at = -1, int gap_ms = 0) {
    std::vector<int16_t> samples(160 * 2, 0);
    uint64_t next = SDL_GetTicksNS();
    for (int i = 0; !stop.load(); ++i) {
        if (i == gap_at) next += uint64_t(gap_ms) * 1'000'000;
        out.push(samples.data(), 160, 32000);
        next += 5'000'000;
        // (SDL_DelayPrecise: to the tenth of a millisecond; a plain sleep on Windows can come 15 ms late.)
        if (const uint64_t now = SDL_GetTicksNS(); next > now) SDL_DelayPrecise(next - now);
    }
}
// The stats from now on, added up: over at least `least_ms`, then until the device has called back,
// at most 5 s more. (A fixed wait failed under load: the device's thread can get no time for 100 ms
// and more, so the callbacks read 0. Nothing is pushed here: the pushes are counted, and pushing
// with no callback for a second would take the device for lost.)
qilin::host::AudioOut::Stats stats_after(qilin::host::AudioOut& out, unsigned least_ms) {
    qilin::host::AudioOut::Stats total{};
    double queued_ms = 0;
    const uint64_t start = SDL_GetTicksNS(), least = uint64_t(least_ms) * 1'000'000, most = least + 5'000'000'000;
    for (uint64_t waited = 0; waited < least || (total.callbacks == 0 && waited < most); waited = SDL_GetTicksNS() - start) {
        SDL_Delay(10);
        const auto s = out.take_stats();
        queued_ms += s.average_ms * s.pushes;
        total.max_ms = s.max_ms > total.max_ms ? s.max_ms : total.max_ms;
        total.ratio = s.ratio;
        total.dropped_ms += s.dropped_ms;
        total.pushes += s.pushes, total.empty += s.empty, total.dropped += s.dropped, total.callbacks += s.callbacks;
    }
    total.average_ms = total.pushes ? queued_ms / total.pushes : 0;
    return total;
}
}  // namespace

int main() {
    using qilin::host::AudioOut;
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");  // (whatever the environment says: this test is never heard)

    // The queue's limits for a latency and a device's period.
    {
        using qilin::host::audio_limits;
        const auto a = audio_limits(40, 10), b = audio_limits(10, 2.7), c = audio_limits(15, 0), d = audio_limits(40, 21.3);
        if (a.target_ms != 40 || a.cap_ms != 80 || std::fabs(b.target_ms - 15.4) > 1e-9 || c.target_ms != 15 || c.cap_ms != 35 ||
            std::fabs(d.target_ms - 52.6) > 1e-9) {
            std::printf("FAIL audio_limits: %f/%f %f %f/%f %f\n", a.target_ms, a.cap_ms, b.target_ms, c.target_ms, c.cap_ms, d.target_ms);
            return 1;
        }
        std::puts("the queue's limits: 40 ms as before; less down to twice the device's period and 10 ms");
    }
    // Exclusive mode's choice of format (wasapi.hpp): 48 kHz first, then the device's own rate, then
    // the rest; float, 24 in 32, 32, then 16-bit; none when the device takes none.
    {
        using qilin::host::wasapi::SampleFormat;
        using qilin::host::wasapi::choose_format;
        std::vector<SampleFormat> asked;
        const auto all = [&](const SampleFormat& f) { return asked.push_back(f), false; };
        const bool none = !choose_format(44100, all);
        // 48000 then 44100 (the device's own), then 96000, 88200, 192000: 44100 not asked twice.
        bool order = none && asked.size() == 20 && asked[0] == SampleFormat{48000, 32, 32, true} && asked[1] == SampleFormat{48000, 32, 24, false} &&
                     asked[3] == SampleFormat{48000, 16, 16, false} && asked[4].rate == 44100 && asked[8].rate == 96000 && asked[16].rate == 192000;
        asked.clear();
        (void)choose_format(48000, all);  // the device's own is 48 kHz: asked once
        order = order && asked.size() == 20 && asked[4].rate == 44100;
        const auto only_16_at_44 = [](const SampleFormat& f) { return f.rate == 44100 && f.bits == 16; };
        const auto pro = [](const SampleFormat& f) { return f.rate == 96000 && f.valid == 24; };
        const auto got = choose_format(96000, only_16_at_44), got_pro = choose_format(96000, pro);
        if (!order || !got || !(*got == SampleFormat{44100, 16, 16, false}) || !got_pro || !(*got_pro == SampleFormat{96000, 32, 24, false})) {
            std::printf("FAIL exclusive mode's format choice\n");
            return 1;
        }
        using qilin::host::wasapi::refusal;
        if (std::string(refusal(0x8889000Au)).find("another program") == std::string::npos ||
            std::string(refusal(0x8889000Eu)).find("settings") == std::string::npos || std::string(refusal(0x12345678u)).empty()) {
            std::printf("FAIL exclusive mode's reasons\n");
            return 1;
        }
        // Windows' volume and mute, which exclusive mode bypasses: applied here where the device
        // doesn't (its hardware bits: 1 the volume, 2 the mute), the volume by its decibels; the
        // game's own volume isn't in it (it is on the samples, AudioOut's feed), so never twice.
        using qilin::host::wasapi::windows_gain;
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };
        if (!near(windows_gain(0, false, 0.0f), 1.0f) || !near(windows_gain(0, false, -20.0f), 0.1f) || windows_gain(0, true, 0.0f) != 0.0f ||
            windows_gain(1, true, -20.0f) != 0.0f ||          // the device's volume but not its mute: muted here (it was let through)
            !near(windows_gain(1, false, -20.0f), 1.0f) ||    // the device's volume: not applied again
            !near(windows_gain(2, true, -20.0f), 0.1f) ||     // the device's mute: only the volume here
            !near(windows_gain(3, true, -20.0f), 1.0f)) {     // both the device's
            std::printf("FAIL Windows' volume and mute in exclusive mode\n");
            return 1;
        }
        std::puts("exclusive mode's format choice and reasons: passed");
    }
    // Exclusive asked for on another driver than WASAPI (here the dummy): shared through SDL, playing.
    {
        AudioOut::Options options;
        options.exclusive = true;
        AudioOut out(options);
        std::atomic<bool> stop{false};
        std::thread producer([&] { play(out, stop); });
        const auto s = stats_after(out, 300);
        stop.store(true);
        producer.join();
        if (out.exclusive() || s.callbacks == 0) {
            std::printf("FAIL exclusive mode on the dummy driver: exclusive=%d callbacks=%u\n", int(out.exclusive()), s.callbacks);
            return 1;
        }
        std::printf("exclusive asked for on the dummy driver: shared, on %s\n", out.device_name().c_str());
    }
    for (int cycle = 0; cycle < 3; ++cycle) {
        AudioOut out;
        std::vector<int16_t> samples(8192 * 2, 1000);
        std::thread producer([&] {
            for (int i = 0; i < 300; ++i) {
                const unsigned rate = i % 2 ? 48000u : 32000u;
                out.push(samples.data(), 4096, rate);
                SDL_Delay(1);
            }
        });
        std::thread second([&] { for (int i = 0; i < 100; ++i) { out.push(samples.data(), 160, 32000); SDL_Delay(2); } });
        for (unsigned i = 0; i < 200; ++i) { out.set_volume(i % 101, i % 3 == 0); SDL_Delay(1); }
        producer.join(); second.join();
        out.push(samples.data(), 8192, 32000);
        const auto stats = stats_after(out, 60);
        if (stats.callbacks == 0 || stats.dropped == 0 || stats.pushes != 401 || stats.ratio < .995 || stats.ratio > 1.005) {
            std::printf("FAIL callbacks=%u drops=%u pushes=%u ratio=%f\n", stats.callbacks, stats.dropped, stats.pushes, stats.ratio);
            return 1;
        }
        out.push(nullptr, 0, 0);
    }
    std::puts("concurrent callbacks, format changes, volume and shutdown: passed");
    {
        // A device that stops asking for sound (unplugged) is left for the default, while the game pushes on.
        AudioOut out;
        std::vector<int16_t> samples(160 * 2, 1000);
        std::atomic<bool> stop{false};
        std::thread producer([&] {
            while (!stop.load()) {
                out.push(samples.data(), 160, 32000);
                SDL_Delay(5);
            }
        });
        std::string note;
        for (int i = 0; i < 120 && note.empty(); ++i) note = out.keep_playing(), SDL_Delay(10);  // 1.2 s of a live device
        if (!note.empty()) {
            std::printf("FAIL a playing device was taken for lost: %s\n", note.c_str());
            return 1;
        }
        out.stop_device_for_test();
        for (int i = 0; i < 400 && note.empty(); ++i) note = out.keep_playing(), SDL_Delay(10);
        if (note.find("now on") == std::string::npos) {
            std::printf("FAIL a silent device wasn't replaced (%s)\n", note.c_str());
            return 1;
        }
        out.take_stats();
        const auto stats = stats_after(out, 300);
        stop.store(true);
        producer.join();
        if (stats.callbacks == 0 || stats.pushes == 0) {
            std::printf("FAIL the new device doesn't play: callbacks=%u pushes=%u\n", stats.callbacks, stats.pushes);
            return 1;
        }
        std::printf("a lost device: %s; then %u callbacks in 300 ms or more\n", note.c_str(), stats.callbacks);
    }
    // The device named in the settings stops while SDL still lists it: the default takes over, it is
    // gone back to 3 s later, and once it stops again it is left alone.
    if (const auto names = [] { const AudioOut any; return AudioOut::playback_devices(); }(); !names.empty()) {
        AudioOut::Options options;
        options.device = names.front();
        AudioOut out(options);
        std::atomic<bool> stop{false};
        std::thread producer([&] { play(out, stop); });
        const auto note_within = [&](unsigned ms) {
            std::string note;
            for (const uint64_t end = SDL_GetTicks() + ms; note.empty() && SDL_GetTicks() < end; SDL_Delay(10)) note = out.keep_playing();
            return note;
        };
        out.stop_device_for_test();
        const std::string away = note_within(5000), back = note_within(8000);
        out.stop_device_for_test();
        const std::string again = note_within(5000), then = note_within(5000);
        stop.store(true);
        producer.join();
        if (away.find("stopped") == std::string::npos || back.find("connected again") == std::string::npos ||
            again.find("stopped") == std::string::npos || !then.empty()) {
            std::printf("FAIL a device that hangs: \"%s\", \"%s\", \"%s\", \"%s\"\n", away.c_str(), back.c_str(), again.c_str(), then.c_str());
            return 1;
        }
        std::printf("a named device that hangs: %s; %s; then left alone\n", away.c_str(), back.c_str());
    } else {
        std::puts("FAIL the dummy driver lists no device");
        return 1;
    }
    // SDL moves a stream on the default device to the new default when the system's changes, and
    // that device takes its sound in pieces of its own size: the queue's target follows the period
    // keep_playing reads again. Here the limits are set as for a device of 1024 frames at 48 kHz, and
    // the next look reads the dummy device's own short one (the latency's) and goes back to it.
    {
        AudioOut::Options options;
        options.latency_ms = AudioOut::kLeastLatencyMs;
        AudioOut out(options);
        std::atomic<bool> stop{false};
        std::thread producer([&] { play(out, stop); });
        SDL_Delay(300);
        // (Without the cushion, which grows by itself where a busy machine lets the queue run dry.)
        const auto target = [&] { return out.target_ms() - out.cushion_ms(); };
        const auto same = [](double a, double b) { return std::fabs(a - b) < 1e-6; };
        const double own = out.device_period_ms(), own_target = target();
        out.set_device_period_for_test(21.3);
        const bool followed = out.device_period_ms() == 21.3 && same(target(), qilin::host::audio_limits(10, 21.3).target_ms);
        std::string note;
        for (int i = 0; i < 120 && note.empty(); ++i) note = out.keep_playing(), SDL_Delay(10);
        stop.store(true);
        producer.join();
        if (own <= 0 || own > 10 || !followed || note.find("period is now") == std::string::npos || out.device_period_ms() != own ||
            !same(target(), own_target)) {
            std::printf("FAIL the device's period isn't followed: %.1f ms (target %.1f), then %s, %.1f ms (target %.1f)\n", own, own_target,
                        followed ? "followed" : "not followed", out.device_period_ms(), target());
            return 1;
        }
        std::printf("a device's period read again: %s\n", note.c_str());
    }
    // The latency setting: what is queued at each push (how far the device's output trails the
    // game's mixing, the device's own period after it), over 2 s once settled. A busy computer that
    // holds one of the threads up for a moment moves the average: a wrong one is measured again, twice
    // at most. A queue that is really held at the wrong length is wrong each time.
    for (const unsigned latency : {AudioOut::kDefaultLatencyMs, 30u, 20u, 16u, AudioOut::kLeastLatencyMs}) {
        AudioOut::Options options;
        options.latency_ms = latency;
        AudioOut out(options);
        std::atomic<bool> stop{false};
        std::thread producer([&] { play(out, stop); });
        SDL_Delay(1000);
        out.take_stats();
        SDL_Delay(2000);
        auto s = out.take_stats();
        // (The dummy device sleeps whole milliseconds a period, at 44.1 kHz: a period under 10 ms isn't
        // a whole number of them, and it plays up to 25% fast, running dry whatever is queued. The
        // queue is only held to account where the device keeps time.)
        const bool keeps_time = out.device_period_ms() >= 10.0;
        const auto off = [&] { return keeps_time && std::fabs(s.average_ms - out.target_ms()) > out.target_ms() * 0.5; };
        for (int again = 0; again < 2 && off(); ++again) {
            std::printf("latency %u: %.1f ms queued on average, aiming for %.1f: measured again\n", latency, s.average_ms, out.target_ms());
            SDL_Delay(500);
            out.take_stats();
            SDL_Delay(2000);
            s = out.take_stats();
        }
        stop.store(true);
        producer.join();
        std::printf("latency %u: aiming for %.1f ms, %.1f ms queued on average, %.1f at most, a %.1f ms device period "
                    "(about %.0f ms behind the game); ran dry %u times, dropped %u times, played at %.4fx\n",
                    latency, out.target_ms(), s.average_ms, s.max_ms, out.device_period_ms(), s.average_ms + out.device_period_ms(),
                    s.empty, s.dropped, s.ratio);
        if (s.pushes < 300 || s.callbacks == 0 || off()) {
            std::printf("FAIL latency %u: %u pushes, %u callbacks, %.1f ms queued against %.1f\n", latency, s.pushes, s.callbacks,
                        s.average_ms, out.target_ms());
            return 1;
        }
        if (latency < AudioOut::kDefaultLatencyMs && out.device_period_ms() > std::clamp((double(latency) - 10.0) / 2.0, 2.0, 10.0) + 0.5) {
            std::printf("FAIL latency %u: the device wasn't asked for a shorter period (%.1f ms)\n", latency, out.device_period_ms());
            return 1;
        }
    }
    {
        // SDL opens a new default device with the old one held, for as long as that takes (a Bluetooth headset): the thread
        // that feeds the sound mustn't wait for it, nor take the output for lost. (Here a second stream on the same device
        // whose mix takes 1.8 s: SDL holds the device meanwhile.)
        AudioOut out;
        const std::vector<int16_t> silence(160 * 2, 0);
        std::string lost;
        const auto play_for = [&](Uint64 ms) {  // the longest turn
            Uint64 longest = 0;
            for (const Uint64 end = SDL_GetTicks() + ms; SDL_GetTicks() < end; SDL_DelayPrecise(5'000'000)) {
                const Uint64 from = SDL_GetTicks();
                out.push(silence.data(), 160, 32000);
                if (const std::string note = out.keep_playing(); !note.empty()) lost = note;
                longest = std::max(longest, SDL_GetTicks() - from);
            }
            return longest;
        };
        play_for(400);
        static std::atomic<bool> held{false};
        SDL_AudioStream* other = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr, nullptr, nullptr);
        const bool set = other && SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(other), [](void*, const SDL_AudioSpec*, float*, int) {
            if (!held.exchange(true)) SDL_Delay(1800);
        }, nullptr) && SDL_ResumeAudioStreamDevice(other);
        const Uint64 longest = play_for(2100);
        SDL_DestroyAudioStream(other);
        if (!set || !held.load() || longest > 700 || !lost.empty()) {
            std::printf("FAIL a device held for 1.8 s: %sheld, the longest turn %d ms, \"%s\"\n", held.load() ? "" : "not ", static_cast<int>(longest),
                        lost.c_str());
            return 1;
        }
        std::printf("a device held for 1.8 s: the longest turn %d ms\n", static_cast<int>(longest));
    }
    // The game stalls for 200 ms (more than the queue ever holds here): the device runs dry, and that is counted (the log's 5-second report says it).
    {
        AudioOut out;
        std::atomic<bool> stop{false};
        std::thread producer([&] { play(out, stop, 200, 200); });
        SDL_Delay(500);
        out.take_stats();
        SDL_Delay(1000);
        const auto s = out.take_stats();
        stop.store(true);
        producer.join();
        if (s.empty == 0) {
            std::printf("FAIL a 200 ms stall ran the queue dry without its being counted\n");
            return 1;
        }
        std::printf("a 200 ms stall: ran dry %u times, counted\n", s.empty);
    }
    return 0;
}
