// The memory card replacements (card.cpp) over synthetic guest memory and a
// temporary user folder, through the calls Billy Hatcher's SDK has: CARD is
// asynchronous only there (each call's result by callback, CARDGetResultCode
// meanwhile). The card's file system as the SDK presents it (results, free
// blocks, permissions), the time calls take, the order asynchronous calls
// finish in, safe writes and the save history.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "boot.hpp"
#include "card.hpp"
#include "save_history.hpp"
#include "device_harness.hpp"
#include "held_card_cases.hpp"
#include "builds.hpp"

namespace rt = qilin::rt;
namespace fs = std::filesystem;
using namespace harness;

namespace {
fs::path folder;
constexpr uint64_t kSeconds = 123456;
void os_get_time(rt::Cpu& c) {  // the OS's clock, where card.cpp calls it
    const uint64_t t = kSeconds * billy::kTimerHz + 17;
    c.r[3] = static_cast<uint32_t>(t >> 32);
    c.r[4] = static_cast<uint32_t>(t);
}
const rt::FunctionEntry kFunctions[] = {{0x801D98B8u, os_get_time}};  // OSGetTime
uint64_t g_lag = 0;  // how far the game's clock is behind the calendar (os.cpp's calendar_lag_ticks)
}  // namespace
namespace billy {
uint64_t calendar_lag_ticks() { return g_lag; }
}
namespace qilin::host {
fs::path user_folder() { return folder; }
}

int main(int argc, char** argv) try {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    // A data folder named outside the system's code page (Japanese, accents), as a player's own
    // %LOCALAPPDATA% can be, and no UTF-8 manifest in this test: every card file and message goes
    // through it.
    folder = fs::temp_directory_path() / u8"billy-card-メモリーカード-Ærø-";
    folder += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(std::random_device{}());
    // --deep: only the cases of a data folder so deep in others that its files' whole names pass Windows' usual limit.
    const bool deep = argc > 1 && std::string_view(argv[1]) == "--deep";
    [[maybe_unused]] const fs::path top = folder;
    [[maybe_unused]] const auto long_form = [](fs::path p) { return fs::path("\\\\?\\") += p.make_preferred(); };  // (for the test's own look at the files)
    if (deep) folder = folder / std::string(235 - std::min<size_t>(200, folder.native().size()), 'd');
    fs::create_directories(folder);
    rt::init({kFunctions, {}});
    auto cpu = rt::new_cpu();
    std::memcpy(rt::guest_ptr(0x80000000u), "GEZE8P", 6);
    constexpr uint32_t name = 0x80100000, name2 = 0x80100040, info = 0x80100100, info2 = 0x80100120, out = 0x80100200,
                       stat = 0x80100300, buffer = 0x80110000, buffer2 = 0x80120000, cb = 0x80200000, cb2 = 0x80200040,
                       detach_cb = 0x80200080, done = 0x802000C0;
    const auto call = [&](const char* fn, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0, uint32_t e = 0) {
        cpu.r[3] = a, cpu.r[4] = b, cpu.r[5] = c, cpu.r[6] = d, cpu.r[7] = e;
        for (const auto& r : billy::card_replacements())
            if (std::strcmp(fn, r.name) == 0) { r.fn(cpu); return static_cast<int32_t>(cpu.r[3]); }
        std::fprintf(stderr, "unknown replacement: %s\n", fn);
        ++failures;
        return -999;
    };
    // An asynchronous call made with `done` as its callback, waited for as the game's card
    // code waits: a refusal is its return; otherwise the callback's result, `took` after.
    uint64_t took = 0;
    int busy_seen = 0, agreed = 0;
    const auto wait = [&](int32_t returned, uint32_t slot) {
        if (returned != 0) return returned;
        if (call("CARDGetResultCode", slot) == -1) ++busy_seen;
        const uint64_t from = now;
        for (int i = 0; i < 10000; ++i) {
            for (size_t k = 0; k < callbacks.size(); ++k)
                if (callbacks[k].fn == done) {
                    const Callback got = callbacks[k];
                    callbacks.erase(callbacks.begin() + static_cast<std::ptrdiff_t>(k));
                    took = got.at - from;
                    const auto result = static_cast<int32_t>(got.a1);
                    if (got.a0 == slot && call("CARDGetResultCode", slot) == result) ++agreed;
                    return result;
                }
            advance(cpu, ms(1));
        }
        std::fprintf(stderr, "FAIL no callback came\n");
        ++failures;
        return -999;
    };
    const auto mount = [&](uint32_t slot, uint32_t detach = 0) { return wait(call("CARDMountAsync", slot, buffer, detach, done), slot); };
    const auto create = [&](uint32_t slot, uint32_t at, uint32_t size, uint32_t i) { return wait(call("CARDCreateAsync", slot, at, size, i, done), slot); };
    const auto read = [&](uint32_t i, uint32_t to, uint32_t length, uint32_t offset) {
        return wait(call("CARDReadAsync", i, to, length, offset, done), rt::peek32(i) & 1);
    };
    const auto write = [&](uint32_t i, uint32_t from, uint32_t length, uint32_t offset) {
        return wait(call("CARDWriteAsync", i, from, length, offset, done), rt::peek32(i) & 1);
    };
    const auto set_status = [&](uint32_t slot, uint32_t no) { return wait(call("CARDSetStatusAsync", slot, no, stat, done), slot); };
    const auto remove = [&](uint32_t slot, uint32_t at) { return wait(call("CARDDeleteAsync", slot, at, done), slot); };
    const auto set = [&](uint32_t at, const char* text) { std::strcpy(reinterpret_cast<char*>(rt::guest_ptr(at)), text); };
    const auto tmp_of = [](fs::path p) { p += ".tmp"; return p; };  // (not through string(): the folder's name)
    const auto bytes = [&](const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); };
    const auto free_bytes = [&] { return call("CARDFreeBlocks", 0, out, out + 4) == 0 ? static_cast<int32_t>(rt::peek32(out)) : -1; };
    const auto free_files = [&] { return rt::peek32(out + 4); };
    const fs::path save = folder / "card-a" / "GEZE8P-Billy Hatcher.gci";

    // --off-thread: the card's files written and looked at on a thread of its own, as in play (card.hpp's g_card_off_thread).
    if (argc > 1 && std::string_view(argv[1]) == "--off-thread") {
        call("CARDInit");
        billy::g_card_off_thread = true;
        const fs::path card = folder / "card-a", file = card / "GEZE8P-OffThread.gci";
        // Match guest ticks to elapsed host time: the file worker runs in real time,
        // and the host can sleep much longer than one millisecond.
        const auto until = [&](const auto& so) {
            using Clock = std::chrono::steady_clock;
            using GuestTicks = std::chrono::duration<uint64_t, std::ratio<1, billy::kTimerHz>>;
            const auto from = Clock::now();
            const auto deadline = from + std::chrono::seconds(4);
            uint64_t elapsed = 0;
            for (;;) {
                if (so()) return true;
                if (Clock::now() >= deadline) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const auto ticks = std::chrono::duration_cast<GuestTicks>(Clock::now() - from).count();
                advance(cpu, ticks - elapsed);
                elapsed = ticks;
            }
        };
        int32_t ended = 0;
        const auto finished = [&](int32_t returned) {
            if (returned != 0) return returned;
            const bool came = until([&] {
                for (size_t k = 0; k < callbacks.size(); ++k)
                    if (callbacks[k].fn == done) {
                        ended = static_cast<int32_t>(callbacks[k].a1);
                        callbacks.erase(callbacks.begin() + static_cast<std::ptrdiff_t>(k));
                        return true;
                    }
                return false;
            });
            return came ? ended : -999;
        };
        const auto mounted = [&] { return finished(call("CARDMountAsync", 0, buffer, 0, done)); };
        set(name2, "OffThread");
        const uint64_t began = now;
        const int32_t mount_result = mounted();
        const int32_t create_result = mount_result == 0 ? finished(call("CARDCreateAsync", 0, name2, 8192, info2, done)) : mount_result;
        if (create_result != 0 || !fs::exists(file)) {
            std::fprintf(stderr, "mount result %d, create result %d, expected file %s\n", mount_result, create_result, file.filename().string().c_str());
            return 1;
        }
        check(now - began >= ms(600),
              "a call ends once its file is there, and not before the card's own time");
        std::memset(rt::guest_ptr(buffer), 0x5A, 8192);
        const int32_t started = call("CARDWriteAsync", info2, buffer, 8192, 0, done);
        check(started == 0 && billy::card_saving(0) && call("CARDOpen", 0, name2, info) == -1, "a write under way keeps the card busy");
        check(finished(started) == 0 && bytes(file).size() == 64 + 8192 && bytes(file).find_first_not_of('\x5A', 64) == std::string::npos,
              "and its callback comes once the file is written");
        std::memset(rt::guest_ptr(buffer2), 0, 0x400);
        check(finished(call("CARDReadAsync", info2, buffer2, 0x200, 0x200, done)) == 0 && *rt::guest_ptr(buffer2) == 0x5A &&
                  *rt::guest_ptr(buffer2 + 0x1FF) == 0x5A && *rt::guest_ptr(buffer2 + 0x200) == 0,
              "a read fills the buffer, and only it");
        const fs::path aside = folder / "aside.gci";
        fs::rename(file, aside);
        check(finished(call("CARDReadAsync", info2, buffer2, 0x200, 0, done)) == -5, "a file that has gone: an I/O error");
        fs::rename(aside, file);
        call("CARDUnmount", 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // (a look at the slot under way: the folder is taken away next)
        fs::rename(card, folder / "card-gone");
        const auto probed = [&](int32_t wanted) { return until([&] { return call("CARDProbeEx", 0, out, out + 4) == wanted; }); };
        check(probed(-3) && call("CARDMountAsync", 0, buffer, 0, done) == -3, "a card pulled out: the probe says so a moment later, and it can't be mounted");
        fs::rename(folder / "card-gone", card);
        check(probed(0) && mounted() == 0 && call("CARDOpen", 0, name2, info2) == 0, "put back, it mounts with its save");
        call("CARDWriteAsync", info2, buffer, 8192, 0, done);
        check(billy::card_finish_now() == 1, "a change asked to be made now is made");
        check(finished(0) == 0 && finished(call("CARDDeleteAsync", 0, name2, done)) == 0 && !fs::exists(file), "and its call ends in its own time");
        // The cases of a save another program holds.
        set(name2, "Held.sav");
        held_cases::Card held;
        held.folder = card;
        held.game = "GEZE8P";
        held.unmount = [&] {
            call("CARDUnmount", 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        };
        held.mount = [&] {
            (void)probed(0);
            return static_cast<int>(mounted());
        };
        held.open = [&] { return static_cast<int>(call("CARDOpen", 0, name2, info2)); };
        held.create = [&] { return static_cast<int>(finished(call("CARDCreateAsync", 0, name2, 0x2000, info2, done))); };
        held.first_byte = [&] { return finished(call("CARDReadAsync", info2, buffer2, 0x200, 0, done)) == 0 ? static_cast<int>(*rt::guest_ptr(buffer2)) : -1; };
        held.said = billy::take_card_problem;
        held.import = [&](const fs::path& from, std::string& why) {
            std::string said;
            return billy::card_import(0, from, false, said, why);
        };
        held.listed = [&](const std::string& wanted) -> std::string {
            using Copy = billy::CardSave::Copy;
            for (const auto& s : billy::card_saves(0))
                if (s.file.filename() == wanted) return s.copy == Copy::only ? "only" : s.copy == Copy::used ? "used" : "left out";
            return "";
        };
        held_cases::run(held, [](bool ok, const char* what) { check(ok, what); });
        fs::remove_all(folder);
        std::printf("%s\n", failures ? "FAILED" : "all passed");
        return failures ? 1 : 0;
    }

    // ---- cards and slots
    // ---- a save another program holds, and the "~2" copy earlier versions made of one (held_card_cases.hpp)
    const auto held_saves = [&](const fs::path& card_folder) {
        set(name2, "Held.sav");
        held_cases::Card card;
        card.folder = card_folder;
        card.game = "GEZE8P";
        card.unmount = [&] { call("CARDUnmount", 0); };
        card.mount = [&] { return static_cast<int>(mount(0)); };
        card.open = [&] { return static_cast<int>(call("CARDOpen", 0, name2, info2)); };
        card.create = [&] { return static_cast<int>(create(0, name2, 0x2000, info2)); };
        card.first_byte = [&] { return wait(call("CARDReadAsync", info2, buffer2, 0x200, 0, done), 0) == 0 ? static_cast<int>(*rt::guest_ptr(buffer2)) : -1; };
        card.said = billy::take_card_problem;
        card.import = [&](const fs::path& file, std::string& why) {
            std::string said;
            return billy::card_import(0, file, false, said, why);
        };
        card.listed = [&](const std::string& file) -> std::string {
            using Copy = billy::CardSave::Copy;
            for (const auto& s : billy::card_saves(0))
                if (s.file.filename() == file) return s.copy == Copy::only ? "only" : s.copy == Copy::used ? "used" : "left out";
            return "";
        };
        held_cases::run(card, [](bool ok, const char* what) { check(ok, what); });
    };
#if defined(_WIN32)
    if (deep) {
        const fs::path data = long_form(folder), file = data / "card-a" / "GEZE8P-Held.sav.gci";
        check(folder.native().size() < 248 && file.native().size() > 264, "the folder is within the limit, its files aren't");
        call("CARDInit");
        held_saves(data / "card-a");
        fs::remove(file);
        call("CARDUnmount", 0);
        check(mount(0) == 0 && create(0, name2, 0x2000, info2) == 0 && fs::is_regular_file(file), "a save is made there");
        call("CARDUnmount", 0);
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info2) == 0, "and found at the next start");
        call("CARDUnmount", 0);
        // The save history, asked for with the folder as the game's settings have it.
        const std::string first = bytes(file);
        std::string why;
        check(billy::backup_save(folder, folder / "card-a" / "GEZE8P-Held.sav.gci", why), "a backup of it is made");
        const auto backups = billy::save_backups(folder);
        check(!backups.empty() && bytes(backups.front().file) == first, "and listed");
        std::ofstream(file, std::ios::binary | std::ios::trunc) << std::string(first.size(), 'n');
        check(!backups.empty() && billy::request_save_restore(folder, backups.front().file, why) && billy::apply_save_restore(folder, why) && bytes(file) == first,
              "and put back");
        std::error_code gone;
        fs::remove_all(long_form(top), gone);
        std::printf("%s\n", failures ? "FAILED" : "all passed");
        return failures ? 1 : 0;
    }
#endif

    call("CARDInit");
    check(fs::is_directory(folder / "card-a") && !fs::exists(folder / "card-b"), "slot A's card is made; slot B stays empty");
    check(call("CARDProbeEx", 0, out, out + 4) == 0 && rt::peek32(out) == 16 && rt::peek32(out + 4) == 8192,
          "slot A: a 16-megabit card with 8 KiB sectors");
    check(call("CARDProbeEx", 1, out, out + 4) == -3 && call("CARDProbeEx", 2, out, out + 4) == -128, "slot B: no card; slot 2: no such slot");
    callbacks.clear();
    check(call("CARDFreeBlocks", 0, out, out + 4) == -3 && call("CARDMountAsync", 1, buffer, 0, done) == -3 && callbacks.empty(),
          "an unmounted card and an empty slot: no card, and no callback");
    check(call("CARDGetResultCode", 1) == -3 && call("CARDGetResultCode", 5) == -128, "CARDGetResultCode: the last call's result; no slot 5");
    check(call("CARDGetResultCode", 0) == 0, "a call refused for want of a mounted card leaves the result code alone");
    check(call("CARDMountAsync", 0, buffer, 0, done) == 0 && call("CARDGetResultCode", 0) == -1 && call("CARDProbeEx", 0, out, out + 4) == -1 &&
              call("CARDFreeBlocks", 0, out, out + 4) == -1,
          "a mount under way: BUSY to the result code, a probe and other calls");
    check(wait(0, 0) == 0 && took == ms(300), "mounting takes 300 ms, then the callback says READY");
    check(free_bytes() == 251 * 8192 && free_files() == 127 && wait(call("CARDCheckAsync", 0, done), 0) == 0,
          "an empty card: 251 blocks, 127 files, sound");

    // ---- the game's save: 3 blocks
    set(name, "Billy Hatcher");
    check(call("CARDOpen", 0, name, info) == -4, "opening a file that isn't there");
    check(call("CARDCreateAsync", 0, name, 100, info, done) == -128 && call("CARDCreateAsync", 0, name, 252 * 8192, info, done) == -9,
          "a size that isn't whole sectors is refused outright; one past the card's room for lack of space");
    set(name2, "a name of thirty-three characters");
    check(call("CARDCreateAsync", 0, name2, 8192, info, done) == -12 && call("CARDGetResultCode", 0) == -9,
          "a name over 32 characters is too long, refused before the card is taken: the result code stays INSSPACE");
    check(call("CARDReadAsync", info, buffer, 0x100, 0, done) == -128 && call("CARDGetResultCode", 0) == -9,
          "so is a read of part of a segment");
    check(create(0, name, 0x6000, info) == 0 && took == ms(300), "creating writes the block map and the directory");
    check(rt::peek32(info) == 0 && rt::peek32(info + 4) == 0 && rt::peek32(info + 12) == 0x6000, "the new file is open: slot 0, file 0");
    check(free_bytes() == 248 * 8192 && free_files() == 126, "3 blocks and a directory entry are taken");
    check(call("CARDCreateAsync", 0, name, 0x6000, info2, done) == -7, "a second file of the same name: exists");
    // ---- a host disk nearly full: a full card to the game (free blocks, INSSPACE), not an I/O error
    // partway through a save. Each block needs room twice on the disk while it's written, and a sector more.
    static uint64_t disk_bytes = 0;
    billy::set_disk_space_query([](const fs::path&) -> std::optional<uint64_t> { return disk_bytes; });
    disk_bytes = 8192 + 2 * 2 * 8192;
    set(name2, "Second");
    check(free_bytes() == 2 * 8192, "a disk with room for 2 blocks: 2 blocks free on the card");
    check(call("CARDCreateAsync", 0, name2, 0x6000, info2, done) == -9 && !fs::exists(folder / "card-a" / "GEZE8P-Second.gci"),
          "a 3-block file is refused for lack of space (INSSPACE), and nothing is written");
    disk_bytes = 8191;
    check(free_bytes() == 0, "a full disk: no blocks free");
    check(billy::take_card_problem().find("disk") != std::string::npos, "and the player is told it is the disk that fills the card");
    billy::set_disk_space_query([](const fs::path&) -> std::optional<uint64_t> { return std::nullopt; });
    check(free_bytes() == 248 * 8192, "a disk that can't be asked: the card's own count");
    billy::set_disk_space_query(nullptr);
    check(free_bytes() == 248 * 8192 && free_files() == 126, "the system's disk, with room: the card's own count");
    std::string image = bytes(save);
    check(image.size() == 64 + 0x6000 && image.compare(0, 6, "GEZE8P") == 0 && image.compare(8, 14, std::string("Billy Hatcher") + '\0') == 0 &&
          image[0x38] == 0 && image[0x39] == 3 && image[0x34] == 4 && static_cast<uint8_t>(image[64]) == 0xFF,
          "the host file is a .gci: the entry (game, name, 3 blocks, public), then erased blocks");
    for (uint32_t i = 0; i < 0x2000; ++i) rt::poke8(buffer + i, static_cast<uint8_t>(i * 3 + 1));
    check(call("CARDWriteAsync", info, buffer, 0x2000, 0x1000, done) == -128 && call("CARDWriteAsync", info, buffer, 0x2000, 0x6000, done) == -11 &&
          call("CARDWriteAsync", info, buffer, 0x4000, 0x4000, done) == -11, "writes are whole sectors inside the file");
    check(write(info, buffer, 0x2000, 0x2000) == 0 && took == ms(300), "writing a sector: the sector, then the directory");
    check(call("CARDReadAsync", info, buffer2, 0x200, 0x2100, done) == -128 && call("CARDReadAsync", info, buffer2, 0x200, 0x6000, done) == -11,
          "reads are whole 512-byte segments inside the file");
    check(read(info, buffer2, 0x400, 0x2200) == 0 && std::memcmp(rt::guest_ptr(buffer2), rt::guest_ptr(buffer + 0x200), 0x400) == 0,
          "what was written is read back");
    check(billy::save_backups(folder).empty(), "a new file's first contents leave nothing to keep");

    // ---- status: the banner, icons and comment
    check(call("CARDGetStatus", 0, 0, stat) == 0 && rt::peek32(stat + 0x20) == 0x6000 && rt::peek32(stat + 0x24) == kSeconds &&
          std::memcmp(rt::guest_ptr(stat + 0x28), "GEZE8P", 6) == 0 && rt::peek32(stat + 0x30) == 0xFFFFFFFFu &&
          rt::peek32(stat + 0x3C) == 0xFFFFFFFFu && rt::peek32(stat + 0x68) == 0,
          "a new file's status: its size, time and game, no banner or icons");
    rt::poke8(stat + 0x2E, 1);        // an 8-bit banner
    rt::poke32(stat + 0x30, 0x40);    // pictures from 0x40
    rt::poke16(stat + 0x34, 0x0015);  // three 8-bit icons
    rt::poke16(stat + 0x36, 0x002A);
    rt::poke32(stat + 0x38, 0);       // the comment at the start
    check(set_status(0, 0) == 0 && took == ms(150) && call("CARDGetStatus", 0, 0, stat) == 0, "the status is set (one sector's time) and read back");
    check(rt::peek32(stat + 0x3C) == 0x40 && rt::peek32(stat + 0x40) == 0x40 + 3072 && rt::peek32(stat + 0x44) == 0x40 + 3584 &&
          rt::peek32(stat + 0x4C) == 0x40 + 3584 + 2048 && rt::peek32(stat + 0x50) == 0xFFFFFFFFu &&
          rt::peek32(stat + 0x64) == 0x40 + 3584 + 3072 && rt::peek32(stat + 0x68) == 0x40 + 3584 + 3072 + 512,
          "the banner, its palette, the icons and theirs follow one another");
    image = bytes(save);
    check(image[7] == 1 && image[0x31] == 0x15 && image[0x33] == 0x2A && image[0x2F] == 0x40, "the .gci's entry holds the new status");
    rt::poke32(stat + 0x30, 512);
    check(call("CARDSetStatusAsync", 0, 0, stat, done) == -128, "pictures must start in the first 512 bytes");
    rt::poke32(stat + 0x30, 0x40);
    check(call("CARDClose", info) == 0 && rt::peek32(info) == 0xFFFFFFFFu && call("CARDReadAsync", info, buffer2, 0x200, 0, done) == -128,
          "a closed file's info names no card");
    check(call("CARDGetStatus", 0, 5, stat) == -4 && call("CARDGetStatus", 0, 127, stat) == -128, "the status of an empty entry; of no entry");
    check(call("CARDOpen", 0, name, info) == 0 && rt::peek32(info + 4) == 0, "opened again by name");

    // ---- the save history: the file as it was before the first change since it was opened
    const std::string before = bytes(save);
    std::memset(rt::guest_ptr(buffer), 0x11, 0x2000);
    check(write(info, buffer, 0x2000, 0) == 0 && billy::save_backups(folder).size() == 1 &&
          bytes(billy::save_backups(folder)[0].file) == before, "the first write after opening keeps the old file");
    check(write(info, buffer, 0x2000, 0x4000) == 0 && set_status(0, 0) == 0 && billy::save_backups(folder).size() == 1,
          "the rest of that save adds nothing to the history");
    check(billy::save_backups(folder)[0].label.starts_with("Card A: GEZE8P-Billy Hatcher / "), "the history names the card and the file");

    // ---- safe writes
    const std::string good = bytes(save);
    { std::ofstream cut(tmp_of(save), std::ios::binary); cut << "half a save"; }
    check(call("CARDUnmount", 0) == 0 && call("CARDFreeBlocks", 0, out, out + 4) == -3 && call("CARDUnmount", 0) == -3, "unmounting; then there is no card to ask");
    check(mount(0) == 0 && !fs::exists(tmp_of(save)) && bytes(save) == good && free_bytes() == 248 * 8192,
          "a write cut short by a crash is discarded at the next mount: the save before it stands");
    check(call("CARDOpen", 0, name, info) == 0 && rt::peek32(info + 4) == 0, "the file keeps its number across a mount");
    fs::rename(folder / "save-backups", folder / "saved-history");
    { std::ofstream obstruction(folder / "save-backups"); obstruction << "blocked"; }
    std::memset(rt::guest_ptr(buffer), 0x22, 0x2000);
    check(billy::take_card_problem().empty(), "no save has failed yet: nothing to tell the player");
    check(write(info, buffer, 0x2000, 0) == -5 && bytes(save) == good, "if the old save can't be kept, the write fails and the save stays");
    check(billy::take_card_problem().find("save-backups") != std::string::npos && billy::take_card_problem().empty(),
          "and the player is told why (once), not only billy.log");
    fs::remove(folder / "save-backups");
    fs::rename(folder / "saved-history", folder / "save-backups");
    check(write(info, buffer, 0x2000, 0) == 0 && billy::save_backups(folder).size() == 2, "with the history back, the write goes through");

    // ---- other games' files
    {
        std::string other(64 + 2 * 8192, '\x33');
        std::memset(other.data(), 0, 64);
        std::memcpy(other.data(), "GZLE01", 6);
        std::memcpy(other.data() + 8, "gczelda", 7);
        other[0x34] = 4, other[0x39] = 2;
        std::ofstream(folder / "card-a" / "public.gci", std::ios::binary) << other;
        std::memcpy(other.data() + 8, "private", 7);
        other[0x34] = 0;
        std::ofstream(folder / "card-a" / "private.gci", std::ios::binary) << other;
        std::ofstream(folder / "card-a" / "broken.gci", std::ios::binary) << "not a card file";
    }
    call("CARDUnmount", 0);
    check(mount(0) == 0 && free_bytes() == 244 * 8192 && free_files() == 124, "files dropped into the folder are on the card; a malformed one isn't");
    // (new files take the free entries in the order of their host names: private.gci entry 1, public.gci entry 2)
    set(name2, "gczelda");
    check(call("CARDOpen", 0, name2, info2) == -4 && call("CARDDeleteAsync", 0, name2, done) == -4,
          "another game's file can't be opened or deleted by name");
    check(call("CARDGetStatus", 0, 2, stat) == 0 && std::memcmp(rt::guest_ptr(stat), "gczelda", 8) == 0 &&
              std::memcmp(rt::guest_ptr(stat + 0x28), "GZLE01", 6) == 0,
          "a public one's status can be read by number");
    check(call("CARDGetStatus", 0, 1, stat) == -10 && call("CARDSetStatusAsync", 0, 2, stat, done) == -10, "a private one's can't; nor can either be changed");

    // ---- deleting
    const size_t history = billy::save_backups(folder).size();
    const std::string the_save = bytes(save);
    check(remove(0, name) == 0 && took == ms(300) && !fs::exists(save) && free_bytes() == 247 * 8192 && remove(0, name) == -4,
          "deleting, once: the directory, then the block map");
    check(billy::save_backups(folder).size() == history + 1 && bytes(billy::save_backups(folder)[0].file) == the_save,
          "a deleted save goes to the history first");
    std::string error;
    check(billy::request_save_restore(folder, billy::save_backups(folder)[0].file, error) && billy::apply_save_restore(folder, error) &&
          bytes(save) == the_save, "and can be restored from it");
    call("CARDUnmount", 0);
    check(mount(0) == 0 && call("CARDOpen", 0, name, info) == 0 && rt::peek32(info + 4) == 0, "the restored save is on the card at the next mount");

    // ---- calls on two cards at once: back at once, the result by callback when each card is done
    callbacks.clear();
    uint64_t t = now;
    check(call("CARDReadAsync", info, buffer2, 0x200, 0x100, cb) == -128 && callbacks.empty(), "a refused call returns its error and never calls back");
    check(!billy::card_saving(0), "no save under way before the write");
    check(call("CARDWriteAsync", info, buffer, 0x2000, 0, cb) == 0 && now == t && callbacks.empty(), "an accepted one returns READY at once");
    check(billy::card_saving(0), "a save is under way while it writes (a quit waits for it)");
    check(call("CARDFreeBlocks", 0, out, out + 4) == -1 && call("CARDReadAsync", info, buffer2, 0x200, 0, cb) == -1, "the card is busy meanwhile");
    fs::create_directories(folder / "card-b");
    check(call("CARDProbeEx", 1, out, out + 4) == 0 && call("CARDMountAsync", 1, buffer, detach_cb, cb2) == 0, "a card put in slot B mounts while A writes");
    advance(cpu, ms(299));
    check(callbacks.empty(), "nothing is done before its time");
    advance(cpu, ms(2));
    check(callbacks.size() == 2 && callbacks[0] == Callback{cb, 0, 0, t + ms(300)} && callbacks[1] == Callback{cb2, 1, 0, t + ms(300)},
          "both finish at 300 ms, in the order they began");
    check(!billy::card_saving(0) && billy::card_saving(60'000'000'000), "after it, nothing under way, but it ended just now");
    callbacks.clear();
    t = now;
    set(name, "ghost");
    check(call("CARDCreateAsync", 1, name, 5 * 8192, info2, cb2) == 0 && call("CARDReadAsync", info, buffer2, 0x2000, 0, cb) == 0, "a create on B, then a read on A");
    advance(cpu, ms(400));
    check(callbacks.size() == 2 && callbacks[0] == Callback{cb, 0, 0, t + ms(6)} && callbacks[1] == Callback{cb2, 1, 0, t + ms(300)},
          "the short read finishes first");
    check(*rt::guest_ptr(buffer2) == 0x22, "the read's data is there");
    callbacks.clear();
    check(call("CARDCheckExAsync", 1, out, cb) == 0 && callbacks.empty(), "a check with nothing to repair still answers by callback");
    advance(cpu, 1);
    check(callbacks.size() == 1 && callbacks[0].a0 == 1 && callbacks[0].a1 == 0 && rt::peek32(out) == 0, "at the next chance");

    // ---- a card pulled out while it writes: NOCARD, and the file as it was
    const fs::path ghost = folder / "card-b" / "GEZE8P-ghost.gci", ghost_out = folder / "card-b-out" / "GEZE8P-ghost.gci";
    const std::string ghost_before = bytes(ghost);
    const size_t history_before = billy::save_backups(folder).size();
    std::memset(rt::guest_ptr(buffer), 0x44, 0x2000);
    callbacks.clear();
    t = now;
    check(call("CARDWriteAsync", info2, buffer, 0x2000, 0, cb) == 0, "a write to card B begins");
    advance(cpu, ms(100));
    fs::rename(folder / "card-b", folder / "card-b-out");
    advance(cpu, ms(300));
    check(callbacks.size() == 2 && callbacks[0] == Callback{cb, 1, 0xFFFFFFFDu, t + ms(300)} &&
              callbacks[1] == Callback{detach_cb, 1, 0xFFFFFFFDu, t + ms(300)},
          "pulled out 100 ms into it: the write's callback says NOCARD, then the detach callback");
    check(call("CARDGetResultCode", 1) == -3, "and so does the result code");
    check(bytes(ghost_out) == ghost_before && !fs::exists(tmp_of(ghost_out)) && billy::save_backups(folder).size() == history_before,
          "the card holds the file as it was, and the history has nothing new");
    fs::rename(folder / "card-b-out", folder / "card-b");
    callbacks.clear();
    check(call("CARDFreeBlocks", 1, out, out + 4) == -3 && mount(1, detach_cb) == 0 && call("CARDOpen", 1, name, info2) == 0 &&
              read(info2, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0xFF,
          "put back, the card must be mounted again; the file reads as before the write");
#if defined(_WIN32)
    _putenv_s("BILLY_CARD_PULL_AT", "1");
#else
    setenv("BILLY_CARD_PULL_AT", "1", 1);
#endif
    call("CARDInit");  // (the hook counts the writes from here)
    const fs::path pulled = folder / "card-a.pulled" / save.filename();
    const std::string save_before = bytes(save);
    std::memset(rt::guest_ptr(buffer), 0x55, 0x2000);
    check(write(info, buffer, 0x2000, 0x2000) == -3 && took == ms(300),
          "BILLY_CARD_PULL_AT=1: card A pulled out halfway through a write, which says NOCARD when its time is over");
    check(bytes(pulled) == save_before && !fs::exists(tmp_of(pulled)) && callbacks.empty() &&
              call("CARDProbeEx", 0, out, out + 4) == -3,
          "the file is as it was; no detach callback (none was given); the slot is empty");
    fs::rename(folder / "card-a.pulled", folder / "card-a");
    set(name, "Billy Hatcher");
    check(mount(0) == 0 && call("CARDOpen", 0, name, info) == 0 && read(info, buffer2, 0x2000, 0x2000) == 0 &&
              std::memcmp(rt::guest_ptr(buffer2), save_before.data() + 64 + 0x2000, 0x2000) == 0,
          "put back and mounted: the old contents");

    // ---- a card pulled out; a card formatted
    callbacks.clear();
    fs::remove_all(folder / "card-b");
    t = now;
    check(call("CARDFreeBlocks", 1, out, out + 4) == -3, "a card pulled out is gone for the next call");
    advance(cpu, 1);
    check(callbacks.size() == 1 && callbacks[0] == Callback{detach_cb, 1, 0xFFFFFFFDu, t}, "and its detach callback says so");
    callbacks.clear();
    check(call("CARDFormatAsync", 1, done) == -3 && call("__CARDFormatRegionAsync", 1, 0, done) == -3, "there's no formatting an empty slot");
    std::vector<std::string> held;  // (a file the same as its newest backup already is in the history)
    for (const auto& e : fs::directory_iterator(folder / "card-a"))
        if (e.path().extension() == ".gci" && e.path().filename() != "broken.gci") held.push_back(bytes(e.path()));
    check(wait(call("CARDFormatAsync", 0, done), 0) == 0 && took == ms(750) && free_bytes() == 251 * 8192 && free_files() == 127 &&
          !fs::exists(folder / "card-a" / "public.gci") && !fs::exists(save), "formatting empties the card");
    bool all_kept = !held.empty();
    for (const std::string& file : held) {
        bool found = false;
        for (const auto& b : billy::save_backups(folder)) found |= bytes(b.file) == file;
        all_kept &= found;
    }
    check(all_kept && fs::exists(folder / "card-a" / "broken.gci"), "each file it held is in the history; what wasn't a card file is left alone");
    check(create(0, name, 0x2000, info) == 0 && wait(call("__CARDFormatRegionAsync", 0, 0, done), 0) == 0 && took == ms(750) &&
              free_bytes() == 251 * 8192,
          "__CARDFormatRegionAsync (with the encoding) formats as well");
    check(busy_seen >= 20 && agreed == busy_seen, "each accepted call showed BUSY to CARDGetResultCode, then its callback's result");

    // ---- two copies of one save (a download beside the game's own): the game's is the one on the card
    {
        std::string save_file(64 + 8192, '\x11');
        std::memset(save_file.data(), 0, 64);
        std::memcpy(save_file.data(), "GEZE8P", 6);
        std::memcpy(save_file.data() + 8, "Copied", 6);
        save_file[0x34] = 4, save_file[0x39] = 1;
        std::ofstream(folder / "card-a" / "GEZE8P-Copied.gci", std::ios::binary) << save_file;
        save_file[64] = '\x22';
        std::ofstream(folder / "card-a" / "Copied (download).gci", std::ios::binary) << save_file;
    }
    call("CARDUnmount", 0);
    set(name2, "Copied");
    check(mount(0) == 0 && free_bytes() == 250 * 8192 && free_files() == 126 && call("CARDOpen", 0, name2, info) == 0 &&
              read(info, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0x11,
          "a second file of the same name is left out, and the one under the game's own name is kept");
    check(wait(call("CARDDeleteAsync", 0, name2, done), 0) == 0 && call("CARDOpen", 0, name2, info) == -4 &&
              fs::exists(folder / "card-a" / "Copied (download).gci"),
          "deleting the save deletes it once; the copy left out stays in the folder");

    // ---- a save whose extension is in capitals (SAVE.GCI, from a card manager) is on the card too;
    // another manager's format (.gcs, .sav) is said and left alone
    {
        std::string save_file(64 + 8192, '\x66');
        std::memset(save_file.data(), 0, 64);
        std::memcpy(save_file.data(), "GEZE8P", 6);
        std::memcpy(save_file.data() + 8, "Loud", 4);
        save_file[0x34] = 4, save_file[0x39] = 1;
        std::ofstream(folder / "card-a" / "LOUD.GCI", std::ios::binary) << save_file;
        std::ofstream(folder / "card-a" / "other.gcs", std::ios::binary) << "a .gcs header and then a save";
    }
    call("CARDUnmount", 0);
    set(name2, "Loud");
    check(mount(0) == 0 && call("CARDOpen", 0, name2, info) == 0 && read(info, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0x66,
          "a .GCI file is read as a .gci");
    check(wait(call("CARDDeleteAsync", 0, name2, done), 0) == 0 && !fs::exists(folder / "card-a" / "LOUD.GCI") &&
              fs::exists(folder / "card-a" / "other.gcs"),
          "and deleted as one; the .gcs is left in the folder");

#if !defined(_WIN32)
    // ---- a card folder that can't be listed (its permissions changed, a network share's hiccup): the
    // saves stay as last seen, rather than the card reading as empty and the game offering a new save.
    // (Not as root, whom permissions don't stop.)
    if (geteuid() != 0) {
        call("CARDUnmount", 0);
        set(name2, "Copied");
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info) == 0 && read(info, buffer2, 0x200, 0) == 0 &&
                  *rt::guest_ptr(buffer2) == 0x22,
              "mounted again: the copy left out is now the save");
        call("CARDUnmount", 0);
        fs::permissions(folder / "card-a", fs::perms::none);
        const bool mounted = mount(0) == 0, opened = call("CARDOpen", 0, name2, info) == 0;
        fs::permissions(folder / "card-a", fs::perms::owner_all);
        check(mounted && opened, "a card folder that can't be listed keeps the saves it was last seen with");
    }
#endif

    // ---- the SDK's own rules for names, the result code and writes; files changed while the card was
    // out; saves the host has made read-only; a card pulled out while it mounts
    {
        call("CARDUnmount", 0);
        check(call("CARDGetResultCode", 0) == -3, "an unmount leaves NOCARD as the result code, as the SDK's DoUnmount does");
        const fs::path junk = folder / "card-a" / "GEZE8P-Junk.gci", notes = folder / "card-a" / "notes.tmp";
        std::string file(64 + 8192, '\x77');
        std::memset(file.data(), 0, 64);
        std::memcpy(file.data(), "GEZE8P", 6);
        static const char kJunkName[] = "Junk\0left after the name";  // (a card manager's bytes after the NUL)
        std::memcpy(file.data() + 8, kJunkName, sizeof kJunkName);
        file[0x34] = 4, file[0x39] = 1;
        std::ofstream(junk, std::ios::binary) << file;
        std::ofstream(notes, std::ios::binary) << "a player's own file";
        set(name2, "Junk");
        check(mount(0) == 0 && fs::exists(notes) && call("CARDOpen", 0, name2, info) == 0 && rt::peek32(info + 12) == 8192,
              "a name is compared up to its NUL, not what an entry holds after it; another .tmp in the folder is left alone");
        set(name2, "Junk but a name of over 32 letters");
        rt::poke32(info2, 0);
        check(call("CARDOpen", 0, name2, info2) == -4 && rt::peek32(info2) == 0xFFFFFFFFu, "a file not opened names no card in its info");
        check(call("CARDWriteAsync", info, buffer, 0x2000, 0x1000, done) == -11, "a write past the file is LIMIT before it is half a sector");
        check(call("CARDWriteAsync", info, buffer, 0x1000, 0, done) == -128 && call("CARDGetResultCode", 0) == -128,
              "a write of half a sector inside it: FATAL_ERROR, the result code's too");
        fs::permissions(junk, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
        std::memset(rt::guest_ptr(buffer), 0x78, 0x2000);
        check(write(info, buffer, 0x2000, 0) == 0 && static_cast<uint8_t>(bytes(junk)[64]) == 0x78, "a read-only save is written over");
        call("CARDUnmount", 0);
        file.resize(64 + 2 * 8192, '\x79');
        file[0x39] = 2;
        fs::permissions(junk, fs::perms::owner_write, fs::perm_options::add);
        std::ofstream(junk, std::ios::binary | std::ios::trunc) << file;
        set(name2, "Junk");
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info) == 0 && rt::peek32(info + 12) == 2 * 8192 &&
                  read(info, buffer2, 0x200, 0x2000) == 0 && *rt::guest_ptr(buffer2) == 0x79,
              "a file replaced while the card was out is used as it now is");
        std::string bannered(64 + 8192, '\0');
        std::memcpy(bannered.data(), "GEZE8P", 6);
        std::memcpy(bannered.data() + 8, "Bannered", 8);
        bannered[0x07] = 1;  // an 8-bit banner in the entry, but no pictures (icon address none)
        std::memset(bannered.data() + 0x2C, 0xFF, 4);
        bannered[0x34] = 4, bannered[0x39] = 1;
        std::memset(bannered.data() + 0x3C, 0xFF, 4);
        std::ofstream(folder / "card-a" / "GEZE8P-Bannered.gci", std::ios::binary) << bannered;
        call("CARDUnmount", 0);
        set(name2, "Bannered");
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info2) == 0 && call("CARDGetStatus", 0, rt::peek32(info2 + 4), stat) == 0 &&
                  *rt::guest_ptr(stat + 0x2E) == 0 && rt::peek32(stat + 0x3C) == 0 && rt::peek32(stat + 0x40) == 3072 &&
                  rt::peek32(stat + 0x68) == 3584,
              "with no icon address the status shows no formats, but the offsets follow the entry's, as the SDK's");
        fs::create_directories(folder / "card-b");
        callbacks.clear();
        check(call("CARDMountAsync", 1, buffer, detach_cb, done) == 0, "a card in slot B begins to mount");
        fs::remove_all(folder / "card-b");
        advance(cpu, ms(400));
        check(callbacks.size() == 1 && callbacks[0].fn == done && callbacks[0].a1 == 0xFFFFFFFDu,
              "pulled out while it mounts: the mount says NOCARD, and the detach callback isn't told");
    }

    // ---- a write's time is the end of its sectors, as the SDK stamps it; files replaced while the
    // card was out are checked as new ones are
    {
        callbacks.clear();
        set(name2, "Long");
        check(create(0, name2, 8 * 8192, info) == 0 && call("CARDGetStatus", 0, rt::peek32(info + 4), stat) == 0 &&
                  rt::peek32(stat + 0x24) == kSeconds,
              "a new file is stamped once its block map is written");
        check(write(info, buffer, 8 * 8192, 0) == 0 && call("CARDGetStatus", 0, rt::peek32(info + 4), stat) == 0 &&
                  rt::peek32(stat + 0x24) == kSeconds + 1,
              "eight sectors take 1.2 s: the write is stamped when they are done, not when it was asked");
        const fs::path junk = folder / "card-a" / "GEZE8P-Junk.gci", bannered = folder / "card-a" / "GEZE8P-Bannered.gci";
        call("CARDUnmount", 0);
        std::string copy = bytes(bannered);
        copy[64] = '\x5A';
        std::ofstream(junk, std::ios::binary | std::ios::trunc) << copy;  // Junk's file now holds a copy of the Bannered save
        set(name2, "Bannered");
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info2) == 0 && read(info2, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0 &&
                  fs::exists(junk),
              "a file replaced by a copy of another save is left out: the save is the one that was there");
        set(name2, "Junk");
        check(call("CARDOpen", 0, name2, info2) == -4, "and the save it replaced is gone with it");
        call("CARDUnmount", 0);
        fs::remove(junk);
        std::string big = bytes(bannered);
        big.resize(64 + 251 * 8192, '\0');
        big[0x38] = 0, big[0x39] = static_cast<char>(251);
        std::ofstream(bannered, std::ios::binary | std::ios::trunc) << big;
        set(name2, "Bannered");
        const int32_t mounted = mount(0);
        const int32_t free_now = free_bytes();
        check(mounted == 0 && call("CARDOpen", 0, name2, info2) == -4 && free_now > 0 && free_now <= 251 * 8192,
              "a file grown past the card's room while it was out is left out; the card's free space stays a card's");
        fs::remove(bannered);
    }

    // ---- the calendar's time on a file, though the game's clock stood still a while (the menu open,
    // the PC asleep); and a reset that can't wait: the change under way is made at once, whole,
    // and its callback still comes when the card's time is up, with the result it had.
    {
        callbacks.clear();
        g_lag = 3600 * billy::kTimerHz;  // an hour behind
        set(name2, "Reset");
        check(create(0, name2, 8192, info) == 0 && call("CARDGetStatus", 0, rt::peek32(info + 4), stat) == 0 &&
                  rt::peek32(stat + 0x24) == kSeconds + 3600,
              "a file is stamped with the calendar's time, not the game's clock left behind by an hour");
        g_lag = 0;
        const fs::path reset_save = folder / "card-a" / "GEZE8P-Reset.gci";
        std::memset(rt::guest_ptr(buffer), 0x6B, 8192);
        check(call("CARDWriteAsync", info, buffer, 8192, 0, done) == 0 && bytes(reset_save)[64] == '\xFF',
              "a write under way has changed nothing yet");
        check(billy::card_finish_now() == 1 && bytes(reset_save)[64] == '\x6B' && bytes(reset_save)[64 + 8191] == '\x6B' &&
                  !fs::exists(tmp_of(reset_save)),
              "the reset makes it now, whole");
        check(billy::card_finish_now() == 0, "and only once");
        const size_t heard = callbacks.size();
        advance(cpu, ms(400));
        check(callbacks.size() == heard + 1 && callbacks.back().fn == done && callbacks.back().a1 == 0 &&
                  call("CARDGetResultCode", 0) == 0 && bytes(reset_save)[64] == '\x6B',
              "its callback comes at the card's time with READY, and the card is free again");
        callbacks.clear();
        check(remove(0, name2) == 0 && !fs::exists(reset_save), "(and it goes)");
    }

    // ---- other card managers' saves dropped into the folder: a .gcs (a 0x110-byte header) and a
    // MaxDrive .sav (a 0x80-byte header, its entry's two-byte fields swapped) are made .gci files as the
    // card is mounted, the originals kept; one whose size doesn't add up is left as it is, and said.
    {
        const auto gci_of = [](const char* save_name, char fill) {
            std::string file(64 + 8192, fill);
            std::memset(file.data(), 0, 64);
            std::memcpy(file.data(), "GEZE8P", 6);
            file[0x06] = '\xFF', file[0x07] = 2;  // (a 16-bit banner: where a .sav's swap shows)
            std::memcpy(file.data() + 8, save_name, std::strlen(save_name));
            file[0x2C] = 0, file[0x2D] = 0, file[0x2E] = 0x12, file[0x2F] = 0x34;  // icon address 0x1234
            file[0x34] = 4, file[0x39] = 1;
            std::memset(file.data() + 0x3C, 0xFF, 4);
            return file;
        };
        const fs::path card = folder / "card-a";
        const std::string gcs_save = gci_of("FromGcs", '\x31'), sav_save = gci_of("FromSav", '\x32');
        std::string sav_entry = sav_save.substr(0, 64);
        std::swap(sav_entry[0x06], sav_entry[0x07]);
        for (size_t at = 0x2C; at < 64; at += 2) std::swap(sav_entry[at], sav_entry[at + 1]);
        std::ofstream(card / "dropped.gcs", std::ios::binary) << std::string(0x110, 'G') << gcs_save;
        std::ofstream(card / "dropped.SAV", std::ios::binary) << "DATELGC_SAVE" << std::string(0x80 - 12, '\0') << sav_entry << sav_save.substr(64);
        std::ofstream(card / "short.gcs", std::ios::binary) << std::string(0x110, 'G') << gcs_save.substr(0, 64 + 4096);
        call("CARDUnmount", 0);
        (void)billy::take_card_problem();
        set(name2, "FromGcs");
        check(mount(0) == 0 && call("CARDOpen", 0, name2, info2) == 0 && read(info2, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0x31,
              "a .gcs dropped into the folder is on the card at the next mount");
        check(bytes(card / "GEZE8P-FromGcs.gci") == gcs_save && fs::exists(card / "dropped.gcs.imported") && !fs::exists(card / "dropped.gcs"),
              "as the .gci it holds, the original kept under another name");
        set(name2, "FromSav");
        check(call("CARDOpen", 0, name2, info2) == 0 && read(info2, buffer2, 0x200, 0) == 0 && *rt::guest_ptr(buffer2) == 0x32 &&
                  bytes(card / "GEZE8P-FromSav.gci") == sav_save && fs::exists(card / "dropped.SAV.imported"),
              "a .sav's entry is put back in the card's byte order");
        const std::string told = billy::take_card_problem();
        check(fs::exists(card / "short.gcs") && told.find("short.gcs") != std::string::npos && told.find("Imported dropped.gcs") != std::string::npos,
              "one cut short is left as it is, and the player is told of both");
        call("CARDUnmount", 0);
        check(mount(0) == 0 && billy::take_card_problem().empty(), "and told once, not at every mount");

        // ---- the settings menu's card manager: the saves listed, exported, imported back, deleted
        const std::vector<billy::CardSave> saves = billy::card_saves(0);
        const auto listed = std::find_if(saves.begin(), saves.end(), [](const billy::CardSave& s) { return s.name == "FromGcs"; });
        check(listed != saves.end() && listed->blocks == 1 && listed->this_game && listed->game == "GEZE8P",
              "the manager lists a save with its blocks and game");
        fs::path exported;
        std::string said;
        check(write(info2, buffer2, 8192, 0) == 0 && !billy::card_delete(0, card / "GEZE8P-FromSav.gci", error) &&
                  error.find("using the memory card") != std::string::npos && billy::card_saving(billy::kCardQuietNs) &&
                  fs::exists(card / "GEZE8P-FromSav.gci"),
              "just after a write the save may go on: the manager changes nothing, however long the menu is open");
        advance(cpu, ms(500));
        check(!billy::card_in_use(), "and may once the card has been quiet for half a second of the game's time");
        std::ofstream(card / "GEZE8P-FromSav.gci", std::ios::binary | std::ios::trunc) << sav_save;
        check(billy::card_export(card / "GEZE8P-FromGcs.gci", folder / "exports", exported, error) && bytes(exported) == gcs_save,
              "a save is exported as its .gci");
        fs::path again;
        check(billy::card_export(card / "GEZE8P-FromGcs.gci", folder / "exports", again, error) && again != exported && bytes(exported) == gcs_save,
              "a second export takes a name of its own, not the first's");
        set(name2, "FromGcs");
        check(!billy::card_import(0, exported, false, said, error) && error.find("already") != std::string::npos,
              "importing a save of a name the card has is refused");
        std::string newer = gcs_save;
        newer[64] = '\x41';
        std::ofstream(exported, std::ios::binary | std::ios::trunc) << newer;
        check(billy::card_import(0, exported, true, said, error) && bytes(card / "GEZE8P-FromGcs.gci") == newer &&
                  call("CARDOpen", 0, name2, info2) == 0,
              "with replace it is written over, the card mounted seeing the change at once");
        bool kept_copy = false;
        for (const auto& b : billy::save_backups(folder)) kept_copy = kept_copy || bytes(b.file) == gcs_save;
        check(kept_copy, "and the save it replaced is in the history");
        check(billy::card_delete(0, card / "GEZE8P-FromSav.gci", error) && !fs::exists(card / "GEZE8P-FromSav.gci"), "a save is deleted");
        set(name2, "FromSav");
        kept_copy = false;
        for (const auto& b : billy::save_backups(folder)) kept_copy = kept_copy || (bytes(b.file) == sav_save && b.label.find("no longer on the card") != std::string::npos);
        check(call("CARDOpen", 0, name2, info2) == -4 && kept_copy, "gone from the mounted card, kept in the history, which says so");
        check(!billy::card_import(0, folder / "exports" / "nothing.txt", false, said, error), "only .gci, .gcs and .sav are imported");

        // ---- card B out and in from the menu: its folder kept aside meanwhile
        fs::create_directories(folder / "card-b");
        std::ofstream(folder / "card-b" / "GEZE8P-OnB.gci", std::ios::binary) << gci_of("OnB", '\x33');
        std::ofstream(folder / "card-b" / "GEZE8P-Gone.gci", std::ios::binary) << gci_of("Gone", '\x34');
        check(billy::card_delete(1, folder / "card-b" / "GEZE8P-Gone.gci", error), "a save on card B is deleted");
        fs::path b_backup;
        for (const auto& b : billy::save_backups(folder))
            if (b.label.starts_with("Card B: GEZE8P-Gone")) b_backup = b.file;
        check(billy::set_card_inserted(1, false, error) && !billy::card_present(1) && fs::exists(folder / "card-b.removed" / "GEZE8P-OnB.gci"),
              "card B taken out: its folder is set aside");
        check(!b_backup.empty() && !billy::request_save_restore(folder, b_backup, error) && error.find("isn't in") != std::string::npos &&
                  !fs::exists(folder / "card-b"),
              "a card B save isn't restored onto a new, empty card B while it is out");
        check(billy::set_card_inserted(1, true, error) && billy::card_present(1) && billy::card_saves(1).size() == 1, "and back in with its save");
        check(billy::request_save_restore(folder, b_backup, error), "then it can be restored");
        check(!billy::set_card_inserted(0, false, error), "slot A always holds a card");
        fs::remove(folder / "restore-save.txt");
    }

    held_saves(folder / "card-a");

    fs::remove_all(folder);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

catch (const std::filesystem::filesystem_error& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
