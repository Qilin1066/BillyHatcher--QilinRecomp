// Sound out: interleaved 16-bit stereo through an SDL audio stream on a
// playback device (the system's default, or one by name), as stereo or as 5.1
// decoded from the game's Dolby Surround signal. push() may be called from
// any thread.
//
// The sound waits in a queue of our own (AudioQueue), which the device's
// thread empties as it plays (SDL asks for what it needs: the stream itself
// holds next to nothing), so what is queued is known exactly, and it stays
// bounded whatever happens on either side:
// - The guest makes sound by the host's clock and the sound card plays it by
//   its own crystal; the two differ by up to a few hundred parts per million,
//   so a plain queue slowly fills (latency creeps up) or drains (gaps).
//   push() keeps it near the target by playing up to 0.5% faster or slower (a
//   pitch change far below hearing), steered by the queue's smoothed length.
// - Whenever one side stops for a moment (the game for a long disc read, the
//   sound device for a dropout under load) the queue is left longer by that
//   much once both run again, and at 0.5% that takes minutes to play off: heard
//   as sound that lags the picture. Past the cap, the oldest sound is dropped
//   down to the target (crossfaded into what plays on): the time is already
//   lost, and the lag isn't kept.
// - Run dry, it plays nothing until the target's worth has gathered again,
//   one gap rather than many small ones.
#pragma once

#include <array>
#include <functional>
#include <thread>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "qilin/host/audio_band_limit.hpp"
#include "qilin/host/playing_device.hpp"
#include "qilin/host/wasapi.hpp"

struct SDL_AudioStream;

namespace qilin::host {

// The queue's rules, on their own (no device): frames are left/right pairs.
class AudioQueue {
public:
    AudioQueue(size_t target_frames, size_t cap_frames) { set_limits(target_frames, cap_frames); }

    size_t size() const { return (data_.size() - head_) / 2; }
    bool playing() const { return playing_; }
    // Returns true if sound was trimmed (the queue was over the new cap).
    bool set_limits(size_t target_frames, size_t cap_frames) {
        target_ = std::max(size_t{1}, target_frames);
        cap_ = std::max(cap_frames, target_);
        const size_t queued = size();
        if (queued <= cap_) return false;
        keep_next(nullptr, 0, queued - target_);
        head_ += (queued - target_) * 2;
        blend_head();
        return true;
    }
    // A drop of the oldest sound (over the cap, or a trim to a shorter one) goes from what would have
    // played next into what plays now over `frames` (AudioOut: 5 ms), the two crossfaded at equal
    // power. (It jumped from one place in the music to another, which the 2 ms bridge of the edges
    // only turned from a click into a thump.) 0: no crossfade, the jump is the caller's to bridge.
    void set_crossfade(size_t frames) { fade_ = frames; }
    // The last drop was crossfaded (no jump is left in the samples).
    bool crossfaded() const { return crossfaded_; }

    // Add sound. Over the cap, the oldest goes, down to the target: returns how many frames that was.
    size_t push(const int16_t* lr, size_t frames) {
        if (!frames) return 0;
        const size_t before = size();
        size_t dropped = 0;
        if (frames > cap_ || before > cap_ - frames) {
            dropped = before + frames - target_;
            keep_next(lr, frames, dropped);
            if (frames >= target_) {
                // A large batch never allocates more than the retained target.
                data_.assign(lr + (frames - target_) * 2, lr + frames * 2);
                head_ = 0;
                blend_head();
                return dropped;
            }
            head_ += dropped * 2;
        }
        if (head_ > 0 && (head_ * 2 >= data_.size() || data_.size() + frames * 2 > cap_ * 2)) {
            data_.erase(data_.begin(), data_.begin() + static_cast<std::ptrdiff_t>(head_));
            head_ = 0;
        }
        data_.insert(data_.end(), lr, lr + frames * 2);
        if (dropped) blend_head();
        return dropped;
    }

    // Take up to `frames` for the device: none until the target's worth is there (at the start, and
    // after running dry). Returns how many were written to `out`; `ran_dry` is set when the device
    // wanted more than there was while playing.
    size_t pull(int16_t* out, size_t frames, bool& ran_dry) {
        ran_dry = false;
        if (!frames) return 0;
        if (!playing_) {
            if (size() < target_) return 0;
            playing_ = true;
        }
        const size_t n = std::min(frames, size());
        if (n) std::memcpy(out, data_.data() + head_, n * 2 * sizeof(int16_t));
        head_ += n * 2;
        if (n < frames) playing_ = false, ran_dry = true;
        return n;
    }

    void clear() { data_.clear(), head_ = 0, playing_ = false; }

    // The sound queued, made again at another rate (the game's audio DMA went from 32 to 48 kHz or
    // back): the same time's worth at the same pitch, by a cubic through each four samples (Catmull-
    // Rom). It was dropped, a gap of the whole queue at every change; played as it was at the new
    // rate, it would have come out half as high again or two thirds as low. Playing or not, as it was.
    void resample(unsigned from, unsigned to) {
        const size_t n = size();
        if (!n || !from || !to || from == to) return;
        const size_t m = std::max<size_t>(1, static_cast<size_t>((uint64_t(n) * to + from / 2) / from));
        std::vector<int16_t> out(m * 2);
        const int16_t* in = data_.data() + head_;
        const auto at = [&](std::ptrdiff_t i, unsigned c) {
            return float(in[2 * size_t(std::clamp<std::ptrdiff_t>(i, 0, std::ptrdiff_t(n) - 1)) + c]);
        };
        const double step = double(from) / double(to);
        for (size_t j = 0; j < m; ++j) {
            const double x = double(j) * step;
            const auto i = static_cast<std::ptrdiff_t>(x);
            const float t = float(x - double(i));
            for (unsigned c = 0; c < 2; ++c) {
                const float p0 = at(i - 1, c), p1 = at(i, c), p2 = at(i + 1, c), p3 = at(i + 2, c);
                const float v = p1 + 0.5f * t * (p2 - p0 + t * (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3 + t * (3.0f * (p1 - p2) + p3 - p0)));
                out[2 * j + c] = static_cast<int16_t>(std::lround(std::clamp(v, -32768.0f, 32767.0f)));
            }
        }
        data_.swap(out);
        head_ = 0;
    }

private:
    // Before a drop of `dropped` frames: the frames that would have played next (the queue's, then
    // the batch `lr` being pushed), as many as the crossfade takes and the sound kept after it has.
    void keep_next(const int16_t* lr, size_t frames, size_t dropped) {
        crossfaded_ = false;
        const size_t available = size() + frames;
        fading_ = std::min({fade_, available - std::min(available, dropped), available});
        next_.resize(fading_ * 2);
        const size_t queued = size();
        for (size_t j = 0; j < fading_; ++j)
            for (unsigned c = 0; c < 2; ++c) next_[2 * j + c] = j < queued ? data_[head_ + 2 * j + c] : lr[2 * (j - queued) + c];
    }
    // After it: the kept frames' first ones faded in from those, which fade out (cos/sin: equal power,
    // for two pieces of music that don't line up; a linear crossfade dips 3 dB in the middle).
    void blend_head() {
        if (!fading_) return;
        constexpr double quarter_turn = 1.57079632679489661923;
        for (size_t j = 0; j < fading_; ++j) {
            const double t = (double(j) + 0.5) / double(fading_) * quarter_turn;
            const float in = float(std::sin(t)), out = float(std::cos(t));
            for (unsigned c = 0; c < 2; ++c) {
                int16_t& s = data_[head_ + 2 * j + c];
                s = static_cast<int16_t>(std::lround(std::clamp(float(s) * in + float(next_[2 * j + c]) * out, -32768.0f, 32767.0f)));
            }
        }
        crossfaded_ = true;
        fading_ = 0;
    }

    std::vector<int16_t> data_;
    size_t head_ = 0;  // index of the oldest sample
    size_t target_, cap_;
    bool playing_ = false;
    size_t fade_ = 0, fading_ = 0;  // the crossfade's length; frames kept in next_ for the drop under way
    std::vector<int16_t> next_;
    bool crossfaded_ = false;
};

// A gap (the queue ran dry, or starts again) or a trim of the queue is a jump in the samples: a
// click. Just that boundary is bridged over 2 ms; continuous sound passes through bit for bit.
// Silence is input too, so that the surround decoder's delay lines and SDL's resampler move on
// through a gap instead of keeping old sound until playing resumes. (From Mario Kart: Double
// Dash!! QilinRecomp.)
//
// Where the sound itself is there, its edges are faded rather than bridged: the queue running dry
// in the middle of a callback fades out the last 2 ms it has (it stopped mid-waveform and held its
// last value down to nothing: a tick, at every hitch of the game), and sound starting after silence
// fades in over 2 ms (it started at full level under a falling offset, its first waveform's edge
// intact: a tick on loud music).
class AudioTransitions {
public:
    void set_rate(unsigned rate) {
        ramp_ = std::max(1u, rate / 500);
        remaining_ = rising_ = 0;
        last_[0] = last_[1] = 0;
        sounding_ = false;
    }
    // The rate changed under sound that goes on (its queue made again at the new rate): the ramp's
    // length follows, the place and the last samples stay. (set_rate started again from silence,
    // so every change of rate ramped the sound down to nothing and up again: a 2 ms dip.) A ramp
    // under way keeps how far it has come (its frames left scaled to the new length: kept as they
    // were, the level stepped).
    void retime(unsigned rate) {
        const unsigned ramp = std::max(1u, rate / 500);
        const auto scaled = [&](unsigned left) { return static_cast<unsigned>((uint64_t(left) * ramp + ramp_ / 2) / ramp_); };
        remaining_ = std::min(scaled(remaining_), ramp);
        rising_ = std::min(scaled(rising_), ramp);
        ramp_ = ramp;
    }
    // `data` has room for `frames` stereo pairs, of which the first `valid` hold sound: the rest
    // become silence, the sound before it faded out.
    void process(int16_t* data, size_t valid, size_t frames, bool discontinuity = false) {
        // The sound ends in this callback: its last frames (up to the ramp's length) fade out.
        const size_t tail = valid < frames ? std::min(valid, size_t(ramp_)) : 0, tail_from = valid - tail;
        for (size_t i = 0; i < frames; ++i) {
            const bool sounding = i < valid;
            const int16_t raw[2] = {sounding ? data[2 * i] : int16_t{0}, sounding ? data[2 * i + 1] : int16_t{0}};
            if (sounding && !sounding_) rising_ = ramp_;  // (a start after silence)
            float gain = rising_ ? float(ramp_ - rising_) / float(ramp_) : 1.0f;
            if (i >= tail_from && sounding) gain *= float(valid - i) / float(tail + 1);
            // What is left of a jump (a trim; the end when there was nothing to fade; a start before
            // the last ramp down was over) is bridged from the last sample out.
            if ((i == 0 && discontinuity) || sounding != sounding_) {
                for (unsigned c = 0; c < 2; ++c) offset_[c] = float(last_[c]) - float(raw[c]) * gain;
                remaining_ = ramp_;
            }
            sounding_ = sounding;
            for (unsigned c = 0; c < 2; ++c) {
                const float v = float(raw[c]) * gain + (remaining_ ? offset_[c] * float(remaining_) / float(ramp_) : 0.0f);
                data[2 * i + c] = last_[c] = static_cast<int16_t>(std::clamp(v, -32768.0f, 32767.0f));
            }
            if (remaining_) --remaining_;
            if (rising_) --rising_;
        }
    }

private:
    unsigned ramp_ = 64, remaining_ = 0, rising_ = 0;
    int16_t last_[2] = {};
    float offset_[2] = {};
    bool sounding_ = false;
};

// The volume, and the mute while another window has the focus (settings), on the samples
// themselves, changed over 10 ms: SDL's stream gain jumps at once, and a jump in the middle of a
// waveform clicks as a gap's edge would (AudioTransitions). At full volume the samples pass as
// they are.
class AudioGain {
public:
    void set_rate(unsigned rate) { step_ = 1.0f / float(std::max(1u, rate / 100)); }
    void set(float gain) { target_ = std::clamp(gain, 0.0f, 1.0f); }  // reached over 10 ms
    void jump(float gain) { now_ = target_ = std::clamp(gain, 0.0f, 1.0f); }  // at once: nothing sounding yet
    float now() const { return now_; }
    // `frames` left/right pairs.
    void process(int16_t* data, size_t frames) {
        if (now_ == 1.0f && target_ == 1.0f) return;
        for (size_t i = 0; i < frames; ++i) {
            if (now_ != target_) now_ = now_ < target_ ? std::min(target_, now_ + step_) : std::max(target_, now_ - step_);
            for (unsigned c = 0; c < 2; ++c) data[2 * i + c] = static_cast<int16_t>(float(data[2 * i + c]) * now_);
        }
    }
private:
    float now_ = 1.0f, target_ = 1.0f, step_ = 1.0f / 480;
};

// What the player asked of the finished mix (settings): one channel for both ears (a single earbud, hearing on one
// side), the sides' balance, and a night mode that brings loud moments down and quiet ones up. As the game mixed it
// by default: the samples then pass untouched.
struct AudioShape {
    bool mono = false, night = false;
    int balance = 0;  // -100 (left only) to 100 (right only)
    bool operator==(const AudioShape&) const = default;
};

// AudioShape on the samples, a change taken over 10 ms as AudioGain's. Layouts: 1, 2, or 6 (FL FR FC LFE RL RR);
// in others only the first pair has sides.
class AudioShaper {
public:
    void set_rate(unsigned rate) {
        rate_ = std::max(rate, 1000u);
        step_ = 1.0f / float(rate_ / 100);
    }
    void set(const AudioShape& s) {
        const float b = float(std::clamp(s.balance, -100, 100)) / 100.0f;
        want_[kLeft] = std::min(1.0f, 1.0f - b);
        want_[kRight] = std::min(1.0f, 1.0f + b);
        want_[kMono] = s.mono ? 1.0f : 0.0f;
        want_[kNight] = s.night ? 1.0f : 0.0f;
    }
    void jump(const AudioShape& s) {
        set(s);
        std::copy(std::begin(want_), std::end(want_), std::begin(now_));
        level_ = 0;
        night_gain_ = 1;
    }
    bool idle() const {
        return now_[kLeft] == 1 && now_[kRight] == 1 && now_[kMono] == 0 && now_[kNight] == 0 &&
               std::equal(std::begin(want_), std::end(want_), std::begin(now_));
    }
    // T: int16_t, or float in the same units, as AudioGain's.
    template <class T>
    void process(T* data, size_t frames, unsigned channels = 2) {
        if (idle()) return;
        const unsigned ch = std::max(channels, 1u);
        const unsigned pairs = ch < 2 ? 0 : ch == 6 ? 2 : 1;
        for (size_t at = 0; at < frames; at += kBlock) {
            const size_t n = std::min(kBlock, frames - at);
            // The balance and mono move with every sample: block by block they went in steps of a fifteenth, a crackle
            // while the balance was moved.
            float was[kValues], by_sample[kValues];
            for (unsigned k = 0; k < kValues; ++k) {
                was[k] = now_[k];
                const float by = step_ * float(n);
                now_[k] = now_[k] < want_[k] ? std::min(want_[k], now_[k] + by) : std::max(want_[k], now_[k] - by);
                by_sample[k] = (now_[k] - was[k]) / float(n);
            }
            T* const block = data + at * ch;
            float from = night_gain_, to = 1.0f;
            if (now_[kNight] > 0) {
                // The level follows within 5 ms: a loud sound after a quiet moment went through them at twice its
                // height, cut off flat. The gain is down already where the sound (as far as it is known) would pass
                // full scale; only what is raised is held, not what the game made that loud.
                const float peak = peak_of(block, n * ch);
                to = 1.0f + (follow(peak, n) - 1.0f) * now_[kNight];
                const float next = at + n < frames ? peak_of(block + n * ch, std::min(kBlock, frames - at - n) * ch) : 0.0f;
                from = std::min(from, most_gain(peak));
                to = std::min(to, most_gain(std::max(peak, next)));
            }
            night_gain_ = to;
            for (size_t i = 0; i < n; ++i) {
                T* const f = block + i * ch;
                const float gain = from + (to - from) * float(i + 1) / float(n);
                const float done = float(i + 1);
                const float left = was[kLeft] + by_sample[kLeft] * done, right = was[kRight] + by_sample[kRight] * done,
                            mono = was[kMono] + by_sample[kMono] * done;
                float v[2 * 2] = {};  // (GCC 14 can't tell that `pairs` is the same in both loops)
                for (unsigned p = 0; p < pairs; ++p) {
                    const float l = f[p * 4], r = f[p * 4 + 1], middle = (l + r) * 0.5f;
                    v[p * 2] = (l + (middle - l) * mono) * left * gain;
                    v[p * 2 + 1] = (r + (middle - r) * mono) * right * gain;
                }
                if (gain != 1.0f)
                    for (unsigned c = 0; c < ch; ++c) f[c] = sample<T>(float(f[c]) * gain);
                for (unsigned p = 0; p < pairs; ++p) f[p * 4] = sample<T>(v[p * 2]), f[p * 4 + 1] = sample<T>(v[p * 2 + 1]);
            }
        }
    }
private:
    enum { kLeft, kRight, kMono, kNight, kValues };
    static constexpr size_t kBlock = 32;
    // Night mode: a third of the change in level over -20 dB, everything twice as loud. The level rises within 5 ms
    // and falls over half a second, so the gain doesn't pump with every note.
    static constexpr float kKnee = 0.1f, kMakeUp = 2.0f;
    template <class T>
    static T sample(float v) {
        v = std::clamp(v, -32768.0f, 32767.0f);
        if constexpr (std::is_same_v<T, float>) return v;
        else return static_cast<T>(v + (v < 0 ? -0.49f : 0.49f));
    }
    template <class T>
    static float peak_of(const T* data, size_t samples) {
        float peak = 0;
        for (size_t i = 0; i < samples; ++i) peak = std::max(peak, std::fabs(float(data[i])));
        return peak / 32768.0f;
    }
    static float most_gain(float peak) { return peak * kMakeUp > 0.99f ? std::max(0.99f / peak, 1.0f) : kMakeUp; }
    float follow(float now, size_t frames) {
        const float seconds = float(frames) / float(rate_);
        level_ += (now - level_) * std::min(1.0f, seconds / (now > level_ ? 0.005f : 0.5f));
        return level_ <= kKnee ? kMakeUp : kMakeUp * std::pow(level_ / kKnee, -2.0f / 3.0f);
    }
    unsigned rate_ = 48000;
    float step_ = 1.0f / 480, level_ = 0, night_gain_ = 1;
    float now_[kValues] = {1, 1, 0, 0}, want_[kValues] = {1, 1, 0, 0};
};

// What the device is given: the game's two channels as they are; 5.1 decoded
// from them (SurroundDecoder); or whichever suits the device (surround where
// it has six channels or more).
enum class SoundOutput : uint8_t { stereo, surround, device };

// The GameCube has two channels; its surround is Dolby Surround, carried in
// them: what is the same in both is the centre's, what is opposite is the
// rear's. This is the passive decoder a receiver of the time had: left and
// right as they are, the centre their sum, the rear their difference (band
// limited to 100 Hz - 7 kHz, each edge a second-order Butterworth filter, and
// 10 ms late, as the specification asks, so that front sounds leaking into it
// are heard from the front), both 3 dB down; nothing
// in the LFE channel (bass is the speakers' own to manage). Frames in:
// left, right. Frames out: front left, front right, centre, LFE, rear left,
// rear right (SDL's order for six channels).
class SurroundDecoder {
public:
    void set_rate(unsigned rate) {
        rate_ = rate ? rate : 32000;
        delay_.assign(std::max<size_t>(1, size_t(rate_) / 100), 0.0f);  // 10 ms (a sample at least: none below 100 Hz read past an empty line)
        at_ = 0;
        // The band's edges at 12 dB an octave, 3 dB down at 100 Hz and 7 kHz exactly: one pole each
        // let through a quarter of the sound an octave outside the band (the bass of a wide stereo
        // mix, which isn't the rear's, and the hiss and sibilance the specification keeps out of
        // it). An edge at or past Nyquist has nothing to take away and is left out.
        high_pass_ = Biquad::butterworth(100.0, rate_, true);
        low_pass_ = Biquad::butterworth(7000.0, rate_, false);
    }
    // The same, under sound that goes on: the rear's 10 ms of delay made again at the new rate (in
    // order, oldest first) and the filters' state kept, so the rear doesn't fall silent for 10 ms
    // and start again with a click at every change of rate (set_rate empties both).
    void change_rate(unsigned rate) {
        if (!rate || rate == rate_ || delay_.empty()) return set_rate(rate);
        std::vector<float> ordered(delay_.size());
        for (size_t i = 0; i < ordered.size(); ++i) ordered[i] = delay_[(at_ + i) % delay_.size()];
        rate_ = rate;
        delay_.assign(std::max<size_t>(1, size_t(rate_) / 100), 0.0f);
        for (size_t j = 0; j < delay_.size(); ++j) {
            const double x = delay_.size() > 1 ? double(j) * double(ordered.size() - 1) / double(delay_.size() - 1) : 0.0;
            const auto i = static_cast<size_t>(x);
            const double t = x - double(i);
            delay_[j] = float(ordered[i] + (i + 1 < ordered.size() ? (ordered[i + 1] - ordered[i]) * t : 0.0));
        }
        at_ = 0;
        const Biquad high = high_pass_, low = low_pass_;
        high_pass_ = Biquad::butterworth(100.0, rate_, true);
        low_pass_ = Biquad::butterworth(7000.0, rate_, false);
        high_pass_.z1 = high.z1, high_pass_.z2 = high.z2, low_pass_.z1 = low.z1, low_pass_.z2 = low.z2;
    }
    unsigned rate() const { return rate_; }
    size_t delay_frames() const { return delay_.size(); }
    void decode(const int16_t* lr, size_t frames, int16_t* out) {
        if (delay_.empty()) set_rate(rate_);
        constexpr float half_power = 0.70710678f;
        for (size_t i = 0; i < frames; ++i) {
            const float l = lr[2 * i], r = lr[2 * i + 1];
            const float difference = (l - r) * half_power;
            const float band = low_pass_.run(high_pass_.run(difference));
            const float rear = delay_[at_];
            delay_[at_] = band;
            at_ = (at_ + 1) % delay_.size();
            int16_t* o = out + 6 * i;
            o[0] = lr[2 * i], o[1] = lr[2 * i + 1];
            o[2] = clip((l + r) * half_power);
            o[3] = 0;
            // One rear signal for two speakers: each at half its power.
            o[4] = o[5] = clip(rear * half_power);
        }
    }

private:
    // A second-order section (transposed direct form II), its state flushed to zero once it has
    // decayed out of hearing: in the silence after a sound it would otherwise sink into the
    // denormal floats, a hundred times slower each on x86, on the device's thread.
    struct Biquad {
        float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f, z1 = 0.0f, z2 = 0.0f;
        // A Butterworth low or high pass at `hz` (Q of 1/sqrt 2, the bilinear transform's); one
        // that passes everything where the edge isn't below Nyquist.
        static Biquad butterworth(double hz, unsigned rate, bool high) {
            constexpr double pi = 3.14159265358979323846;
            const double w = 2.0 * pi * hz / double(rate);
            Biquad f;
            if (!(w < pi)) return f;
            const double c = std::cos(w), alpha = std::sin(w) * 0.70710678118654752, a0 = 1.0 + alpha;
            const double edge = high ? (1.0 + c) / 2.0 : (1.0 - c) / 2.0;
            f.b0 = float(edge / a0), f.b1 = float((high ? -2.0 : 2.0) * edge / a0), f.b2 = f.b0;
            f.a1 = float(-2.0 * c / a0), f.a2 = float((1.0 - alpha) / a0);
            return f;
        }
        float run(float x) {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            if (std::fabs(z1) < 1e-15f) z1 = 0.0f;
            if (std::fabs(z2) < 1e-15f) z2 = 0.0f;
            return y;
        }
    };
    static int16_t clip(float v) { return static_cast<int16_t>(std::clamp(v, -32768.0f, 32767.0f)); }
    unsigned rate_ = 32000;
    std::vector<float> delay_;
    size_t at_ = 0;
    Biquad high_pass_, low_pass_;
};

// When to go back to the settings' device while the system's default stands in for it. One plugged
// in again: at the next look (every 3 s). One that won't open: 30 s later. One that is listed but
// takes no sound (a driver that hangs) was gone back to every 3 s, a second and more of silence
// each time, for as long as the game ran: where it stops again within a minute of the return, the
// next is 30 s later, then twice as long each time, to ten minutes. Times in nanoseconds.
class DeviceReturn {
public:
    static constexpr uint64_t kSecond = 1'000'000'000, kLook = 3 * kSecond;
    bool look_due(uint64_t now) {  // whether to see if it is listed now
        if (looked_ && now - looked_ < kLook) return false;
        looked_ = now;
        return true;
    }
    bool go_back(uint64_t now, bool listed) {  // after that look
        if (!listed) not_before_ = wait_ = returned_ = 0;  // (unplugged: as new when it is there again)
        return listed && now >= not_before_;
    }
    void returned(uint64_t now) { returned_ = now; }
    void refused(uint64_t now) { not_before_ = now + 30 * kSecond; }
    // It stopped asking for sound, and the default takes over.
    void stopped(uint64_t now) {
        looked_ = now;
        wait_ = returned_ && now - returned_ < 60 * kSecond ? std::clamp(wait_ * 2, 30 * kSecond, 600 * kSecond) : 0;
        not_before_ = now + wait_;
    }

private:
    uint64_t looked_ = 0, not_before_ = 0, wait_ = 0, returned_ = 0;
};

// More sound queued ahead while the set latency proves too short (from Rhythm Heaven Fever
// QilinRecomp). A queue held at a set length that keeps running dry, because the system wakes the
// threads later than it did (a power plan's change, a laptop put on its charger), crackled for as long
// as that lasted; the player had to find the latency setting. Three dry moments within ten seconds add
// 10 ms, at most 40; a minute without one takes 10 ms off again, and longer each time that proves too
// soon. The queue follows by its playback speed, or at the dry moment by the silence that is put there
// anyway. Times in milliseconds.
class AudioCushion {
public:
    static constexpr int kStepMs = 10, kMostMs = 40;
    static constexpr uint64_t kWindowMs = 10'000, kCalmMs = 60'000, kLongestCalmMs = 16 * kCalmMs;
    // The game's sound this late is a stall (a load, a window being moved): no cushion covers it.
    static constexpr double kStallMs = 150;

    // The queue ran dry at `now`, the game's sound having come `waited_ms` after the block before.
    // True: the cushion grew.
    bool dry(uint64_t now, double waited_ms) {
        if (waited_ms > kStallMs) return false;
        calm_since_ = now;
        const uint64_t third = at_[1];  // (the dry moment two before this one; +1 as kept)
        at_ = {now + 1, at_[0]};
        if (ms_ >= kMostMs || third == 0 || now + 1 - third > kWindowMs) return false;
        ms_ += kStepMs;
        at_ = {};
        if (shrunk_) calm_ = std::min(2 * calm_, kLongestCalmMs), shrunk_ = false;
        return true;
    }
    int ms(uint64_t now) {
        if (ms_ > 0 && now - calm_since_ >= calm_) ms_ -= kStepMs, calm_since_ = now, shrunk_ = true;
        return ms_;
    }

private:
    int ms_ = 0;
    bool shrunk_ = false;
    uint64_t calm_ = kCalmMs, calm_since_ = 0;
    std::array<uint64_t, 2> at_{};  // the last two dry moments, plus 1 (0: none)
};

class AudioOut {
public:
    // The sound queued ahead of the device, the latency it adds (settings: [sound] latency): 40 ms
    // unless asked otherwise, never under what the device can be kept fed with (audio_limits).
    static constexpr unsigned kDefaultLatencyMs = 40, kLeastLatencyMs = 10, kMostLatencyMs = 200;
    // A drop of queued sound (over the cap, or a trim to a shorter one) crossfades this long (AudioQueue).
    static constexpr double kCrossfadeMs = 5.0;
    struct Options {
        std::string device;  // by its name; empty, or one that isn't there: the system's default
        SoundOutput output = SoundOutput::stereo;
        unsigned latency_ms = kDefaultLatencyMs;
        // Windows: the device in WASAPI's exclusive mode (wasapi.hpp), shared through SDL where it's
        // refused (said in the log); elsewhere, and with an SDL driver other than WASAPI, ignored.
        bool exclusive = false;
    };
    // The playback devices' names, for the settings.
    static std::vector<std::string> playback_devices();

    AudioOut();  // the system's default device, stereo
    explicit AudioOut(const Options& options);  // silent while audio is unavailable; keep_playing retries
    ~AudioOut();
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Queue `frames` left/right pairs at `rate` Hz.
    void push(const int16_t* left_right, size_t frames, unsigned rate);

    void set_volume(unsigned percent, bool muted = false);
    // Mono, balance and night mode, taken over 10 ms. Any thread, without a lock.
    void set_shape(const AudioShape& shape);
    // The device stopped (true) or playing again: for an app sent to the
    // background (iPadOS). A device opened again meanwhile stays as asked,
    // and keep_playing doesn't take the quiet for a lost device. Main thread.
    void set_paused(bool paused);

    // For the main thread, every pass (cheap: it looks twice a second): a
    // device that stopped asking for sound for a second (unplugged, lost) is
    // left for the system's default; with no device at all, again every 3 s
    // until one is there; the settings' device, plugged in again while the
    // default stood in for it, is gone back to. Returns what changed, for the
    // log (empty: nothing). The opening, which can take half a second and more (a Bluetooth headset
    // waking up), is done on a thread of its own: its answer comes from a later call, and the sound
    // made meanwhile goes nowhere.
    std::string keep_playing();
    // Tests: the device stops asking for sound, as an unplugged one does.
    void stop_device_for_test();
    // SDL removed device `which` (its event watch, any thread): if the stream plays on it, keep_playing opens the
    // system's default (Toy Commander's).
    void device_removed(uint32_t which);
    // Tests: the SDL device the stream plays on (0: none).
    uint32_t stream_device_for_test() const { return stream_device_.load(std::memory_order_acquire); }
    // Tests: the queue's limits set for a device that takes `period_ms` at a time, as after SDL moved
    // the stream to another device (keep_playing reads the device's own period again).
    void set_device_period_for_test(double period_ms);

    // (What the main thread reads is as it was after the last keep_playing: Shown.)
    double target_ms() const { return shown_.target_ms + cushion_ms(); }
    // Of it, what was added because the sound kept running dry (AudioCushion).
    int cushion_ms() const { return cushion_ms_.load(std::memory_order_relaxed); }
    // The device's own buffer, played after the queue: a period, the sound it takes at a time (0: not known).
    double device_period_ms() const { return shown_.period_ms; }
    // Asked for below what the device can be kept fed with: raised to target_ms() (for the log).
    bool latency_raised() const { return shown_.target_ms > double(options_.latency_ms); }
    // What was opened, for the log: the device's name, and whether it's given 5.1.
    const std::string& device_name() const { return shown_.name; }
    bool surround() const { return shown_.surround; }
    bool exclusive() const { return shown_.exclusive; }

    // Since the last call (any thread): how much was queued on average and at
    // most, the playback speed, how often the queue ran dry, and how often and
    // how much of it was dropped for being over the cap.
    struct Stats {
        double average_ms = 0, max_ms = 0, ratio = 1, dropped_ms = 0;
        uint32_t pushes = 0, empty = 0, dropped = 0, callbacks = 0;
    };
    Stats take_stats();

private:
    void feed(SDL_AudioStream* stream, int bytes);
    bool open(bool fallback);
    void set_target();
    bool limit_queue();
    // Closes and opens a device on a thread of its own (here, where the system gives none), then the
    // note for the log from finish_reopening.
    std::string reopen(std::function<std::string()> work);
    std::string finish_reopening();
    void look_again();
    std::string follow_device_period();
    std::string return_to_chosen(uint64_t now);
    void set_device_period(double period_ms);
    // `fade`: a device still playing is faded out first (fade_out), not cut off in the middle of a
    // waveform (a click when going back to the settings' device, and at the end).
    void close(bool fade = false);
    void fade_out();

    // What the main thread is told of the device, taken while no other thread opens one.
    struct Shown {
        std::string name;
        double target_ms = kDefaultLatencyMs, period_ms = 0;
        bool surround = false, exclusive = false;
    } shown_;
    std::thread reopening_thread_;
    std::atomic<bool> reopening_{false};  // it holds device_lock_ and everything it guards
    std::string reopened_note_;
    float wanted_gain_ = 1.0f;     // set_volume's and set_paused's, given on once it is done
    bool wanted_paused_ = false;

    Options options_;
    // Taken before the stream's lock by push and set_volume, and by
    // keep_playing while it replaces the stream (null: no device for now).
    std::mutex device_lock_;
    SDL_AudioStream* stream_ = nullptr;
    bool audio_up_ = false;
#if defined(_WIN32)
    std::unique_ptr<wasapi::Exclusive> exclusive_;  // the device exclusively, which owns stream_ (null: SDL's device stream)
    std::string exclusive_refused_;                 // why it was last refused (said once)
#endif
    std::atomic<uint64_t> feeds_{0};  // the device's callbacks so far
    std::atomic<bool> lost_{false};   // SDL failed on the stream (lose): keep_playing opens a device again
    // The device the stream plays on (SDL's id; 0 with none, or exclusive). A device chosen by name and unplugged goes
    // on taking the sound and dropping it (SDL's zombie device), so its callback never stops: SDL says so only by an
    // event (audio.cpp's removal_watch).
    std::atomic<uint32_t> stream_device_{0};
    PlayingDevice device_;  // its format, as its callbacks last had it (feed; SDL's shared one only)
    uint64_t feeds_seen_ = 0, checked_ns_ = 0, retry_ns_ = 0;  // keep_playing's own
    // The system's default plays while the settings name a device (not connected at open, or
    // unplugged since): keep_playing looks for it every few seconds and goes back to it.
    bool on_fallback_ = false;
    DeviceReturn chosen_;
    unsigned silent_ = 0;
    bool paused_ = false;  // set_paused's (the main thread's, as keep_playing)
    unsigned rate_ = 0, channels_ = 2;
    std::string device_name_;
    SurroundDecoder surround_;       // the device thread's own
    std::vector<int16_t> decoded_;
    double target_ms_ = kDefaultLatencyMs, cap_ms_ = 2.0 * kDefaultLatencyMs, device_period_ms_ = 0;
    double smoothed_ms_ = kDefaultLatencyMs, ratio_ = 1.0;  // the pushing thread's own
    AudioCushion cushion_;             // the same thread's, kept from one device to the next
    std::atomic<int> cushion_ms_{0};   // of the queue's target, on top of target_ms_
    std::atomic<bool> dry_{false};     // the queue ran dry since the last push
    std::atomic<uint64_t> pushed_ns_{0};  // when the last push was (0: none since a pause or an opening)
    // SDL stream lock protects the queue, format and resampler state, including callbacks.
    float gain_ = 1.0f;
    AudioQueue queue_{0, 0};
    // What a low-rate device can't play, taken out last (feed; under the stream's lock), and that device's rate.
    AudioBandLimit band_limit_;
    unsigned device_rate_ = 0;
    std::atomic<uint32_t> shape_{100};  // set_shape's: the balance + 100, then a bit for mono and one for night
    uint32_t applied_shape_ = 100;      // as shaper_ has it (feed)
    AudioShaper shaper_;                // on the samples, before the volume (feed)
    AudioGain gain_ramp_;  // gain_ on the samples (feed)
    // The fade at a pause and before a playing device is closed (feed; 0 while paused), and whether
    // feed has brought it to silence (fade_out waits for that, then a period for it to be heard).
    AudioGain pause_ramp_;
    std::atomic<bool> pause_faded_{false};
    AudioTransitions transitions_;
    bool discontinuity_ = false;  // under the stream lock: a producer trimmed the queue
    std::vector<int16_t> feeding_;  // the device thread's own
    std::atomic<uint64_t> sum_us_{0}, dropped_us_{0};
    std::atomic<uint32_t> max_us_{0}, pushes_{0}, empty_{0}, dropped_{0}, ratio_ppm_{1000000}, callbacks_{0};
};

// The queue's target and cap for the latency asked for and the device's period
// (0: not known). The device takes a period at a time, and the game's sound
// comes 5 ms at a time with the game thread's jitter on top, so the target is
// at least twice a period and 10 ms: less, and the queue runs dry before each
// read. The cap leaves room for a burst: twice the target, at least 20 ms over.
struct AudioLimits {
    double target_ms, cap_ms;
};
inline AudioLimits audio_limits(double latency_ms, double period_ms) {
    const double target = std::max(latency_ms, 2.0 * period_ms + 10.0);
    return {target, std::max(2.0 * target, target + 20.0)};
}

// The playback speed for a queue of `smoothed_ms` against `target_ms`: up to
// 0.5% faster when over, slower when under; 0.4% per target's worth of error,
// so 40 ms too much drains in about 10 s.
inline double audio_rate_ratio(double smoothed_ms, double target_ms) {
    if (!std::isfinite(smoothed_ms) || !std::isfinite(target_ms) || target_ms <= 0.0) return 1.0;
    const double err = (smoothed_ms - target_ms) / target_ms;
    return 1.0 + std::clamp(0.004 * err, -0.005, 0.005);
}

}  // namespace qilin::host
