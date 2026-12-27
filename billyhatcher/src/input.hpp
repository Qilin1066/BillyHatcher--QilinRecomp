#pragma once
#include <cstdint>
namespace billy {
struct GcPad { bool connected; uint16_t buttons; int8_t stick_x, stick_y, c_x, c_y; uint8_t l, r; };  // buttons: the SDK's PAD_BUTTON_* bits (LEFT 0x0001, RIGHT 0x0002, DOWN 0x0004, UP 0x0008, Z 0x0010, R 0x0020, L 0x0040, A 0x0100, B 0x0200, X 0x0400, Y 0x0800, START 0x1000); sticks -128..127 before the SDK's clamp; l, r 0..255
GcPad gc_pad(int port);            // a consistent snapshot
GcPad consume_gc_pad(int port);    // PADRead: the snapshot with the presses since the last read added (input.cpp)
void gc_rumble(int port, bool on); // PADControlMotor
}

// The four controller ports between the window's thread and the guest
// (input.cpp). The main thread writes each port's pad after every poll, made
// from the player's bindings (input_map.hpp) or a script (BILLY_INPUT); the
// guest's PADRead reads it, and PADControlMotor says whether a port's
// controller should rumble. Ports are 0 to 3; any other reads as an empty
// port. While the settings menu is open every port reads as its controller
// at rest (still connected).
//
// The main thread looks at the input more often than the game reads it (a
// fast display, and the look again just before the retrace), so a quick tap
// can be pressed and let go between two PADReads: each press seen is kept
// for the next read (consume_gc_pad), which sees the button down once, a
// trigger's click with how far it went. A press no read takes within 100 ms
// (the game parked by the menu, a load) is dropped rather than arriving late.
namespace billy {

inline constexpr int kGcPorts = 4;
// After the menu or another window the game gets nothing until all is let go (the press that closed the menu isn't
// play). But a worn stick or trigger never rests, and a key may be held for another program: after this long what is
// still held counts as it is, where the game would otherwise have stayed without any input for good.
class LetGo {
public:
    static constexpr uint64_t kMostMs = 1500;
    // Something is to be let go first (again): said at each pass while it is so.
    void ask() { waiting_ = true, since_ms_ = 0; }
    bool waiting() const { return waiting_; }
    // A look at the controls; whether the game is to have nothing of this one.
    bool look(bool any_held, uint64_t now_ms) {
        if (!waiting_) return false;
        if (since_ms_ == 0) since_ms_ = now_ms ? now_ms : 1;
        if (!any_held || now_ms - since_ms_ >= kMostMs) waiting_ = false;
        return true;
    }

private:
    bool waiting_ = false;
    uint64_t since_ms_ = 0;
};
enum GcButton : uint16_t {
    kGcLeft = 0x0001, kGcRight = 0x0002, kGcDown = 0x0004, kGcUp = 0x0008, kGcZ = 0x0010, kGcR = 0x0020, kGcL = 0x0040,
    kGcA = 0x0100, kGcB = 0x0200, kGcX = 0x0400, kGcY = 0x0800, kGcStart = 0x1000,
};

// The main thread's side.
void set_gc_pad(int port, const GcPad& pad);
// The main thread's. A knock the game began and ended between two looks counts at the next one, for a frame (17 ms).
bool gc_rumble_wanted(int port);
// Deterministic runs (os.hpp's set_deterministic): a port's controller worked out where the game
// reads it, on the game's thread (gc_pad, consume_gc_pad), so a script's press lands on the same
// frame every run, not on whichever the main thread's last pass happened to be. True: the port's
// pad is `pad`; false: the main thread's, as ever. Set once, before the game starts.
using PadSource = bool (*)(int port, GcPad& pad);
void set_pad_source(PadSource source);

}  // namespace billy
