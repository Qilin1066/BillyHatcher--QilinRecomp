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
#include <string>
#include <system_error>
#include <thread>
#include <utility>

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

#include "qilin/rt/thread.hpp"

namespace qilin::host::wasapi {

namespace {

// The interfaces', formats' and property's identifiers, written out (the SDK's
// own need __uuidof or INITGUID, which differ between compilers).
constexpr GUID kClsidEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
constexpr GUID kIidEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
constexpr GUID kIidClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
constexpr GUID kIidRender = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
constexpr GUID kIidVolume = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};
constexpr GUID kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidNotification = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};  // IMMNotificationClient
constexpr GUID kIidVolumeCallback = {0x657804FA, 0xD6AD, 0x4496, {0x8A, 0x60, 0x35, 0x27, 0x52, 0xAF, 0x4F, 0x89}};  // IAudioEndpointVolumeCallback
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

// The usual speakers for a count of channels (Windows' KSAUDIO_SPEAKER_* layouts), 0 for an unusual count.
DWORD default_channel_mask(WORD channels) {
    constexpr DWORD fl = SPEAKER_FRONT_LEFT, fr = SPEAKER_FRONT_RIGHT, fc = SPEAKER_FRONT_CENTER, lfe = SPEAKER_LOW_FREQUENCY;
    constexpr DWORD bl = SPEAKER_BACK_LEFT, br = SPEAKER_BACK_RIGHT, sl = SPEAKER_SIDE_LEFT, sr = SPEAKER_SIDE_RIGHT;
    switch (channels) {
        case 1: return fc;
        case 2: return fl | fr;
        case 4: return fl | fr | bl | br;
        case 6: return fl | fr | fc | lfe | bl | br;
        case 8: return fl | fr | fc | lfe | bl | br | sl | sr;
        default: return 0;
    }
}

std::string utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? size_t(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr), s.pop_back();
    return s;
}

// The endpoint's own id (stable for the device), empty if it can't be had.
std::wstring endpoint_id(IMMDevice* device) {
    std::wstring id;
    LPWSTR text = nullptr;
    if (device && SUCCEEDED(device->GetId(&text)) && text) id = text;
    if (text) CoTaskMemFree(text);
    return id;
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

// Windows' word of its devices (IMMNotificationClient), on threads of Windows': the device held
// was unplugged, disabled or removed, or, held on the system's default, the default changed. It
// only notes why and wakes the device's thread, which lets the device go so that AudioOut opens
// another at once. (The default was looked at once a second, and a device unplugged was noticed
// only by AudioOut after a second of silence: its events stop, and the thread just waited on.)
class Watch final : public IMMNotificationClient {
public:
    Watch(std::wstring id, bool on_default, HANDLE wake) : id_(std::move(id)), on_default_(on_default), wake_(wake) {}
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;
    const char* why() const { return why_.load(std::memory_order_acquire); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (std::memcmp(&riid, &kIidUnknown, sizeof(GUID)) == 0 || std::memcmp(&riid, &kIidNotification, sizeof(GUID)) == 0) {
            *out = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) override {
        if (on_default_ && flow == eRender && role == eConsole && (!id || id_ != id)) say("Windows' default device changed");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR id, DWORD state) override {
        if (id && id_ == id && state != DEVICE_STATE_ACTIVE) say("the device was unplugged or disabled");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR id) override {
        if (id && id_ == id) say("the device was removed");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~Watch() = default;  // (Release's)
    void say(const char* why) {
        const char* none = nullptr;
        if (why_.compare_exchange_strong(none, why, std::memory_order_acq_rel)) SetEvent(wake_);
    }
    const std::wstring id_;
    const bool on_default_;
    const HANDLE wake_;
    std::atomic<ULONG> refs_{1};
    std::atomic<const char*> why_{nullptr};
};

// Windows' word that the device's volume or mute changed (IAudioEndpointVolumeCallback), on a
// thread of Windows': only noted, for the device's thread to read the level at its next period
// (within a few milliseconds). Before, the level was read every 100 ms whether or not it changed,
// and a change heard up to that late.
class VolumeWatch final : public IAudioEndpointVolumeCallback {
public:
    VolumeWatch() = default;
    VolumeWatch(const VolumeWatch&) = delete;
    VolumeWatch& operator=(const VolumeWatch&) = delete;
    bool take() { return changed_.exchange(false, std::memory_order_acq_rel); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (std::memcmp(&riid, &kIidUnknown, sizeof(GUID)) == 0 || std::memcmp(&riid, &kIidVolumeCallback, sizeof(GUID)) == 0) {
            *out = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA) override {
        changed_.store(true, std::memory_order_release);
        return S_OK;
    }

private:
    ~VolumeWatch() = default;  // (Release's)
    std::atomic<ULONG> refs_{1};
    std::atomic<bool> changed_{false};
};

// A period's samples of the device's format through the gain's ramp.
void apply_gain(RampedGain& gain, BYTE* data, UINT32 frames, unsigned channels, const SampleFormat& f) {
    if (f.is_float) gain.process(reinterpret_cast<float*>(data), frames, channels);
    else if (f.bits == 32) gain.process(reinterpret_cast<int32_t*>(data), frames, channels);
    else gain.process(reinterpret_cast<int16_t*>(data), frames, channels);
}

// MMCSS's "Pro Audio" class for the device's thread, from avrt.dll when it's there (not linked:
// a thread at its normal priority still plays, only with less margin).
struct Mmcss {
    HANDLE task = nullptr;
    HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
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
    std::atomic<const char*> gone{nullptr};  // why the device's thread stopped by itself (Exclusive::gone)
    SDL_AudioStream* stream = nullptr;
    ~State() {
        if (stop) CloseHandle(stop);
    }
};

namespace {

struct Opened {
    bool ok = false;
    std::string why, description;
    SDL_AudioStream* stream = nullptr;
    double period_ms = 0;
    unsigned rate = 0;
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
    const bool on_default = !device.p;
    if (!device.p && FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.out()))) return refuse("no output device");
    const std::string name = friendly_name(device.p);
    const std::wstring id = endpoint_id(device.p);
    if (FAILED(device->Activate(kIidClient, CLSCTX_ALL, nullptr, client.out<void>()))) return refuse("the device can't be opened");
    // The device's own channels and layout, from its shared format.
    WAVEFORMATEX* mix = nullptr;
    if (FAILED(client->GetMixFormat(&mix)) || !mix) return refuse("the device has no format");
    const WORD channels = mix->nChannels;
    const unsigned mix_rate = mix->nSamplesPerSec;
    DWORD mask = 0;
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
    // A shared format that names no layout (a plain WAVEFORMATEX, or an extensible one with a mask
    // of 0: some drivers' own) is the usual one for its channels; a mask of 0 offered for more than
    // two was refused by every format, and exclusive mode with it.
    if (mask == 0) mask = default_channel_mask(channels);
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
    // Exclusive mode passes Windows' volume and mute by where the device doesn't apply them itself:
    // those are applied here, as the shared mode would (windows_gain).
    Com<IAudioEndpointVolume> volume;
    DWORD hardware = 0;
    if (SUCCEEDED(device->Activate(kIidVolume, CLSCTX_ALL, nullptr, volume.out<void>()))) {
        if (FAILED(volume->QueryHardwareSupport(&hardware))) hardware = 0;
        hardware &= ENDPOINT_HARDWARE_SUPPORT_VOLUME | ENDPOINT_HARDWARE_SUPPORT_MUTE;
        if (hardware == (ENDPOINT_HARDWARE_SUPPORT_VOLUME | ENDPOINT_HARDWARE_SUPPORT_MUTE)) volume.reset();  // (both the device's)
    } else {
        volume.reset();
    }
    // Windows' volume as it is now, the gain the first period plays at (it was read only after the
    // first period, which played at full volume whatever Windows' was: a blip at the start).
    const auto system_gain_now = [&] {
        BOOL mute = FALSE;
        float db = 0.0f;
        if (FAILED(volume->GetMute(&mute))) mute = FALSE;
        if (FAILED(volume->GetMasterVolumeLevel(&db))) db = 0.0f;
        return windows_gain(uint32_t(hardware), mute != FALSE, db);
    };
    float system_gain = volume.p ? system_gain_now() : 1.0f;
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
    r.ok = true, r.stream = stream, r.description = description, r.period_ms = 1000.0 * frames / chosen->rate, r.rate = chosen->rate;
    ready.set_value(std::move(r));

    const UINT32 block = wf.Format.nBlockAlign;
    const int bytes = int(frames * block);
    // Held on the system's default, Windows' default changed (a headset chosen, speakers plugged
    // in): this one is let go so that AudioOut opens the new one, as SDL moves a shared stream; and
    // the device held unplugged: let go at once. Told by Windows (Watch), from here on: the default is
    // looked at once, as it may have changed while this device was being opened (a headset plugged in
    // changes it more than once). Where Windows won't tell, once a second.
    const HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Watch* watch = wake && !id.empty() ? new Watch(id, on_default, wake) : nullptr;
    if (watch && FAILED(enumerator->RegisterEndpointNotificationCallback(watch))) watch->Release(), watch = nullptr;
    const HANDLE waits[] = {st->stop, event, wake};
    const DWORD wait_count = watch ? 3 : 2;
    VolumeWatch* volume_watch = volume.p ? new VolumeWatch() : nullptr;
    if (volume_watch && FAILED(volume->RegisterControlChangeNotify(volume_watch))) volume_watch->Release(), volume_watch = nullptr;
    // The game's own volume is on the samples (AudioOut's feed); Windows' is here, on the device's
    // samples, through a 10 ms ramp, as are the fades at a pause and at the stop.
    RampedGain gain;
    gain.set_length(std::max(1u, chosen->rate / 100));
    gain.jump(st->paused.load(std::memory_order_relaxed) ? 0.0f : system_gain);
    bool stopping = false;
    bool look = true;
    ULONGLONG looked = GetTickCount64(), volume_looked = looked, stop_asked = 0;
    for (;;) {
        DWORD woke;
        if (stopping) woke = WaitForSingleObject(event, 200) == WAIT_OBJECT_0 ? WAIT_OBJECT_0 + 1 : WAIT_TIMEOUT;
        else woke = WaitForMultipleObjects(wait_count, waits, FALSE, 200);
        if (woke == WAIT_OBJECT_0) {  // told to stop: the sound faded out first, then a silent period (it was cut off: a click)
            if (gain.now() == 0.0f) break;
            stopping = true, stop_asked = GetTickCount64();
            continue;
        }
        if (stopping && (woke != WAIT_OBJECT_0 + 1 || GetTickCount64() - stop_asked > 100)) break;  // (a device that no longer asks)
        if (woke == WAIT_FAILED) {                 // (would return at once again: a busy spin of a core, no sound)
            st->gone = "the device's wait failed";
            break;
        }
        if (woke == WAIT_OBJECT_0 + 2) {           // Windows said the device went, or the default moved
            st->gone = watch->why();
            break;
        }
        if (on_default && !id.empty() && (look || (!watch && GetTickCount64() - looked >= 1000))) {
            look = false, looked = GetTickCount64();
            Com<IMMDevice> now;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, now.out())) && endpoint_id(now.p) != id) {
                st->gone = "Windows' default device changed";
                break;
            }
        }
        if (woke != WAIT_OBJECT_0 + 1) continue;   // a stall: wait on
        if (const HRESULT got_buffer = render->GetBuffer(frames, &data); FAILED(got_buffer)) {
            // An event before the device has played the buffer out (some drivers signal early once
            // in a while): this period's fill waits for the next event. Anything else: the device
            // went away (AudioOut sees its callbacks stop), as before; this one dropped it too.
            if (got_buffer == AUDCLNT_E_BUFFER_TOO_LARGE) continue;
            if (!stopping) st->gone = "the device went away";
            break;
        }
        // Paused (the app in the background) or stopping: faded to silence, then the stream left
        // alone; playing again, faded in. (A pause went silent at once, a click each way.)
        gain.set(stopping || st->paused.load(std::memory_order_relaxed) ? 0.0f : system_gain);
        const bool silent = gain.target() == 0.0f && gain.now() == 0.0f;
        int got = 0;
        // SDL takes the stream's lock and asks AudioOut for what it needs (its feed): the same path as shared.
        if (!silent) got = std::max(SDL_GetAudioStreamData(stream, data, bytes), 0);
        if (got < bytes) std::memset(data + got, 0, size_t(bytes - got));
        if (!silent) apply_gain(gain, data, frames, channels, *chosen);
        render->ReleaseBuffer(frames, 0);
        if (stopping && silent) break;  // (the faded period before this one has been heard)
        // Windows' volume: when Windows says it changed (VolumeWatch), and once a second besides; where
        // it can't say, ten times a second.
        if (const ULONGLONG at = GetTickCount64();
            volume.p && ((volume_watch && volume_watch->take()) || at - volume_looked >= (volume_watch ? 1000u : 100u))) {
            volume_looked = at;
            system_gain = system_gain_now();
        }
    }
    if (volume_watch) {
        volume->UnregisterControlChangeNotify(volume_watch);
        volume_watch->Release();
    }
    client->Stop();
    if (watch) {
        enumerator->UnregisterEndpointNotificationCallback(watch);
        watch->Release();
    }
    if (wake) CloseHandle(wake);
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
    try {
        out->state_->thread = rt::start_thread(run, out->state_.get(), device, source, std::move(ready));
    } catch (const std::system_error&) {  // (shared through SDL then, as where the device refuses)
        why = "no thread to be had for the device";
        return nullptr;
    }
    Opened r = answer.get();
    if (!r.ok) {
        out->state_->thread.join();  // (it has returned)
        why = r.why;
        return nullptr;
    }
    out->stream_ = r.stream, out->period_ms_ = r.period_ms, out->rate_ = r.rate, out->description_ = std::move(r.description);
    return out;
}

Exclusive::~Exclusive() {
    if (state_->thread.joinable()) {
        SetEvent(state_->stop);
        state_->thread.join();
    }
    if (stream_) SDL_DestroyAudioStream(stream_);
}

void Exclusive::set_paused(bool paused) { state_->paused.store(paused, std::memory_order_relaxed); }
const char* Exclusive::gone() const { return state_->gone.load(std::memory_order_acquire); }

}  // namespace qilin::host::wasapi
#endif
