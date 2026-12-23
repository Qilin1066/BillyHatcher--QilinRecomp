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
//
// The serial interface's own calls that the game's code makes (its GBA library,
// and the SDK's PAD code around the natives) are natives too, over one model of
// the four channels: a transfer at a time a channel, one on the bus at a time,
// each answered by what is in the port (a standard controller, or nothing: no
// Game Boy Advance is ever fitted), its callback hearing the result as an
// interrupt after the transfer's time.
#include <vector>
#include <algorithm>
#include <array>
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
constexpr int8_t kErrNone = 0, kErrNoController = -1, kErrNotReady = -2, kErrTransfer = -3;
// What SIProbe says of a port (si.h): a standard controller, or no answer.
constexpr uint32_t kTypeController = 0x09000000u, kTypeNoResponse = 0x00000008u;
// The buttons a standard controller has: the D-pad, Z, R, L, A, B, X, Y, START.
constexpr uint16_t kButtons = 0x1F7F;
constexpr uint32_t kStatusSize = 12;  // PADStatus: buttons, four stick bytes, two triggers, analogue A and B, err

constexpr uint32_t bit(uint32_t port) { return 0x80000000u >> port; }  // PAD_CHANn_BIT
constexpr uint32_t kCurrentContext = 0x800000D4u;  // the OS's word in low memory: an interrupt's handler is given it

uint32_t g_enabled = 0, g_resetting = 0;
// The enabled ports whose polling SIDisablePolling stopped (PAD_CHANn_BIT): they read
// PAD_ERR_TRANSFER, no new data having come, until a reset enables polling again.
uint32_t g_poll_off = 0;
uint64_t g_reset_free = 0;  // when the reset in flight ends: the next one starts then
// The triggers' origin, as a reset (and PADRecalibrate) reads it from the controller: where each
// rests, which PADRead takes off what it reads (the SDK's ClampU8 against Origin), so a trigger
// that rests a little in, as worn ones do, reads 0 at rest rather than a slight pull for good. One
// held in further than a light touch as the port resets isn't taken for its rest (a controller
// would take it, and read short of full until recalibrated).
constexpr uint8_t kOriginMost = 64;
uint8_t g_origin[kPorts][2] = {};
// Whether the controller in the port has an origin yet. A controller takes its origin as it is plugged
// in (its first reset here) and keeps it: PADReset reads it back (the SDK's read-origin command, 0x41),
// PADRecalibrate takes it anew (0x42). (Every reset took it anew: a trigger resting a little in as the
// game reset a port for another reason became its rest.) Forgotten when the controller goes.
bool g_origin_known[kPorts] = {};
void take_origin(uint32_t port, const GcPad& rest) {
    g_origin[port][0] = rest.l < kOriginMost ? rest.l : 0;
    g_origin[port][1] = rest.r < kOriginMost ? rest.r : 0;
    g_origin_known[port] = true;
}
// A controller's own recalibration: X, Y and START held together for three seconds make it take
// where the sticks and triggers are as their rest (the console's manual's way to fix a controller
// that reads a pull at rest). When each port's three began to be held (0: they aren't; done: taken).
constexpr uint16_t kRecalibrateButtons = 0x0400 | 0x0800 | 0x1000;  // X, Y, START
constexpr uint64_t kRecalibrateDone = UINT64_MAX;
uint64_t g_recalibrate_since[kPorts] = {};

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

// The channels' transfers (SIBios.c's Packet, Si.chan and XferTime): the one in flight on a channel,
// queued or on the bus, from `start` to `end`; when the last one ended, which a transfer's delay counts
// from; and when the bus is free (it carries one at a time). Type commands go through it too.
struct Channel {
    uint64_t start = 0, end = 0;
    uint64_t done = 0;
};
Channel g_channels[kPorts];
uint64_t g_bus_free = 0;
bool channel_busy(uint32_t port, uint64_t now) { return now < g_channels[port].end; }
// Puts a transfer of `ticks` on the channel, from `fire` or as soon after as the channel and the bus
// are free; returns when it ends.
uint64_t book_transfer(uint32_t port, uint64_t now, uint64_t fire, uint64_t ticks) {
    Channel& ch = g_channels[port];
    ch.start = std::max({now, fire, ch.end, g_bus_free});
    ch.end = ch.done = g_bus_free = ch.start + ticks;
    return ch.end;
}

// A reset asks the port what is there and, of a controller, its origin: two
// short transfers, about a millisecond together (an estimate, not measured).
uint64_t reset_ticks() { return ticks_from_us(1000); }

void disable(uint32_t port) {
    if (devices_log() && (g_enabled & bit(port))) rt::log("pad: port %u disabled", port);
    g_enabled &= ~bit(port);
    gc_rumble(static_cast<int>(port), false);
}

// `recalibrate`: PADRecalibrate's, which takes the triggers' rest anew (above).
void reset(uint32_t mask, bool recalibrate) {
    mask &= 0xF0000000u & ~g_resetting;
    for (uint32_t port = 0; port < kPorts; ++port) {
        if (!(mask & bit(port))) continue;
        g_resetting |= bit(port);
        disable(port);
        const uint64_t now = time_base();
        g_reset_free = std::max(g_reset_free, now) + reset_ticks();
        run_after(g_reset_free - now, [port, recalibrate](Cpu&) {
            g_resetting &= ~bit(port);
            // The SDK's reset asks the type (SIGetTypeAsync) before it enables polling: its answer is
            // the cache's, a controller's or no response alike. (An empty port kept the type of a
            // controller pulled out since, for whoever asked next.)
            const uint32_t found = device_type(port);
            if (TypeCache& t = g_types[port]; t.type != kTypeBusy) t.type = found, t.time = time_base();
            if (found == kTypeController) {
                if (devices_log()) rt::log("pad: port %u has a controller", port);
                g_enabled |= bit(port);
                g_poll_off &= ~bit(port);  // (the reset's end enables its polling: SIEnablePolling)
                if (recalibrate || !g_origin_known[port]) take_origin(port, gc_pad(static_cast<int>(port)));
            } else {
                g_origin_known[port] = false;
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
// The SDK's PADInit also registers PAD's reset function (OnReset, 801E2E30), which recalibrates
// every port before a reset with the PAD code's own state and transfers. That code is lifted, over
// state the natives here don't keep (its resetting bits and channel, 802C5EE8 and 802C498C), so it
// isn't registered: it would start the lifted reset chain against ports these natives own. What it
// does for the player, stopping every motor, OSResetSystem does (os.cpp), and the program started
// next begins with every port reset by its own PADInit.
void PADInit(Cpu& c) {  // -> TRUE; the first call resets every port
    static bool done = false;
    if (!done) reset(0xF0000000u, false);
    done = true;
    c.r[3] = 1;
}
void PADReset(Cpu& c) {  // (mask) -> TRUE
    reset(c.r[3], false);
    c.r[3] = 1;
}
void PADRecalibrate(Cpu& c) {  // (mask) -> TRUE: a reset that also takes the rest position anew (the triggers' origin, above)
    reset(c.r[3], true);
    c.r[3] = 1;
}
// X, Y and START held for three seconds (of the game's clock, as PADRead sees them).
void watch_recalibrate(uint32_t port, const GcPad& p) {
    uint64_t& since = g_recalibrate_since[port];
    if ((p.buttons & kRecalibrateButtons) != kRecalibrateButtons) {
        since = 0;
        return;
    }
    const uint64_t now = time_base();
    if (since == 0) since = now;
    if (since == kRecalibrateDone || now - since < 3 * kTimerHz) return;
    since = kRecalibrateDone;  // (once, until they are let go)
    take_origin(port, p);
    rt::log("pad: port %u recalibrated (X, Y and START held for three seconds)", port);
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
        } else if (g_poll_off & bit(port)) {
            // Its polling stopped: no new data (SIGetResponse fails), the SDK's transfer error. It
            // can still rumble.
            write_error(s, kErrTransfer);
            motor |= bit(port);
        } else if (GcPad p = consume_gc_pad(static_cast<int>(port)); !p.connected) {
            disable(port);
            g_origin_known[port] = false;
            g_recalibrate_since[port] = 0;
            write_error(s, kErrNoController);
        } else {
            watch_recalibrate(port, p);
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
    // SITransfer's delay as the SDK asks it, after a transfer the channel has in flight (a GBA
    // library's): the channel is busy meanwhile, as for any transfer. (The SDK's SITransfer would
    // refuse the command and the next question 75 ms on send it again; here it waits its turn.)
    Channel& ch = g_channels[port];
    ch.start = std::max(now, ch.end);
    t.due = ch.end = ch.done = ch.start + ticks_from_us(65);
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
    const bool polled = g_enabled & ~g_poll_off & bit(port);  // (SIDisablePolling's ports ask their device again)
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
// ---- the channels' transfers
// SIBusy() -> TRUE while a transfer is on the bus (Si.chan set).
void SIBusy(Cpu& c) {
    const uint64_t now = time_base();
    bool busy = false;
    for (const Channel& ch : g_channels) busy = busy || (ch.start <= now && now < ch.end);
    c.r[3] = busy;
}
// SIIsChanBusy(chan) -> TRUE while the channel has a transfer queued or under way. (Ended once its
// time is up, its interrupt taken or not: a loop asking with interrupts off ends.)
void SIIsChanBusy(Cpu& c) { c.r[3] = channel_busy(port_of(c, "SIIsChanBusy"), time_base()); }

// The SI status's error bits for a channel (si.h's SI_ERROR_*): what a transfer's callback hears.
constexpr uint32_t kSiNoResponse = 0x08;
// What a channel's device answers a command with (empty: nothing answers). A standard controller
// answers the type and reset commands (0x00, 0xFF) with its three bytes of type, and the origin
// commands (0x41, 0x42) with its rest, ten bytes as PADStatus's first ten: no buttons but the bit
// the controller always sets, sticks centred, the triggers' origin. Asked for another length, or any
// other command (its status poll, which the natives here answer from the host's controller), it
// is said once and takes it as no answer. An empty port answers nothing, and no Game Boy Advance is
// ever fitted.
std::vector<uint8_t> device_answer(uint32_t port, uint32_t output, uint32_t out_bytes, uint32_t in_bytes) {
    if (device_type(port) != kTypeController || out_bytes == 0) return {};
    const uint8_t command = *rt::guest_ptr(output);
    std::vector<uint8_t> reply;
    if (command == 0x00 || command == 0xFF) reply = {static_cast<uint8_t>(kTypeController >> 24), 0x00, 0x00};
    if (command == 0x41 || command == 0x42)
        reply = {0x00, 0x80, 0x80, 0x80, 0x80, 0x80, g_origin[port][0], g_origin[port][1], 0x00, 0x00};
    if (!reply.empty() && reply.size() == in_bytes) return reply;
    static bool said[kPorts] = {};
    if (!std::exchange(said[port], true))
        rt::log("si: SITransfer of command %02X to port %u's controller, %u bytes back: not modelled, taken as no answer", command,
                port, in_bytes);
    return {};
}
// A transfer's time: the bits each way at the controllers' 4 microseconds a bit, a stop bit after
// each direction, and about 100 microseconds before a channel nothing answers on is given up on
// (an estimate, not measured).
uint64_t transfer_ticks(uint32_t out_bytes, uint32_t in_bytes, bool answered) {
    return ticks_from_us(4 * (8 * uint64_t{out_bytes} + 1) + (answered ? 4 * (8 * uint64_t{in_bytes} + 1) : 100));
}
// A buffer of a transfer's in guest memory (MEM1, either view), as its cached address.
uint32_t si_buffer(Cpu& c, uint32_t address, uint32_t bytes, const char* what) {
    if (bytes == 0) return address;
    const uint32_t view = address >> 28, physical = address & 0x0FFFFFFFu;
    if ((view != 0x8 && view != 0xC) || uint64_t{physical} + bytes > 0x01800000u)
        rt::fatal(&c, "SITransfer: its %s (%u bytes at %08X) isn't in main memory", what, bytes, address);
    return 0x80000000u | physical;
}
// SITransfer(chan, output, outputBytes, input, inputBytes, callback(chan, status, context), delay
// (64 bits: r9, r10)) -> TRUE, or FALSE while the channel has one in flight (SIBios.c). It starts
// `delay` after the channel's last transfer ended (at once for 0), when the bus is free; at its end the
// answer is in `input` and the callback hears the channel's error bits, 0 or no response. Billy
// Hatcher's GBA library (8023FD2C) sends its commands this way once it has found a Game Boy
// Advance, which it never does.
void SITransfer(Cpu& c) {
    const uint32_t port = port_of(c, "SITransfer"), out_bytes = c.r[5], in_bytes = c.r[7], callback = c.r[8];
    const uint64_t delay = uint64_t{c.r[9]} << 32 | c.r[10];
    if (out_bytes > 128 || in_bytes > 128)  // (the interface's buffer: the SDK asserts it)
        rt::fatal(&c, "SITransfer(%u): %u bytes out and %u back, past the serial interface's 128-byte buffer", port, out_bytes, in_bytes);
    const uint32_t output = si_buffer(c, c.r[4], out_bytes, "output"), input = si_buffer(c, c.r[6], in_bytes, "input");
    const uint64_t now = time_base();
    if (channel_busy(port, now)) {
        c.r[3] = 0;
        return;
    }
    std::vector<uint8_t> reply = device_answer(port, output, out_bytes, in_bytes);
    const uint64_t fire = delay == 0 ? now : g_channels[port].done + delay;
    const uint64_t end = book_transfer(port, now, fire, transfer_ticks(out_bytes, in_bytes, !reply.empty()));
    if (devices_log())
        rt::log("si: port %u transfer of %u bytes (command %02X), %u back: %s", port, out_bytes, out_bytes ? *rt::guest_ptr(output) : 0, in_bytes,
                reply.empty() ? "no response" : "answered");
    run_after(end - now, [port, input, callback, reply = std::move(reply)](Cpu& cc) {
        if (!reply.empty()) std::memcpy(rt::guest_ptr(input), reply.data(), reply.size());
        if (callback) guest_callback(cc, callback, port, reply.empty() ? kSiNoResponse : 0, rt::peek32(kCurrentContext));
    });
    c.r[3] = 1;
}

// ---- polling: the hardware's sampling of the controllers PAD enabled, and the handlers that hear
// each field's data (SIRegisterPollingHandler: PADSetSamplingCallback's). The natives' polling is
// PADRead's look at the host's controllers; the bits here are the interface's.
uint32_t g_polling_handlers[4] = {};  // (SIBios.c's RDSTHandler)
bool g_polling_interrupt = false;     // the interface's interrupt for polled data (RDSTINTMSK)
uint32_t polled() { return g_enabled & ~g_poll_off & ~g_resetting; }
// SIEnablePollingInterrupt(enable) -> whether it was on (static: the two below).
void SIEnablePollingInterrupt(Cpu& c) { c.r[3] = std::exchange(g_polling_interrupt, c.r[3] != 0); }
// (handler) -> TRUE once it is registered (or was), FALSE with all four places taken; the first
// turns the interrupt on.
void SIRegisterPollingHandler(Cpu& c) {
    const uint32_t handler = c.r[3];
    c.r[3] = 1;
    if (std::ranges::find(g_polling_handlers, handler) != std::end(g_polling_handlers)) return;
    uint32_t* const slot = std::ranges::find(g_polling_handlers, 0u);
    if (slot == std::end(g_polling_handlers)) {
        c.r[3] = 0;
        return;
    }
    *slot = handler;
    g_polling_interrupt = true;
}
// (handler) -> TRUE if it was registered; the last one gone turns the interrupt off.
void SIUnregisterPollingHandler(Cpu& c) {
    uint32_t* const at = c.r[3] ? std::ranges::find(g_polling_handlers, c.r[3]) : std::end(g_polling_handlers);
    c.r[3] = at != std::end(g_polling_handlers);
    if (!c.r[3]) return;
    *at = 0;
    if (std::ranges::all_of(g_polling_handlers, [](uint32_t h) { return h == 0; })) g_polling_interrupt = false;
}
// The polling register's enable bits as Si.poll keeps them (0x80 >> channel; its lines, which
// SISetXY sets, aren't modelled).
uint32_t si_poll() { return polled() >> 24 & 0xF0u; }
// SIDisablePolling(PAD_CHANn_BITs) -> Si.poll after: those channels are polled no more (PAD's
// resets and its reset function call it), until PAD enables them again as a reset ends.
void SIDisablePolling(Cpu& c) {
    const uint32_t mask = c.r[3];
    if (mask & 0x0FFFFFFFu) rt::fatal(&c, "SIDisablePolling(%08X): only the four channels' bits can be given (the SDK's assertion)", mask);
    g_poll_off |= mask & g_enabled;
    c.r[3] = si_poll();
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
    {"SIBusy", SIBusy},
    {"SIIsChanBusy", SIIsChanBusy},
    {"SIEnablePollingInterrupt", SIEnablePollingInterrupt},
    {"SIRegisterPollingHandler", SIRegisterPollingHandler},
    {"SIUnregisterPollingHandler", SIUnregisterPollingHandler},
    {"SIDisablePolling", SIDisablePolling},
    {"SITransfer", SITransfer},
    {"SISetSamplingRate", SISetSamplingRate},
    {"SIRefreshSamplingRate", SIRefreshSamplingRate},
    {"SIGetType", SIGetType},
    {"SIGetTypeAsync", SIGetTypeAsync},
    {"SIProbe", SIProbe},
};

}  // namespace

// Once a field, the polled controllers' data in: each polling handler as the interface's interrupt
// calls it, (OS interrupt 20, the context interrupted), while one is registered and a port polled.
void si_field(Cpu& c) {
    if (!g_polling_interrupt || !polled()) return;
    const auto handlers = std::to_array(g_polling_handlers);  // (one may unregister itself)
    for (const uint32_t handler : handlers)
        if (handler) guest_callback(c, handler, 20, rt::peek32(kCurrentContext));
}

std::span<const rt::Provided> pad_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

}  // namespace billy
