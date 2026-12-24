// The command stream's scan (command_scan.hpp): fed in pieces of any size, it reports the same
// CP register writes, display list calls and vertex sizes, at the same stream offsets, as a
// scan that gathers every command a byte at a time; and it stops at an unknown command.
#include "command_scan.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {
int g_failures = 0;
void check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++g_failures;
    }
}

struct Event {
    char kind;  // 'c' CP write, 'v' vertex size asked, 'l' list called
    uint64_t at;
    uint32_t a, b;
    bool operator==(const Event&) const = default;
};

// A vertex's size from the formats' CP registers as written (any function of them will do).
unsigned vertex_size(const uint32_t (&cp)[8], unsigned vat) { return 1u + (cp[vat] & 0x1Fu); }

struct Recorder : billy::CommandScan<Recorder> {
    bool record = true;
    uint32_t cp[8] = {};
    std::vector<Event> events;
    void set_cp(uint8_t written, uint32_t value) {
        if (record) events.push_back({'c', command_at, written, value});
        if (written >= 0x70 && written < 0x78) cp[written & 7u] = value;
    }
    unsigned vertex(unsigned vat) {
        if (record) events.push_back({'v', command_at, vat, 0});
        return vertex_size(cp, vat);
    }
    void called(uint64_t call_at, uint32_t address, uint32_t size) {
        if (record) events.push_back({'l', call_at, address, size});
        if (address == 0xDEAD0000u) lost = true;  // as a call outside memory stops the scan
    }
};

// The scan as it was: every command's head gathered a byte at a time.
struct Bytewise {
    bool record = true;
    uint32_t cp[8] = {};
    std::vector<Event> events;
    uint8_t head[9] = {};
    unsigned have = 0, need = 0;
    uint64_t skip = 0, at = 0, command_at = 0;
    bool lost = false;
    void feed(const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n && !lost;) {
            if (skip) {
                const size_t k = static_cast<size_t>(std::min<uint64_t>(skip, n - i));
                skip -= k, i += k;
                continue;
            }
            if (have == 0) {
                command_at = at + i;
                if ((need = billy::head_size(p[i])) == 0) {
                    lost = true;
                    break;
                }
            }
            head[have++] = p[i++];
            if (have < need) continue;
            have = 0;
            const uint8_t op = head[0];
            if (op == 0x08) {
                const uint32_t value = billy::command_be32(head + 2);
                if (record) events.push_back({'c', command_at, head[1], value});
                if (head[1] >= 0x70 && head[1] < 0x78) cp[head[1] & 7u] = value;
            } else if (op == 0x10) {
                skip = 4u * ((head[2] & 0xFu) + 1);
            } else if (op == 0x40) {
                const uint32_t address = billy::command_be32(head + 1);
                if (record) events.push_back({'l', command_at, address, billy::command_be32(head + 5)});
                if (address == 0xDEAD0000u) lost = true;
            } else if (op >= 0x80) {
                if (record) events.push_back({'v', command_at, op & 7u, 0});
                skip = uint64_t{static_cast<uint32_t>(head[1] << 8 | head[2])} * vertex_size(cp, op & 7u);
            }
        }
        at += n;
    }
};

void put32(std::vector<uint8_t>& s, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) s.push_back(static_cast<uint8_t>(v >> shift));
}

// A stream of every kind of command, with data the scan must pass over: vertex formats
// rewritten between primitives, XF loads of 1-16 words, calls, NOPs, BP and index loads.
// State-heavy (a race's frames: thousands of short draws, each after BP, CP and XF writes): mostly
// register writes, and primitives of 1-4 vertices.
std::vector<uint8_t> stream(std::mt19937& rng, bool state_heavy = false) {
    std::vector<uint8_t> s;
    std::discrete_distribution<int> kind = state_heavy ? std::discrete_distribution<int>{1, 0, 6, 3, 12, 1, 4, 0, 0, 0}
                                                       : std::discrete_distribution<int>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    std::uniform_int_distribution<uint32_t> word;
    const int commands = 200 + static_cast<int>(rng() % 300);
    for (int c = 0; c < commands; ++c) {
        switch (kind(rng)) {
        case 0: s.push_back(0x00); break;
        case 1: s.push_back(rng() & 1 ? 0x44 : 0x48); break;
        case 2:
            s.push_back(0x08);
            s.push_back(static_cast<uint8_t>(rng() & 1 ? 0x70 + rng() % 8 : rng() % 256));
            put32(s, word(rng));
            break;
        case 3: {
            const unsigned words = rng() % 16;
            s.push_back(0x10);
            s.push_back(static_cast<uint8_t>(rng()));
            s.push_back(static_cast<uint8_t>(words));
            s.push_back(static_cast<uint8_t>(rng())), s.push_back(static_cast<uint8_t>(rng()));
            for (unsigned w = 0; w <= words; ++w) put32(s, word(rng));
            break;
        }
        case 4: {
            static constexpr uint8_t ops[] = {0x20, 0x28, 0x30, 0x38, 0x61};
            s.push_back(ops[rng() % 5]);
            put32(s, word(rng));
            break;
        }
        case 5:
            s.push_back(0x40);
            put32(s, 0x00100000u + (word(rng) & 0xFFFE0u));
            put32(s, (word(rng) & 0xFFE0u));
            break;
        default: {
            // (the vertices' bytes are laid down by with_vertices: their size is the formats' as written before)
            const unsigned vat = rng() % 8, count = state_heavy ? 1 + rng() % 4 : rng() % 40;
            s.push_back(static_cast<uint8_t>(0x80 + 8 * (rng() % 8) + vat));
            s.push_back(static_cast<uint8_t>(count >> 8)), s.push_back(static_cast<uint8_t>(count));
            break;
        }
        }
    }
    return s;
}

// The stream above has no vertex data yet: lay it down, each primitive's bytes as long as the
// formats written before it make them, so that the stream decodes as the GPU would read it.
std::vector<uint8_t> with_vertices(const std::vector<uint8_t>& commands) {
    std::vector<uint8_t> out;
    uint32_t cp[8] = {};
    for (size_t i = 0; i < commands.size();) {
        const uint8_t op = commands[i];
        const unsigned h = billy::head_size(op);
        size_t n = h;
        if (op == 0x10) n += 4u * ((commands[i + 2] & 0xFu) + 1);
        out.insert(out.end(), commands.begin() + static_cast<std::ptrdiff_t>(i), commands.begin() + static_cast<std::ptrdiff_t>(i + n));
        if (op == 0x08 && commands[i + 1] >= 0x70 && commands[i + 1] < 0x78) cp[commands[i + 1] & 7u] = billy::command_be32(&commands[i + 2]);
        if (op >= 0x80) {
            const unsigned count = static_cast<unsigned>(commands[i + 1] << 8 | commands[i + 2]);
            for (unsigned b = 0; b < count * vertex_size(cp, op & 7u); ++b) out.push_back(static_cast<uint8_t>(0xA5 ^ b));
        }
        i += n;
    }
    return out;
}

void compare(const std::vector<uint8_t>& s, std::mt19937& rng, const std::string& name) {
    Bytewise want;
    want.feed(s.data(), s.size());
    for (int split = 0; split < 4; ++split) {
        Recorder got;
        for (size_t i = 0; i < s.size();) {  // pieces of 1 to 64 bytes; 32 as the pipe's bursts
            const size_t piece = split == 0 ? 32 : split == 1 ? 1 : 1 + rng() % 64;
            const size_t n = std::min(piece, s.size() - i);
            got.feed(s.data() + i, n);
            i += n;
        }
        const std::string what = name + " in pieces (" + std::to_string(split) + ")";
        check(got.events == want.events, what + ": the same events at the same offsets (" + std::to_string(got.events.size()) + " and " +
                                             std::to_string(want.events.size()) + ")");
        check(got.at == want.at && got.lost == want.lost && got.skip == want.skip && got.have == want.have,
              what + ": the same place in the stream");
    }
}

// --bench: the time to scan 256 MB of such streams in the pipe's 32-byte bursts, either way.
template <class Scan>
double seconds_to_scan(const std::vector<uint8_t>& s, int times, uint64_t& at) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int t = 0; t < times; ++t) {
        Scan scan;
        scan.record = false;
        for (size_t i = 0; i + 32 <= s.size(); i += 32) scan.feed(s.data() + i, 32);
        at += scan.at;
        if (scan.lost) at = 0;  // (the streams are all known commands: a scan that stopped is reported as 0)
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}
int bench() {
    for (const bool state_heavy : {false, true}) {
        std::mt19937 rng(7);
        std::vector<uint8_t> commands;  // (vertices laid down once: their sizes follow the formats across the whole stream)
        while (commands.size() < (2u << 20)) {
            const std::vector<uint8_t> more = stream(rng, state_heavy);
            commands.insert(commands.end(), more.begin(), more.end());
        }
        const std::vector<uint8_t> s = with_vertices(commands);
        uint64_t at = 0;
        const int times = static_cast<int>((256u << 20) / s.size());
        const double bytewise = seconds_to_scan<Bytewise>(s, times, at), pieces = seconds_to_scan<Recorder>(s, times, at);
        std::printf("%s, 256 MB: a byte at a time %.3f s, from the burst %.3f s (%.2fx); %llu\n", state_heavy ? "state-heavy" : "mixed",
                    bytewise, pieces, bytewise / pieces, static_cast<unsigned long long>(at));
    }
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--bench") return bench();
    static_assert(billy::head_size(0x00) == 1 && billy::head_size(0x08) == 6 && billy::head_size(0x10) == 5 && billy::head_size(0x40) == 9 &&
                  billy::head_size(0x61) == 5 && billy::head_size(0x80) == 3 && billy::head_size(0xBF) == 3 && billy::head_size(0xC0) == 0 &&
                  billy::head_size(0x01) == 0 && billy::head_size(0x60) == 0);
    std::mt19937 rng(20261224);
    int events = 0;
    for (int round = 0; round < 60; ++round) {
        std::vector<uint8_t> s = with_vertices(stream(rng));
        if (round % 3 == 1) s.insert(s.begin() + static_cast<std::ptrdiff_t>(rng() % s.size()), 0x01);  // an unknown opcode somewhere
        if (round % 5 == 2) {  // a call that stops the scan
            std::vector<uint8_t> call{0x40};
            put32(call, 0xDEAD0000u), put32(call, 0x40);
            s.insert(s.begin(), call.begin(), call.end());
            s.insert(s.end(), call.begin(), call.end());
        }
        compare(s, rng, "stream " + std::to_string(round));
        Bytewise count;
        count.feed(s.data(), s.size());
        events += static_cast<int>(count.events.size());
    }
    check(events > 5000, "the streams exercise the scan (" + std::to_string(events) + " events)");
    // A command whose head is cut off by the piece's end, then finished by the next.
    {
        std::vector<uint8_t> s{0x08, 0x71};
        put32(s, 0x00000003u);
        s.push_back(0x91), s.push_back(0x00), s.push_back(0x02);  // two vertices of 4 bytes (format 1)
        for (int b = 0; b < 8; ++b) s.push_back(0xFF);
        s.push_back(0x40);
        put32(s, 0x00123400u), put32(s, 0x00000080u);
        Recorder r;
        r.feed(s.data(), 3), r.feed(s.data() + 3, 9), r.feed(s.data() + 12, s.size() - 12);
        check(r.events.size() == 3 && r.events[0] == Event{'c', 0, 0x71, 3} && r.events[1].kind == 'v' &&
                  r.events[2] == Event{'l', 17, 0x00123400u, 0x80u},
              "a head cut off by a piece's end is gathered, the call at its own offset");
        check(r.at == s.size() && !r.lost && r.skip == 0 && r.have == 0, "the scan ends between commands");
    }
    if (g_failures) return 1;
    std::printf("command_scan_test: all passed\n");
    return 0;
}
