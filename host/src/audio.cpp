#include "qilin/host/audio.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/vulkan.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace qilin::host {

namespace {
// Through the host's fatal path (vulkan.hpp's die), so the message reaches the log.
[[noreturn]] void fail(const char* what) { die("sound: %s: %s", what, SDL_GetError()); }
// SDL holds this same recursive lock while calling feed(). All producers
// take it first as well: there is no second mutex whose order can invert.
struct StreamLock {
    SDL_AudioStream* stream;
    explicit StreamLock(SDL_AudioStream* s) : stream(s) { if (!SDL_LockAudioStream(stream)) fail("sound lock failed"); }
    ~StreamLock() { SDL_UnlockAudioStream(stream); }
};
// The device `stream` plays on, as it is now. While playing only from its own callback, which has the device
// (playing_device.hpp).
PlayingDevice::Format device_of(SDL_AudioStream* stream) {
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream), &spec, &frames)) return {};
    return {spec.freq, frames, spec.channels};
}
// The playback devices, each by a name of its own: of two that SDL calls the same (two screens with
// speakers, two alike USB cards) the second is "<name> (2)". The settings keep these names, so one saved
// before names the first, as it did.
std::vector<std::pair<SDL_AudioDeviceID, std::string>> named_devices() {
    std::vector<std::pair<SDL_AudioDeviceID, std::string>> out;
    std::vector<std::string> names;
    int n = 0;
    if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
        for (int i = 0; i < n; ++i)
            if (const char* name = SDL_GetAudioDeviceName(ids[i])) out.emplace_back(ids[i], std::string()), names.push_back(name);
        SDL_free(ids);
    }
    number_display_names(names, "Sound device");
    for (size_t i = 0; i < out.size(); ++i) out[i].second = std::move(names[i]);
    return out;
}
// set_shape's three in one word, for the device's thread to read whole.
AudioShape unpack_shape(uint32_t bits) { return {(bits & 256) != 0, (bits & 512) != 0, int(bits & 255) - 100}; }
size_t frames_of(double ms, unsigned rate) { return static_cast<size_t>(ms * double(rate) / 1000.0); }
// SDL failing on a running stream (a driver hiccup, a device gone in the middle
// of a call) doesn't end the game, as in Punch-Out!! QilinRecomp's host: the
// device counts as lost, the sound goes nowhere, and keep_playing opens one
// again on its next look (within half a second). Said once a loss.
void lose(std::atomic<bool>& lost, const char* what) {
    if (!lost.exchange(true, std::memory_order_acq_rel))
        std::fprintf(stderr, "billy: sound: %s: %s: opening the device again\n", what, SDL_GetError());
}
// SDL_EVENT_AUDIO_DEVICE_REMOVED: SDL keeps a removed device's streams going (a "zombie" that takes the sound and
// drops it), so the callback never falls silent for keep_playing to see; SDL says so only with this event, which may
// come on any thread: it only sets a flag here.
bool SDLCALL removal_watch(void* self, SDL_Event* event) {
    if (event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED && !event->adevice.recording)
        static_cast<AudioOut*>(self)->device_removed(event->adevice.which);
    return true;
}
}  // namespace

void AudioOut::device_removed(uint32_t which) {
    if (which == 0 || which != stream_device_.load(std::memory_order_acquire)) return;
    if (!lost_.exchange(true, std::memory_order_acq_rel))
        std::fprintf(stderr, "billy: sound: the output device was disconnected: opening another\n");
}

std::vector<std::string> AudioOut::playback_devices() {
    std::vector<std::string> out;
    const bool started = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (started)
        for (auto& device : named_devices()) out.push_back(std::move(device.second));
    if (started) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return out;
}

AudioOut::AudioOut() : AudioOut(Options{}) {}

AudioOut::AudioOut(const Options& options) : options_(options) {
    rate_ = 32000;
    (void)SDL_AddEventWatch(removal_watch, this);
    audio_up_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (!audio_up_) {
        std::fprintf(stderr, "billy: audio can't start (%s): playing silently until it can be initialized\n", SDL_GetError());
        device_name_ = "none";
        look_again();
        return;
    }
    if (open(false)) {
        look_again();
        return;
    }
    // The settings' device is connected but won't open (taken by another program in exclusive
    // mode, say): the system's default, as for one that isn't connected.
    if (!options_.device.empty() && device_name_ == options_.device) {
        std::fprintf(stderr, "billy: the settings' sound device \"%s\" can't be opened (%s): using the system's default\n",
                     options_.device.c_str(), SDL_GetError());
        if (open(true)) {
            look_again();
            return;
        }
    }
    // No sound device at all (none connected, a driver that doesn't answer): not a reason to stop.
    // The game plays without sound, and keep_playing opens a device once there is one, as it does
    // after the last one is unplugged. (As Toy Commander QilinRecomp's.)
    std::fprintf(stderr, "billy: no sound output device (%s): silent until one is connected\n", SDL_GetError());
    device_name_ = "none";
    look_again();
}

void AudioOut::look_again() {
    shown_ = {device_name_, target_ms_, device_period_ms_, channels_ == 6, false};
#if defined(_WIN32)
    shown_.exclusive = exclusive_ != nullptr;
#endif
}

// A device can take half a second and more to open (a Bluetooth headset waking up), which this
// thread, the one that shows the picture, stood still for at every try. `work` closes and opens; until it
// is done the sound made goes nowhere (push), and the volume and pause asked for wait (finish_reopening).
std::string AudioOut::reopen(std::function<std::string()> work) {
    pushed_ns_.store(0, std::memory_order_relaxed), dry_.store(false, std::memory_order_relaxed);
    reopening_.store(true, std::memory_order_release);
    const auto job = [this, work = std::move(work)] {
        {
            const std::lock_guard l(device_lock_);
            reopened_note_ = work();
        }
        reopening_.store(false, std::memory_order_release);
    };
    try {
        reopening_thread_ = std::thread(job);
        return {};
    } catch (const std::system_error&) {  // (no thread to be had: here, as before)
        job();
        return finish_reopening();
    }
}
std::string AudioOut::finish_reopening() {
    if (reopening_thread_.joinable()) reopening_thread_.join();
    look_again();
    if (wanted_gain_ != gain_) set_volume(static_cast<unsigned>(std::lround(wanted_gain_ * 100.0f)), false);
    if (wanted_paused_ != paused_) set_paused(wanted_paused_);
    checked_ns_ = SDL_GetTicksNS(), feeds_seen_ = feeds_.load(std::memory_order_relaxed), silent_ = 0;
    return std::exchange(reopened_note_, {});
}

// The stream on the device the options name (or, `fallback`, the system's
// default whatever they name), at the current rate. Under device_lock_ once
// running.
bool AudioOut::open(bool fallback) {
    // The device asked for, if it's there; else the system's default, which SDL
    // moves to the new default device when the system's changes.
    SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    device_name_ = "the system's default device";
    if (!options_.device.empty() && !fallback) {
        for (const auto& [device, name] : named_devices())
            if (id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK && options_.device == name) id = device, device_name_ = name;
        if (id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)
            std::fprintf(stderr, "billy: the settings' sound device \"%s\" isn't connected: using the system's default\n", options_.device.c_str());
    }
    on_fallback_ = !options_.device.empty() && id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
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
    shaper_.set_rate(rate_);
    applied_shape_ = shape_.load(std::memory_order_relaxed);
    shaper_.jump(unpack_shape(applied_shape_));
    pause_ramp_.set_rate(rate_);
    pause_ramp_.jump(paused_ ? 0.0f : 1.0f);
    pause_faded_.store(paused_, std::memory_order_relaxed);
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
        const std::string shared_name = device_name_;  // (the exclusive description replaces it below)
        if (exclusive_) {
            stream_ = exclusive_->stream();
            device_name_ = exclusive_->description();
            device_period_ms_ = exclusive_->period_ms();
            device_rate_ = exclusive_->rate(), band_limit_.set(rate_, device_rate_);
            // The queue set up before feed is installed: the device's thread is already running and
            // calls feed (which reads the queue under the stream's lock) from the moment it is.
            set_target();
            exclusive_->set_paused(paused_);
            // (Its own thread fades at a pause, and set_paused leaves feed's fade alone: at full here, or a
            // device opened while paused stayed silent once playing again.)
            pause_ramp_.jump(1.0f);
            pause_faded_.store(false, std::memory_order_relaxed);
            if (SDL_SetAudioStreamGetCallback(stream_, feed_it, this)) return true;
            pause_ramp_.jump(paused_ ? 0.0f : 1.0f);
            pause_faded_.store(paused_, std::memory_order_relaxed);
            // Not a reason to stop the game: the device is shared through SDL instead, as for any
            // other refusal of exclusive mode (this ended the game before).
            why = std::string("its stream can't be fed: ") + SDL_GetError();
            close();
            // The device by its own name again: the log, the menu and the look for the settings' device
            // (keep_playing, the constructor's fallback) went on with the exclusive description.
            device_name_ = shared_name;
        }
        if (why != exclusive_refused_)  // (said once, not at every retry for a lost device)
            std::fprintf(stderr, "billy: sound: no exclusive mode on %s (%s): sharing it through SDL\n", device_name_.c_str(), why.c_str());
        exclusive_refused_ = why;
    }
#endif
    // A latency under the default needs a device that takes less at a time than the system's usual
    // 10 ms (the target is at least twice a period and 10 ms: audio_limits): a period that fits the
    // latency asked for, 2 to 10 ms in whole milliseconds of the device's rate, which WASAPI's shared
    // mode grants down to its driver's least (IAudioClient3) and the other systems' drivers likewise.
    // One that refuses it is opened with its own. (SDL_AUDIO_DEVICE_SAMPLE_FRAMES set by hand wins.)
    if (options_.latency_ms < kDefaultLatencyMs && !SDL_GetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES)) {
        SDL_AudioSpec own{};
        const int freq = SDL_GetAudioDeviceFormat(id, &own, nullptr) && own.freq > 0 ? own.freq : 48000;
        const int ms = std::clamp((int(options_.latency_ms) - 10) / 2, 2, 10);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(freq * ms / 1000).c_str());
        stream_ = SDL_OpenAudioDeviceStream(id, &spec, feed_it, this);
        SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES);
    }
    if (!stream_) stream_ = SDL_OpenAudioDeviceStream(id, &spec, feed_it, this);
    if (!stream_) return false;
    // A device that takes its sound in large pieces needs more queued than one that takes 10 ms at a time.
    const PlayingDevice::Format device = device_of(stream_);  // (just opened)
    device_.set(device);
    device_period_ms_ = device.known() ? double(device.frames) * 1000.0 / double(device.rate) : 0;
    device_rate_ = device.rate > 0 ? static_cast<unsigned>(device.rate) : 0;
    band_limit_.set(rate_, device_rate_);
    set_target();
    if (!SDL_ResumeAudioStreamDevice(stream_)) {
        SDL_DestroyAudioStream(stream_);
        stream_ = nullptr;
        return false;
    }
    if (paused_) SDL_PauseAudioStreamDevice(stream_);  // opened while paused: stays quiet
    stream_device_.store(SDL_GetAudioStreamDevice(stream_), std::memory_order_release);
    return true;
}

AudioOut::~AudioOut() {
    if (reopening_thread_.joinable()) reopening_thread_.join();
    SDL_RemoveEventWatch(removal_watch, this);
    close(true);
    if (audio_up_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// The stream and its device gone (exclusive: its thread stopped first, which owns the stream).
void AudioOut::close(bool fade) {
    if (fade) fade_out();
    stream_device_.store(0, std::memory_order_release);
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
    (void)limit_queue();
    queue_.set_crossfade(frames_of(kCrossfadeMs, rate_));
}

// The queue's target and cap at the current rate, the cushion on top. True if it was trimmed.
bool AudioOut::limit_queue() {
    const double cushion = cushion_ms();
    return queue_.set_limits(frames_of(target_ms_ + cushion, rate_), frames_of(cap_ms_ + cushion, rate_));
}

// The main thread, each pass: a device that has stopped asking for sound (its
// callback silent for a second while the program ran) was unplugged or lost
// (a Bluetooth headset gone, a USB card pulled, the driver restarted): SDL
// moves a stream on the default device by itself, but one on a device chosen
// by name just goes quiet. Here it moves to the system's default, and with no
// device at all it tries again every few seconds; nothing stops the game.
std::string AudioOut::keep_playing() {
    const uint64_t now = SDL_GetTicksNS();
    if (reopening_.load(std::memory_order_acquire)) return {};  // (a device is being opened: its answer first)
    if (reopening_thread_.joinable()) return finish_reopening();
    if (now - checked_ns_ < 500'000'000) return {};
    // A stream SDL failed on (lose), or an exclusive device let go (wasapi.hpp's gone): opened again
    // now, paused or not.
#if defined(_WIN32)
    const char* exclusive_gone = exclusive_ ? exclusive_->gone() : nullptr;
#else
    const char* exclusive_gone = nullptr;
#endif
    const bool lost = lost_.load(std::memory_order_acquire) || exclusive_gone;
    if (lost) {
        checked_ns_ = now, feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    } else {
        const uint64_t since = now - checked_ns_;
        checked_ns_ = now;
        const uint64_t feeds = feeds_.load(std::memory_order_relaxed);
        const bool moved = feeds != feeds_seen_;
        feeds_seen_ = feeds;
        if (paused_) {  // quiet because it was asked to be (set_paused)
            silent_ = 0;
            return {};
        }
        // A long time since the last look: this thread didn't run either (the PC asleep): not the device's fault.
        if (moved || since > 2'000'000'000) {
            silent_ = 0;
            if (!moved) return {};
            if (std::string back = return_to_chosen(now); !back.empty()) return back;
            return follow_device_period();
        }
        const bool on_default = options_.device.empty() || on_fallback_;
        if (stream_ && ++silent_ < (on_default ? kSilentLooksOnDefault : kSilentLooks)) return {};
        if (!stream_ && now - retry_ns_ < 3'000'000'000) return {};
    }
    retry_ns_ = now;
    silent_ = 0;
    if (!audio_up_) {
        audio_up_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
        if (!audio_up_) return {};
    }
    // (Its message is a system's text of this thread's: taken here.)
    const std::string stopped = exclusive_gone ? exclusive_gone : "";
    return reopen([this, now, lost, stopped]() -> std::string {
        const std::string was = device_name_;
        if (stream_ && !lost && !on_fallback_ && !options_.device.empty()) chosen_.stopped(now);
        close();
        lost_.store(false, std::memory_order_release);  // (the old stream is gone: nothing more of it)
        // A stream SDL failed on, or no device before: the settings' device if it's there (open's
        // own choice); one that stopped asking for sound: the system's default, as it may be listed
        // still and stopped (a driver that hangs) rather than gone.
        const bool chosen_first = (lost || was == "none") && !options_.device.empty();
        if (!(chosen_first && open(false)) && !open(true)) {
            device_name_ = "none";
            return was == "none" ? std::string() : "sound: " + was + " stopped, and there is no other sound device: silent until one is connected";
        }
        // (As Mario Kart: Double Dash!! QilinRecomp's: no device before isn't one that stopped.)
        const char* const shape = channels_ == 6 ? ", 5.1" : ", stereo";
        if (was == "none") return "sound: a device is connected: now on " + device_name_ + shape;
        const std::string how = !stopped.empty() ? " stopped (" + stopped + ")" : lost ? " failed" : " stopped (unplugged?)";
        return "sound: " + was + how + ": now on " + device_name_ + shape;
    });
}

// The settings' device while the default stands in for it: plugged in again (SDL lists it), the
// stream goes back to it. Looked for every 3 s; if it's listed but won't open (another program
// has it exclusively, say), the default is opened again and the next try is 30 s on; one that
// stops again soon after is left alone for longer (DeviceReturn).
std::string AudioOut::return_to_chosen(uint64_t now) {
    if (!on_fallback_ || options_.device.empty() || !chosen_.look_due(now)) return {};
    bool listed = false;
    for (const auto& device : named_devices()) listed = listed || options_.device == device.second;
    if (!chosen_.go_back(now, listed)) return {};
    silent_ = 0;
    return reopen([this, now]() -> std::string {
        const std::string was = device_name_;
        close(true);  // (the default is playing: faded out, not cut off)
        if (open(false)) {
            if (on_fallback_) return {};  // (gone again between the look and the open: on the default as before)
            chosen_.returned(now);
            return "sound: " + options_.device + " is connected again: now on " + device_name_ + (channels_ == 6 ? ", 5.1" : ", stereo");
        }
        const std::string why = SDL_GetError();
        chosen_.refused(now);
        if (!open(true)) {
            device_name_ = "none";
            return "sound: " + options_.device + " is connected but won't open (" + why + "), nor will " + was + ": silent until a device does";
        }
        return "sound: " + options_.device + " is connected but won't open (" + why + "): staying on " + device_name_ + ", looking again in 30 s";
    });
}

// SDL moves a stream on the system's default device to the new default when the system's
// changes, and that device takes its sound in pieces of its own size: the period asked for at
// open (a short one for a low latency) isn't asked of it. The queue's target follows the period
// read again while the device plays, so a longer one doesn't run it dry until a restart; what is
// queued stays. Returns what changed, for the log. (The period was read only at open.)
std::string AudioOut::follow_device_period() {
#if defined(_WIN32)
    if (exclusive_) return {};  // (its own device, never moved)
#endif
    const PlayingDevice::Format device = device_.get();
    if (!stream_ || !device.known()) return {};
    const double period = double(device.frames) * 1000.0 / double(device.rate), was = device_period_ms_;
    if (static_cast<unsigned>(device.rate) != device_rate_) {
        const StreamLock stream_lock(stream_);
        device_rate_ = static_cast<unsigned>(device.rate), band_limit_.set(rate_, device_rate_);
    }
    if (std::fabs(period - was) < 0.5) return {};
    set_device_period(period);
    char note[160];
    std::snprintf(note, sizeof note, "sound: the device's period is now %.1f ms (was %.1f): aiming for %.1f ms queued", period, was, target_ms());
    return note;
}

// The queue's target and cap for a device period, without emptying it.
void AudioOut::set_device_period(double period_ms) {
    const std::lock_guard l(device_lock_);
    device_period_ms_ = period_ms;
    const AudioLimits limits = audio_limits(double(std::clamp(options_.latency_ms, kLeastLatencyMs, kMostLatencyMs)), period_ms);
    shown_.target_ms = limits.target_ms, shown_.period_ms = period_ms;
    if (!stream_) {
        target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
        return;
    }
    const StreamLock stream_lock(stream_);
    target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
    // A shorter cap trims the queue's oldest sound: crossfaded into what plays on (AudioQueue); without
    // a crossfade, a jump in the samples bridged as any trim (feed's AudioTransitions).
    if (limit_queue() && !queue_.crossfaded()) discontinuity_ = true;
}
void AudioOut::set_device_period_for_test(double period_ms) { set_device_period(period_ms); }

void AudioOut::stop_device_for_test() {
    const std::lock_guard l(device_lock_);
#if defined(_WIN32)
    if (exclusive_) return exclusive_->set_paused(true);
#endif
    if (stream_) SDL_PauseAudioStreamDevice(stream_);
}

// The device's thread: SDL needs `bytes` more of the stream's own format.
void AudioOut::feed(SDL_AudioStream* stream, int bytes) {
    feeds_.fetch_add(1, std::memory_order_relaxed);  // (alive: keep_playing)
#if defined(_WIN32)
    if (!exclusive_)  // (its stream is on no device of SDL's)
#endif
        device_.set(device_of(stream));
    if (bytes <= 0) return;
    const size_t frame_bytes = size_t{2} * channels_;
    const size_t frames = (static_cast<size_t>(bytes) + frame_bytes - 1) / frame_bytes;
    feeding_.resize(frames * 2);
    callbacks_.fetch_add(1, std::memory_order_relaxed);
    bool ran_dry;
    const size_t n = queue_.pull(feeding_.data(), frames, ran_dry);
    if (ran_dry) empty_.fetch_add(1, std::memory_order_relaxed), dry_.store(true, std::memory_order_relaxed);
    // Everything asked for is given, what the queue lacks as silence: the gap's edges are ramped
    // (AudioTransitions), and the surround decoder and SDL's resampler run on through it.
    transitions_.process(feeding_.data(), n, frames, discontinuity_);
    discontinuity_ = false;
    if (const uint32_t shape = shape_.load(std::memory_order_relaxed); shape != applied_shape_) {
        applied_shape_ = shape;
        shaper_.set(unpack_shape(shape));
    }
    shaper_.process(feeding_.data(), frames);  // (mono, balance, night mode: the game's two channels, before any surround)
    gain_ramp_.process(feeding_.data(), frames);  // (the volume)
    pause_ramp_.process(feeding_.data(), frames);  // (a pause's or a close's fade)
    pause_faded_.store(pause_ramp_.now() == 0.0f, std::memory_order_relaxed);
    const int16_t* data = feeding_.data();
    if (channels_ == 6) {
        decoded_.resize(frames * 6);
        surround_.decode(feeding_.data(), frames, decoded_.data());
        data = decoded_.data();
    }
    if (!SDL_PutAudioStreamData(stream, band_limit_.process(data, frames, channels_), static_cast<int>(frames * frame_bytes))) lose(lost_, "the sound callback can't queue data");
}

void AudioOut::push(const int16_t* lr, size_t frames, unsigned rate) {
    if (!frames) return;
    if (!lr || rate == 0 || rate > 192000 || frames > size_t(std::numeric_limits<int>::max()) / 4)
        fail("invalid sound buffer or sample rate");
    std::unique_lock device_lock(device_lock_, std::try_to_lock);  // (before the stream's: keep_playing takes them in this order)
    while (!device_lock.owns_lock()) {
        // (A device being opened on another thread: the sound goes nowhere rather than the game waiting for it.)
        if (reopening_.load(std::memory_order_acquire)) return;
        std::this_thread::yield();
        (void)device_lock.try_lock();
    }
    // No device for now, or a lost one until keep_playing opens another: the sound goes nowhere.
    if (!stream_ || lost_.load(std::memory_order_acquire)) return;
    const StreamLock stream_lock(stream_);
    const uint64_t now = SDL_GetTicksNS(), last = pushed_ns_.exchange(now, std::memory_order_relaxed);
    if (dry_.exchange(false, std::memory_order_relaxed) && last && !paused_) (void)cushion_.dry(now / 1'000'000, double(now - last) / 1e6);
    if (const int cushion = cushion_.ms(now / 1'000'000); cushion != cushion_ms()) {
        cushion_ms_.store(cushion, std::memory_order_relaxed);
        if (limit_queue() && !queue_.crossfaded()) discontinuity_ = true;
    }
    const double target = target_ms_ + cushion_ms();
    size_t before, dropped;
    {
        if (rate != rate_) {
            // The game's DMA rate changed (32 <-> 48 kHz). What is queued was made at the old rate: it
            // is made again at the new one (AudioQueue::resample) and plays on, as do the edges' ramp,
            // the surround's delay and filters and the volume's ramp. (All of it was dropped: a gap
            // of the whole queue, which ran dry, faded out and in again at every change.) What SDL's
            // stream still holds stays as it is: SDL converts it in the format it was put in.
            const SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels_), static_cast<int>(rate)};
            if (!SDL_SetAudioStreamFormat(stream_, &spec, nullptr)) return lose(lost_, "the sound rate can't change");
            queue_.resample(rate_, rate);
            rate_ = rate;
            surround_.change_rate(rate_);
            transitions_.retime(rate_);
            gain_ramp_.set_rate(rate_);
            shaper_.set_rate(rate_);
            pause_ramp_.set_rate(rate_);
            band_limit_.set(rate_, device_rate_);
            queue_.set_crossfade(frames_of(kCrossfadeMs, rate_));
            // (Trimmed to the cap in frames of the new rate: crossfaded, else bridged.)
            if (limit_queue() && !queue_.crossfaded()) discontinuity_ = true;
        }
        before = queue_.size();
        dropped = queue_.push(lr, frames);
    }
    if (dropped) {
        if (!queue_.crossfaded()) discontinuity_ = true;  // (crossfaded: nothing is left to bridge)
        dropped_.fetch_add(1, std::memory_order_relaxed);
        dropped_us_.fetch_add(static_cast<uint64_t>(double(dropped) * 1e6 / double(rate)), std::memory_order_relaxed);
        smoothed_ms_ = target;
    }
    const double ms = double(before) * 1000.0 / double(rate);
    // Smoothed over about 50 pushes (a quarter second at 5 ms each): the drift is slow.
    smoothed_ms_ += ((dropped ? target : ms) - smoothed_ms_) * 0.02;
    const double ratio = audio_rate_ratio(smoothed_ms_, target);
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

void AudioOut::set_shape(const AudioShape& s) {
    shape_.store(uint32_t(std::clamp(s.balance, -100, 100) + 100) | (s.mono ? 256u : 0u) | (s.night ? 512u : 0u),
                 std::memory_order_relaxed);
}

void AudioOut::set_volume(unsigned percent, bool muted) {
    const float gain = muted ? 0.0f : float(std::min(percent, 100u)) / 100.0f;
    wanted_gain_ = gain;
    if (reopening_.load(std::memory_order_acquire)) return;  // (given on once it is open)
    const std::lock_guard device_lock(device_lock_);
    if (gain == gain_ || !stream_) {
        gain_ = gain;  // (a device opened later takes it)
        return;
    }
    gain_ = gain;
    // On the samples, over 10 ms (feed), exclusive or not: the stream's gain is left to Windows'
    // own volume (wasapi.cpp).
    const StreamLock stream_lock(stream_);
    gain_ramp_.set(gain);
}

void AudioOut::set_paused(bool paused) {
    wanted_paused_ = paused;
    if (reopening_.load(std::memory_order_acquire)) return;  // (as above)
    const std::lock_guard device_lock(device_lock_);
    if (paused == paused_) return;
    paused_ = paused;
    pushed_ns_.store(0, std::memory_order_relaxed);  // (the quiet of a pause isn't the queue running dry)
    // Resumed: keep_playing's look for a device that stopped starts again from now (as Mario Kart:
    // Double Dash!! QilinRecomp's), so a device slow to start again (an iPad's audio session back
    // in front) isn't taken for an unplugged one by a look whose count began while it was paused.
    if (!paused) silent_ = 0, checked_ns_ = SDL_GetTicksNS(), feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    if (!stream_) return;  // (a device opened later takes it: open)
#if defined(_WIN32)
    if (exclusive_) return exclusive_->set_paused(paused);
#endif
    // A pause fades the sound out over 10 ms before the device stops, and playing again fades it
    // in: the device stopped and started in the middle of a waveform, a click each way.
    if (paused) {
        fade_out();
    } else {
        const StreamLock stream_lock(stream_);
        pause_ramp_.set(1.0f);
    }
    if (!(paused ? SDL_PauseAudioStreamDevice(stream_) : SDL_ResumeAudioStreamDevice(stream_)))
        std::fprintf(stderr, "billy: the sound device can't be %s: %s\n", paused ? "paused" : "resumed", SDL_GetError());
}

// The sound brought to silence by feed over 10 ms, then a device period for that to be heard
// before the caller stops the device: at most about 60 ms, for one that has stopped asking.
// (Exclusive mode fades in its own thread: wasapi.cpp.) Under device_lock_.
void AudioOut::fade_out() {
    if (!stream_ || lost_.load(std::memory_order_acquire) || pause_faded_.load(std::memory_order_relaxed)) return;
#if defined(_WIN32)
    if (exclusive_) return;
#endif
    {
        const StreamLock stream_lock(stream_);
        pause_ramp_.set(0.0f);
        pause_faded_.store(false, std::memory_order_relaxed);
    }
    const uint64_t start = SDL_GetTicksNS();
    while (!pause_faded_.load(std::memory_order_relaxed) && SDL_GetTicksNS() - start < 40'000'000) SDL_Delay(1);
    if (pause_faded_.load(std::memory_order_relaxed)) SDL_DelayNS(static_cast<uint64_t>(std::clamp(device_period_ms_, 1.0, 20.0) * 1e6));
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
