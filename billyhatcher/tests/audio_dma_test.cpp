// billyhatcher_audio_dma_test: the audio interface's real registers and DMA clock (dsp.cpp) with
// made-up stereo buffers: the order of left and right, a buffer sent as it starts and its end asking
// for the next, a stall of 150 ms (no buffer lost or played twice, the interrupt comes at once, the
// DMA goes on 40 ms behind to refill the host's cushion, a buffer catching up waits for the game to
// queue the next), the console's own clocks (32028 and 48043 Hz), and the AI's sample
// counter across a change of the stream's rate; a change of the DMA's rate in the middle of a
// buffer, the AI's own interrupt at its timing (once until acknowledged, held by "valid", seen by a
// look that comes late), the ARAM DMA registers' unwired bits, and the stores the hardware ignores
// (the outgoing mailbox, control's top bits). No game data, no microcode, no host device. (From
// Mario Kart: Double Dash!! QilinRecomp.)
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
bool answer = false;  // the handler queues the next buffer, as AX's does (AIInitDMA)
std::vector<int16_t> played;
std::vector<uint32_t> raised;  // OS interrupts raised by number (the AI's own, 8)
}  // namespace
namespace billy {
void map_mmio(const MmioRange& range) { ranges.push_back(range); }
uint32_t interrupt_mask() { return 0; }
void wake_idle() {}
bool set_this_thread_priority(Priority) { return true; }
void raise_interrupt(uint32_t n) { raised.push_back(n); }
bool call_interrupt_handler(qilin::rt::Cpu& c, uint32_t n) {
    harness::check(n == 5, "the audio DMA's interrupt is number 5");
    ++interrupts;
    ranges[0].write(c, 0xCC00500A, 0x18, 2);  // AID acknowledged, its enable kept
    if (answer) ranges[0].write(c, 0xCC005030, 0x0010, 2), ranges[0].write(c, 0xCC005032, 0x1000, 2);  // (buffer b)
    return true;
}
}  // namespace billy
static constexpr uint64_t us_ticks(uint64_t us) { return us * billy::kTimerHz / 1'000'000; }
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
        check(rate == 32028 && frames == 160, "a DMA buffer of 20 blocks is 5 ms of stereo at the console's 32 kHz (32028 Hz)");
        played.insert(played.end(), lr, lr + 2 * frames);
    }, nullptr);
    const auto write = [&](uint32_t offset, uint32_t v) { ranges[0].write(c, 0xCC005000 + offset, v, 2); };
    // The console's audio clocks in time-base ticks: 54 MHz / 1686 and / 1124, two frames' worth.
    constexpr uint64_t two32 = 2529, two48 = 1686;
    static_assert(two32 * 54000000 == 2 * billy::kTimerHz * 1686 && two48 * 54000000 == 2 * billy::kTimerHz * 1124);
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
    check(played.size() == 320 && played[0] == 100 && played[1] == 200,
          "a buffer goes to the host as it starts to play; the DMA's right-then-left words come out left then right");
    write(0x30, b >> 16), write(0x32, b & 0xFFFF);
    advance(c, ms(5));
    check(played.size() == 640 && played[320] == 300 && played[321] == 400, "the next buffer as the first ends");
    check(interrupts == 2, "a buffer's end asks for the next");
    write(0x30, a >> 16), write(0x32, a & 0xFFFF);
    // A stall (pipelines compiling, the disc): nothing polls the timers for 150 ms, then once.
    now += ms(150);
    deliver(c);
    check(interrupts == 3, "after a stall the next buffer is asked for at once");
    check(next_deadline() == now + 80 * two32,
          "and the next, due at once to refill the host's cushion, waits for the game to queue it (here never: its own length)");
    const auto recovered = played.size();
    check(recovered == 960 && played[640] == 100, "after the stall the buffer that starts then plays; none is lost or played twice");
    advance(c, ms(5));
    check(interrupts == 4 && played.size() == recovered + 320 && played[recovered] == 100 && played[recovered + 1] == 200,
          "the buffer loaded at the recovery plays as ever");
    write(0x36, 0);
    advance(c, ms(20));
    check(interrupts == 4, "stopping the DMA stops its clock");
    // A game that queues its next buffer at each interrupt (AX): after a stall the buffer then and
    // the 40 ms of buffers behind it play at once, one each time the game has answered, and the
    // clock is caught up after them (the host's cushion full again at once, not 40 ms later).
    answer = true;
    write(0x36, 0x8000 | 20);
    deliver(c);
    advance(c, ms(5));
    const size_t before_stall = played.size();
    const unsigned asked = interrupts;
    now += ms(150);
    deliver(c);
    check(played.size() == before_stall + 9 * 320 && interrupts == asked + 9 && played[before_stall + 8 * 320] == 300,
          "after a stall, 40 ms of buffers play back to back, each after the game queued it");
    check(next_deadline() == now - ms(40) + 9 * 80 * two32, "and then the clock is caught up: the next comes at its time");
    advance(c, ms(5));
    check(played.size() == before_stall + 10 * 320, "one buffer a period again");
    write(0x36, 0);
    answer = false;
    deliver(c);
    ai_write(0x41);  // running, the stream at 32 kHz
    const uint64_t started = now;
    advance(c, ms(10));
    check(billy::ai_counter_next_step() == UINT64_MAX, "a counter nobody reads says no loop is timing it");
    check(counter() == 320, "the AI's sample counter counts at 32 kHz");
    // AIInit times one step of the counter to within microseconds: a loop polling it must wake at
    // that step (os.cpp's poll_loop), not a millisecond's sleep after it (it retried for 30 s).
    check(billy::ai_counter_next_step() == started + (321 * two32 + 1) / 2,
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
    check(counter() == static_cast<uint32_t>(long_seconds * billy::kTimerHz * 2 / two48), "the AI sample counter tracks long runs modulo 32 bits");

    // The game's start (AIInit's __AI_SRC_INIT) as it is, on a computer that sees every step `late`
    // ticks after its time: the 32 and the 48 kHz step timed until they are the right time apart.
    const auto tries_when = [&](uint64_t late) {
        const auto us = [](double t) { return uint64_t(t * billy::kTimerHz / 1e6); };
        const auto step = [&](uint32_t rate) {
            ai_write(0x40 | rate), ai_write(0x41 | rate);
            const uint32_t from = counter();
            while (counter() == from) now = std::max(now, std::min(billy::ai_counter_next_step(), now + ms(1))) + late;
            return billy::ai_step_time(now);
        };
        for (unsigned tries = 1; tries <= 1000; ++tries) {
            ai_write(0x60);
            const uint64_t at32 = step(0), at48 = step(2), apart = at48 - at32;
            check(at48 >= at32 && at48 <= now, "the time told is never ahead of the clock, nor back");
            ai_write(0x42), ai_write(0x42);
            if (apart < us(28.524) || (apart >= us(34.524) && apart < us(39.024))) return tries;
        }
        return 0u;
    };
    check(tries_when(0) == 1 && tries_when(us_ticks(3)) == 1, "a step seen on time is timed right the first time");
    for (const uint64_t late : {us_ticks(12), us_ticks(150), ms(1), ms(16)}) {
        const unsigned tries = tries_when(late);
        check(tries > 1 && tries <= billy::kAiTries + 1, "however late the steps are seen, the start goes on");
    }
    check(billy::ai_step_time(now) == now, "and nobody else's time is touched");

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
    write(0x36, 0);
    deliver(c);

    // The DMA's rate changed in the middle of a buffer: what has played of it stays played, the rest
    // goes at the new rate (its end was worked out again from its start, all of it at the new rate).
    write(0x36, 0x8000 | 20);
    deliver(c);
    now += ms(2);  // 64 of its 160 frames played at 32 kHz
    ai_write(0x00);  // the DMA at 48 kHz
    check(next_deadline() == now + 96 * two48 / 2, "a new DMA rate plays the rest of the buffer at it");
    write(0x36, 0);
    ai_write(0x40);
    deliver(c);

    // The AI's interrupt: the running counter reaching the timing raises the flag, and with the
    // enable OS interrupt 8, once until the flag is acknowledged by writing 1 to it.
    const auto ai_read = [&](uint32_t offset) { return ranges[1].read(c, 0xCC006C00 + offset, 4); };
    const auto ai_timing = [&](uint32_t v) { ranges[1].write(c, 0xCC006C0C, v, 4); };
    ai_timing(480);
    ai_write(0x40 | 0x20 | 0x04 | 0x02 | 0x01);  // counted from 0 at 48 kHz, the interrupt enabled
    const uint64_t counted = now;
    check(next_deadline() == counted + 480 * two48 / 2, "the AI's interrupt is timed for the count it waits for (at 48043 Hz)");
    advance(c, ms(9));
    check(raised.empty() && !(ai_read(0) & 8), "nothing before the count");
    advance(c, ms(2));
    check(raised.size() == 1 && raised[0] == 8 && (ai_read(0) & 8), "the count reached raises the flag and interrupt 8");
    advance(c, ms(20));
    check(raised.size() == 1 && next_deadline() == UINT64_MAX, "once, until it is acknowledged");
    ai_write(0x40 | 0x08 | 0x04 | 0x02 | 0x01);  // acknowledged, still running
    const uint32_t acknowledged_at = ai_read(8);
    check(!(ai_read(0) & 8) && acknowledged_at == ms(31) * 2 / two48, "writing 1 to the flag clears it; the count runs on");
    ai_timing(acknowledged_at + 48);
    advance(c, ms(2));
    check(raised.size() == 2, "a later timing raises it again");
    ai_write(0x40 | 0x10 | 0x08 | 0x04 | 0x02 | 0x01);  // acknowledged, and "valid" set: the flag held as it is
    ai_timing(ai_read(8) + 48);
    advance(c, ms(2));
    check(raised.size() == 2 && !(ai_read(0) & 8), "with valid set the count doesn't touch the flag");
    ai_write(0x40 | 0x04 | 0x02 | 0x01);
    ai_timing(ai_read(8) + 48);
    now += ms(5);  // no look until well past it
    deliver(c);
    check(raised.size() == 3, "a look that comes late still sees the count passed");
    ai_write(0x40 | 0x08);  // stopped, acknowledged, the interrupt off
    ai_timing(0);
    check(next_deadline() == UINT64_MAX, "a stopped counter times no interrupt");

    // The ARAM DMA's registers keep the bits the hardware has: 32-byte blocks, 10-bit high halves.
    write(0x20, 0xFFFF), write(0x22, 0x1234), write(0x24, 0x8001), write(0x26, 0x00FF);
    const auto read16 = [&](uint32_t offset) { return ranges[0].read(c, 0xCC005000 + offset, 2); };
    check(read16(0x20) == 0x03FF && read16(0x22) == 0x1220 && read16(0x24) == 0x0001 && read16(0x26) == 0x00E0,
          "the ARAM DMA's addresses are in 32-byte blocks below 64 MB");
    write(0x28, 0xFFFF);
    check(read16(0x28) == 0x83FF, "the ARAM DMA's length is 26 bits, beside its direction");
    // The CPU can't write the DSP's mailbox to it (read-only on the console: it stopped the game),
    // and DSP control's top four bits are nothing.
    const uint32_t mail_high = read16(0x04);
    write(0x04, 0x1234), write(0x06, 0x5678);
    check(read16(0x04) == mail_high, "a store to the DSP's outgoing mailbox goes nowhere");
    write(0x0A, 0xF000 | 0x10);
    check((read16(0x0A) & 0xF000) == 0, "DSP control's top bits read as 0 after a write to them");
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
