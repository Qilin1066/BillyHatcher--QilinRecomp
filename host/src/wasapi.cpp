// WASAPI's exclusive mode (wasapi.hpp). Windows only; elsewhere this file is empty.
#if defined(_WIN32)
#include "qilin/host/wasapi.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propidl.h>

namespace qilin::host::wasapi {

namespace {

// The interfaces', formats' and property's identifiers, written out (the SDK's
// own need __uuidof or INITGUID, which differ between compilers).
constexpr GUID kClsidEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
constexpr GUID kIidEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
constexpr GUID kIidClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
constexpr GUID kIidRender = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
constexpr GUID kIidVolume = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};
constexpr GUID kSubPcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kSubFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const PROPERTYKEY kFriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};  // PKEY_Device_FriendlyName (SDL's names)

// A COM pointer, released when it goes.
template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { reset(); }
    void reset() {
        if (p) p->Release();
        p = nullptr;
    }
    T* operator->() const { return p; }
    template <class U = T>
    U** out() {
        reset();
        return reinterpret_cast<U**>(&p);
    }
};

WAVEFORMATEXTENSIBLE wave_format(const SampleFormat& f, WORD channels, DWORD mask) {
    WAVEFORMATEXTENSIBLE wf{};
    WAVEFORMATEX& w = wf.Format;
    w.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.nChannels = channels, w.nSamplesPerSec = f.rate, w.wBitsPerSample = WORD(f.bits);
    w.nBlockAlign = WORD(channels * f.bits / 8), w.nAvgBytesPerSec = f.rate * w.nBlockAlign;
    w.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = WORD(f.valid);
    wf.dwChannelMask = mask;
    wf.SubFormat = f.is_float ? kSubFloat : kSubPcm;
    return wf;
}

std::string utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? size_t(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr), s.pop_back();
    return s;
}

std::string friendly_name(IMMDevice* device) {
    Com<IPropertyStore> props;
    std::string name;
    if (FAILED(device->OpenPropertyStore(STGM_READ, props.out()))) return name;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(props->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = utf8(v.pwszVal);
    PropVariantClear(&v);
    return name;
}

// MMCSS's "Pro Audio" class for the device's thread, from avrt.dll when it's there (not linked:
// a thread at its normal priority still plays, only with less margin).
struct Mmcss {
    HANDLE task = nullptr;
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    Mmcss() {
        using Set = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        if (!avrt) return;
        if (const auto set = reinterpret_cast<Set>(reinterpret_cast<void*>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")))) {
            DWORD index = 0;
            task = set(L"Pro Audio", &index);
        }
    }
    ~Mmcss() {
        using Revert = BOOL(WINAPI*)(HANDLE);
        if (task)
            if (const auto revert = reinterpret_cast<Revert>(reinterpret_cast<void*>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics"))))
                revert(task);
        if (avrt) FreeLibrary(avrt);
    }
};

}  // namespace

struct Exclusive::State {
    std::thread thread;
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> paused{false};
    std::atomic<float> gain{1.0f}, system_gain{1.0f};
    SDL_AudioStream* stream = nullptr;
    ~State() {
        if (stop) CloseHandle(stop);
    }
    // The game's volume times Windows' where it falls to us; under the stream's lock, so the two
    // threads that set it agree.
    void apply_gain() {
        SDL_LockAudioStream(stream);
        SDL_SetAudioStreamGain(stream, gain.load(std::memory_order_relaxed) * system_gain.load(std::memory_order_relaxed));
        SDL_UnlockAudioStream(stream);
    }
};

namespace {

struct Opened {
    bool ok = false;
    std::string why, description;
    SDL_AudioStream* stream = nullptr;
    double period_ms = 0;
};

// The device's thread: opens the device (answering through `ready`), then
// fills each period from the stream until told to stop or the device goes.
// (COM started around it: its interfaces are released before COM ends.)
void serve(Exclusive::State* st, const std::string& wanted, const SDL_AudioSpec& source, std::promise<Opened>& ready) {
    Opened r;
    const auto refuse = [&](std::string why) {
        r.why = std::move(why);
        ready.set_value(std::move(r));
    };
    Com<IMMDeviceEnumerator> enumerator;
    Com<IMMDevice> device;
    Com<IAudioClient> client;
    if (FAILED(CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator, enumerator.out<void>())))
        return refuse("Windows' device list can't be had");
    // The device by its name, if it's there; else the default.
    if (!wanted.empty()) {
        Com<IMMDeviceCollection> all;
        UINT n = 0;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, all.out())) && SUCCEEDED(all->GetCount(&n)))
            for (UINT i = 0; i < n && !device.p; ++i) {
                Com<IMMDevice> d;
                if (SUCCEEDED(all->Item(i, d.out())) && friendly_name(d.p) == wanted) std::swap(device.p, d.p);
            }
    }
    if (!device.p && FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.out()))) return refuse("no output device");
    const std::string name = friendly_name(device.p);
    if (FAILED(device->Activate(kIidClient, CLSCTX_ALL, nullptr, client.out<void>()))) return refuse("the device can't be opened");
    // The device's own channels and layout, from its shared format.
    WAVEFORMATEX* mix = nullptr;
    if (FAILED(client->GetMixFormat(&mix)) || !mix) return refuse("the device has no format");
    const WORD channels = mix->nChannels;
    const unsigned mix_rate = mix->nSamplesPerSec;
    DWORD mask = channels == 2 ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) : 0;
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
    CoTaskMemFree(mix);
    const std::optional<SampleFormat> chosen = choose_format(mix_rate, [&](const SampleFormat& f) {
        const WAVEFORMATEXTENSIBLE wf = wave_format(f, channels, mask);
        return client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wf.Format, nullptr) == S_OK;
    });
    if (!chosen) return refuse("the device takes none of the usual formats exclusively");
    const WAVEFORMATEXTENSIBLE wf = wave_format(*chosen, channels, mask);
    // Its shortest period, one buffer of it, the device's events saying when to fill it.
    REFERENCE_TIME default_period = 0, least_period = 0;
    client->GetDevicePeriod(&default_period, &least_period);
    REFERENCE_TIME period = least_period ? least_period : default_period;
    HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &wf.Format, nullptr);
    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        // The period in whole frames the device can align to, on a fresh client (a refused Initialize leaves it unusable).
        UINT32 frames = 0;
        client->GetBufferSize(&frames);
        period = REFERENCE_TIME(10'000'000.0 * frames / chosen->rate + 0.5);
        if (FAILED(device->Activate(kIidClient, CLSCTX_ALL, nullptr, client.out<void>()))) return refuse("the device went away");
        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &wf.Format, nullptr);
    }
    if (FAILED(hr)) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(hr));
        return refuse(std::string(refusal(uint32_t(hr))) + " (" + code + ")");
    }
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 frames = 0;
    Com<IAudioRenderClient> render;
    if (!event || FAILED(client->SetEventHandle(event)) || FAILED(client->GetBufferSize(&frames)) || frames == 0 ||
        FAILED(client->GetService(kIidRender, render.out<void>()))) {
        if (event) CloseHandle(event);
        return refuse("the device's buffer can't be set up");
    }
    // Exclusive mode passes Windows' volume and mute by unless the device applies them itself:
    // then they're applied here, as the shared mode would.
    Com<IAudioEndpointVolume> volume;
    bool soft_volume = false;
    if (SUCCEEDED(device->Activate(kIidVolume, CLSCTX_ALL, nullptr, volume.out<void>()))) {
        DWORD hardware = 0;
        volume->QueryHardwareSupport(&hardware);
        soft_volume = !(hardware & ENDPOINT_HARDWARE_SUPPORT_VOLUME);
    } else {
        volume.reset();
    }
    const SDL_AudioFormat sdl_format = chosen->is_float ? SDL_AUDIO_F32LE : chosen->bits == 32 ? SDL_AUDIO_S32LE : SDL_AUDIO_S16LE;
    const SDL_AudioSpec device_spec{sdl_format, int(channels), int(chosen->rate)};
    SDL_AudioStream* stream = SDL_CreateAudioStream(&source, &device_spec);
    if (!stream) {
        CloseHandle(event);
        return refuse(std::string("SDL can't convert to the device's format: ") + SDL_GetError());
    }
    st->stream = stream;
    // Silence first (the queue gathers its target before it gives any sound), then started.
    BYTE* data = nullptr;
    if (SUCCEEDED(render->GetBuffer(frames, &data))) render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(client->Start())) {
        SDL_DestroyAudioStream(stream);
        st->stream = nullptr;
        CloseHandle(event);
        return refuse("the device won't start");
    }
    const Mmcss mmcss;
    char description[256];
    std::snprintf(description, sizeof description, "%s, exclusive: %u Hz, %u channels, %s samples", name.c_str(), chosen->rate,
                  unsigned(channels), chosen->is_float ? "32-bit float" : chosen->bits == 16 ? "16-bit" : chosen->valid == 24 ? "24-bit in 32" : "32-bit");
    r.ok = true, r.stream = stream, r.description = description, r.period_ms = 1000.0 * frames / chosen->rate;
    ready.set_value(std::move(r));

    const UINT32 block = wf.Format.nBlockAlign;
    const int bytes = int(frames * block);
    const HANDLE waits[] = {st->stop, event};
    for (unsigned n = 0;; ++n) {
        const DWORD woke = WaitForMultipleObjects(2, waits, FALSE, 200);
        if (woke == WAIT_OBJECT_0) break;          // told to stop
        if (woke != WAIT_OBJECT_0 + 1) continue;   // a stall: wait on
        if (FAILED(render->GetBuffer(frames, &data))) break;  // the device went away (AudioOut sees its callbacks stop)
        int got = 0;
        // SDL takes the stream's lock and asks AudioOut for what it needs (its feed): the same path as shared.
        if (!st->paused.load(std::memory_order_relaxed)) got = std::max(SDL_GetAudioStreamData(stream, data, bytes), 0);
        if (got < bytes) std::memset(data + got, 0, size_t(bytes - got));
        render->ReleaseBuffer(frames, 0);
        if (volume.p && soft_volume && n % 128 == 0) {  // Windows' volume, every few tenths of a second
            BOOL mute = FALSE;
            float level = 1.0f;
            volume->GetMute(&mute);
            volume->GetMasterVolumeLevelScalar(&level);
            const float g = mute ? 0.0f : level * level;  // (the slider's scalar is about the square root of the gain Windows applies)
            if (g != st->system_gain.load(std::memory_order_relaxed)) st->system_gain.store(g, std::memory_order_relaxed), st->apply_gain();
        }
    }
    client->Stop();
    CloseHandle(event);
}

void run(Exclusive::State* st, std::string wanted, SDL_AudioSpec source, std::promise<Opened> ready) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(co) && co != RPC_E_CHANGED_MODE) {
        Opened r;
        r.why = "COM can't start";
        ready.set_value(std::move(r));
        return;
    }
    serve(st, wanted, source, ready);
    if (SUCCEEDED(co)) CoUninitialize();
}

}  // namespace

std::unique_ptr<Exclusive> Exclusive::open(const std::string& device, const SDL_AudioSpec& source, std::string& why) {
    std::unique_ptr<Exclusive> out(new Exclusive());
    out->state_ = std::make_unique<State>();
    if (!out->state_->stop) {
        why = "no event for the device's thread";
        return nullptr;
    }
    std::promise<Opened> ready;
    std::future<Opened> answer = ready.get_future();
    out->state_->thread = std::thread(run, out->state_.get(), device, source, std::move(ready));
    Opened r = answer.get();
    if (!r.ok) {
        out->state_->thread.join();  // (it has returned)
        why = r.why;
        return nullptr;
    }
    out->stream_ = r.stream, out->period_ms_ = r.period_ms, out->description_ = std::move(r.description);
    return out;
}

Exclusive::~Exclusive() {
    if (state_->thread.joinable()) {
        SetEvent(state_->stop);
        state_->thread.join();
    }
    if (stream_) SDL_DestroyAudioStream(stream_);
}

void Exclusive::set_gain(float gain) {
    state_->gain.store(gain, std::memory_order_relaxed);
    state_->apply_gain();
}

void Exclusive::set_paused(bool paused) { state_->paused.store(paused, std::memory_order_relaxed); }

}  // namespace qilin::host::wasapi
#endif
