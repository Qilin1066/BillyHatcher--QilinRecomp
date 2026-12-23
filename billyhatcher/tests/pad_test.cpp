// The controller replacements (pad.cpp) over synthetic guest memory: ports
// coming and going through the SDK's reset protocol, the status PADRead
// assembles from the host's GcPad, rumble, and the serial interface's type
// queries (a controller or nothing: no Game Boy Advance is ever fitted).
#include <cstdlib>
#include <cstring>

#include "boot.hpp"
#include "input.hpp"
#include "later.hpp"
#include "device_harness.hpp"
#include "builds.hpp"

namespace rt = qilin::rt;
using namespace harness;

namespace {
billy::GcPad pads[4] = {};
bool rumble[4] = {};
}
namespace billy {
GcPad gc_pad(int port) { return pads[port]; }
GcPad consume_gc_pad(int port) { return pads[port]; }
void gc_rumble(int port, bool on) { rumble[port] = on; }
}

int main() {
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    // PADRead watches BILLY_WATCH's words (later.cpp): a list with a trailing comma, or spaces around
    // an item, reads as one without (it stopped the game, '' isn't an address).
#if defined(_WIN32)
    _putenv("BILLY_WATCH=80100000:2, ,");
#else
    setenv("BILLY_WATCH", "80100000:2, ,", 1);
#endif
    rt::init({{}, {}});
    auto cpu = rt::new_cpu();
    constexpr uint32_t status = 0x80100000;
    const auto call = [&](const char* name, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0) {
        cpu.r[3] = a, cpu.r[4] = b, cpu.r[5] = c;
        for (const auto& r : billy::pad_replacements())
            if (std::strcmp(name, r.name) == 0) { r.fn(cpu); return cpu.r[3]; }
        std::fprintf(stderr, "unknown replacement: %s\n", name);
        ++failures;
        return 0xDEADBEEFu;
    };
    const auto err = [&](uint32_t port) { return static_cast<int8_t>(*rt::guest_ptr(status + port * 12 + 10)); };
    const auto read = [&] { std::memset(rt::guest_ptr(status), 0xAA, 48); return call("PADRead", status); };

    pads[0] = {true, 0xFFFF, -128, 127, -37, 90, 0x7B, 0xFF};
    call("SIInit");
    check(call("SIGetTypeAsync", 0, 0x80200000u) == 0x09000000u && callbacks.size() == 1 && callbacks[0].a1 == 0x09000000u,
          "SIInit asks every port's type: the controller in port 1 is known from the start");
    callbacks.clear();
    check(read() == 0 && err(0) == -1 && err(3) == -1, "before PADInit every port reads as no controller");
    call("PADSetSpec", 5);
    check(call("PADInit") == 1, "PADInit succeeds");
    check(read() == 0 && err(0) == -2 && err(1) == -2 && err(2) == -2 && err(3) == -2, "ports are not ready while they reset");
    check(rt::peek16(status) == 0 && *rt::guest_ptr(status + 2) == 0, "a port that isn't ready reads as zeros");
    advance(cpu, ms(1));
    check(read() == 0x80000000u && err(0) == 0 && err(1) == -2, "ports finish their resets one after the other");
    advance(cpu, ms(5));
    check(read() == 0x80000000u && err(0) == 0 && err(1) == -1 && err(2) == -1 && err(3) == -1,
          "the port with a controller is enabled and can rumble; the others are empty");
    check(rt::peek16(status) == 0x1F7F, "only a controller's own buttons are reported");
    check(static_cast<int8_t>(*rt::guest_ptr(status + 2)) == -128 && static_cast<int8_t>(*rt::guest_ptr(status + 3)) == 127 &&
          static_cast<int8_t>(*rt::guest_ptr(status + 4)) == -37 && static_cast<int8_t>(*rt::guest_ptr(status + 5)) == 90,
          "sticks pass through signed");
    // (Billy Hatcher never calls PADSetAnalogMode: the controller stays in the SDK's default, mode 3.)
    check(*rt::guest_ptr(status + 6) == 0x7B && *rt::guest_ptr(status + 7) == 0xFF && *rt::guest_ptr(status + 8) == 0 && *rt::guest_ptr(status + 9) == 0,
          "analogue mode 3: triggers at eight bits, no pressure on A and B");
    check(*rt::guest_ptr(status + 11) == 0xAA, "a status is twelve bytes with one of padding, left alone");

    call("PADControlMotor", 0, 1);
    check(rumble[0], "rumble starts on an enabled port");
    call("PADControlMotor", 0, 2);
    check(!rumble[0], "stop hard stops it");
    call("PADControlMotor", 1, 1);
    check(!rumble[1], "an empty port has no motor to start");
    call("PADControlMotor", 0, 0x101);
    check(rumble[0], "only a command's two low bits reach the controller, as the SDK sends them: 0x101 rumbles");
    call("PADControlMotor", 0, 0x100);
    check(!rumble[0], "and 0x100 stops");

    // A second controller is plugged in: found by the reset the game issues on "no controller".
    pads[1] = {true, 0x0100, 5, -5, 0, 0, 0, 0};
    check(read() == 0x80000000u && err(1) == -1, "a new controller isn't seen until its port is reset");
    check(call("PADReset", 0x40000000u) == 1 && (read(), err(1)) == -2 && err(0) == 0, "PADReset makes only that port not ready");
    advance(cpu, ms(1));
    check(read() == 0xC0000000u && err(1) == 0 && rt::peek16(status + 12) == 0x0100, "the new controller reads after its reset");

    // PADControlAllMotors: one command a port, from an array.
    constexpr uint32_t commands = 0x80100200;
    const auto all_motors = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        rt::poke32(commands, a), rt::poke32(commands + 4, b), rt::poke32(commands + 8, c), rt::poke32(commands + 12, d);
        call("PADControlAllMotors", commands);
    };
    all_motors(1, 1, 1, 0);
    check(rumble[0] && rumble[1] && !rumble[2], "PADControlAllMotors starts each enabled port's motor; an empty port has none");
    all_motors(0, 2, 1, 1);
    check(!rumble[0] && !rumble[1] && !rumble[2] && !rumble[3], "and stops them, softly or hard");

    // The first is pulled out while it rumbles.
    call("PADControlMotor", 0, 1);
    pads[0].connected = false;
    check(read() == 0x40000000u && err(0) == -1 && !rumble[0], "a controller that goes reads as none, and its rumble stops");
    pads[0].connected = true;
    check((read(), err(0)) == -1, "and stays disabled until reset");
    call("PADRecalibrate", 0x80000000u);
    advance(cpu, ms(1));
    check((read(), err(0)) == 0, "PADRecalibrate brings it back like a reset");

    // The serial interface's type queries (Billy Hatcher's GBA library asks them): a controller or nothing.
    check(call("SIProbe", 0) == 0x09000000u && call("SIProbe", 2) == 0x00000008u, "SIProbe: a standard controller, or no response");
    check(call("SIGetType", 1) == 0x09000000u && call("SIGetType", 3) == 0x00000008u,
          "SIGetType answers as SIProbe: an empty port asked within 75 ms of its reset says no response again");
    // SIGetTypeAsync as the game's SDK (8023C310 over SIGetType 8023C118): from the type cache at once, or after a type command.
    advance(cpu, ms(100));
    callbacks.clear();
    check(call("SIGetTypeAsync", 0, 0x80200000u) == 0x09000000u && callbacks.size() == 1 &&
              callbacks[0] == Callback{0x80200000u, 0, 0x09000000u, now},
          "SIGetTypeAsync on a polled controller: its known type, and the callback (port, type) at once");
    callbacks.clear();
    const uint64_t asked = now, answered = asked + 65 * billy::kTimerHz / 1000000;
    check(call("SIGetTypeAsync", 2, 0x80200040u) == 0x80u && call("SIGetTypeAsync", 2, 0x80200040u) == 0x80u &&
              call("SIGetTypeAsync", 2, 0x80200080u) == 0x80u && callbacks.empty(),
          "an unpolled port asked 75 ms after its last type command is BUSY: a new command goes out");
    advance(cpu, ms(1));
    check(callbacks.size() == 2 && callbacks[0] == Callback{0x80200040u, 2, 0x00000008u, answered} &&
              callbacks[1] == Callback{0x80200080u, 2, 0x00000008u, answered},
          "its callbacks hear the result 65 microseconds later, each once however often it was registered");
    callbacks.clear();
    check(call("SIGetTypeAsync", 2, 0x80200040u) == 0x00000008u && callbacks.empty() && (advance(cpu, ms(1)), callbacks.size()) == 1,
          "no response isn't cached: within 75 ms the old type comes back and the callback waits for another command");

    // A controller in a port PAD doesn't poll: cached for 50 ms after a command finds it.
    pads[3].connected = true;
    callbacks.clear();
    check(call("SIGetTypeAsync", 3, 0x802000C0u) == 0x80u && (advance(cpu, ms(1)), callbacks.size()) == 1 &&
              callbacks[0].a1 == 0x09000000u,
          "an unpolled controller is found by a type command");
    callbacks.clear();
    advance(cpu, ms(48));
    check(call("SIGetTypeAsync", 3, 0x802000C0u) == 0x09000000u && callbacks.size() == 1, "and answered from the cache within 50 ms");
    callbacks.clear();
    advance(cpu, ms(2));
    check(call("SIGetTypeAsync", 3, 0x802000C0u) == 0x09000000u && callbacks.empty() && (advance(cpu, ms(1)), callbacks.size()) == 1,
          "after 50 ms it is asked again: the old type within 75 ms, the callback when the command ends");
    pads[3].connected = false;
    callbacks.clear();
    check(call("SIGetTypeAsync", 1, 0) == 0x09000000u && (advance(cpu, ms(1)), callbacks.empty()), "without a callback it only answers");

    // SIGetType and SIProbe go through the same cache and commands as SIGetTypeAsync (SIProbe is the
    // SDK's SIDecodeType over SIGetType): an empty port not asked for a while is BUSY, then answered.
    advance(cpu, ms(100));
    callbacks.clear();
    check(call("SIProbe", 2) == 0x80u && call("SIGetType", 2) == 0x80u, "SIProbe on a port not asked for 75 ms: BUSY while its command goes out");
    check(call("SIGetTypeAsync", 2, 0x80200100u) == 0x80u && callbacks.empty(), "SIGetTypeAsync waits for that same command");
    now += ms(1);  // (the command's interrupt not delivered yet: the game asking in a loop)
    check(call("SIProbe", 2) == 0x00000008u && callbacks.empty(),
          "a command due is answered at the next question even before its interrupt: polling never hangs");
    advance(cpu, 0);
    check(callbacks.size() == 1 && callbacks[0].a0 == 2 && callbacks[0].a1 == 0x00000008u, "and the waiting callback hears it from the interrupt, once");
    callbacks.clear();
    advance(cpu, ms(1));
    check(callbacks.empty(), "a command's interrupt answers only its own callbacks");

    // A port reset with nothing in it: the cache says no response (not the controller pulled out before).
    pads[1].connected = false;
    check((read(), err(1)) == -1, "port 2's controller pulled out");
    call("PADReset", 0x40000000u);
    advance(cpu, ms(2));
    callbacks.clear();
    check(call("SIGetTypeAsync", 1, 0x80200140u) == 0x00000008u && callbacks.empty() && (advance(cpu, ms(1)), callbacks.size()) == 1 &&
              callbacks[0].a1 == 0x00000008u,
          "its reset found nothing: no response, the callback after a fresh command");

    // The triggers' origin: where each rests as its port resets (or recalibrates) is taken off what is read.
    pads[2] = {true, 0, 0, 0, 0, 0, 40, 10};
    call("PADRecalibrate", 0x20000000u);
    advance(cpu, ms(2));
    pads[2].r = 200;
    check((read(), err(2)) == 0 && *rt::guest_ptr(status + 24 + 6) == 0 && *rt::guest_ptr(status + 24 + 7) == 190,
          "a trigger resting a little in reads 0 at rest, and the rest of its travel from there");
    pads[2].l = 30;
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 0, "below its rest, still 0");
    pads[2] = {true, 0, 0, 0, 0, 0, 220, 0};
    call("PADReset", 0x20000000u);
    advance(cpu, ms(2));
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 180,
          "PADReset reads the controller's origin back: a trigger held as the game resets the port doesn't become its rest");
    call("PADRecalibrate", 0x20000000u);
    advance(cpu, ms(2));
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 220, "a trigger held in as its port recalibrates isn't taken for its rest");
    pads[2] = {false, 0, 0, 0, 0, 0, 20, 0};
    check((read(), err(2)) == -1, "pulled out");
    pads[2].connected = true;
    call("PADReset", 0x20000000u);
    advance(cpu, ms(2));
    check((read(), err(2)) == 0 && *rt::guest_ptr(status + 24 + 6) == 0, "a controller plugged in again takes its origin anew at its first reset");

    // X, Y and START held for three seconds: the controller's own recalibration.
    pads[2] = {true, 0x1C00, 0, 0, 0, 0, 35, 0};
    read();
    advance(cpu, ms(2900));
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 15, "X, Y and START held under three seconds: nothing yet");
    advance(cpu, ms(200));
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 0, "after three seconds the triggers' rest is taken anew");
    pads[2].buttons = 0, pads[2].l = 100;
    check((read(), *rt::guest_ptr(status + 24 + 6)) == 65, "and read from there");

    // The serial interface's transfers (SITransfer, the GBA library's): one in flight a channel, the
    // answer of what is in the port, the callback (channel, error bits, context) after the transfer's time.
    constexpr uint32_t out = 0x80100300u, in = 0x80100340u, cb = 0x80200200u;
    const auto transfer = [&](uint32_t port, uint8_t command, uint32_t out_bytes, uint32_t in_bytes, uint64_t delay) {
        rt::poke8(out, command);
        cpu.r[6] = in, cpu.r[7] = in_bytes, cpu.r[8] = cb, cpu.r[9] = uint32_t(delay >> 32), cpu.r[10] = uint32_t(delay);
        return call("SITransfer", port, out, out_bytes);
    };
    advance(cpu, ms(100));
    callbacks.clear();
    rt::poke32(0x800000D4u, 0x80190000u);  // (the current context, as the OS keeps it)
    check(call("SIBusy") == 0 && call("SIIsChanBusy", 2) == 0, "nothing in flight: the bus and the channels are free");
    const uint64_t sent = now;
    check(transfer(2, 0x14, 1, 5, 0) == 1 && call("SIIsChanBusy", 2) == 1 && call("SIBusy") == 1 && call("SIIsChanBusy", 1) == 0,
          "a GBA command to an empty port goes out: that channel and the bus are busy");
    check(transfer(2, 0x14, 1, 5, 0) == 0, "a second transfer on the channel is refused while the first is in flight");
    advance(cpu, ms(1));
    check(callbacks.size() == 1 && callbacks[0].fn == cb && callbacks[0].a0 == 2 && callbacks[0].a1 == 0x08 && callbacks[0].at > sent &&
              callbacks_r5.size() == 1 && callbacks_r5[0] == 0x80190000u,
          "no Game Boy Advance answers: the callback hears no response, with the context interrupted");
    check(call("SIIsChanBusy", 2) == 0 && call("SIBusy") == 0, "and the channel is free again");
    callbacks.clear();
    std::memset(rt::guest_ptr(in), 0xAA, 16);
    const uint64_t typed = now, took = billy::ticks_from_us(4 * 9 + 4 * 25);  // (a byte out, three back: 4 us a bit, a stop bit each way)
    check(transfer(0, 0x00, 1, 3, 0) == 1, "a type command to the controller in port 1");
    advance(cpu, ms(1));
    check(callbacks.size() == 1 && callbacks[0].a1 == 0 && *rt::guest_ptr(in) == 0x09 && *rt::guest_ptr(in + 1) == 0 &&
              *rt::guest_ptr(in + 2) == 0 && *rt::guest_ptr(in + 3) == 0xAA,
          "it answers its three bytes of type, the status clear");
    callbacks.clear();
    check(transfer(0, 0x00, 1, 3, ms(5)) == 1 && (advance(cpu, ms(4)), callbacks.empty()) && (advance(cpu, ms(2)), callbacks.size()) == 1 &&
              callbacks[0].at == typed + took + ms(5) + took,
          "a transfer's delay counts from the channel's last transfer's end");

    // Polling handlers (SIRegisterPollingHandler): four places, each called once a field while a port is polled.
    callbacks.clear();
    check(call("SIRegisterPollingHandler", 0x80200300u) == 1 && call("SIRegisterPollingHandler", 0x80200300u) == 1 &&
              call("SIRegisterPollingHandler", 0x80200304u) == 1 && call("SIRegisterPollingHandler", 0x80200308u) == 1 &&
              call("SIRegisterPollingHandler", 0x8020030Cu) == 1 && call("SIRegisterPollingHandler", 0x80200310u) == 0,
          "four handlers fit, once each; a fifth is refused");
    billy::si_field(cpu);
    check(callbacks.size() == 4 && callbacks[0] == Callback{0x80200300u, 20, 0x80190000u, now}, "each hears the field's data (SI's interrupt, the context)");
    check(call("SIUnregisterPollingHandler", 0x80200304u) == 1 && call("SIUnregisterPollingHandler", 0x80200304u) == 0,
          "one taken away, once");
    for (uint32_t h : {0x80200300u, 0x80200308u, 0x8020030Cu}) call("SIUnregisterPollingHandler", h);
    callbacks.clear();
    billy::si_field(cpu);
    check(callbacks.empty(), "with none left the interrupt is off");

    // SIDisablePolling: a polled controller gets no new data (PAD_ERR_TRANSFER) until its port is reset.
    const uint32_t poll = call("SIDisablePolling", 0x80000000u);
    check((poll & 0x80u) == 0 && (poll & 0x20u) != 0, "SIDisablePolling stops port 1's polling; port 3's goes on");
    check((read() & 0x80000000u) != 0 && err(0) == -3 && rt::peek16(status) == 0 && err(2) == 0,
          "port 1 reads the transfer error, zeros, and can still rumble");
    call("PADReset", 0x80000000u);
    advance(cpu, ms(2));
    check((read(), err(0)) == 0, "its reset polls it again");
    return failures ? 1 : 0;
}
