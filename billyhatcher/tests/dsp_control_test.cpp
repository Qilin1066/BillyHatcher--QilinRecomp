// billyhatcher_dsp_control_test: the DSP's boot and control (dsp.cpp) as the console's OS and DSP library drive
// them: the control register, the mailboxes, the ROM's loader, and the ROM's two entries a microcode
// jumps to. The microcodes here are two C++ functions of this test's, in place of the lifted
// table (dsp_no_ucode.cpp is not linked). No game data, no host device.
//
// With an argument it does one thing that must stop with a message, and exits with 1 if it did not
// stop by itself: name (not a parameter's name), parameter (an unknown one), place (instruction memory other
// than 0), data (data memory to load), program (a microcode there is no program for), rom (a jump to an
// unknown place in the ROM).
// billyhatcher.cmake makes each a test of its own, passed by the text beside it below.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "audio.hpp"
#include "device_harness.hpp"
#include "dsp_core.hpp"
#include "hw.hpp"
#include "os.hpp"
#include "priority.hpp"

namespace {

using qilin::dsp::Core;

constexpr uint16_t kReset = 1, kAssert = 2, kHalt = 4, kInitCode = 0x400, kInit = 0x800, kAramFlag = 0x20;
constexpr uint32_t kFirstImage = 0x00100000, kSecondImage = 0x00100100, kTaskData = 0x00100200;
constexpr unsigned kFirstBytes = 64, kSecondBytes = 32;

std::vector<billy::MmioRange> ranges;
std::atomic<int> interrupts_taken{0};
bool second_ran = false, second_saw_all = false;
uint16_t jump_to = 0x8000;  // where the first microcode goes on the CPU's CDD10002

// The images: what the hash is taken from. Their words are never run.
uint8_t image_byte(bool second, unsigned i) { return static_cast<uint8_t>(second ? 0xA0 + i : 3 * i + 1); }
uint32_t image_hash(bool second) {
    std::vector<uint8_t> image(second ? kSecondBytes : kFirstBytes);
    for (unsigned i = 0; i < image.size(); ++i) image[i] = image_byte(second, i);
    return qilin::dsp::ector_hash(image.data(), image.size());
}

// Says it has started, then waits for a mail: CDD10001 switches to the second microcode, CDD10002
// leaves for the ROM. Its interrupt handler (000E) counts.
void first_microcode(Core& c) {
    if (c.pc == 0x000E) {
        ++interrupts_taken;
        c.r.sr = c.pop(1);
        c.pc = c.pop(0);
    }
    if (c.pc == 0x0010) {
        c.dram[0x0050] = 0x5A5A;  // stays over a switch of tasks
        c.dsp_mail = 0xDCD10000u;
        c.pc = 0x0020;
    }
    if (!(c.cpu_mail & 0x80000000u)) return;
    const uint32_t mail = c.cpu_mail.fetch_and(0x7FFFFFFFu);
    if (mail == 0xCDD10002u) c.pc = jump_to;
    if (mail == 0xCDD10001u) {
        c.r.ix0 = kSecondImage >> 16, c.r.ix1 = kSecondImage & 0xFFFF, c.r.ix3 = kSecondBytes, c.r.ix2 = 0;
        c.r.ar0 = 0x0030;
        c.r.axh0 = kTaskData >> 16, c.r.axl0 = kTaskData & 0xFFFF, c.r.axl1 = 6, c.r.axh1 = 0x0FFD;  // the last three words
        c.pc = 0x80B5;
    }
}
void second_microcode(Core& c) {
    if (c.pc != 0x0030) return;
    second_ran = true;
    second_saw_all = c.dram[0x0FFC] == 0 && c.dram[0x0FFD] == 0x1122 && c.dram[0x0FFE] == 0x3344 && c.dram[0x0FFF] == 0x5566 &&
                     c.dram[0x0050] == 0x5A5A && c.iram[0] == 0xA0A1 && c.iram[15] == 0xBEBF && c.iram[16] == 0;
    c.dsp_mail = 0xDCD10001u;
    c.pc = 0x0031;
}
const qilin::dsp::Program programs[] = {{image_hash(false), kFirstBytes, first_microcode, "first"},
                                        {image_hash(true), kSecondBytes, second_microcode, "second"}};

}  // namespace

namespace qilin::dsp {
const Program* const g_programs = programs;
const size_t g_program_count = 2;
}  // namespace qilin::dsp

namespace billy {
void map_mmio(const MmioRange& range) { ranges.push_back(range); }
uint32_t interrupt_mask() { return 0; }
void wake_idle() {}
bool set_this_thread_priority(Priority) { return true; }
void raise_interrupt(uint32_t) {}
bool call_interrupt_handler(qilin::rt::Cpu&, uint32_t) { return false; }
}  // namespace billy

int main(int argc, char** argv) {
    using namespace harness;
    namespace rt = qilin::rt;
    rt::init({{}, {}});
    auto c = rt::new_cpu();
    billy::init_audio();
    const auto write = [&](uint32_t offset, uint32_t v) { ranges[0].write(c, 0xCC005000 + offset, v, 2); };
    const auto read = [&](uint32_t offset) { return ranges[0].read(c, 0xCC005000 + offset, 2); };
    const auto control = [&](uint32_t v) { write(0x0A, v); };
    const auto mail_waits = [&] { return (read(0x04) & 0x8000) != 0; };
    const auto take_mail = [&] {
        const uint32_t high = read(0x04);
        return (high << 16) | read(0x06);
    };
    const auto send = [&](uint32_t mail) { write(0x00, mail >> 16), write(0x02, mail & 0xFFFF); };
    const auto pair = [&](uint32_t name, uint32_t value) { send(name), send(value); };
    const auto tell_image = [&](uint32_t bytes) {
        pair(0x80F3A001, kFirstImage), pair(0x80F3C002, 0), pair(0x80F3A002, bytes), pair(0x80F3B002, 0);
    };
    for (unsigned i = 0; i < kFirstBytes; i += 2)
        rt::poke16(0x80000000 + kFirstImage + i, static_cast<uint16_t>((image_byte(false, i) << 8) | image_byte(false, i + 1)));
    for (unsigned i = 0; i < kSecondBytes; i += 2)
        rt::poke16(0x80000000 + kSecondImage + i, static_cast<uint16_t>((image_byte(true, i) << 8) | image_byte(true, i + 1)));
    rt::poke16(0x80000000 + kTaskData, 0x1122), rt::poke16(0x80000000 + kTaskData + 2, 0x3344), rt::poke16(0x80000000 + kTaskData + 4, 0x5566);

    if (argc > 1) {
        const std::string what = argv[1];
        control(kInit);
        if (what == "name") send(0x12345678);  // "12345678"
        if (what == "parameter") pair(0x80F3D002, 5);  // "80F3D002"
        if (what == "place") pair(0x80F3C002, 0x0123);  // "00000123"
        if (what == "data") pair(0x80F3B002, 0x0456);  // "00000456"
        if (what == "program") tell_image(kFirstBytes - 2), pair(0x80F3D001, 0x0010);  // "62 bytes at 00100000"
        if (what == "rom") {
            jump_to = 0x8123;
            tell_image(kFirstBytes), pair(0x80F3D001, 0x0010);
            send(0xCDD10002);  // "8123"
        }
        std::printf("FAIL %s did not stop\n", what.c_str());
        return 1;
    }

    // The OS's start, as libogc's system.c has it.
    control(0x8AC), control(0x8AC | kReset);
    check(read(0x0A) == (kInit | kHalt), "a reset is over at once; the DSP stays halted");
    write(0x00, 0);
    check(!mail_waits(), "a halted DSP has sent no mail");
    for (int i = 0; i < 2; ++i) {
        write(0x20, kFirstImage >> 16), write(0x22, kFirstImage & 0xFFFF), write(0x24, 0), write(0x26, 0), write(0x28, 0), write(0x2A, 32);
        advance(c, ms(1));
        check((read(0x0A) & kAramFlag) != 0, "the copy into ARAM raises its flag");
        control(read(0x0A) | kAramFlag);
        check(!(read(0x0A) & kAramFlag), "which writing 1 clears");
    }
    control(read(0x0A) & ~uint32_t{kInit});
    check((read(0x0A) & (kInitCode | kInit)) == kInitCode, "init falling sets the init code bit");
    advance(c, ms(1));
    check(!(read(0x0A) & kInitCode), "which clears by itself");
    check(!mail_waits(), "the test program is still halted");
    control(read(0x0A) & ~uint32_t{kHalt});
    check(mail_waits() && take_mail() == 0x80544348, "let go, it has sent its mail by the next read");
    check(!mail_waits(), "a mail taken waits no more");
    control(read(0x0A) | kHalt), control(0x8AC), control(0x8AC | kReset);
    check(!(read(0x0A) & kReset), "the reset at the end of the start is over at once");

    // The OS's stop.
    control(kInit | kHalt), write(0x36, 0);
    advance(c, ms(1));
    check(!(read(0x0A) & (kInitCode | 0x200)), "nothing for the stop to wait for");
    control(0x8AC), write(0x00, 0);
    check(!mail_waits(), "no mail at the stop");
    control(0x8AC | kReset);
    check(!(read(0x0A) & kReset), "the reset at the stop is over at once");

    // The init code bit written by the CPU clears as well.
    control(kInit | kHalt | kInitCode);
    check((read(0x0A) & kInitCode) != 0, "the init code bit reads as written at first");
    advance(c, ms(1));
    check(!(read(0x0A) & kInitCode), "and then clears");

    // The loader's greeting.
    check(!mail_waits(), "the loader is halted: no greeting");
    control(kInit);
    check(mail_waits() && take_mail() == 0x8071FEED, "the loader greets when it is let go");
    check(!mail_waits(), "its greeting is taken");
    control(kInit);
    check(!mail_waits(), "it greets once");
    control(kInit | kReset);
    check(mail_waits(), "a reset with the DSP running greets again");
    control(kInit | kHalt | kReset);
    check(!mail_waits(), "a reset takes a waiting greeting away, and halted there is no other");
    control(kInit | kAssert);
    check(!(read(0x0A) & kAssert), "with no microcode to interrupt, the interrupt bit reads 0");
    check(take_mail() == 0x8071FEED, "the greeting after that reset");

    // The loader's mails.
    tell_image(kFirstBytes);
    check(!mail_waits() && !(read(0x00) & 0x8000), "the loader takes its parameters and answers nothing");
    send(0x80F3A001);
    control(kInit | kReset);
    check(take_mail() == 0x8071FEED, "reset between a parameter's name and its value");
    tell_image(kFirstBytes);  // (a half left over would take the first name for its value)
    check(!mail_waits(), "the reset forgot the half");

    // Booted halted, the microcode has not run; an interrupt sent to it then waits.
    control(kInit | kHalt);
    pair(0x80F3D001, 0x0010);
    check(!mail_waits() && billy::audio_stats().ucode_crc == image_hash(false), "a microcode booted while halted waits");
    control(kInit | kHalt | kAssert);
    check((read(0x0A) & (kHalt | kAssert)) == (kHalt | kAssert) && interrupts_taken == 0, "the interrupt bit reads 1 until it is taken");
    control(kInit);
    check(take_mail() == 0xDCD10000, "let go, the microcode says it has started");
    check(!(read(0x0A) & kAssert) && interrupts_taken == 1, "and has taken the interrupt");
    control(kInit | kAssert);
    (void)mail_waits();  // (which lets a DSP on a thread of its own get on)
    check(!(read(0x0A) & kAssert) && interrupts_taken == 2, "running, it takes one at once");

    // Back to the ROM: its greeting at once. Then a boot with the DSP running.
    send(0xCDD10002);
    check(take_mail() == 0x8071FEED, "a jump to the ROM's start greets at once");
    tell_image(kFirstBytes), pair(0x80F3D001, 0x0010);
    check(take_mail() == 0xDCD10000, "a microcode booted with the DSP running has started");

    // A switch of tasks through the ROM.
    send(0xCDD10001);
    check(take_mail() == 0xDCD10001 && second_ran, "the second microcode runs from its start");
    check(second_saw_all, "with its data loaded, the rest of data memory kept, and its image in instruction memory");
    check(billy::audio_stats().ucode_crc == image_hash(true), "the hash is the second's");

    if (failures) {
        std::printf("%d checks failed\n", failures);
        return 1;
    }
    std::printf("the DSP's boot and control: all passed\n");
    return 0;
}
