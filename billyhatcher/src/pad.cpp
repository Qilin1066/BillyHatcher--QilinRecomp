// The controller library's replacements (dolphin/pad, and the serial
// interface below it, dolphin/si): four controller ports, each a standard
// GameCube controller while the host has one for it (input.hpp: the player's
// pad or keyboard through the host's bindings), empty otherwise.
//
// Replaced at the library's API, so there is no serial hardware: the game
// (lifted) calls PADRead once a frame and does the rest itself,
// including the SDK's clamps (PADClamp, PADClampCircle: pure, lifted).
//
// A port follows the SDK's states. It starts disabled; PADInit, PADReset and
// PADRecalibrate reset the ports named, one after the other, and a port with
// a controller is enabled when its reset ends. Until then PADRead reports it
// as not ready; a disabled port reads as "no controller", which is what makes
// the game reset it again, so a controller plugged in later is found on the
// game's next try. One that goes away is disabled by the read that misses it.
// A reset also reads the triggers' rest position, their origin, which PADRead
// takes off what it reads, as the SDK does with a controller's.
//
// PADRead takes each port's pad with the presses since the last read
// (input.hpp's consume_gc_pad), so a quick tap between two reads isn't lost.
#include <vector>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

#include "build.hpp"
#include "boot.hpp"
#include "input.hpp"
#include "later.hpp"
#include "latency.hpp"
#include "os.hpp"
#if defined(QILIN_ANDROID)
#include "android_touch.hpp"
#endif

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

constexpr uint32_t kPorts = 4;
// PAD_ERR_* (pad.h).
constexpr int8_t kErrNone = 0, kErrNoController = -1, kErrNotReady = -2;
// What SIProbe says of a port (si.h): a standard controller, or no answer.
constexpr uint32_t kTypeController = 0x09000000u, kTypeNoResponse = 0x00000008u;
// The buttons a standard controller has: the D-pad, Z, R, L, A, B, X, Y, START.
constexpr uint16_t kButtons = 0x1F7F;
constexpr uint32_t kStatusSize = 12;  // PADStatus: buttons, four stick bytes, two triggers, analogue A and B, err

constexpr uint32_t bit(uint32_t port) { return 0x80000000u >> port; }  // PAD_CHANn_BIT

uint32_t g_enabled = 0, g_resetting = 0;
uint64_t g_reset_free = 0;  // when the reset in flight ends: the next one starts then
// The triggers' origin, as a reset (and PADRecalibrate) reads it from the controller: where each
// rests, which PADRead takes off what it reads (the SDK's ClampU8 against Origin), so a trigger
// that rests a little in, as worn ones do, reads 0 at rest rather than a slight pull for good. One
// held in further than a light touch as the port resets isn't taken for its rest (a controller
// would take it, and read short of full until recalibrated).
constexpr uint8_t kOriginMost = 64;
uint8_t g_origin[kPorts][2] = {};

// The SDK's type cache for SIGetType and SIGetTypeAsync (si.c's Type, TypeTime and TypeCallback).
constexpr uint32_t kTypeBusy = 0x80;  // SI_ERROR_BUSY: a type command is in flight
struct TypeCache {
    uint32_t type = kTypeNoResponse;  // what the last command found (SIInit's at boot)
    uint64_t time = 0;                // when it was last asked, or its command answered
    uint64_t due = 0;                 // the command in flight: when its answer comes
    uint32_t serial = 0;              // the last command sent
    uint32_t answered = kTypeNoResponse;  // what the last command answered found
    struct Waiting {
        uint32_t fn = 0, serial = 0;  // a callback, and the command it waits for
    } callbacks[4];
};
TypeCache g_types[kPorts];
// What a type command finds: the answer of a port's device (si.h's SI_GC_CONTROLLER), or
// SI_ERROR_NO_RESPONSE alone, as GetTypeCallback leaves the type with the transfer's error.
uint32_t device_type(uint32_t port) { return gc_pad(static_cast<int>(port)).connected ? kTypeController : kTypeNoResponse; }

// A reset asks the port what is there and, of a controller, its origin: two
// short transfers, about a millisecond together (an estimate, not measured).
uint64_t reset_ticks() { return ticks_from_us(1000); }

void disable(uint32_t port) {
    if (devices_log() && (g_enabled & bit(port))) rt::log("pad: port %u disabled", port);
    g_enabled &= ~bit(port);
    gc_rumble(static_cast<int>(port), false);
}

void reset(uint32_t mask) {
    mask &= 0xF0000000u & ~g_resetting;
    for (uint32_t port = 0; port < kPorts; ++port) {
        if (!(mask & bit(port))) continue;
        g_resetting |= bit(port);
        disable(port);
        const uint64_t now = time_base();
        g_reset_free = std::max(g_reset_free, now) + reset_ticks();
        run_after(g_reset_free - now, [port](Cpu&) {
            g_resetting &= ~bit(port);
            // The SDK's reset asks the type (SIGetTypeAsync) before it enables polling: its answer is
            // the cache's, a controller's or no response alike. (An empty port kept the type of a
            // controller pulled out since, for whoever asked next.)
            const uint32_t found = device_type(port);
            if (TypeCache& t = g_types[port]; t.type != kTypeBusy) t.type = found, t.time = time_base();
            if (found == kTypeController) {
                if (devices_log()) rt::log("pad: port %u has a controller", port);
                g_enabled |= bit(port);
                const GcPad rest = gc_pad(static_cast<int>(port));
                g_origin[port][0] = rest.l < kOriginMost ? rest.l : 0;
                g_origin[port][1] = rest.r < kOriginMost ? rest.r : 0;
            }
        });
    }
}

// The controller's last four bytes in analogue mode 3, the SDK's default: the game's AnalogMode
// (802C4994) holds 0x300 and nothing writes it, as Billy Hatcher links no PADSetAnalogMode, and
// its mode-3 arm (801E2BC0) keeps the C stick and both triggers at eight bits and the pressure of
// A and B, which a standard controller lacks, at 0.
void write_status(uint32_t s, uint32_t port, const GcPad& p) {
    const int8_t cx = p.c_x, cy = p.c_y;
    const uint8_t* origin = g_origin[port];
    const auto from_origin = [](uint8_t v, uint8_t o) { return v <= o ? uint8_t{0} : uint8_t(v - o); };
    const uint8_t l = from_origin(p.l, origin[0]), r = from_origin(p.r, origin[1]);
    rt::poke16(s, p.buttons & kButtons);
    rt::poke8(s + 2, static_cast<uint8_t>(p.stick_x));
    rt::poke8(s + 3, static_cast<uint8_t>(p.stick_y));
    rt::poke8(s + 4, static_cast<uint8_t>(cx));
    rt::poke8(s + 5, static_cast<uint8_t>(cy));
    rt::poke8(s + 6, l);
    rt::poke8(s + 7, r);
    rt::poke8(s + 8, 0);
    rt::poke8(s + 9, 0);
    rt::poke8(s + 10, static_cast<uint8_t>(kErrNone));
}
void write_error(uint32_t s, int8_t err) {
    std::memset(rt::guest_ptr(s), 0, kStatusSize);
    rt::poke8(s + 10, static_cast<uint8_t>(err));
}

uint32_t port_of(Cpu& c, const char* who) {
    if (c.r[3] >= kPorts) rt::fatal(&c, "%s: there is no controller port %u", who, c.r[3]);
    return c.r[3];
}

// ---- PAD
void PADInit(Cpu& c) {  // -> TRUE; the first call resets every port
    static bool done = false;
    if (!done) reset(0xF0000000u);
    done = true;
    c.r[3] = 1;
}
void PADReset(Cpu& c) {  // (mask) -> TRUE
    reset(c.r[3]);
    c.r[3] = 1;
}
void PADRecalibrate(Cpu& c) {  // (mask) -> TRUE: a reset that also takes the rest position anew (the triggers' origin, above)
    reset(c.r[3]);
    c.r[3] = 1;
}
void PADRead(Cpu& c) {  // (PADStatus[4]) -> the ports whose controllers can rumble
    watch_guest_values();
    const uint32_t status = c.r[3];
    uint32_t motor = 0;
    for (uint32_t port = 0; port < kPorts; ++port) {
        const uint32_t s = status + port * kStatusSize;
        if (g_resetting & bit(port)) {
            write_error(s, kErrNotReady);
        } else if (!(g_enabled & bit(port))) {
            write_error(s, kErrNoController);
        } else if (GcPad p = consume_gc_pad(static_cast<int>(port)); !p.connected) {
            disable(port);
            write_error(s, kErrNoController);
        } else {
#if defined(QILIN_ANDROID)
            if (port == 0) android_touch::apply(p);  // the touch controller
#endif
            if (port == 0) latency::pad_read(p);
            write_status(s, port, p);
            motor |= bit(port);
        }
    }
    c.r[3] = motor;
}
// The SDK sends the command's two low bits to the controller as they are (SISetCommand's
// 0x40 << 16 | mode | command & 3), whatever else a caller passes: the motor runs on 1 alone.
void PADControlMotor(Cpu& c) {  // (port, command): 0 stop, 1 rumble, 2 stop hard
    const uint32_t port = port_of(c, "PADControlMotor"), command = c.r[4] & 3;
    if (devices_log()) {
        static uint32_t last[kPorts] = {~0u, ~0u, ~0u, ~0u};
        if (last[port] != command) rt::log("pad: port %u motor %u%s", port, command, g_enabled & bit(port) ? "" : " (no controller)");
        last[port] = command;
    }
    if (g_enabled & bit(port)) gc_rumble(static_cast<int>(port), command == 1);
}
void PADControlAllMotors(Cpu& c) {  // (const u32 commands[4]), as four PADControlMotor calls
    const uint32_t commands = c.r[3];
    for (uint32_t port = 0; port < kPorts; ++port) {
        Cpu each = c;
        each.r[3] = port;
        each.r[4] = rt::peek32(commands + 4 * port);
        PADControlMotor(each);
    }
}
// (spec): how the SDK unpacks old controllers' reports. PADRead fills the status
// from the host's controllers in the final format whatever the spec, so it changes nothing.
void PADSetSpec(Cpu&) {}

// ---- SI
// The type commands (si.c's SIGetType, GetTypeCallback and SIGetTypeAsync), shared by every way
// the game asks: SIGetType, SIProbe (the SDK's SIDecodeType over SIGetType, which leaves the
// answers here as they are) and SIGetTypeAsync. A command is answered 65 microseconds after it
// goes out, by an interrupt; until then the port's type is BUSY. A command due whose interrupt
// hasn't come yet (the game asking in a loop between safe points) is answered at the next
// question, as the hardware's interrupt would have been by then: its callbacks still wait for
// the interrupt. Each command has a serial, and its interrupt calls the callbacks that wait for
// it (a question after the early answer may have sent the next command already).
void answer_type(uint32_t port) {
    TypeCache& t = g_types[port];
    if (t.type != kTypeBusy) return;
    t.type = t.answered = device_type(port);
    t.time = t.due;  // (GetTypeCallback's TypeTime: when the answer came)
}
void settle_type(uint32_t port) {
    if (const TypeCache& t = g_types[port]; t.type == kTypeBusy && time_base() >= t.due) answer_type(port);
}
void send_type_command(uint32_t port, uint64_t now) {
    TypeCache& t = g_types[port];
    t.due = now + ticks_from_us(65);  // SITransfer's delay as the SDK asks it
    const uint32_t serial = ++t.serial;
    run_after(t.due - now, [port, serial](Cpu& cc) {
        TypeCache& done = g_types[port];
        if (done.serial == serial) answer_type(port);  // (else answered early, and the next one sent)
        for (TypeCache::Waiting& w : done.callbacks)
            if (w.fn && w.serial == serial) guest_callback(cc, std::exchange(w.fn, 0), port, done.answered);
    });
}
// SIGetType (8023C118) on the cache: a polled port (one PAD enabled) whose type is known, or
// another port asked within 50 ms of a command that found a device, answers from the cache;
// otherwise a type command goes out (unless one is in flight), and the answer is BUSY, or the
// old type within 75 ms of the last question.
uint32_t get_type(uint32_t port) {
    settle_type(port);
    TypeCache& t = g_types[port];
    const bool polled = g_enabled & bit(port);
    const uint64_t now = time_base(), since = now - t.time;
    if (polled && t.type != kTypeNoResponse) {
        if (t.type != kTypeBusy) t.time = now;
        return t.type;
    }
    if (!polled && since <= ticks_from_us(50000) && t.type != kTypeNoResponse) return t.type;
    const uint32_t answer = !polled && since <= ticks_from_us(75000) ? t.type : kTypeBusy;
    const bool in_flight = t.type == kTypeBusy;
    t.type = kTypeBusy;
    t.time = now;
    if (!in_flight) send_type_command(port, now);  // (SITransfer refuses a second one for the port)
    return answer;
}
// The game's own questions (PAD's resets are native and never come here): its GBA library
// looking for a Game Boy Advance, said once a port. None is ever fitted.
void note_probe(uint32_t port, const char* who) {
    static bool said[kPorts] = {};
    if (std::exchange(said[port], true)) return;
    rt::log("si: %s(%u): the game asks what is in the port (its Game Boy Advance link looks for one): %s, no Game Boy Advance",
            who, port, device_type(port) == kTypeController ? "a controller" : "nothing");
}

// SIInit asks every port's type (si.c), so the cache starts with what is plugged in, as if
// those first commands were answered at once (65 microseconds, before anything can ask).
void SIInit(Cpu&) {
    const uint64_t now = time_base();
    for (uint32_t port = 0; port < kPorts; ++port)
        if (TypeCache& t = g_types[port]; t.type != kTypeBusy) t.type = device_type(port), t.time = now;
}
void SIGetType(Cpu& c) {  // (port) -> its type, or BUSY while a command finds it
    const uint32_t port = port_of(c, "SIGetType");
    note_probe(port, "SIGetType");
    c.r[3] = get_type(port);
}
void SIProbe(Cpu& c) {  // (port) -> SIDecodeType(SIGetType(port)): the same for a controller, nothing, or BUSY
    const uint32_t port = port_of(c, "SIProbe");
    note_probe(port, "SIProbe");
    c.r[3] = get_type(port);
}
// SIGetTypeAsync(port, callback(port, type)) (8023C310 over SIGetType): with a type known, the
// callback at once; while a command is in flight it waits for its result, once however often
// it is registered. Billy Hatcher's GBA library asks this way: it sees a controller or nothing
// and leaves the port alone.
void SIGetTypeAsync(Cpu& c) {
    const uint32_t port = port_of(c, "SIGetTypeAsync"), callback = c.r[4];
    note_probe(port, "SIGetTypeAsync");
    const uint32_t answer = get_type(port);
    TypeCache& t = g_types[port];
    const auto waiting = [&](uint32_t fn) {
        return std::find_if(std::begin(t.callbacks), std::end(t.callbacks), [fn](const TypeCache::Waiting& w) { return w.fn == fn; });
    };
    if (t.type != kTypeBusy) {
        if (callback) guest_callback(c, callback, port, t.type);
    } else if (callback && waiting(callback) == std::end(t.callbacks)) {
        TypeCache::Waiting* const free = waiting(0);
        if (free == std::end(t.callbacks)) rt::fatal(&c, "SIGetTypeAsync(%u): a fifth callback waits for the type", port);
        *free = {callback, t.serial};
    }
    c.r[3] = answer;
}
// How often the hardware samples the controllers, in milliseconds (0: once a
// field). The host's input is sampled when PADRead asks, so it changes nothing.
void SISetSamplingRate(Cpu&) {}
void SIRefreshSamplingRate(Cpu&) {}

const build::Native kReplacements[] = {
    {"PADReset", PADReset},
    {"PADRecalibrate", PADRecalibrate},
    {"PADInit", PADInit},
    {"PADRead", PADRead},
    {"PADControlAllMotors", PADControlAllMotors},
    {"PADControlMotor", PADControlMotor},
    {"PADSetSpec", PADSetSpec},
    {"SIInit", SIInit},
    {"SISetSamplingRate", SISetSamplingRate},
    {"SIRefreshSamplingRate", SIRefreshSamplingRate},
    {"SIGetType", SIGetType},
    {"SIGetTypeAsync", SIGetTypeAsync},
    {"SIProbe", SIProbe},
};

}  // namespace

std::span<const rt::Provided> pad_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

}  // namespace billy
