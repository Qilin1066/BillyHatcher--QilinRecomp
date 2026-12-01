// billyhatcher_dsp_bench: one AX frame captured from the game (BILLY_DSP_CAPTURE, dsp_capture.hpp)
// mixed again and again by the lifted microcode, without the game.
//
//   billyhatcher_dsp_bench <capture> [--frames n] [--profile] [--voices]
//
// Each frame is the captured one's mails: the command list (0xBABE0180 and its address), then,
// once the microcode has mailed DCD10002, the CPU's answer. The voices' parameter blocks the
// microcode writes back carry on from frame to frame, so the voices play on. It prints the host
// time a frame and a hash of everything the DSP can change (main memory, ARAM, its data memory
// and registers) after the last: a change to the DSP's host code that is meant to keep its
// output must keep the hash. --profile (Windows) samples where the time goes, by source line of
// the lifted microcode (whose comments give the DSP address) and of dsp_core. Built only with
// the disc (the microcode's C++ comes from it); a developer's tool, not a test. --voices prints
// the parameter blocks of the voices playing in the first frame, as the microcode reads them.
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

std::vector<uint8_t> g_main(cap::kCaptureMain), g_aram(qilin::dsp::kAramSize);
bool g_irq = false, g_voices = false;

[[noreturn]] void fail(const std::string& m) {
    std::fprintf(stderr, "billyhatcher_dsp_bench: %s\n", m.c_str());
    std::exit(1);
}

uint64_t fnv(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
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

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) fail("usage: billyhatcher_dsp_bench <capture> [--frames n] [--profile]");
    unsigned frames = 2000;
    bool profile = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) frames = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--profile") profile = true;
        else if (a == "--voices") g_voices = true;
        else fail("unknown argument " + a);
    }

    FILE* f = std::fopen(argv[1], "rb");
    if (!f) fail(std::string("can't read ") + argv[1]);
    const auto get = [&](void* p, size_t n) {
        if (std::fread(p, 1, n, f) != n) fail("the capture is cut short");
    };
    char magic[8];
    uint32_t head[2];
    get(magic, sizeof magic);
    get(head, sizeof head);
    if (std::memcmp(magic, cap::kCaptureMagic, sizeof magic) || head[0] != cap::kCaptureVersion) fail("not a capture of this version");
    const qilin::dsp::Program* program = nullptr;
    for (size_t i = 0; i < qilin::dsp::g_program_count; ++i)
        if (qilin::dsp::g_programs[i].hash == head[1]) program = &qilin::dsp::g_programs[i];
    if (!program) fail("the captured microcode isn't lifted into this build");

    auto core = std::make_unique<Core>();
    Core& c = *core;
    cap::for_each_plain_field(c, get);
    uint32_t atomics[4];
    get(atomics, sizeof atomics);
    c.halted = atomics[0] != 0, c.ext_int = atomics[1] != 0, c.cpu_mail = atomics[2], c.dsp_mail = atomics[3];
    get(g_main.data(), g_main.size());
    get(g_aram.data(), g_aram.size());
    unsigned mail_count = 0;
    get(&mail_count, sizeof mail_count);
    if (mail_count != cap::kCaptureMails) fail("the capture's frame has " + std::to_string(mail_count) + " mails");
    uint32_t mails[cap::kCaptureMails];
    get(mails, sizeof mails);
    std::fclose(f);

    c.program = program;
    c.aram = g_aram.data();
    c.memory = [](void*, uint32_t address, uint32_t bytes) -> uint8_t* {
        const uint32_t a = address & 0x1FFFFFFFu;
        if (a + bytes > cap::kCaptureMain) fail("the DSP reached outside main memory");
        return g_main.data() + a;
    };
    c.irq = [](void*) { g_irq = true; };
    if (g_voices)
        c.dma_hook = [](void*, unsigned control, unsigned at, unsigned words, const uint8_t* p) {
            if (control & 1 || at != 0x0B80 || words != 0x62 || ((p[14] << 8) | p[15]) != 1) return;
            std::printf("voice at %08X:", static_cast<unsigned>(p - g_main.data()) | 0x80000000u);
            for (unsigned i = 0; i < words; ++i) std::printf("%s%04X", i % 16 ? " " : "\n ", (p[2 * i] << 8) | p[2 * i + 1]);
            std::printf("\n");
        };
    c.fatal = [](void*, const char* m) { fail(m); };
    c.rom = [](void*, Core&, uint16_t address) -> bool { fail("the microcode jumped into the ROM at " + std::to_string(address)); };

    const auto send = [&](uint32_t mail) {
        if (c.cpu_mail & 0x80000000u) fail("the DSP did not take the CPU's last mail");
        c.cpu_mail = mail | 0x80000000u;
        c.run();
    };
#ifdef _WIN32
    Profiler profiler;
    if (profile) profiler.start();
#else
    if (profile) fail("--profile is for Windows");
#endif
    const auto t0 = std::chrono::steady_clock::now();
    for (unsigned n = 0; n < frames; ++n) {
        send(mails[0]);
        send(mails[1]);
        if (c.dsp_mail != (0xDCD10002u | 0x80000000u) || !g_irq) fail("the frame did not end with DCD10002 and the interrupt");
        c.dsp_mail = c.dsp_mail & 0x7FFFFFFFu;
        g_irq = false;
        send(mails[2]);
        c.dma_hook = nullptr;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
#ifdef _WIN32
    if (profile) profiler.stop_and_report();
#endif
    uint64_t h = 0xCBF29CE484222325ull;
    h = fnv(h, g_main.data(), g_main.size());
    h = fnv(h, g_aram.data(), g_aram.size());
    cap::for_each_plain_field(c, [&](const void* p, size_t n) { h = fnv(h, p, n); });
    std::printf("%u frames: %.4f ms a frame (%.2f%% of the 5 ms each plays); hash %016llX\n", frames, ms / frames, ms / frames / 5.0 * 100.0,
                static_cast<unsigned long long>(h));
    return 0;
}
