// billyhatcher_dsp_bench: AX frames captured from the game (BILLY_DSP_CAPTURE, dsp_capture.hpp)
// mixed again and again without the game, by the lifted microcode or the native one
// (host/src/dsp_ax.hpp), or by both side by side.
//
//   billyhatcher_dsp_bench <capture>... [--frames n] [--native | --compare] [--profile] [--voices]
//
// Each frame is the captured one's mails: the command list (0xBABE0180 and its address), then,
// once the DSP has mailed DCD10002, the CPU's answer. The voices' parameter blocks the DSP
// writes back carry on from frame to frame, so the voices play on. It prints the host time a
// frame and a hash of everything the DSP can change (main memory, ARAM, its data memory and
// registers) after the last: a change to the DSP's host code that is meant to keep its output
// must keep the hash. --native runs the native microcode instead of the lifted one (the hash
// leaves out the registers, which the two keep differently). --compare runs both from the
// capture and after every frame compares what the CPU could see (mails, interrupts, the bytes
// of every DMA into main memory, in order) and the DSP's data memory, accelerator and stack,
// and stops at the first difference; then both are timed. --profile (Windows) samples where
// the time goes, by source line. Built only with the disc (the lifted microcode's C++ comes
// from it); a developer's tool, not a test. --voices prints the parameter blocks of the voices
// playing in the first frame, as the microcode reads them.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "dsp_ax.hpp"
#include "dsp_capture.hpp"
#include "dsp_core.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#endif

namespace {

using qilin::dsp::Core;
namespace cap = billy::dsp;

[[noreturn]] void fail(const std::string& m) {
    std::fprintf(stderr, "billyhatcher_dsp_bench: %s\n", m.c_str());
    std::exit(1);
}

uint64_t fnv(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

bool g_voices = false;

// A capture as read: the core's fields, main memory, ARAM and the frame's mails.
struct Capture {
    uint32_t hash = 0;
    std::vector<uint8_t> fields, main, aram;
    uint32_t atomics[4] = {};
    uint32_t mails[cap::kCaptureMails] = {};
};

Capture read_capture(const std::string& path) {
    Capture c;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) fail("can't read " + path);
    const auto get = [&](void* p, size_t n) {
        if (std::fread(p, 1, n, f) != n) fail(path + ": cut short");
    };
    char magic[8];
    uint32_t head[2];
    get(magic, sizeof magic);
    get(head, sizeof head);
    if (std::memcmp(magic, cap::kCaptureMagic, sizeof magic) || head[0] != cap::kCaptureVersion) fail(path + ": not a capture of this version");
    c.hash = head[1];
    auto probe = std::make_unique<Core>();
    size_t bytes = 0;
    cap::for_each_plain_field(*probe, [&](void*, size_t n) { bytes += n; });
    c.fields.resize(bytes);
    get(c.fields.data(), bytes);
    get(c.atomics, sizeof c.atomics);
    c.main.resize(cap::kCaptureMain);
    c.aram.resize(qilin::dsp::kAramSize);
    get(c.main.data(), c.main.size());
    get(c.aram.data(), c.aram.size());
    unsigned mail_count = 0;
    get(&mail_count, sizeof mail_count);
    if (mail_count != cap::kCaptureMails) fail(path + ": the frame has " + std::to_string(mail_count) + " mails");
    get(c.mails, sizeof c.mails);
    std::fclose(f);
    return c;
}

// One DSP and its world, started from a capture.
struct Dsp {
    std::unique_ptr<Core> core = std::make_unique<Core>();
    std::vector<uint8_t> main, aram;
    unsigned irqs = 0;
    std::vector<std::pair<uint32_t, uint32_t>> writes;  // this frame's DMAs into main memory: address, bytes
    bool log_writes = false;

    Dsp(const Capture& c, const qilin::dsp::Program* program) : main(c.main), aram(c.aram) {
        Core& k = *core;
        size_t at = 0;
        cap::for_each_plain_field(k, [&](void* p, size_t n) {
            std::memcpy(p, c.fields.data() + at, n);
            at += n;
        });
        k.halted = c.atomics[0] != 0, k.ext_int = c.atomics[1] != 0, k.cpu_mail = c.atomics[2], k.dsp_mail = c.atomics[3];
        k.program = program;
        k.aram = aram.data();
        k.user = this;
        k.memory = [](void* user, uint32_t address, uint32_t bytes) -> uint8_t* {
            const uint32_t a = address & 0x1FFFFFFFu;
            if (a + bytes > cap::kCaptureMain) fail("the DSP reached outside main memory");
            return static_cast<Dsp*>(user)->main.data() + a;
        };
        k.irq = [](void* user) { ++static_cast<Dsp*>(user)->irqs; };
        k.dma_hook = [](void* user, unsigned control, unsigned at, unsigned words, const uint8_t* p) {
            auto& d = *static_cast<Dsp*>(user);
            if (d.log_writes && (control & 1)) d.writes.emplace_back(static_cast<uint32_t>(p - d.main.data()), words * 2);
            if (g_voices && !(control & 1) && at == 0x0B80 && words == 0x62 && ((p[14] << 8) | p[15]) == 1) {
                std::printf("voice at %08X:", static_cast<unsigned>(p - d.main.data()) | 0x80000000u);
                for (unsigned i = 0; i < words; ++i) std::printf("%s%04X", i % 16 ? " " : "\n ", (p[2 * i] << 8) | p[2 * i + 1]);
                std::printf("\n");
            }
        };
        k.fatal = [](void*, const char* m) { fail(m); };
        k.rom = [](void*, Core&, uint16_t address) -> bool { fail("the microcode jumped into the ROM at " + std::to_string(address)); };
    }

    void send(uint32_t mail) {
        Core& k = *core;
        if (k.cpu_mail & 0x80000000u) fail("the DSP did not take the CPU's last mail");
        k.cpu_mail = mail | 0x80000000u;
        k.run();
    }
    void frame(const uint32_t* mails) {
        Core& k = *core;
        writes.clear();
        send(mails[0]);
        send(mails[1]);
        if (k.dsp_mail != (0xDCD10002u | 0x80000000u) || irqs != 1) fail("the frame did not end with DCD10002 and the interrupt");
        k.dsp_mail = k.dsp_mail & 0x7FFFFFFFu;
        irqs = 0;
        send(mails[2]);
    }
    uint64_t hash(bool registers) const {
        uint64_t h = 0xCBF29CE484222325ull;
        h = fnv(h, main.data(), main.size());
        h = fnv(h, aram.data(), aram.size());
        if (registers) {
            cap::for_each_plain_field(*core, [&](const void* p, size_t n) { h = fnv(h, p, n); });
        } else {
            h = fnv(h, core->dram, sizeof core->dram);
            h = fnv(h, core->ifx, sizeof core->ifx);
        }
        return h;
    }
};

// The first difference the CPU or a later frame could see, or an empty string.
std::string differ(const Dsp& a, const Dsp& b) {
    const Core &x = *a.core, &y = *b.core;
    char t[256];
    if (x.pc != y.pc) return std::snprintf(t, sizeof t, "pc %04X / %04X", x.pc, y.pc), t;
    if (x.dsp_mail != y.dsp_mail || x.cpu_mail != y.cpu_mail)
        return std::snprintf(t, sizeof t, "mails %08X %08X / %08X %08X", x.dsp_mail.load(), x.cpu_mail.load(), y.dsp_mail.load(), y.cpu_mail.load()), t;
    if (x.halted != y.halted) return "halted";
    for (size_t i = 0; i < std::max(a.writes.size(), b.writes.size()); ++i) {
        const auto wa = i < a.writes.size() ? a.writes[i] : std::pair<uint32_t, uint32_t>{};
        const auto wb = i < b.writes.size() ? b.writes[i] : std::pair<uint32_t, uint32_t>{};
        if (wa != wb)
            return std::snprintf(t, sizeof t, "DMA %zu into main memory: %X bytes at %08X / %X bytes at %08X", i, wa.second, wa.first, wb.second, wb.first), t;
    }
    for (const auto& [address, bytes] : a.writes)
        for (uint32_t i = 0; i < bytes; ++i)
            if (a.main[address + i] != b.main[address + i])
                return std::snprintf(t, sizeof t, "main memory at %08X (a DMA of %X bytes at %08X): %02X / %02X", address + i, bytes, address,
                                     a.main[address + i], b.main[address + i]),
                       t;
    for (unsigned i = 0; i < 0x1000; ++i)
        if (x.dram[i] != y.dram[i]) return std::snprintf(t, sizeof t, "data memory at %04X: %04X / %04X", i, x.dram[i], y.dram[i]), t;
    for (unsigned i = 0; i < 0x100; ++i)
        if (x.ifx[i] != y.ifx[i]) return std::snprintf(t, sizeof t, "hardware register FF%02X: %04X / %04X", i, x.ifx[i], y.ifx[i]), t;
    if (x.acc_start != y.acc_start || x.acc_end != y.acc_end || x.acc_current != y.acc_current || x.acc_samples_stopped != y.acc_samples_stopped ||
        x.acc_sample_exception != y.acc_sample_exception)
        return std::snprintf(t, sizeof t, "accelerator %08X %08X %08X / %08X %08X %08X", x.acc_start, x.acc_end, x.acc_current, y.acc_start, y.acc_end,
                             y.acc_current),
               t;
    if (std::memcmp(x.sp, y.sp, sizeof x.sp) || std::memcmp(x.stack[0], y.stack[0], x.sp[0] * sizeof x.stack[0][0])) return "the call stack";  // (the live part)
    return {};
}

#ifdef _WIN32
// A sampling profiler: another thread stops this one every 100 microseconds or so and notes
// where it was; the places are named from the bench's own PDB at the end.
struct Profiler {
    HANDLE target = nullptr;
    std::atomic<bool> done{false};
    std::map<DWORD64, uint64_t> hits;
    std::thread thread;
    void start() {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &target, 0, FALSE, DUPLICATE_SAME_ACCESS);
        thread = std::thread([this] {
            while (!done.load()) {
                if (SuspendThread(target) != DWORD(-1)) {
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(target, &ctx)) ++hits[ctx.Rip];
                    ResumeThread(target);
                }
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
                while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
            }
        });
    }
    void stop_and_report() {
        done = true;
        thread.join();
        HANDLE process = GetCurrentProcess();
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        if (!SymInitialize(process, nullptr, TRUE)) fail("SymInitialize failed");
        std::map<std::string, uint64_t> by_line, by_function;
        uint64_t total = 0;
        for (const auto& [address, n] : hits) {
            total += n;
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 offset = 0;
            const std::string function = SymFromAddr(process, address, &offset, symbol) ? symbol->Name : "?";
            by_function[function] += n;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof line;
            DWORD displacement = 0;
            std::string where = function;
            if (SymGetLineFromAddr64(process, address, &displacement, &line)) {
                const char* file = std::strrchr(line.FileName, '\\');
                where = std::string(file ? file + 1 : line.FileName) + ":" + std::to_string(line.LineNumber);
            }
            by_line[where] += n;
        }
        const auto top = [&](const std::map<std::string, uint64_t>& m, size_t count, const char* title) {
            std::vector<std::pair<uint64_t, std::string>> v;
            for (const auto& [k, n] : m) v.emplace_back(n, k);
            std::sort(v.rbegin(), v.rend());
            std::printf("%s (of %llu samples):\n", title, static_cast<unsigned long long>(total));
            for (size_t i = 0; i < v.size() && i < count; ++i)
                std::printf("  %5.1f%%  %s\n", 100.0 * double(v[i].first) / double(total), v[i].second.c_str());
        };
        top(by_function, 20, "functions");
        top(by_line, 60, "lines");
    }
};
#endif

const qilin::dsp::Program* lifted_program(uint32_t hash) {
    for (size_t i = 0; i < qilin::dsp::g_program_count; ++i)
        if (qilin::dsp::g_programs[i].hash == hash) return &qilin::dsp::g_programs[i];
    fail("the captured microcode isn't lifted into this build");
}

double time_frames(Dsp& d, const Capture& c, unsigned frames, bool profile) {
#ifdef _WIN32
    Profiler profiler;
    if (profile) profiler.start();
#else
    if (profile) fail("--profile is for Windows");
#endif
    const auto t0 = std::chrono::steady_clock::now();
    for (unsigned n = 0; n < frames; ++n) {
        d.frame(c.mails);
        g_voices = false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
#ifdef _WIN32
    if (profile) profiler.stop_and_report();
#endif
    return ms / frames;
}

}  // namespace

int main(int argc, char** argv) {
    unsigned frames = 2000;
    bool profile = false, native = false, compare = false;
    std::vector<std::string> paths;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) {
            // (0 or a word divided the times by zero; a number past 32 bits wrapped round.)
            char* end = nullptr;
            const unsigned long n = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end || n == 0 || n > 100'000'000ul) fail(std::string("--frames ") + argv[i] + ": not a number of frames from 1");
            frames = static_cast<unsigned>(n);
        }
        else if (a == "--profile") profile = true;
        else if (a == "--voices") g_voices = true;
        else if (a == "--native") native = true;
        else if (a == "--compare") compare = true;
        else if (a.starts_with("--")) fail("unknown argument " + a);
        else paths.push_back(a);
    }
    if (paths.empty()) fail("usage: billyhatcher_dsp_bench <capture>... [--frames n] [--native | --compare] [--profile] [--voices]");
    int status = 0;
    for (const auto& path : paths) {
        const Capture c = read_capture(path);
        const qilin::dsp::Program* lifted = lifted_program(c.hash);
        if (c.hash != qilin::dsp::kAxHash) fail(path + ": not the AX microcode the native one replaces");
        if (!compare) {
            Dsp d(c, native ? &qilin::dsp::kAxNative : lifted);
            const double ms = time_frames(d, c, frames, profile);
            std::printf("%s, %s: %u frames, %.4f ms a frame (%.2f%% of the 5 ms each plays); hash %016llX\n", path.c_str(), native ? "native" : "lifted",
                        frames, ms, ms / 5.0 * 100.0, static_cast<unsigned long long>(d.hash(!native)));
            continue;
        }
        Dsp a(c, lifted), b(c, &qilin::dsp::kAxNative);
        a.log_writes = b.log_writes = true;
        bool same = true;
        bool comparable = true;
        for (unsigned n = 0; n < frames && same && comparable; ++n) {
            // The native frame first: one with a voice on the polyphase converter is one the lifted
            // microcode can't mix here (it stopped the bench at the coefficient ROM): said, and the
            // capture's comparison ends there.
            const uint64_t polyphase = b.core->polyphase_ms;
            b.frame(c.mails);
            g_voices = false;
            if (b.core->polyphase_ms != polyphase) {
                std::printf("%s: frame %u has a voice on the polyphase converter, which the lifted microcode can't run here: compared up to it\n",
                            path.c_str(), n);
                comparable = false;
                break;
            }
            a.frame(c.mails);
            if (const std::string d = differ(a, b); !d.empty()) {
                std::printf("%s: frame %u differs (lifted / native): %s\n", path.c_str(), n, d.c_str());
                same = false;
                status = 1;
            }
        }
        if (!same || !comparable) continue;
        if (a.main != b.main) fail(path + ": main memory differs outside the DMAs logged");
        std::printf("%s: %u frames the same (hash %016llX)\n", path.c_str(), frames, static_cast<unsigned long long>(a.hash(false)));
        Dsp ta(c, lifted), tb(c, &qilin::dsp::kAxNative);
        const double la = time_frames(ta, c, frames, false), nb = time_frames(tb, c, frames, false);
        std::printf("  lifted %.4f ms a frame, native %.4f ms a frame (%.1f times as fast)\n", la, nb, la / nb);
    }
    return status;
}
