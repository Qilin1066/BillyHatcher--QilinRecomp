// billyhatcher_audio_dma_test: the audio interface's real registers and DMA clock (dsp.cpp) with
// made-up stereo buffers: the order of left and right, a buffer's end asking for the next, a stall
// of 150 ms (the old buffer isn't played again, the interrupt comes at once, the next period starts
// then), and the AI's sample counter across a change of the stream's rate. No game data, no
// microcode, no host device. (From Mario Kart: Double Dash!! QilinRecomp.)
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "audio.hpp"
#include "device_harness.hpp"
#include "hw.hpp"
#include "os.hpp"
#include "priority.hpp"

namespace {
std::vector<billy::MmioRange> ranges;
unsigned interrupts = 0;
std::vector<int16_t> played;
}  // namespace
namespace billy {
void map_mmio(const MmioRange& range) { ranges.push_back(range); }
uint32_t interrupt_mask() { return 0; }
void wake_idle() {}
bool set_this_thread_priority(Priority) { return true; }
bool call_interrupt_handler(qilin::rt::Cpu& c, uint32_t n) {
    harness::check(n == 5, "the audio DMA's interrupt is number 5");
    ++interrupts;
    ranges[0].write(c, 0xCC00500A, 0x18, 2);  // AID acknowledged, its enable kept
    return true;
}
}  // namespace billy
int main(int argc, char**) {
    using namespace harness;
    namespace rt = qilin::rt;
    rt::init({{}, {}});
    auto c = rt::new_cpu();
    if (argc > 1) {
        (void)billy::dsp::physical(&c, 0x80000004, UINT32_MAX);
        return 1;
    }
    check(billy::dsp::physical(&c, 0x817FFFFF, 1) == rt::guest_ptr(0x817FFFFF),
          "the DSP can read the last byte of main memory");
    // BILLY_AUDIO_DUMP: the sound played, as a WAV whose header is finished when the program ends
    // by before_exit (the game's every way out is std::_Exit, past atexit).
    const std::filesystem::path wav = std::filesystem::temp_directory_path() / ("billy-audio-dma-test-" + std::to_string(std::rand()) + ".wav");
#if defined(_WIN32)
    _wputenv_s(L"BILLY_AUDIO_DUMP", wav.c_str());
#else
    setenv("BILLY_AUDIO_DUMP", wav.c_str(), 1);
#endif
    billy::init_audio();
    billy::set_audio_sink([](const int16_t* lr, size_t frames, unsigned rate, void*) {
        check(rate == 32000 && frames == 160, "a DMA buffer of 20 blocks is 5 ms of stereo at 32 kHz");
        played.insert(played.end(), lr, lr + 2 * frames);
    }, nullptr);
    const auto write = [&](uint32_t offset, uint32_t v) { ranges[0].write(c, 0xCC005000 + offset, v, 2); };
    constexpr uint32_t a = 0x00100000, b = 0x00101000;
    for (uint32_t i = 0; i < 160; ++i) {
        rt::poke16(0x80000000 + a + i * 4, 200);
        rt::poke16(0x80000000 + a + i * 4 + 2, 100);
        rt::poke16(0x80000000 + b + i * 4, 400);
        rt::poke16(0x80000000 + b + i * 4 + 2, 300);
    }
    const auto ai_write = [&](uint32_t v) { ranges[1].write(c, 0xCC006C00, v, 4); };
    const auto counter = [&] { return ranges[1].read(c, 0xCC006C08, 4); };
    ai_write(0x40);  // the DMA at 32 kHz, the stream stopped
    write(0x0A, 0x10);
    write(0x30, a >> 16), write(0x32, a & 0xFFFF);
    write(0x36, 0x8000 | 20);
    deliver(c);
    check(interrupts == 1, "starting the DMA asks for the next buffer at once");
    write(0x30, b >> 16), write(0x32, b & 0xFFFF);
    advance(c, ms(5));
    check(played.size() == 320 && played[0] == 100 && played[1] == 200, "the DMA's right-then-left words come out left then right");
    check(interrupts == 2, "a buffer's end asks for the next");
    write(0x30, a >> 16), write(0x32, a & 0xFFFF);
    // A stall (pipelines compiling, the disc): nothing polls the timers for 150 ms, then once.
    now += ms(150);
    deliver(c);
    check(interrupts == 3, "after a stall the next buffer is asked for at once");
    check(next_deadline() == now + ms(5), "and the next period starts at that moment");
    const auto recovered = played.size();
    check(recovered == 320, "the buffer the stall overran isn't played");
    advance(c, ms(5));
    check(interrupts == 4 && played.size() == recovered + 320 && played[recovered] == 100 && played[recovered + 1] == 200,
          "the buffer loaded at the recovery plays as ever");
    write(0x36, 0);
    advance(c, ms(20));
    check(interrupts == 4, "stopping the DMA stops its clock");
    ai_write(0x41);  // running, the stream at 32 kHz
    const uint64_t started = now;
    advance(c, ms(10));
    check(billy::ai_counter_next_step() == UINT64_MAX, "a counter nobody reads says no loop is timing it");
    check(counter() == 320, "the AI's sample counter counts at 32 kHz");
    // AIInit times one step of the counter to within microseconds: a loop polling it must wake at
    // that step (os.cpp's poll_loop), not a millisecond's sleep after it (it retried for 30 s).
    check(billy::ai_counter_next_step() == started + (321 * billy::kTimerHz + 31999) / 32000,
          "a counter just read says when it next moves on");
    now += billy::kTimerHz / 5000;  // 200 us with no read
    check(billy::ai_counter_next_step() == UINT64_MAX, "nor once nobody has read it for a while");
    now -= billy::kTimerHz / 5000;
    ai_write(0x43);  // the stream at 48 kHz, still running
    check(counter() == 320, "another stream rate keeps the count");
    advance(c, ms(10));
    check(counter() == 800, "only the time after it is counted at the new rate");
    ai_write(0x42);  // stopped, the rate kept
    advance(c, ms(10));
    check(counter() == 800, "a stopped counter keeps its count");
    check(billy::ai_counter_next_step() == UINT64_MAX, "a stopped counter says no step is coming");
    ai_write(0x63);  // started again from 0
    advance(c, ms(3));
    check(counter() == 144, "a reset counts anew at the rate chosen");
    ai_write(0x63);
    constexpr uint64_t long_seconds = 200ull * 24 * 60 * 60;
    now += long_seconds * billy::kTimerHz;
    check(counter() == static_cast<uint32_t>(long_seconds * 48000), "the AI sample counter tracks long runs modulo 32 bits");

    billy::dsp::trace::take_lateness();
    ai_write(0x40);
    write(0x36, 0x8000 | 20);
    deliver(c);
    check(billy::dsp::trace::take_lateness().poll_gap_us == 0,
          "the first poll after a DMA restart excludes the stopped interval");
    now += ms(2 * 60 * 60 * 1000);
    deliver(c);
    const auto late = billy::dsp::trace::take_lateness();
    check(late.poll_gap_us == UINT32_MAX && late.dma_late_us == UINT32_MAX,
          "long timing diagnostics saturate instead of rolling over");
    const auto remaining = [&] { return ranges[0].read(c, 0xCC00503A, 2); };
    check(remaining() == 19, "the reloaded buffer starts with all blocks remaining");
    now += uint64_t{1} << 58;
    check(remaining() == 0, "a long unpolled interval cannot make DMA blocks reappear");
    billy::before_exit();
    {
        std::ifstream in(wav, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto le32 = [&](size_t at) {
            return bytes.size() < at + 4 ? 0u : uint32_t(uint8_t(bytes[at])) | uint32_t(uint8_t(bytes[at + 1])) << 8 |
                                                   uint32_t(uint8_t(bytes[at + 2])) << 16 | uint32_t(uint8_t(bytes[at + 3])) << 24;
        };
        const uint32_t data = static_cast<uint32_t>(played.size() * 2);
        check(bytes.size() == 44 + data && le32(40) == data && le32(4) == 36 + data,
              "BILLY_AUDIO_DUMP: before_exit finishes the WAV's header with all the sound played");
    }
    std::error_code removed;
    std::filesystem::remove(wav, removed);
    std::puts(failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
