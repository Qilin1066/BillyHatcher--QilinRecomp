#include "qilin/host/audio.hpp"
#include "qilin/host/vulkan.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>

namespace qilin::host {

namespace {
// Through the host's fatal path (vulkan.hpp's die), so the message reaches the log.
[[noreturn]] void fail(const char* what) { die("sound: %s: %s", what, SDL_GetError()); }
// SDL holds this same recursive lock while calling feed(). All producers
// take it first as well: there is no second mutex whose order can invert.
struct StreamLock {
    SDL_AudioStream* stream;
    explicit StreamLock(SDL_AudioStream* s) : stream(SDL_LockAudioStream(s) ? s : nullptr) {}
    ~StreamLock() { if (stream) SDL_UnlockAudioStream(stream); }
    explicit operator bool() const { return stream != nullptr; }
};
size_t frames_of(double ms, unsigned rate) { return static_cast<size_t>(ms * double(rate) / 1000.0); }
// SDL failing on a running stream (a driver hiccup, a device gone in the middle
// of a call) doesn't end the game, as in Punch-Out!! QilinRecomp's host: the
// device counts as lost, the sound goes nowhere, and keep_playing opens one
// again on its next look (within half a second). Said once a loss.
void lose(std::atomic<bool>& lost, const char* what) {
    if (!lost.exchange(true, std::memory_order_acq_rel))
        std::fprintf(stderr, "billy: sound: %s: %s: opening the device again\n", what, SDL_GetError());
}
}  // namespace

std::vector<std::string> AudioOut::playback_devices() {
    std::vector<std::string> out;
    const bool started = SDL_InitSubSystem(SDL_INIT_AUDIO);
    int n = 0;
    if (SDL_AudioDeviceID* ids = started ? SDL_GetAudioPlaybackDevices(&n) : nullptr) {
        for (int i = 0; i < n; ++i)
            if (const char* name = SDL_GetAudioDeviceName(ids[i])) out.push_back(name);
        SDL_free(ids);
    }
    if (started) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return out;
}

AudioOut::AudioOut() : AudioOut(Options{}) {}

AudioOut::AudioOut(const Options& options) : options_(options) {
    rate_ = 32000;
    audio_up_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (!audio_up_) {
        std::fprintf(stderr, "billy: audio can't start (%s): playing silently until it can be initialized\n", SDL_GetError());
        device_name_ = "none";
        return;
    }
    if (open(false)) return;
    // The settings' device is connected but won't open (taken by another program in exclusive
    // mode, say): the system's default, as for one that isn't connected.
    if (!options_.device.empty() && device_name_ == options_.device) {
        std::fprintf(stderr, "billy: the settings' sound device \"%s\" can't be opened (%s): using the system's default\n",
                     options_.device.c_str(), SDL_GetError());
        if (open(true)) return;
    }
    // No sound device at all (none connected, a driver that doesn't answer): not a reason to stop.
    // The game plays without sound, and keep_playing opens a device once there is one, as it does
    // after the last one is unplugged. (As Toy Commander QilinRecomp's.)
    std::fprintf(stderr, "billy: no sound output device (%s): silent until one is connected\n", SDL_GetError());
    device_name_ = "none";
}

// The stream on the device the options name (or, `fallback`, the system's
// default whatever they name), at the current rate. Under device_lock_ once
// running.
static SDL_AudioDeviceID find_playback_device(const std::string& wanted) {
    SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int n = 0;
    if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
        for (int i = 0; i < n && id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK; ++i)
            if (const char* name = SDL_GetAudioDeviceName(ids[i]); name && wanted == name) id = ids[i];
        SDL_free(ids);
    }
    return id;
}

SDL_AudioStream* AudioOut::start_shared_stream(uint32_t on, unsigned channels, unsigned rate) {
    const SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels), static_cast<int>(rate)};
    const SDL_AudioStreamCallback feed_it = [](void* self, SDL_AudioStream* stream, int additional, int) {
        static_cast<AudioOut*>(self)->feed(stream, additional);
    };
    // A latency under the default needs a device that takes less at a time than the system's usual
    // 10 ms (the target is at least twice a period and 10 ms: audio_limits): a period that fits the
    // latency asked for, 2 to 10 ms in whole milliseconds of the device's rate, which WASAPI's shared
    // mode grants down to its driver's least (IAudioClient3) and the other systems' drivers likewise.
    // One that refuses it is opened with its own. (SDL_AUDIO_DEVICE_SAMPLE_FRAMES set by hand wins.)
    const auto start = [this](SDL_AudioStream* candidate) -> SDL_AudioStream* {
        if (!candidate || paused_ || SDL_ResumeAudioStreamDevice(candidate)) return candidate;
        const std::string error = SDL_GetError();
        SDL_DestroyAudioStream(candidate);
        SDL_SetError("%s", error.c_str());
        return nullptr;
    };
    if (options_.latency_ms < kDefaultLatencyMs && !SDL_GetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES)) {
        SDL_AudioSpec own{};
        const int freq = SDL_GetAudioDeviceFormat(on, &own, nullptr) && own.freq > 0 ? own.freq : 48000;
        const int ms = std::clamp((int(options_.latency_ms) - 10) / 2, 2, 10);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(freq * ms / 1000).c_str());
        SDL_AudioStream* candidate = SDL_OpenAudioDeviceStream(on, &spec, feed_it, this);
        SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES);
        if (auto* started = start(candidate)) return started;
    }
    return start(SDL_OpenAudioDeviceStream(on, &spec, feed_it, this));
}

void AudioOut::adopt_shared_stream(SDL_AudioStream* stream, unsigned channels, unsigned rate) {
    // Only the chosen stream can read the queue. Stop the old callback
    // before resetting it, after the replacement has started successfully.
    callback_stream_.store(nullptr, std::memory_order_release);
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = stream;
    channels_ = channels;
    rate_ = rate;
    lost_.store(false, std::memory_order_release);
    // A device that takes its sound in large pieces needs more queued than one that takes 10 ms at a time.
    SDL_AudioSpec device{};
    int piece = 0;
    device_period_ms_ = 0;
    if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &device, &piece) && device.freq > 0 && piece > 0)
        device_period_ms_ = double(piece) * 1000.0 / double(device.freq);
    set_target();
    surround_.set_rate(rate_);
    transitions_.set_rate(rate_);
    gain_ramp_.set_rate(rate_);
    gain_ramp_.jump(gain_);
    discontinuity_ = false;
    silent_ = 0;
    checked_ns_ = SDL_GetTicksNS();
    feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    preferred_probe_ns_ = checked_ns_ + 1'000'000'000;
    callback_stream_.store(stream_, std::memory_order_release);
}

bool AudioOut::try_preferred_device(uint64_t now) {
    if (!stream_ || paused_ || options_.device.empty() || device_name_ != "the system's default device" || now < preferred_probe_ns_) return false;
#if defined(_WIN32)
    if (options_.exclusive) return false;
#endif
    preferred_probe_ns_ = now + 1'000'000'000;
    const auto id = find_playback_device(options_.device);
    if (id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) return false;
    unsigned channels = options_.output == SoundOutput::surround ? 6 : 2;
    if (options_.output == SoundOutput::device) {
        SDL_AudioSpec own{};
        if (SDL_GetAudioDeviceFormat(id, &own, nullptr) && own.channels >= 6) channels = 6;
    }
    SDL_AudioStream* candidate = start_shared_stream(id, channels, requested_rate_);
    if (!candidate) return false;
    device_name_ = options_.device;
    adopt_shared_stream(candidate, channels, requested_rate_);
    return true;
}

bool AudioOut::open(bool fallback, bool allow_default) {
    rate_ = requested_rate_;
    // The device asked for, if it's there; else the system's default, which SDL
    // moves to the new default device when the system's changes.
    SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    device_name_ = "the system's default device";
    if (!options_.device.empty() && !fallback) {
        id = find_playback_device(options_.device);
        if (!allow_default && id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) return false;
        if (id != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) device_name_ = options_.device;
        if (id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)
            std::fprintf(stderr, "billy: the settings' sound device \"%s\" isn't connected: using the system's default\n", options_.device.c_str());
    }
    // Surround where it's asked for, or where it's left to a device that has six channels or more.
    channels_ = options_.output == SoundOutput::surround ? 6 : 2;
    if (options_.output == SoundOutput::device) {
        SDL_AudioSpec own{};
        if (SDL_GetAudioDeviceFormat(id, &own, nullptr) && own.channels >= 6) channels_ = 6;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels_), static_cast<int>(rate_)};
    surround_.set_rate(rate_);
    transitions_.set_rate(rate_);
    gain_ramp_.set_rate(rate_);
    gain_ramp_.jump(gain_);  // (no callback yet: nothing sounding)
    discontinuity_ = false;
    // The device asks for sound as it needs it (feed): nothing waits inside SDL.
    const SDL_AudioStreamCallback feed_it = [](void* self, SDL_AudioStream* stream, int additional, int) {
        static_cast<AudioOut*>(self)->feed(stream, additional);
    };
#if defined(_WIN32)
    // Exclusive mode first where it's asked for (settings: [sound] exclusive), on the device SDL
    // would open. Only with SDL's WASAPI driver: a run with SDL_AUDIO_DRIVER=dummy or disk never
    // takes the real device.
    if (options_.exclusive) {
        const char* driver = SDL_GetCurrentAudioDriver();
        std::string why = "SDL's sound driver isn't WASAPI";
        if (driver && std::string_view(driver) == "wasapi")
            exclusive_ = wasapi::Exclusive::open(id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ? std::string() : device_name_, spec, why);
        if (exclusive_) {
            stream_ = exclusive_->stream();
            device_name_ = exclusive_->description();
            device_period_ms_ = exclusive_->period_ms();
            // The queue set up before feed is installed: the device's thread is already running and
            // calls feed (which reads the queue under the stream's lock) from the moment it is.
            set_target();
            exclusive_->set_paused(paused_);
            callback_stream_.store(stream_, std::memory_order_release);
            if (SDL_SetAudioStreamGetCallback(stream_, feed_it, this)) return true;
            // Not a reason to stop the game: the device is shared through SDL instead, as for any
            // other refusal of exclusive mode (this ended the game before).
            why = std::string("its stream can't be fed: ") + SDL_GetError();
            close();
        }
        if (why != exclusive_refused_)  // (said once, not at every retry for a lost device)
            std::fprintf(stderr, "billy: sound: no exclusive mode on %s (%s): sharing it through SDL\n", device_name_.c_str(), why.c_str());
        exclusive_refused_ = why;
    }
#endif
    SDL_AudioStream* stream = start_shared_stream(id, channels_, rate_);
    if (!stream) return false;
    adopt_shared_stream(stream, channels_, rate_);
    return true;
}

AudioOut::~AudioOut() {
    close();
    if (audio_up_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// The stream and its device gone (exclusive: its thread stopped first, which owns the stream).
void AudioOut::close() {
    callback_stream_.store(nullptr, std::memory_order_release);
#if defined(_WIN32)
    if (exclusive_) {
        exclusive_.reset();
        stream_ = nullptr;
        return;
    }
#endif
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
}

// The queue's target and cap for the latency asked for on this device, the queue emptied (open).
void AudioOut::set_target() {
    const AudioLimits limits = audio_limits(double(std::clamp(options_.latency_ms, kLeastLatencyMs, kMostLatencyMs)), device_period_ms_);
    target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
    smoothed_ms_ = target_ms_;
    ratio_ = 1.0;
    ratio_ppm_.store(1000000, std::memory_order_relaxed);
    queue_.clear();
    queue_.set_limits(frames_of(target_ms_, rate_), frames_of(cap_ms_, rate_));
}

// The main thread, each pass: a device that has stopped asking for sound (its
// callback silent for a second while the program ran) was unplugged or lost
// (a Bluetooth headset gone, a USB card pulled, the driver restarted): SDL
// moves a stream on the default device by itself, but one on a device chosen
// by name just goes quiet. Here it moves to the system's default, and with no
// device at all it tries again every few seconds; nothing stops the game.
std::string AudioOut::keep_playing() {
    const std::lock_guard lock(device_lock_);
    const uint64_t now = SDL_GetTicksNS();
    if (now - checked_ns_ < 500'000'000) return {};
    // A stream SDL failed on (lose): opened again now, paused or not.
    const bool lost = lost_.load(std::memory_order_acquire);
    if (!lost && try_preferred_device(now)) return "sound: returned to the preferred output " + device_name_;
    if (lost) {
        checked_ns_ = now, feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    } else {
        const uint64_t since = now - checked_ns_;
        checked_ns_ = now;
        const uint64_t feeds = feeds_.load(std::memory_order_relaxed);
        const bool moved = feeds != feeds_seen_;
        feeds_seen_ = feeds;
        if (paused_ && stream_) {  // quiet because it was asked to be (set_paused)
            silent_ = 0;
            return {};
        }
        // A long time since the last look: this thread didn't run either (the PC asleep): not the device's fault.
        if (moved || (stream_ && since > 2'000'000'000)) {
            silent_ = 0;
            return moved ? follow_device_format() : std::string();
        }
        if (stream_ && ++silent_ < 2) return {};
        if (!stream_ && now - retry_ns_ < 3'000'000'000) return {};
    }
    retry_ns_ = now;
    const std::string was = device_name_;
    close();
    silent_ = 0;
    lost_.store(false, std::memory_order_release);  // (the old stream is gone: nothing more of it)
    if (!audio_up_) {
        audio_up_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
        if (!audio_up_) return {};
    }
    const bool default_first = !options_.device.empty() && was == options_.device;
    bool opened = open(default_first);
    if (!opened && default_first) opened = open(false, false);
    if (!opened && !default_first && !options_.device.empty() && device_name_ == options_.device)
        opened = open(true);
    if (!opened) {
        device_name_ = "none";
        return was == "none" ? std::string() : "sound: " + was + " stopped, and there is no other sound device: silent until one is connected";
    }
    // (As Mario Kart: Double Dash!! QilinRecomp's: no device before isn't one that stopped.)
    if (was == "none") return "sound: a device is connected: now on " + device_name_ + (channels_ == 6 ? ", 5.1" : ", stereo");
    return "sound: " + was + (lost ? " failed" : " stopped (unplugged?)") + ": now on " + device_name_ + (channels_ == 6 ? ", 5.1" : ", stereo");
}

// SDL moves a stream on the system's default device to the new default when the system's
// changes, and that device takes its sound in pieces of its own size: the period asked for at
// open (a short one for a low latency) isn't asked of it. The queue's target follows the period
// read again while the device plays, so a longer one doesn't run it dry until a restart; what is
// queued stays. Returns what changed, for the log. (The period was read only at open.)
std::string AudioOut::follow_device_format() {
#if defined(_WIN32)
    if (exclusive_) return {};  // (its own device, never moved)
#endif
    SDL_AudioSpec device{};
    int piece = 0;
    if (!stream_ || !SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &device, &piece))
        return {};

    std::string layout_note;
    if (options_.output == SoundOutput::device && device.channels > 0) {
        const unsigned channels = device.channels >= 6 ? 6u : 2u;
        if (channels != channels_) {
            const StreamLock stream_lock(stream_);
            if (!stream_lock) {
                lose(lost_, "cannot lock the audio stream");
                return {};
            }
            // SDL queued frames use the old layout. The producer queue is still stereo.
            const SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels), static_cast<int>(rate_)};
            if (!SDL_ClearAudioStream(stream_) || !SDL_SetAudioStreamFormat(stream_, &spec, nullptr)) {
                lose(lost_, "the sound output layout can't change");
                return {};
            }
            channels_ = channels;
            surround_.set_rate(rate_);
            transitions_.set_rate(rate_);
            discontinuity_ = false;
            layout_note = channels_ == 6 ? "sound: output layout is now 5.1" : "sound: output layout is now stereo";
        }
    }

    if (device.freq <= 0 || piece <= 0) return layout_note;
    const double period = double(piece) * 1000.0 / double(device.freq), was = device_period_ms_;
    if (std::fabs(period - was) < 0.5) return layout_note;
    set_device_period(period);
    char note[160];
    std::snprintf(note, sizeof note, "sound: the device's period is now %.1f ms (was %.1f): aiming for %.1f ms queued", period, was, target_ms_);
    if (layout_note.empty()) return note;
    return layout_note + ". " + note;
}

// The queue's target and cap for a device period, without emptying it.
void AudioOut::set_device_period(double period_ms) {
    device_period_ms_ = period_ms;
    const AudioLimits limits = audio_limits(double(std::clamp(options_.latency_ms, kLeastLatencyMs, kMostLatencyMs)), period_ms);
    if (!stream_) {
        target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
        return;
    }
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        lose(lost_, "cannot lock the audio stream");
        return;
    }
    target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
    const size_t before = queue_.size();
    queue_.set_limits(frames_of(target_ms_, rate_), frames_of(cap_ms_, rate_));
    if (const size_t dropped = before - queue_.size()) {
        discontinuity_ = true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
        dropped_us_.fetch_add(static_cast<uint64_t>(double(dropped) * 1e6 / double(rate_)), std::memory_order_relaxed);
        smoothed_ms_ = target_ms_;
    }
}
void AudioOut::set_device_period_for_test(double period_ms) {
    const std::lock_guard lock(device_lock_);
    set_device_period(period_ms);
}

void AudioOut::stop_device_for_test() {
    const std::lock_guard l(device_lock_);
#if defined(_WIN32)
    if (exclusive_) return exclusive_->set_paused(true);
#endif
    if (stream_) SDL_PauseAudioStreamDevice(stream_);
}

// The device's thread: SDL needs `bytes` more of the stream's own format.
void AudioOut::feed(SDL_AudioStream* stream, int bytes) {
    if (callback_stream_.load(std::memory_order_acquire) != stream) return;
    feeds_.fetch_add(1, std::memory_order_relaxed);  // (alive: keep_playing)
    if (bytes <= 0) return;
    const size_t frame_bytes = size_t{2} * channels_;
    const size_t frames = (static_cast<size_t>(bytes) + frame_bytes - 1) / frame_bytes;
    feeding_.resize(frames * 2);
    callbacks_.fetch_add(1, std::memory_order_relaxed);
    bool ran_dry;
    const size_t n = queue_.pull(feeding_.data(), frames, ran_dry);
    if (ran_dry) empty_.fetch_add(1, std::memory_order_relaxed);
    // Everything asked for is given, what the queue lacks as silence: the gap's edges are ramped
    // (AudioTransitions), and the surround decoder and SDL's resampler run on through it.
    transitions_.process(feeding_.data(), n, frames, discontinuity_);
    discontinuity_ = false;
    gain_ramp_.process(feeding_.data(), frames);  // (the volume)
    const int16_t* data = feeding_.data();
    if (channels_ == 6) {
        decoded_.resize(frames * 6);
        surround_.decode(feeding_.data(), frames, decoded_.data());
        data = decoded_.data();
    }
    if (!SDL_PutAudioStreamData(stream, data, static_cast<int>(frames * frame_bytes))) lose(lost_, "the sound callback can't queue data");
}

void AudioOut::push(const int16_t* lr, size_t frames, unsigned rate) {
    if (!frames) return;
    if (!lr || rate == 0 || rate > 192000 || frames > size_t(std::numeric_limits<int>::max()) / 4)
        fail("invalid sound buffer or sample rate");
    const std::lock_guard device_lock(device_lock_);  // (before the stream's: keep_playing takes them in this order)
    // No device for now, or a lost one until keep_playing opens another: the sound goes nowhere.
    requested_rate_ = rate;
    if (paused_) return;
    if (!stream_ || lost_.load(std::memory_order_acquire)) return;
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        lose(lost_, "cannot lock the audio stream");
        return;
    }
    size_t before, dropped;
    {
        if (rate != rate_) {  // what is queued was made for the old rate: it goes
            if (!SDL_ClearAudioStream(stream_)) return lose(lost_, "the old sound format can't be cleared");
            smoothed_ms_ = target_ms_;
            const SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels_), static_cast<int>(rate)};
            if (!SDL_SetAudioStreamFormat(stream_, &spec, nullptr)) return lose(lost_, "the sound rate can't change");
            if (!SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f)) return lose(lost_, "the sound speed can't reset");
            ratio_ = 1.0;
            ratio_ppm_.store(1000000, std::memory_order_relaxed);
            rate_ = rate;
            surround_.set_rate(rate_);
            transitions_.set_rate(rate_);
            gain_ramp_.set_rate(rate_);
            discontinuity_ = false;
            queue_.clear();
            queue_.set_limits(frames_of(target_ms_, rate_), frames_of(cap_ms_, rate_));
        }
        before = queue_.size();
        dropped = queue_.push(lr, frames);
    }
    if (dropped) {
        discontinuity_ = true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
        dropped_us_.fetch_add(static_cast<uint64_t>(double(dropped) * 1e6 / double(rate)), std::memory_order_relaxed);
        smoothed_ms_ = target_ms_;
    }
    const double ms = double(before) * 1000.0 / double(rate);
    // Smoothed over about 50 pushes (a quarter second at 5 ms each): the drift is slow.
    smoothed_ms_ += ((dropped ? target_ms_ : ms) - smoothed_ms_) * 0.02;
    const double ratio = audio_rate_ratio(smoothed_ms_, target_ms_);
    if (std::fabs(ratio - ratio_) >= 0.0001) {  // SDL rebuilds its resampler: not for every push
        if (!SDL_SetAudioStreamFrequencyRatio(stream_, static_cast<float>(ratio))) return lose(lost_, "the sound speed can't change");
        ratio_ = ratio;
        ratio_ppm_.store(static_cast<uint32_t>(std::lround(ratio * 1e6)), std::memory_order_relaxed);
    }
    const auto us = static_cast<uint32_t>(ms * 1000.0);
    sum_us_.fetch_add(us, std::memory_order_relaxed);
    pushes_.fetch_add(1, std::memory_order_relaxed);
    uint32_t m = max_us_.load(std::memory_order_relaxed);
    while (us > m && !max_us_.compare_exchange_weak(m, us, std::memory_order_relaxed)) {}
}

void AudioOut::set_volume(unsigned percent, bool muted) {
    const std::lock_guard device_lock(device_lock_);
    const float gain = muted ? 0.0f : float(std::min(percent, 100u)) / 100.0f;
    if (gain == gain_ || !stream_) {
        gain_ = gain;  // (a device opened later takes it)
        return;
    }
    gain_ = gain;
    // On the samples, over 10 ms (feed), exclusive or not: the stream's gain is left to Windows'
    // own volume (wasapi.cpp).
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        lose(lost_, "cannot lock the audio stream");
        return;
    }
    gain_ramp_.set(gain);
}

void AudioOut::set_paused(bool paused) {
    const std::lock_guard device_lock(device_lock_);
    if (paused == paused_) return;
    paused_ = paused;  // a replacement opens in the same state
    silent_ = 0;
    checked_ns_ = SDL_GetTicksNS();
    feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    if (!stream_ || (!paused && lost_.load(std::memory_order_acquire))) return;
    if (!paused) {
        (void)follow_device_format();
        if (lost_.load(std::memory_order_acquire)) return;
    }
#if defined(_WIN32)
    if (exclusive_) exclusive_->set_paused(paused);
    else
#endif
    if (!(paused ? SDL_PauseAudioStreamDevice(stream_) : SDL_ResumeAudioStreamDevice(stream_))) {
        if (paused) lose(lost_, "cannot pause the device");
        else lose(lost_, "cannot resume the device");
    }
    if (!paused) return;

    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        lose(lost_, "cannot lock the audio stream");
        return;
    }
    // A resumed game starts with fresh samples, including the SDL buffer.
    queue_.clear();
    smoothed_ms_ = target_ms_;
    ratio_ = 1.0;
    ratio_ppm_.store(1000000, std::memory_order_relaxed);
    transitions_.set_rate(rate_);
    gain_ramp_.jump(gain_);
    discontinuity_ = false;
    surround_.set_rate(rate_);
    if (!SDL_ClearAudioStream(stream_)) lose(lost_, "cannot clear audio on pause");
    if (!SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f)) lose(lost_, "cannot reset playback speed on pause");
}

AudioOut::Stats AudioOut::take_stats() {
    Stats s;
    s.pushes = pushes_.exchange(0, std::memory_order_relaxed);
    const uint64_t sum = sum_us_.exchange(0, std::memory_order_relaxed);
    s.average_ms = s.pushes ? double(sum) / double(s.pushes) / 1000.0 : 0;
    s.max_ms = max_us_.exchange(0, std::memory_order_relaxed) / 1000.0;
    s.empty = empty_.exchange(0, std::memory_order_relaxed);
    s.dropped = dropped_.exchange(0, std::memory_order_relaxed);
    s.callbacks = callbacks_.exchange(0, std::memory_order_relaxed);
    s.dropped_ms = double(dropped_us_.exchange(0, std::memory_order_relaxed)) / 1000.0;
    s.ratio = ratio_ppm_.load(std::memory_order_relaxed) / 1e6;
    return s;
}

}  // namespace qilin::host
