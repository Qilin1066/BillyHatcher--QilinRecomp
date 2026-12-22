// Watching the sound path, for development (audio.hpp):
//   BILLY_AUDIO_DUMP=<file.wav>  everything the audio DMA plays, as a WAV (kept valid as it grows,
//                               so a run that is killed leaves a file that opens)
//   BILLY_AUDIO_TRACE=1          the log gets the first register traffic (control writes, mails
//                               both ways) and, every 5 s of sound: the mails both ways and the
//                               DSP's DMAs counted by kind, the level of the output, and the
//                               microcode's share of the time.
// Neither costs anything when unset. The dump is game data: keep it out of the repository.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "audio.hpp"
#include "os.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/report.hpp"

namespace billy::dsp::trace {
namespace rt = qilin::rt;

namespace {

bool g_on = false;
std::recursive_mutex g_mutex;  // the DSP's thread and the game's both report here
FILE* g_wav = nullptr;
uint64_t g_wav_frames = 0, g_wav_committed_frames = 0;
unsigned g_wav_rate = 0, g_wav_source_rate = 0, g_trace_rate = 0;
unsigned g_events_left = 120;  // of the first register traffic, logged one by one
// Sound at another rate than the dump's (the DMA's rate changed): converted to the dump's, by
// straight lines between the samples, the place carried over from one buffer to the next.
std::vector<int16_t> g_converted;
double g_convert_at = 0;     // where the next output frame falls, in input frames from this buffer's first (-1: the last's)
int16_t g_convert_last[2] = {};

struct Window {
    uint64_t frames = 0, clipped = 0, zero_frames = 0;
    double sum[2] = {0, 0}, squares[2] = {0, 0};
    int peak = 0;
    uint64_t dma = 0, commands = 0, releases = 0;
    std::map<unsigned, uint64_t> mail, mail_in, dsp_dma, pb;
    uint64_t dsp_ns0 = 0, runs0 = 0;
} g_w;

void put16(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
void put32(uint8_t* p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}
bool wav_header() {
    const uint32_t bytes = static_cast<uint32_t>(g_wav_frames * 4);
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                     16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a'};
    put32(h + 4, 36 + bytes);
    put32(h + 24, g_wav_rate);
    put32(h + 28, g_wav_rate * 4);
    put32(h + 40, bytes);
    if (!rt::seek_file(g_wav, 0, SEEK_SET) || std::fwrite(h, 1, sizeof h, g_wav) != sizeof h ||
        std::fflush(g_wav) != 0 || !rt::seek_file(g_wav, 0, SEEK_END)) return false;
    g_wav_committed_frames = g_wav_frames;
    return true;
}

void close_wav() {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_wav) return;
    const bool updated = !g_wav_rate || wav_header();
    const bool closed = std::fclose(g_wav) == 0;
    g_wav = nullptr;
    if (!updated || !closed) rt::log("audio trace: BILLY_AUDIO_DUMP: can't finalize the WAV header");
}

void dump_samples(const int16_t* lr, size_t frames, unsigned rate) {
    if (!g_wav) return;
    if (!g_wav_rate) {
        if (!rate || rate > UINT32_MAX / 4) {
            rt::log("audio trace: BILLY_AUDIO_DUMP: invalid sample rate %u", rate);
            close_wav();
            return;
        }
        g_wav_rate = rate;
        if (!wav_header()) {
            close_wav();
            return;
        }
    } else if (rate != g_wav_rate && rate != g_wav_source_rate) {
        rt::log("audio trace: the rate changed from %u to %u Hz: the dump keeps the first, the sound converted to it", g_wav_rate, rate);
    }
    if (rate != g_wav_rate && frames) {
        // (Before, the samples went in as they were: played at the file's rate, too high or too low and out of time.)
        if (rate != g_wav_source_rate) g_convert_at = 0;
        const double step = double(rate) / double(g_wav_rate);
        g_converted.clear();
        double at = g_convert_at;
        for (; at < double(frames - 1); at += step) {  // (a place past the last pair is the next buffer's, from its i = -1)
            const double whole = std::floor(at), part = at - whole;
            const auto i = static_cast<std::ptrdiff_t>(whole);
            for (unsigned c = 0; c < 2; ++c) {
                const double a = i < 0 ? g_convert_last[c] : lr[2 * size_t(i) + c], b = lr[2 * size_t(i + 1) + c];
                g_converted.push_back(static_cast<int16_t>(std::lround(a + (b - a) * part)));
            }
        }
        g_convert_at = at - double(frames);
        g_convert_last[0] = lr[2 * (frames - 1)], g_convert_last[1] = lr[2 * (frames - 1) + 1];
        lr = g_converted.data();
        frames = g_converted.size() / 2;
    }
    g_wav_source_rate = rate;

    constexpr uint64_t max_frames = (UINT32_MAX - 36u) / 4;
    const size_t wanted = static_cast<size_t>(std::min<uint64_t>(frames, max_frames - g_wav_frames));
    size_t written = 0;
    while (written < wanted) {
        uint8_t buffer[4096];
        const size_t batch = std::min(wanted - written, sizeof buffer / 4);
        for (size_t i = 0; i < batch * 2; ++i)
            put16(buffer + 2 * i, static_cast<uint16_t>(lr[2 * written + i]));
        const size_t count = std::fwrite(buffer, 4, batch, g_wav);
        written += count;
        if (count != batch) break;
    }
    g_wav_frames += written;
    if (written != frames) {
        rt::log("audio trace: BILLY_AUDIO_DUMP: %s: the dump ends here (%llu frames of sound)",
                written == wanted ? "a WAV holds no more" : "can't write more", static_cast<unsigned long long>(g_wav_frames));
        std::clearerr(g_wav);
        close_wav();
    } else if (g_wav_frames - g_wav_committed_frames >= uint64_t{g_wav_rate} * 5 && !wav_header()) {
        close_wav();
    }
}

std::string histogram(const std::map<unsigned, uint64_t>& h, const char* format) {
    std::string out;
    for (const auto& [k, n] : h) {
        char b[48];
        std::snprintf(b, sizeof b, format, k, static_cast<unsigned long long>(n));
        out += b;
    }
    return out.empty() ? " none" : out;
}

void report() {
    const AudioStats& a = audio_stats();
    const double seconds = g_trace_rate ? double(g_w.frames) / g_trace_rate : 0;
    const double n = g_w.frames ? double(g_w.frames) : 1;
    const double dc_l = g_w.sum[0] / n, dc_r = g_w.sum[1] / n;
    const double rms_l = std::sqrt(g_w.squares[0] / n), rms_r = std::sqrt(g_w.squares[1] / n);
    rt::log("audio trace: %.2f s of sound in %llu DMA buffers; DSP interrupts %llu with a mail waiting, %llu without", seconds,
            static_cast<unsigned long long>(g_w.dma), static_cast<unsigned long long>(g_w.commands), static_cast<unsigned long long>(g_w.releases));
    rt::log("  output: rms %.0f / %.0f, DC %.1f / %.1f, peak %d, clipped %llu, all-zero frames %llu of %llu", rms_l, rms_r, dc_l, dc_r, g_w.peak,
            static_cast<unsigned long long>(g_w.clipped), static_cast<unsigned long long>(g_w.zero_frames),
            static_cast<unsigned long long>(g_w.frames));
    rt::log("  mails to the DSP (high half:count)%s", histogram(g_w.mail_in, " %04X:%llu").c_str());
    rt::log("  mails from the DSP%s", histogram(g_w.mail, " %08X:%llu").c_str());
    rt::log("  the DSP's DMAs (direction, words, data address:count)%s", histogram(g_w.dsp_dma, " %08X:%llu").c_str());
    rt::log("  voice parameter blocks read (state, type:count)%s", histogram(g_w.pb, " %08X:%llu").c_str());
    const double dsp_ms = double(a.dsp_ns - g_w.dsp_ns0) / 1e6;
    rt::log("  the microcode: %.1f ms in %llu runs, %.2f%% of the sound's time", dsp_ms, static_cast<unsigned long long>(a.dsp_runs - g_w.runs0),
            seconds > 0 ? dsp_ms / 10.0 / seconds : 0.0);
    const Lateness late = take_lateness();
    rt::log("  lateness at worst: timers unpolled for %.2f ms, a DMA buffer noticed %.2f ms late, the next frame asked for %.2f ms after its interrupt",
            late.poll_gap_us / 1000.0, late.dma_late_us / 1000.0, late.request_us / 1000.0);
    g_w = Window{};
    g_w.dsp_ns0 = a.dsp_ns;
    g_w.runs0 = a.dsp_runs;
}

}  // namespace

bool init() {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    close_wav();
    g_wav_frames = g_wav_committed_frames = 0;
    g_wav_rate = g_wav_source_rate = 0;
    // (Wide on Windows: a file name outside the ANSI code page is kept.)
#if defined(_WIN32)
    const wchar_t* named = _wgetenv(L"BILLY_AUDIO_DUMP");
#else
    const char* named = std::getenv("BILLY_AUDIO_DUMP");
#endif
    if (named && *named) {
        const std::filesystem::path path(named);
        g_wav = rt::open_file(path, "wb");
        if (!g_wav) rt::fatal(nullptr, "BILLY_AUDIO_DUMP: can't write %s", qilin::utf8_path(path).c_str());
        static const bool installed = std::atexit(close_wav) == 0;
        if (!installed) rt::fatal(nullptr, "BILLY_AUDIO_DUMP: can't register final WAV header update");
        g_before_exit_audio = close_wav;  // (the game ends by std::_Exit, past atexit: os.hpp's before_exit)
    }
    g_on = std::getenv("BILLY_AUDIO_TRACE") != nullptr;
    return g_on || g_wav;
}

void event(const char* what, uint32_t value) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_on || !g_events_left) return;
    --g_events_left;
    rt::log("audio trace: %s %08X", what, value);
}

void samples(const int16_t* lr, size_t frames, unsigned rate) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    dump_samples(lr, frames, rate);
    if (!g_on || !rate) return;
    if (g_trace_rate && g_trace_rate != rate && g_w.frames) report();
    g_trace_rate = rate;
    ++g_w.dma;
    for (size_t i = 0; i < frames; ++i) {
        const int l = lr[2 * i], r = lr[2 * i + 1];
        g_w.sum[0] += l, g_w.sum[1] += r;
        g_w.squares[0] += double(l) * l, g_w.squares[1] += double(r) * r;
        g_w.peak = std::max(g_w.peak, std::max(std::abs(l), std::abs(r)));
        if (l == 32767 || l == -32768 || r == 32767 || r == -32768) ++g_w.clipped;
        if (l == 0 && r == 0) ++g_w.zero_frames;
    }
    g_w.frames += frames;
    if (g_w.frames >= uint64_t(rate) * 5) report();
}

// A DMA between main memory and the DSP's data RAM: counted by direction, length and place.
// AX's voice parameter blocks read in: counted by their words 7 and 8 (state and type).
void dma(unsigned control, unsigned at, unsigned words, const uint8_t* p) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_on) return;
    // (Direction in the top bit: a whole data memory's 0x1000 words reached the direction's bit 28 and read as the other way.)
    ++g_w.dsp_dma[((control & 1u) << 31) | ((words & 0x7FFFu) << 16) | at];
    if (at == 0x0B80 && words == 0x62 && !(control & 1)) ++g_w.pb[(unsigned(p[14] << 8 | p[15]) << 16) | unsigned(p[16] << 8 | p[17])];
}

void mail_from_dsp(uint32_t mail) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_on) return;
    event("the CPU read mail", mail);
    ++g_w.mail[mail];
}
void mail_to_dsp(uint32_t mail, bool lifted) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_on) return;
    event(lifted ? "mail to the microcode" : "mail to the ROM", mail);
    if (lifted) ++g_w.mail_in[mail >> 16];
}
void interrupt_dsp(uint32_t waiting_mail) {
    const std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_on) return;
    if ((waiting_mail & 0xFFFF) == 0) ++g_w.releases;
    else ++g_w.commands;
}

}  // namespace billy::dsp::trace
