// Following the GPU's command stream only as far as its commands' lengths, as it arrives in
// pieces (the pipe's 32-byte bursts): gpu.cpp's ListScan, which copies each display list as
// it is called, is one (a scan of the stream the GPU thread hasn't decoded yet).
//
// A command whose first bytes, enough to know its length, are all in the piece is taken
// from the piece where it lies; only one cut off at the piece's end is gathered a byte at a
// time. The order of what is reported (CP register writes, calls, vertex sizes asked for)
// and where in the stream is the same either way (command_scan_test.cpp feeds both ways).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace billy {

// A command's first bytes, enough to know its length (0: an opcode the decoder doesn't know).
// The opcodes are the hardware's: NOP 0x00, CP register 0x08, XF 0x10, the indexed XF loads
// 0x20-0x38, display list call 0x40, cache invalidates 0x44 and 0x48, BP 0x61, primitives
// 0x80-0xBF.
constexpr std::array<uint8_t, 256> kCommandHead = [] {
    std::array<uint8_t, 256> t{};
    t[0x00] = t[0x44] = t[0x48] = 1;
    t[0x08] = 6;
    t[0x10] = t[0x20] = t[0x28] = t[0x30] = t[0x38] = t[0x61] = 5;
    t[0x40] = 9;
    for (unsigned op = 0x80; op <= 0xBF; ++op) t[op] = 3;
    return t;
}();
constexpr unsigned head_size(uint8_t op) { return kCommandHead[op]; }

inline uint32_t command_be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v >> 24 | (v >> 8 & 0xFF00u) | (v << 8 & 0xFF0000u) | v << 24;
}

// Scan is the class built on this one (CRTP), with
//   void set_cp(uint8_t written, uint32_t value)                       a CP register write (0x08)
//   unsigned vertex(unsigned vat)                                      the size of a vertex in that format
//   void called(uint64_t command_at, uint32_t address, uint32_t size)  a display list call (0x40)
// It may set `lost` (the decoder stops there, so this does too).
template <class Scan>
struct CommandScan {
    uint8_t head[9] = {};     // the first bytes of a command cut off at a piece's end
    unsigned have = 0, need = 0;
    uint64_t skip = 0;        // the rest of a command's bytes, still to pass
    uint64_t at = 0;          // the stream offset of the next byte
    uint64_t command_at = 0;  // and of the command being read
    bool lost = false;        // an unknown command

    void feed(const uint8_t* p, size_t n) {
        size_t i = 0;
        while (i < n && !lost) {
            if (skip) {
                const size_t k = static_cast<size_t>(std::min<uint64_t>(skip, n - i));
                skip -= k, i += k;
                continue;
            }
            if (have == 0) {
                // A BP write, most of the stream (a material's come in runs), has nothing to report:
                // passed where it lies, or up to the piece's end and the rest with the next one.
                if (p[i] == 0x61) {
                    if (n - i >= 5) i += 5;
                    else skip = 5 - (n - i), i = n;
                    continue;
                }
                command_at = at + i;
                const unsigned h = head_size(p[i]);
                if (h == 0) {
                    lost = true;
                    break;
                }
                if (h <= n - i) {  // the whole head is here
                    i += h;
                    take(p + i - h);
                    continue;
                }
                need = h;
            }
            head[have++] = p[i++];
            if (have < need) continue;
            have = 0;
            take(head);
        }
        at += n;
    }

private:
    void take(const uint8_t* h) {
        Scan& s = static_cast<Scan&>(*this);
        const uint8_t op = h[0];
        if (op == 0x08) s.set_cp(h[1], command_be32(h + 2));
        else if (op == 0x10) skip = 4u * ((h[2] & 0xFu) + 1);
        else if (op == 0x40) s.called(command_at, command_be32(h + 1), command_be32(h + 5));
        else if (op >= 0x80) skip = uint64_t{static_cast<uint32_t>(h[1] << 8 | h[2])} * s.vertex(op & 7u);
    }
};

}  // namespace billy
