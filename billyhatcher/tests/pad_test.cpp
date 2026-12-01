// The controller replacements (pad.cpp) over synthetic guest memory: ports
// coming and going through the SDK's reset protocol, the status PADRead
// assembles from the host's GcPad, rumble, and the serial interface's type
// queries (a controller or nothing: no Game Boy Advance is ever fitted).
#include <cstring>

#include "boot.hpp"
#include "input.hpp"
#include "device_harness.hpp"

namespace rt = qilin::rt;
using namespace harness;

namespace {
billy::GcPad pads[4] = {};
bool rumble[4] = {};
}
namespace billy {
GcPad gc_pad(int port) { return pads[port]; }
void gc_rumble(int port, bool on) { rumble[port] = on; }
void pilot_frame() {}  // (pilot.hpp: no pilot here)
bool pilot_pad(GcPad&) { return false; }
void pilot_status(uint32_t) {}
}

int main() {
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
    // (Billy Hatcher never calls PADSetAnalogMode: the controller stays in mode 0.)
    check(*rt::guest_ptr(status + 6) == 0x70 && *rt::guest_ptr(status + 7) == 0xF0 && *rt::guest_ptr(status + 8) == 0 && *rt::guest_ptr(status + 9) == 0,
          "analogue mode 0: triggers at four bits, no pressure on A and B");
    check(*rt::guest_ptr(status + 11) == 0xAA, "a status is twelve bytes with one of padding, left alone");

    call("PADControlMotor", 0, 1);
    check(rumble[0], "rumble starts on an enabled port");
    call("PADControlMotor", 0, 2);
    check(!rumble[0], "stop hard stops it");
    call("PADControlMotor", 1, 1);
    check(!rumble[1], "an empty port has no motor to start");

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
    check(call("SIGetType", 1) == 0x09000000u && call("SIGetType", 3) == 0x00000008u, "SIGetType answers as SIProbe");
    callbacks.clear();
    check(call("SIGetTypeAsync", 0, 0x80200000u) == 0x09000000u && call("SIGetTypeAsync", 2, 0x80200040u) == 0x00000008u &&
              callbacks.empty(),
          "SIGetTypeAsync answers at once");
    const uint64_t asked = now;
    advance(cpu, ms(1));
    check(callbacks.size() == 2 && callbacks[0] == Callback{0x80200000u, 0, 0x09000000u, asked + billy::kTimerHz / 15625} &&
              callbacks[1] == Callback{0x80200040u, 2, 0x00000008u, asked + billy::kTimerHz / 15625},
          "and tells its callback (port, type) 64 microseconds later, in the order asked");
    check(call("SIGetTypeAsync", 1, 0) == 0x09000000u && (advance(cpu, ms(1)), callbacks.size()) == 2, "without a callback it only answers");
    return failures ? 1 : 0;
}
