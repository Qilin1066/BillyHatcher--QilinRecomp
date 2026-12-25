// The DVD replacements (dvd.cpp) over a small synthetic disc image, without
// the game: path lookups as the SDK resolves them, what a file's information
// holds, and the drive: one command at a time, by priority, each finishing as
// an interrupt after a drive's time, with the data and the callback then and
// not before; cancelling, synchronously and (Billy Hatcher's SDK) asynchronously;
// the reader thread, whose bytes reach the guest only when a read completes.
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "boot.hpp"
#include "device_harness.hpp"
#include "../src/os.hpp"
#include "qilin/disc/disc.hpp"
#include "builds.hpp"

namespace rt = qilin::rt;
using namespace harness;

namespace {
std::optional<qilin::disc::Disc> disc;
}
namespace billy {
const qilin::disc::Disc& game_disc() { return *disc; }
void wake_idle() {}
// The CPU's interrupt flag, and how many callbacks came while it was off.
bool g_enabled = true;
size_t g_off_from = 0, g_with_interrupts_off = 0;
bool interrupts_enabled() { return g_enabled; }
void set_interrupts_enabled(bool on) {
    if (!on && g_enabled) g_off_from = harness::callbacks.size();
    if (on && !g_enabled) g_with_interrupts_off += harness::callbacks.size() - g_off_from;
    g_enabled = on;
}
void deliver_interrupts(rt::Cpu& c) { harness::deliver(c); }
void status_poll(rt::Cpu& c, uint32_t) { harness::deliver(c); }
}  // namespace billy

namespace {

using Bytes = std::vector<uint8_t>;
void put32(Bytes& b, size_t at, uint32_t v) {
    b[at] = uint8_t(v >> 24), b[at + 1] = uint8_t(v >> 16), b[at + 2] = uint8_t(v >> 8), b[at + 3] = uint8_t(v);
}
void put(Bytes& b, size_t at, std::string_view s) { std::memcpy(b.data() + at, s.data(), s.size()); }

// Files on the test's disc: /a.bin, /Course/Luigi.arc, /Course/big.bin.
constexpr uint32_t kDolAt = 0x2600, kFstAt = 0x2800, kA = 0x3000, kLuigi = 0x4000, kBig = 0x8000;
constexpr uint32_t kASize = 100, kLuigiSize = 0x1234, kBigSize = 0x60000;
uint8_t byte_at(uint32_t offset) { return static_cast<uint8_t>(offset * 7 + (offset >> 8)); }

Bytes build() {
    Bytes image(kBig + kBigSize);
    put(image, 0, "GTSE01");
    put32(image, 0x1C, qilin::disc::kMagic);
    put(image, qilin::disc::kApploaderOffset, "2026/11/26");
    put32(image, qilin::disc::kApploaderOffset + 0x14, 0x40);
    put32(image, qilin::disc::kApploaderOffset + 0x18, 0x20);
    // A DOL of one text and one data section.
    put32(image, kDolAt + 0x00, 0x100), put32(image, kDolAt + 0x48, 0x80003100), put32(image, kDolAt + 0x90, 0x20);
    put32(image, kDolAt + 0x1C, 0x120), put32(image, kDolAt + 0x64, 0x80004000), put32(image, kDolAt + 0xAC, 0x10);
    put32(image, kDolAt + 0xE0, 0x80003100);
    // The file table: root, a.bin, Course (a directory of two files).
    const char names[] = "\0a.bin\0Course\0Luigi.arc\0big.bin";
    Bytes fst(5 * 12);
    put32(fst, 0, 1u << 24), put32(fst, 8, 5);
    put32(fst, 12, 1), put32(fst, 16, kA), put32(fst, 20, kASize);
    put32(fst, 24, 1u << 24 | 7), put32(fst, 28, 0), put32(fst, 32, 5);
    put32(fst, 36, 14), put32(fst, 40, kLuigi), put32(fst, 44, kLuigiSize);
    put32(fst, 48, 24), put32(fst, 52, kBig), put32(fst, 56, kBigSize);
    fst.insert(fst.end(), names, names + sizeof names);
    std::memcpy(image.data() + kFstAt, fst.data(), fst.size());
    put32(image, 0x420, kDolAt), put32(image, 0x424, kFstAt);
    put32(image, 0x428, static_cast<uint32_t>(fst.size())), put32(image, 0x42C, static_cast<uint32_t>(fst.size()));
    for (uint32_t a = kA; a < kA + kASize; ++a) image[a] = byte_at(a);
    for (uint32_t a = kLuigi; a < kLuigi + kLuigiSize; ++a) image[a] = byte_at(a);
    for (uint32_t a = kBig; a < kBig + kBigSize; ++a) image[a] = byte_at(a);
    return image;
}

bool holds(uint32_t guest, uint32_t disc_offset, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i)
        if (*rt::guest_ptr(guest + i) != byte_at(disc_offset + i)) return false;
    return true;
}

}  // namespace

int main() {
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
#if defined(_WIN32)
    _putenv("BILLY_DVD_SPEED=");  // (the player's setting counts: g_disc_speed)
    _putenv("BILLY_DVD_HOST_WAIT=1");  // (its clock is its own: a completion waits for the reader thread)
#else
    unsetenv("BILLY_DVD_SPEED");  // (the player's setting counts: g_disc_speed)
    setenv("BILLY_DVD_HOST_WAIT", "1", 1);  // (its clock is its own: a completion waits for the reader thread)
#endif
    const auto path = std::filesystem::temp_directory_path() / ("billy_dvd_test-" + std::to_string(std::random_device{}()) + ".iso");  // this run's own
    {
        const Bytes image = build();
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    }
    auto opened = qilin::disc::Disc::open(path);
    if (!opened) {
        std::fprintf(stderr, "FAIL the test's own disc doesn't open: %s\n", opened.error().c_str());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return 1;
    }
    disc.emplace(std::move(*opened));

    rt::init({{}, {}});
    auto cpu = rt::new_cpu();
    const auto dvd = [&](const char* name, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0, uint32_t e = 0, uint32_t f = 0) {
        cpu.r[3] = a, cpu.r[4] = b, cpu.r[5] = c, cpu.r[6] = d, cpu.r[7] = e, cpu.r[8] = f;
        for (const auto& r : billy::dvd_replacements())
            if (std::strcmp(name, r.name) == 0) {
                r.fn(cpu);
                return cpu.r[3];
            }
        std::fprintf(stderr, "unknown replacement: %s\n", name);
        ++failures;
        return 0xDEADBEEFu;
    };
    constexpr uint32_t text = 0x80100000, file1 = 0x80100100, file2 = 0x80100200, file3 = 0x80100300, buffer = 0x80200000,
                       buffer2 = 0x80300000, cb = 0x80004000;
    const auto entry = [&](const char* p) {
        std::strcpy(reinterpret_cast<char*>(rt::guest_ptr(text)), p);
        return static_cast<int32_t>(dvd("DVDConvertPathToEntrynum", text));
    };
    const auto open = [&](const char* p, uint32_t fi) {
        std::strcpy(reinterpret_cast<char*>(rt::guest_ptr(text)), p);
        return dvd("DVDOpen", text, fi);
    };
    dvd("DVDInit");
    dvd("DVDInit");  // the game calls it again after OSInit
    rt::poke32(file1 + 0x20, 123);

    // ---- lookups
    check(entry("/a.bin") == 1 && entry("a.bin") == 1 && entry("/Course") == 2, "a path resolves to its entry number, from the root");
    check(entry("/course/LUIGI.ARC") == 3 && entry("Course/./big.bin") == 4, "names compare without case; '.' stays in place");
    check(entry("/Course/../a.bin") == 1 && entry("/") == 0, "'..' steps up; '/' is the root");
    check(entry("/Course/none.bin") == -1 && entry("/a.bin/x") == -1, "a missing file, and a file used as a directory, aren't found");
    check(open("/Course/Luigi.arc", file1) == 1 && rt::peek32(file1 + 0x30) == kLuigi && rt::peek32(file1 + 0x34) == kLuigiSize &&
              rt::peek32(file1 + 0x0C) == 0,
          "DVDOpen fills the file's start (in bytes), its length and an idle state");
    check(rt::peek32(file1 + 0x20) == 0, "opening a file clears the previous byte count");
    check(open("/nothing", file2) == 0 && open("/Course", file2) == 0, "there's no opening a missing file or a directory");
    check(open("/Course/big.bin", file2) == 1 && rt::peek32(file2 + 0x30) == kBig && open("a.bin", file3) == 1, "and the others open");

    // ---- an asynchronous read: busy until the drive's time has passed, then the data and the callback
    std::memset(rt::guest_ptr(buffer), 0xEE, 0x2000);
    check(dvd("DVDReadAsyncPrio", file1, buffer, 0x1220, 0x20, cb, 2) == 1 && rt::peek32(file1 + 0x0C) == 1 && dvd("DVDGetDriveStatus") == 1,
          "an asynchronous read returns at once with its block busy");
    check(callbacks.empty() && *rt::guest_ptr(buffer) == 0xEE && rt::peek32(file1 + 0x20) == 0 && dvd("DVDGetTransferredSize", file1) == 0,
          "nothing has arrived yet: no data, no callback, nothing transferred");
    // A second and a third queue behind it; the third has the better priority.
    dvd("DVDReadAsyncPrio", file2, buffer2, 0x40000, 0, cb + 4, 3);
    dvd("DVDReadAsyncPrio", file3, buffer2 + 0x50000, 96, 0, cb + 8, 1);
    check(rt::peek32(file2 + 0x0C) == 2 && rt::peek32(file3 + 0x0C) == 2 && dvd("DVDGetCommandBlockStatus", file2) == 2, "the next reads wait their turn");
    const uint64_t t0 = now;
    advance(cpu, ms(1));  // 0x1220 bytes take over 2 ms at the start of the disc (2 MiB a second)
    check(callbacks.empty() && rt::peek32(file1 + 0x0C) == 1, "a millisecond on, it's still reading");
    advance(cpu, ms(400));
    check(callbacks.size() >= 1 && callbacks[0].fn == cb && callbacks[0].a0 == 0x1220 && callbacks[0].a1 == file1 &&
              callbacks[0].at - t0 >= ms(2),
          "the callback comes with the length and the file, after the transfer's time");
    check(holds(buffer, kLuigi + 0x20, kLuigiSize - 0x20) && rt::peek32(file1 + 0x20) == 0x1220 && rt::peek32(file1 + 0x0C) == 0 &&
              dvd("DVDGetTransferredSize", file1) == 0x1220,
          "the data is there, the count (DVDGetTransferredSize too) is the length, the block is done");
    check(callbacks.size() == 3 && callbacks[1].fn == cb + 8 && callbacks[2].fn == cb + 4, "waiting reads run by priority, one at a time");
    check(callbacks[2].at - callbacks[1].at >= 0x40000 * billy::kTimerHz / (4u << 20), "a larger read takes its bytes' time (under 4 MiB a second)");
    check(holds(buffer2, kBig, 0x40000) && holds(buffer2 + 0x50000, kA, 96) && dvd("DVDGetDriveStatus") == 0, "both arrived; the drive is idle");

    // ---- a synchronous read sleeps its thread until the drive is done
    callbacks.clear();
    const uint64_t t1 = now;
    check(dvd("DVDReadPrio", file2, buffer, 0x8000, 0x10000, 2) == 0x8000 && holds(buffer, kBig + 0x10000, 0x8000) && now > t1 && callbacks.empty(),
          "a synchronous read returns the bytes read, after the drive's time, with no callback");
    check(dvd("DVDReadPrio", file3, buffer, 128, 0, 2) == 128 && holds(buffer, kA, kASize) && *rt::guest_ptr(buffer + kASize) == 0,
          "a read may run past a file's end to the drive's 32 bytes: the disc's own bytes there (none)");
    check(dvd("DVDReadPrio", file3, buffer, 0, kASize, 2) == 0, "a read of nothing at the file's very end is allowed, as the SDK's bounds have it");
    std::memset(rt::guest_ptr(buffer), 0, 64);
    check(dvd("DVDReadPrio", file3, 0xC0000000u | (buffer & 0x01FFFFFFu), 32, 0, 2) == 32 && holds(buffer, kA, 32),
          "a read to the uncached mirror lands in the same memory");

    // ---- cancelling
    billy::g_with_interrupts_off = 0;
    dvd("DVDReadAsyncPrio", file1, buffer, 0x1000, 0, cb, 2);
    dvd("DVDReadAsyncPrio", file2, buffer2, 0x1000, 0, cb + 4, 2);
    check(dvd("DVDCancel", file2) == 0 && rt::peek32(file2 + 0x0C) == 10 && callbacks.size() == 1 && callbacks[0].fn == cb + 4 &&
              callbacks[0].a0 == 0xFFFFFFFDu,
          "a waiting read is cancelled at once: state 10, its callback hears -3");
    check(dvd("DVDClose", file1) == 1 && rt::peek32(file1 + 0x0C) == 10 && dvd("DVDGetDriveStatus") == 0, "closing a file cancels its read in flight");
    check(billy::g_with_interrupts_off == 2 && billy::g_enabled,
          "a cancel's callbacks run with interrupts off, as the SDK's DVDCancelAsync calls them; on again after");
    advance(cpu, ms(500));
    check(callbacks.size() == 2 && callbacks[1].a0 == 0xFFFFFFFDu, "and nothing more comes of either");

    // ---- DVDCancelAsync: a waiting or ended block at once, the read's own callback hearing -3, then the
    // cancel's 0; the read in flight when the drive has stopped, the same two in the same order (801DCECC)
    callbacks.clear();
    billy::g_with_interrupts_off = 0;
    std::memset(rt::guest_ptr(buffer), 0, 0x1000);
    std::memset(rt::guest_ptr(buffer2), 0, 0x1000);
    dvd("DVDReadAsyncPrio", file1, buffer, 0x1000, 0, cb, 2);
    dvd("DVDReadAsyncPrio", file2, buffer2, 0x1000, 0, cb + 4, 2);
    check(dvd("DVDCancelAsync", file2, cb + 12) == 1 && rt::peek32(file2 + 0x0C) == 10 && callbacks.size() == 2 &&
              callbacks[0] == Callback{cb + 4, 0xFFFFFFFDu, file2, now} && callbacks[1] == Callback{cb + 12, 0, file2, now} &&
              billy::g_with_interrupts_off == 2 && billy::g_enabled,
          "a waiting read cancelled asynchronously: TRUE, state 10, its read's callback hears -3, then the cancel's 0, at once, interrupts off");
    check(dvd("DVDCancelAsync", file2, cb + 16) == 1 && callbacks.size() == 3 && callbacks[2] == Callback{cb + 16, 0, file2, now},
          "a block already cancelled: the callback hears 0 at once");
    check(dvd("DVDCancelAsync", file1, cb + 20) == 1 && rt::peek32(file1 + 0x0C) == 1 && callbacks.size() == 3 &&
              dvd("DVDGetDriveStatus") == 1,
          "the read in flight: TRUE, but it stays busy, and nobody hears anything, until the drive stops");
    check(dvd("DVDCancelAsync", file1, cb + 24) == 0 && dvd("DVDCancel", file1) == 0xFFFFFFFFu && dvd("DVDClose", file1) == 1 &&
              rt::peek32(file1 + 0x0C) == 1 && callbacks.size() == 3,
          "while it stops, another DVDCancelAsync is FALSE, DVDCancel -1 (801DEAE8) and DVDClose leaves it be");
    advance(cpu, 1);
    check(callbacks.size() == 5 && callbacks[3] == Callback{cb, 0xFFFFFFFDu, file1, now} && callbacks[4] == Callback{cb + 20, 0, file1, now} &&
              rt::peek32(file1 + 0x0C) == 10 && dvd("DVDGetDriveStatus") == 0,
          "then the block reads as cancelled, its read's callback hears -3, then the cancel's own 0, together");
    advance(cpu, ms(500));
    check(callbacks.size() == 5 && *rt::guest_ptr(buffer) == 0 && *rt::guest_ptr(buffer2) == 0, "and neither read delivers anything");
    // ---- the next read starts after the finished one's callback, as the SDK's stateReady comes after
    // it (801DDF94): a better read queued from the callback runs before one that was waiting.
    callbacks.clear();
    harness::on_callback = [&](rt::Cpu&, Callback done) {
        if (done.fn == cb + 28) dvd("DVDReadAsyncPrio", file3, buffer2 + 0x50000, 96, 0, cb + 8, 1);
    };
    dvd("DVDReadAsyncPrio", file1, buffer, 0x1000, 0, cb + 28, 2);
    dvd("DVDReadAsyncPrio", file2, buffer2, 0x1000, 0, cb + 4, 3);
    advance(cpu, ms(500));
    harness::on_callback = nullptr;
    check(callbacks.size() == 3 && callbacks[0].fn == cb + 28 && callbacks[1].fn == cb + 8 && callbacks[2].fn == cb + 4 &&
              holds(buffer2 + 0x50000, kA, 96),
          "a read queued from a finished read's callback, with the better priority, runs before the one waiting");
    // A cancel made from inside a finished read's callback (of a read waiting) ends inside it: a read
    // the callback queues after it still waits for the callback to be over.
    callbacks.clear();
    uint32_t state_inside = 0;
    harness::on_callback = [&](rt::Cpu&, Callback done) {
        if (done.fn != cb + 32) return;
        dvd("DVDCancel", file2);
        dvd("DVDReadAsyncPrio", file3, buffer2 + 0x50000, 96, 0, cb + 8, 1);
        state_inside = rt::peek32(file3 + 0x0C);
    };
    dvd("DVDReadAsyncPrio", file1, buffer, 0x1000, 0, cb + 32, 2);
    dvd("DVDReadAsyncPrio", file2, buffer2, 0x1000, 0, cb + 4, 3);
    advance(cpu, ms(500));
    harness::on_callback = nullptr;
    check(state_inside == 2 && callbacks.size() == 3 && callbacks[0].fn == cb + 32 && callbacks[1].fn == cb + 4 &&
              callbacks[1].a0 == 0xFFFFFFFDu && callbacks[2].fn == cb + 8,
          "a cancel inside a read's callback leaves the drive the callback's: the read it queues next waits for its end");
    // ---- the reader thread: the bytes are fetched while the drive's time passes, but reach the
    // guest only when the read completes; a read cancelled after its fetch finished leaves none.
    callbacks.clear();
    std::memset(rt::guest_ptr(buffer), 0, 0x8000);
    dvd("DVDReadAsyncPrio", file2, buffer, 0x8000, 0x20000, cb, 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // (the test's clock stands still: the fetch is long done)
    check(*rt::guest_ptr(buffer) == 0 && rt::peek32(file2 + 0x0C) == 1, "a fetched read is still busy, its buffer untouched");
    dvd("DVDCancel", file2);
    advance(cpu, ms(500));
    check(callbacks.size() == 1 && callbacks[0].a0 == 0xFFFFFFFDu && *rt::guest_ptr(buffer) == 0 && *rt::guest_ptr(buffer + 0x7FFF) == 0,
          "cancelled after its fetch: nothing lands in guest memory");
    // Three queued back to back, each completing as soon as the clock allows (the fetch may
    // still be running then: completion waits for it): all whole, in their queue's order.
    callbacks.clear();
    check(open("/Course/big.bin", file1) == 1 && open("/Course/big.bin", file3) == 1, "two more files on big.bin");
    const uint32_t blocks[] = {file1, file2, file3};
    for (uint32_t k = 0; k < 3; ++k) dvd("DVDReadAsyncPrio", blocks[k], buffer2 + k * 0x10000, 0x10000, k * 0x10000, cb + 4 * k, 2);
    advance(cpu, ms(1000));
    bool whole = callbacks.size() == 3;
    for (uint32_t k = 0; whole && k < 3; ++k)
        whole = callbacks[k].fn == cb + 4 * k && callbacks[k].a0 == 0x10000 && holds(buffer2 + k * 0x10000, kBig + k * 0x10000, 0x10000);
    check(whole, "back-to-back reads all arrive whole, in order");
    // ---- the player's disc speed: asked as each read starts, and even the fastest ends no read before
    // half a millisecond has passed, so its caller has gone on by then
    uint64_t took[3] = {};
    const unsigned speeds[] = {1, 4, 0};
    for (int k = 0; k < 3; ++k) {
        callbacks.clear();
        std::memset(rt::guest_ptr(buffer2), 0, 0x40000);
        billy::g_disc_speed.store(speeds[k]);
        const uint64_t from = now;
        dvd("DVDReadAsyncPrio", file2, buffer2, 0x40000, 0, cb, 2);
        check(callbacks.empty() && rt::peek32(file2 + 0x0C) == 1, "at every disc speed a read returns busy, its callback still to come");
        advance(cpu, ms(1) / 4);
        check(callbacks.empty() && rt::peek32(file2 + 0x0C) == 1, "and is still busy a quarter of a millisecond on");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // (the fetch, on the host's clock)
        advance(cpu, ms(1000));
        check(callbacks.size() == 1 && callbacks[0].a0 == 0x40000 && holds(buffer2, kBig, 0x40000), "then ends once, whole");
        if (callbacks.size() == 1) took[k] = callbacks[0].at - from;
    }
    billy::g_disc_speed.store(1);
    check(took[0] >= ms(60) && took[1] >= took[0] / 5 && took[1] <= took[0] / 3 && took[2] >= ms(1) / 2 && took[2] <= ms(2),
          "4x takes a quarter of the console's time; as fast as the device reads, next to none");
    check(dvd("DVDCheckDisk") == 1 && dvd("DVDGetCurrentDiskID") == 0x80000000u, "the disc is in; its ID is where the boot ROM read it");

    // ---- the disc image lost while the game reads (a drive unplugged): the drive says so, the game
    // isn't stopped, and the read finishes once the game's own disc is back.
    {
        const auto folder = std::filesystem::path(path).replace_extension(".folder"), away = std::filesystem::path(path).replace_extension(".away");
        std::error_code ec;
        const bool extracted = qilin::disc::extract(*disc, folder).has_value();
        auto opened_folder = qilin::disc::Disc::open(folder);
        check(extracted && opened_folder.has_value(), "the disc opens as an extracted folder");
        if (opened_folder) {
            disc.emplace(std::move(*opened_folder));
            // (The reader's thread keeps the time of day, the test's clock stands: both are given some.)
            const auto until = [&](auto&& so) {
                for (int i = 0; i < 100 && !so(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    advance(cpu, ms(50));
                }
                return so();
            };
            std::filesystem::rename(folder, away, ec);
            check(!ec, "the folder is moved away");
            callbacks.clear();
            dvd("DVDReadAsyncPrio", file2, buffer, 0x1000, 0x20000, cb + 16, 2);
            check(until([&] { return dvd("DVDGetDriveStatus") == 4; }) && dvd("DVDGetCommandBlockStatus", file2) == 4 && callbacks.empty(),
                  "with the image gone the drive says there's no disc, and the game goes on");
            std::filesystem::copy(away, folder, std::filesystem::copy_options::recursive, ec);
            {
                std::fstream boot(folder / "sys" / "boot.bin", std::ios::binary | std::ios::in | std::ios::out);
                boot.write("GALE01", 6);
            }
            check(until([&] { return dvd("DVDGetDriveStatus") == 6; }) && callbacks.empty(), "with another game's in its place: the wrong disc");
            std::filesystem::copy_file(away / "sys" / "boot.bin", folder / "sys" / "boot.bin", std::filesystem::copy_options::overwrite_existing, ec);
            check(until([&] { return callbacks.size() == 1; }) && callbacks[0].fn == cb + 16 && callbacks[0].a0 == 0x1000 &&
                      holds(buffer, kBig + 0x20000, 0x1000) && dvd("DVDGetDriveStatus") == 0,
                  "once the disc is back the read finishes and the drive is ready");
        }
        disc.reset();
        std::filesystem::remove_all(folder, ec);
        std::filesystem::remove_all(away, ec);
    }

    disc.reset();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
