// Windows: the sound device in WASAPI's exclusive mode (settings: [sound]
// exclusive), for the least latency the device allows (a USB interface: 3 ms
// periods where the shared mode gives 10). SDL has no exclusive mode, so this
// is the host's own (as Beat the Beat QilinComp's); SDL still converts and
// resamples: AudioOut's stream is an SDL audio stream with no device, which
// the device's thread here pulls a period from at a time, so the queue, the
// speed steering, the volume and the counts are the same as shared. Refused
// (another program has the device to itself, no format it takes, a driver
// that won't), AudioOut opens the device shared through SDL and says why.
//
// The choice of format and the reasons are portable, for the tests; the
// device itself is Windows' only (wasapi.cpp).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

struct SDL_AudioStream;
struct SDL_AudioSpec;

namespace qilin::host::wasapi {

// A format offered to the device: its rate, and samples of `bits` holding `valid` (24 in 32), float or integer.
struct SampleFormat {
    unsigned rate = 0, bits = 0, valid = 0;
    bool is_float = false;
    bool operator==(const SampleFormat&) const = default;
};

// The first format the device takes exclusively (`takes(format)`), in this
// order: 48 kHz first (the game's 32 kHz resamples cleanly to it), then the
// device's own shared rate, then the other usual ones; at each, float, 24 in
// 32, 32 and 16-bit samples. None: the device takes none of them.
template <class Takes>
std::optional<SampleFormat> choose_format(unsigned mix_rate, Takes&& takes) {
    const unsigned rates[] = {48000, mix_rate, 44100, 96000, 88200, 192000};
    for (size_t i = 0; i < std::size(rates); ++i) {
        const unsigned rate = rates[i];
        if (rate == 0 || (i > 1 && rate == mix_rate) || (i == 1 && rate == 48000)) continue;  // each rate once
        for (const SampleFormat f : {SampleFormat{rate, 32, 32, true}, SampleFormat{rate, 32, 24, false}, SampleFormat{rate, 32, 32, false},
                                     SampleFormat{rate, 16, 16, false}})
            if (takes(f)) return f;
    }
    return std::nullopt;
}

// Why exclusive mode was refused, from what Initialize answered (an HRESULT), for the log.
inline const char* refusal(uint32_t hr) {
    switch (hr) {
    case 0x8889000Au: return "another program has the device to itself";           // AUDCLNT_E_DEVICE_IN_USE
    case 0x8889000Eu: return "Windows' sound settings don't allow exclusive mode";  // AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED
    case 0x88890008u: return "the device doesn't take that format exclusively";     // AUDCLNT_E_UNSUPPORTED_FORMAT
    case 0x88890016u: return "the device refused the buffer size";                  // AUDCLNT_E_BUFFER_SIZE_ERROR
    case 0x88890020u: return "the device refused the period";                       // AUDCLNT_E_INVALID_DEVICE_PERIOD
    case 0x88890004u: return "the device went away";                                // AUDCLNT_E_DEVICE_INVALIDATED
    case 0x8889000Fu: return "the driver can't start an audio client";              // AUDCLNT_E_ENDPOINT_CREATE_FAILED
    case 0x8889000Bu: return "the device is busy";                                  // AUDCLNT_E_BUFFER_OPERATION_PENDING
    case 0x88890010u: return "Windows' audio service isn't running";                // AUDCLNT_E_SERVICE_NOT_RUNNING
    case 0x88890017u: return "the driver ran out of processor time";                // AUDCLNT_E_CPUUSAGE_EXCEEDED
    case 0x88890026u: return "the device was reset (a driver update or a format change)";  // AUDCLNT_E_RESOURCES_INVALIDATED
    case 0x88890019u: return "the device refused every period it was offered";      // AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED (after the retry)
    case 0x80070005u: return "access denied";                                       // E_ACCESSDENIED
    case 0x80070057u: return "the driver refused the request";                      // E_INVALIDARG
    default: return "the device refused exclusive mode";
    }
}

// Windows' volume and mute for the device, as a gain on the samples. Exclusive mode bypasses
// Windows' mixer: only what the device does itself reaches the sound (`hardware`, the bits of
// IAudioEndpointVolume::QueryHardwareSupport: 1 the volume, 2 the mute), each of the others is
// applied here, the volume as the mixer applies it: its level in decibels, not the slider's
// position squared (Windows' taper is its own). Before, the mute was let go whenever the device
// had its own volume.
inline float windows_gain(uint32_t hardware, bool mute, float level_db) {
    if (mute && !(hardware & 2u)) return 0.0f;
    return (hardware & 1u) ? 1.0f : std::pow(10.0f, std::min(level_db, 0.0f) / 20.0f);
}

// A gain on the device's own samples (exclusive mode) that moves to a new value over a ramp rather
// than at once: Windows' volume and mute as they change (SDL's stream gain stepped, a click at
// every change), and the fade at a pause and at the stop. Samples of the device's format:
// interleaved float, or integers of 16 or 32 bits. Full gain, settled, leaves them as they are.
class RampedGain {
public:
    void set_length(unsigned frames) { length_ = std::max(1u, frames); }  // full scale's change takes this long
    void jump(float gain) { now_ = target_ = std::clamp(gain, 0.0f, 1.0f); }
    void set(float gain) { target_ = std::clamp(gain, 0.0f, 1.0f); }
    float now() const { return now_; }
    float target() const { return target_; }
    template <class Sample>
    void process(Sample* data, size_t frames, unsigned channels) {
        if (now_ == 1.0f && target_ == 1.0f) return;
        const float step = 1.0f / float(length_);
        for (size_t i = 0; i < frames; ++i) {
            if (now_ != target_) now_ = now_ < target_ ? std::min(target_, now_ + step) : std::max(target_, now_ - step);
            for (unsigned c = 0; c < channels; ++c) data[i * channels + c] = scaled(data[i * channels + c], now_);
        }
    }

private:
    static float scaled(float v, float g) { return v * g; }
    static int16_t scaled(int16_t v, float g) { return static_cast<int16_t>(std::lround(float(v) * g)); }
    static int32_t scaled(int32_t v, float g) { return static_cast<int32_t>(std::llround(double(v) * double(g))); }
    unsigned length_ = 480;
    float now_ = 1.0f, target_ = 1.0f;
};

#if defined(_WIN32)
// The device held exclusively, its thread filling each period from stream().
class Exclusive {
public:
    // The device by its name (as SDL names it; empty, or not there: the system's default), fed
    // with `source` (the stream's input). Null, with the reason in `why`, if it can't be had.
    static std::unique_ptr<Exclusive> open(const std::string& device, const SDL_AudioSpec& source, std::string& why);
    ~Exclusive();  // stops the device and its thread, and destroys the stream
    Exclusive(const Exclusive&) = delete;
    Exclusive& operator=(const Exclusive&) = delete;

    SDL_AudioStream* stream() const { return stream_; }
    double period_ms() const { return period_ms_; }
    unsigned rate() const { return rate_; }  // the device's
    const std::string& description() const { return description_; }  // the device's name, rate, channels and samples, for the log
    // Silence, the stream left alone (the app in the background), or playing again.
    void set_paused(bool paused);
    // Why the device's thread stopped by itself (the device went away; held on the system's
    // default, Windows' default changed), or null while it plays: AudioOut opens a device again
    // at its next look instead of waiting out a second of silence.
    const char* gone() const;

    struct State;  // the device's thread's (wasapi.cpp)

private:
    Exclusive() = default;
    std::unique_ptr<State> state_;
    SDL_AudioStream* stream_ = nullptr;
    double period_ms_ = 0;
    unsigned rate_ = 0;
    std::string description_;
};
#endif

}  // namespace qilin::host::wasapi
