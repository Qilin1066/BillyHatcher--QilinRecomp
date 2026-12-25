// The DVD library's replacements (dolphin/dvd): the disc's file system and its
// data from the disc the port was started with (an image or an extracted
// folder, qilin/disc: every read is by disc offset), and the drive's
// one-at-a-time command queue with a drive's timing.
//
// Guest structures, from this SDK's code (DVDReadAbsAsyncPrio, 801DE2A0;
// DVDReadPrio, 801DC50C): a DVDCommandBlock is 0x30
// bytes, with the command at +0x08, the state at +0x0C (0 done, 1 busy,
// 2 waiting, 10 cancelled, -1 fatal error), the disc offset at +0x10, the
// length at +0x14, the buffer at +0x18, the bytes transferred at +0x20 and the
// callback at +0x28; a DVDFileInfo is a command block, then the file's start
// on the disc in bytes at +0x30, its length at +0x34 and the callback for
// asynchronous reads at +0x38.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "build.hpp"
#include "boot.hpp"
#include "qilin/disc/disc.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/thread.hpp"
#include "later.hpp"
#include "os.hpp"
#include "priority.hpp"
#include "threads.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

// The file table, as the disc library decodes it: an entry's index is the
// SDK's entry number. No call in this game changes the current directory, so
// paths start at the root.
const std::vector<qilin::disc::Entry>& fst() { return game_disc().entries(); }
constexpr uint32_t kCurrentDir = 0;

bool same_name(const std::string& a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

// The SDK's lookup: from the current directory, or the root after a leading
// '/'; "." and ".." step in place and up; names compare without case. (Long
// names are allowed: OSInit sets the flag for it, 801D2254.)
int32_t path_to_entry(std::string_view path) {
    const auto& entries = fst();
    uint32_t dir = kCurrentDir;
    if (!path.empty() && path[0] == '/') {
        dir = 0;
        path.remove_prefix(1);
    }
    while (!path.empty()) {
        const size_t slash = path.find('/');
        const std::string_view part = path.substr(0, slash);
        const bool folder = slash != std::string_view::npos;  // a name followed by '/' names a folder
        path = folder ? path.substr(slash + 1) : std::string_view{};
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            dir = entries[dir].parent;
            continue;
        }
        // As the SDK looks: a file of the name is passed over where a folder is asked for, and the
        // folder after it found. (Names compare without case, so a file "Sound" and a folder "sound"
        // can share a folder: the folder's files read as missing.)
        bool found = false;
        for (uint32_t i = dir + 1; i < entries[dir].end;) {
            if ((entries[i].directory || !folder) && same_name(entries[i].name, part)) {
                dir = i;
                found = true;
                break;
            }
            i = entries[i].directory ? entries[i].end : i + 1;
        }
        if (!found) return -1;
    }
    return static_cast<int32_t>(dir);
}

// ---- the drive: one command at a time, the rest waiting by priority, each
// finishing as an interrupt after the time a drive takes. The game's own
// bookkeeping counts on reads taking time (a completion callback that runs
// before the call that started the read has returned finds it half done).
constexpr uint32_t kCommand = 0x08, kState = 0x0C, kOffset = 0x10, kLength = 0x14, kAddr = 0x18, kTransferred = 0x20,
                   kCallback = 0x28;
constexpr uint32_t kFileStart = 0x30, kFileLength = 0x34, kFileCallback = 0x38;
enum : uint32_t { kEnd = 0, kBusy = 1, kWaiting = 2, kCoverClosed = 3, kNoDisk = 4, kCoverOpen = 5, kWrongDisk = 6, kCancelled = 10,
                  kRetry = 11, kFatal = 0xFFFFFFFFu };
// The drive's error states, which the game shows its disc message for (801BEA54 asks the drive's
// status each frame: -1, 4 to 6 and 11): 4 asks for the game's disc, 5 for the cover to be closed,
// 6 says that another disc is there.
bool disc_error(uint32_t state) { return state == kWrongDisk || state == kNoDisk || state == kCoverOpen || state == kRetry || state == kFatal; }
constexpr uint32_t kSyncQueue = 0x00000200u;  // threads in DVDReadPrio (a key of our own)

// The host's side of a read: the disc's bytes, fetched by the reader thread while the drive's
// time passes, into a buffer of their own. They reach guest memory only when the read
// completes, so a read cancelled meanwhile leaves nothing behind; its fetch is dropped.
struct Fetch {
    uint64_t offset;
    uint32_t length;
    std::vector<uint8_t> data;
    std::string error;  // empty: read
    uint64_t host_ns = 0;  // the host's time for the read (the trace's)
    std::atomic<bool> dropped{false};
    std::mutex lock;
    std::condition_variable ready;
    bool done = false;  // under lock
    uint32_t trouble = 0;  // under lock: while the disc can't be read, the drive state the game is told (kNoDisk...)
};

// One reader thread, one fetch at a time in the order the drive starts them. A read that
// fails is tried again: a disc image on a network or USB drive can stop answering for a moment
// (a drive spinning up, a network hiccup). The game waits, as the console's drive retries a bad
// sector. Still failing after the quick tries (0.7 s), the drive tells the game what a console's
// would, and the game shows its own disc message: no disc while the image is gone (the USB drive
// pulled out, the file moved), the wrong disc if another game's is found in its place, else that
// the disc can't be read; the image is opened again and the read tried every second until it
// reads, and the game goes on from where it was. (It stopped with an error after 6 s, the image
// put back too late.) A read past the image's end can't come right, and stops at once (complete()).
// Never destroyed: the thread is detached and may be waiting at exit (see os.cpp's clock).
void set_trouble(Fetch& f, uint32_t state) {
    {
        std::lock_guard l(f.lock);
        if (f.trouble == state) return;
        f.trouble = state;
    }
    f.ready.notify_all();
    wake_idle();  // (the guest's thread, idle, looks again)
}
// The disc again, from where it was opened: kEnd and the reopened disc if it is the game's, else
// what the drive says (no disc, the wrong one, or unreadable).
uint32_t reopen(std::optional<qilin::disc::Disc>& disc) {
    const qilin::disc::Disc& first = game_disc();
    std::error_code ec;
    if (!std::filesystem::exists(first.path(), ec)) return kNoDisk;
    auto again = qilin::disc::Disc::open(first.path());
    if (!again) return kRetry;
    if (again->header().game_id != first.header().game_id || again->header().revision != first.header().revision) return kWrongDisk;
    disc.emplace(std::move(*again));
    return kEnd;
}
void read_with_trouble(Fetch& f, std::optional<qilin::disc::Disc>& reopened) {
    const auto disc = [&]() -> const qilin::disc::Disc& { return reopened ? *reopened : game_disc(); };
    f.data.resize(f.length);
    auto read = disc().read(f.offset, std::span(f.data));
    if (!read && f.offset + f.length > disc().size()) {  // (past its end: no try makes it right)
        f.error = read.error();
        return;
    }
    unsigned tries = 0;
    for (; !read && tries < 3 && !f.dropped.load(std::memory_order_relaxed); ++tries) {
        rt::log("DVD read of %u bytes at %08llX failed (%s): trying again", f.length, static_cast<unsigned long long>(f.offset),
                read.error().c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(100u << tries));  // 0.1 s, then twice as long each time
        read = disc().read(f.offset, std::span(f.data));
    }
    uint32_t said = kEnd;
    while (!read && !f.dropped.load(std::memory_order_relaxed)) {
        uint32_t state = reopen(reopened);
        if (state == kEnd) {
            read = disc().read(f.offset, std::span(f.data));
            if (read) break;
            state = kRetry;
        }
        if (state != said)
            rt::log("DVD read of %u bytes at %08llX: %s (%s): the game is told, and it is tried again every second", f.length,
                    static_cast<unsigned long long>(f.offset),
                    state == kNoDisk ? "the disc image is gone" : state == kWrongDisk ? "another disc is in its place" : "the disc can't be read",
                    read ? "" : read.error().c_str());
        said = state;
        set_trouble(f, state);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    // Said too when a retry got the bytes: the log then shows a passing hiccup (the drive the image
    // is on), not only the failures, which read as if the game had stopped there.
    if (read && (tries || said != kEnd))
        rt::log("DVD read of %u bytes at %08llX read %s: the game carries on", f.length, static_cast<unsigned long long>(f.offset),
                said != kEnd ? "with the disc back" : "on a retry");
    if (!read && f.error.empty()) f.error = read.error();
}
struct Reader {
    std::mutex lock;
    std::condition_variable wake;
    std::deque<std::shared_ptr<Fetch>> queue;  // under lock
};
Reader& reader() {
    static Reader& r = [] () -> Reader& {
        Reader& made = *new Reader;
        rt::needed_thread("reading the disc", [&made] {
            std::optional<qilin::disc::Disc> reopened;  // the disc opened again after it was lost (read_with_trouble)
            // Ahead of background work: on a loaded machine (shader compiles on every core) a
            // fetch behind them would make complete() wait, and the game's thread with it.
            set_this_thread_priority(Priority::high);
            for (;;) {
                std::shared_ptr<Fetch> f;
                {
                    std::unique_lock l(made.lock);
                    made.wake.wait(l, [&] { return !made.queue.empty(); });
                    f = std::move(made.queue.front());
                    made.queue.pop_front();
                }
                if (!f->dropped.load(std::memory_order_relaxed)) {
                    const auto began = std::chrono::steady_clock::now();
                    read_with_trouble(*f, reopened);
                    f->host_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
                }
                {
                    std::lock_guard l(f->lock);
                    f->done = true;
                }
                f->ready.notify_all();
                wake_idle();  // (a completion put off for these bytes is looked at again)
            }
        }).detach();
        return made;
    }();
    return r;
}
std::shared_ptr<Fetch> fetch(uint64_t offset, uint32_t length) {
    auto f = std::make_shared<Fetch>();
    f->offset = offset, f->length = length;
    Reader& r = reader();
    {
        std::lock_guard l(r.lock);
        r.queue.push_back(f);
    }
    r.wake.notify_one();
    return f;
}

struct Command {
    uint32_t block;
    uint32_t callback;  // guest (result, block), or 0
    int32_t priority;
};
std::deque<Command> g_waiting;
Command g_executing{};
std::shared_ptr<Fetch> g_fetch;  // the executing command's bytes
uint64_t g_due_at = 0;          // the drive's own end for the running read, before any wait for the host
uint64_t g_read_waited_ns = 0;  // what the game's thread has waited for the running read's bytes
bool g_read_looked = false;     // its completion found them not there yet: looked at again without waiting
bool g_busy = false, g_completion_posted = false;
// While the finished command's callbacks run, the SDK's executing block is its dummy (a read's end:
// 801DDF6C, its callback at 801DDF90): a read queued from them waits (issueCommand starts one only
// with the drive idle), and the best one waiting starts after them (stateReady, 801DD718, at 801DDF94).
bool g_finishing = false;
uint64_t g_serial = 0;   // of the command running: a completion posted for one cancelled since finds another
uint64_t g_done_at = 0;  // time base
uint64_t g_head = 0;     // where the last read ended on the disc
// DVDCancelAsync of the command running (801DE8B8): the SDK's Canceling flag (-23256(r13)) and
// CancelCallback (-23252(r13)). The drive is told to stop; the command stays busy until its next
// interrupt, which ends it as cancelled.
bool g_canceling = false;
uint32_t g_cancel_callback = 0;
// The running command's disc error (kNoDisk, kWrongDisk, kRetry), or 0: what its block and the drive's
// status say while the reader thread waits for the disc (read_with_trouble).
uint32_t g_trouble = 0;

// How long a read takes. The drive turns at a constant rate, so data passes
// faster towards the outer edge: 2 MiB/s at the start of the disc to 3.125
// MiB/s at the end of a full one (Dolphin's figures for the GameCube's drive),
// taken here as linear in the offset. Moving the head costs a seek: 20 ms and
// up to 100 ms more with the distance. The player's disc speed (os.hpp's
// g_disc_speed, asked as each read starts), or BILLY_DVD_SPEED=<n> (for tests),
// divides both; 0: no time but the host's. Faster than the console's, a read
// still takes half a millisecond: its caller goes on for a few instructions
// after asking (it notes the read as under way), and none may end before that.
constexpr uint64_t kLeastRead = kTimerHz / 2000;
double drive_speed() {
    static const double asked = [] {
        const auto value = rt::env_finite_real("BILLY_DVD_SPEED");
        return value && *value >= 0.0 ? *value : -1.0;
    }();
    return asked >= 0.0 ? asked : double(g_disc_speed.load(std::memory_order_relaxed));
}
uint64_t read_deadline(uint64_t now, uint64_t offset, uint32_t length) {
    const double speed = drive_speed();
    if (speed == 0.0) return now + kLeastRead;
    constexpr double kFullDisc = double(qilin::disc::kDiscSize), kMiB = 1048576.0;
    const double rate = (2.0 + 1.125 * std::min(1.0, double(offset) / kFullDisc)) * kMiB;
    const double distance = offset > g_head ? double(offset - g_head) : double(g_head - offset);
    const double seek = distance < 32768.0 ? 0.0 : 0.020 + 0.100 * std::min(1.0, distance / kFullDisc);
    const double normal_ticks = (seek + double(length) / rate) * double(kTimerHz);
    const double adjusted_ticks = speed > 1.0 ? std::max(normal_ticks / speed, double(kLeastRead)) : normal_ticks / speed;
    const uint64_t available = UINT64_MAX - now;  // UINT64_MAX means no pending timer.
    if (adjusted_ticks < 0x1p64) {
        const auto ticks = static_cast<uint64_t>(adjusted_ticks);
        if (ticks < available) return now + ticks;
    }
    const auto fallback = static_cast<uint64_t>(normal_ticks);
    return fallback < available ? now + fallback : UINT64_MAX - 1;
}

void start_next() {
    if (g_busy || g_finishing || g_waiting.empty()) return;
    g_executing = g_waiting.front();
    g_waiting.pop_front();
    g_busy = true;
    g_completion_posted = false;
    g_trouble = 0;
    ++g_serial;
    const uint32_t b = g_executing.block;
    rt::poke32(b + kState, kBusy);
    g_fetch = fetch(rt::peek32(b + kOffset), rt::peek32(b + kLength));
    g_read_waited_ns = 0, g_read_looked = false;
    g_done_at = g_due_at = read_deadline(time_base(), rt::peek32(b + kOffset), rt::peek32(b + kLength));
    note_deadline(g_done_at);  // the poll clock
    wake_idle();
}

// Whether a completion waits for the host's read however long it takes, the game's threads
// standing still meanwhile: always in a deterministic run (an end put off by the host's time would
// differ from run to run), and with BILLY_DVD_HOST_WAIT=1 (the old behaviour, for comparing, and
// for tests whose clock is their own).
bool host_wait() {
    static const bool asked = [] {
        const char* e = std::getenv("BILLY_DVD_HOST_WAIT");
        return e && *e == '1';
    }();
    return asked || deterministic();
}

// The host's reads and what the game's thread waited of them. BILLY_DVD_TRACE=1: each read said,
// with the totals so far.
struct HostReads {
    uint64_t reads = 0, bytes = 0, host_ns = 0, worst_ns = 0, waited_ns = 0, worst_wait_ns = 0, late = 0, late_ticks = 0;
};
HostReads g_host_reads;
void note_host_read(const Fetch& f, uint64_t waited_ns, uint64_t late_ticks) {
    static const bool trace = [] {
        const char* e = std::getenv("BILLY_DVD_TRACE");
        return e && *e && *e != '0';
    }();
    HostReads& h = g_host_reads;
    ++h.reads, h.bytes += f.length, h.host_ns += f.host_ns, h.worst_ns = std::max(h.worst_ns, f.host_ns);
    h.waited_ns += waited_ns, h.worst_wait_ns = std::max(h.worst_wait_ns, waited_ns);
    h.late += late_ticks != 0, h.late_ticks += late_ticks;
    if (trace)
        rt::log("DVD: host read of %u bytes at %08llX: %.3f ms, the game waited %.3f ms, %.3f ms after the drive's time; %llu reads, "
                "%.1f MB, %.1f ms reading (worst %.2f), %.1f ms waited (worst %.2f), %llu late by %.1f ms in all",
                f.length, static_cast<unsigned long long>(f.offset), double(f.host_ns) / 1e6, double(waited_ns) / 1e6,
                double(late_ticks) * 1e3 / double(kTimerHz), static_cast<unsigned long long>(h.reads), double(h.bytes) / 1048576.0,
                double(h.host_ns) / 1e6, double(h.worst_ns) / 1e6, double(h.waited_ns) / 1e6, double(h.worst_wait_ns) / 1e6,
                static_cast<unsigned long long>(h.late), double(h.late_ticks) * 1e3 / double(kTimerHz));
}

// `drive`: the command the drive was running, whose end starts the next one after the callbacks
// (the read's, then a cancel's), as the SDK's stateReady comes after them.
void finish(Cpu& c, const Command& cmd, uint32_t state, int32_t result, bool drive, uint32_t cancel_callback = 0) {
    rt::poke32(cmd.block + kState, state);
    if (cmd.callback || cancel_callback) {
        // The SDK calls it from the drive's interrupt, interrupts off. A cancel
        // comes here from the caller's own thread: off for the callback there
        // too, so nothing is delivered (and no thread switched to) inside it.
        // A cancel made from inside a read's callback (of another block, waiting) finishes inside
        // this one: the drive stays the dummy's until the outer callback is over. (It was the
        // drive's again after the inner one, and a read the outer callback queued then started
        // before its callback had returned.)
        const bool enabled = interrupts_enabled(), was_finishing = g_finishing;
        set_interrupts_enabled(false);
        g_finishing = was_finishing || drive;
        if (cmd.callback) guest_callback(c, cmd.callback, static_cast<uint32_t>(result), cmd.block);
        if (cancel_callback) guest_callback(c, cancel_callback, 0, cmd.block);
        g_finishing = was_finishing;
        set_interrupts_enabled(enabled);
    }
    if (drive) start_next();
    wake_all(c, kSyncQueue);
}

void stop_cancelled(Cpu& c);
void complete(Cpu& c, uint64_t serial) {  // as an interrupt
    if (!g_busy || serial != g_serial) return;  // cancelled since
    if (g_canceling) return stop_cancelled(c);
    g_completion_posted = false;
    const Command cmd = g_executing;
    const uint32_t b = cmd.block, offset = rt::peek32(b + kOffset), length = rt::peek32(b + kLength), addr = rt::peek32(b + kAddr);
    // The drive's DMA takes a physical address: a buffer named by its uncached mirror (0xC0000000) or
    // physically is the same memory as its cached view, where the bytes are put.
    const uint32_t physical = addr & 0x0FFFFFFFu, view = addr >> 28;
    if ((view != 0x0 && view != 0x8 && view != 0xC) || uint64_t{physical} + length > 0x01800000u)
        rt::fatal(&c, "DVD read of %u bytes to %08X, outside memory", length, addr);
    const uint32_t to = 0x80000000u | physical;
    // The bytes, which the reader thread has had the drive's time to fetch. A host slower than the
    // drive (a disc image on a hard disk, not yet in the system's cache) makes the drive's end
    // later, as a slower drive's would be: the game's threads run on meanwhile. (The completion
    // waited for the read here, and every guest thread stood still for it, the sound and the
    // frames with them.) Waited for a millisecond at most the first time, then looked at every half
    // millisecond (and when the reader is done) without waiting; one command at a time, so the
    // order the reads end in is the same. While the disc can't be read, the block and the drive say
    // so (the game's disc message) and the command stays running: looked at again a tenth of a
    // second on.
    {
        const auto began = std::chrono::steady_clock::now();
        std::unique_lock l(g_fetch->lock);
        const auto there = [&] { return g_fetch->done || g_fetch->trouble != 0; };
        if (host_wait()) {
            const DetHostWait fetching;
            g_fetch->ready.wait(l, there);
        } else {
            (void)g_fetch->ready.wait_for(l, std::chrono::milliseconds(g_read_looked ? 0 : 1), there);  // (looked at below)
        }
        g_read_waited_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
        if (!g_fetch->done && g_fetch->trouble == 0) {  // (the host still reading)
            g_read_looked = true;
            g_done_at = time_base() + kTimerHz / 2000;
            note_deadline(g_done_at);
            return;
        }
        if (!g_fetch->done) {
            if (g_trouble != g_fetch->trouble) {
                g_trouble = g_fetch->trouble;
                rt::poke32(b + kState, g_trouble);
                rt::log("DVD: the drive reports %s to the game", g_trouble == kNoDisk ? "no disc" : g_trouble == kWrongDisk ? "the wrong disc" : "a disc it can't read");
            }
            g_done_at = time_base() + kTimerHz / 10;
            note_deadline(g_done_at);
            return;
        }
    }
    if (g_trouble) {
        g_trouble = 0;
        rt::poke32(b + kState, kBusy);
        rt::log("DVD: the disc reads again");
    }
    const std::shared_ptr<Fetch> f = std::move(g_fetch);
    if (f->offset != offset || f->length != length)
        rt::fatal(&c, "DVD read: its block (%08X) changed in flight, from %u bytes at %08llX to %u at %08X", b, f->length,
                  static_cast<unsigned long long>(f->offset), length, offset);
    {
        const uint64_t now = time_base();
        note_host_read(*f, g_read_waited_ns, now > g_due_at ? now - g_due_at : 0);
        g_read_waited_ns = 0, g_read_looked = false;
    }
    if (!f->error.empty())
        rt::fatal(&c, "DVD read of %u bytes at %08X: %s (past the end of the disc image: a trimmed or damaged image)", length, offset,
                  f->error.c_str());
    if (length) std::memcpy(rt::guest_ptr(to), f->data.data(), length);  // (a read of nothing has no bytes: no null source)
    g_head = uint64_t{offset} + length;
    rt::poke32(b + kTransferred, length);
    g_busy = false;
    finish(c, cmd, kEnd, static_cast<int32_t>(length), true);
}

void poll_drive() {
    if (g_busy && !g_completion_posted && time_base() >= g_done_at) {
        g_completion_posted = true;
        post_interrupt([serial = g_serial](Cpu& c) { complete(c, serial); });
    }
}

// DVDReadAbsAsyncPrio: queue a read by disc offset.
void queue_read(uint32_t block, uint32_t addr, uint32_t length, uint32_t offset, uint32_t callback, int32_t priority) {
    rt::poke32(block + kCommand, 1);
    rt::poke32(block + kAddr, addr);
    rt::poke32(block + kLength, length);
    rt::poke32(block + kOffset, offset);
    rt::poke32(block + kTransferred, 0);
    rt::poke32(block + kCallback, callback);
    rt::poke32(block + kState, kWaiting);
    auto at = g_waiting.begin();
    while (at != g_waiting.end() && at->priority <= priority) ++at;  // first come first served within a priority
    g_waiting.insert(at, {block, callback, priority});
    start_next();
}

// The bounds DVDReadPrio and DVDReadAsyncPrio check (they panic outside them):
// the offset inside the file or at its end (0 <= offset <= length: a read of an
// empty file, or of nothing at the end, is allowed), the end within the file
// rounded up to the drive's 32 bytes.
void check_bounds(Cpu& c, const char* who, uint32_t fi, uint32_t length, uint32_t offset) {
    const uint32_t size = rt::peek32(fi + kFileLength);
    if (offset > size) rt::fatal(&c, "%s: offset %u is outside the file (%u bytes)", who, offset, size);
    if (uint64_t{offset} + length >= uint64_t{size} + 32) rt::fatal(&c, "%s: %u bytes at %u run past the file's end (%u bytes)", who, length, offset, size);
}

// ---- the API
void DVDInit(Cpu&) {  // OSInit calls it, and the game again
    static bool done = false;
    if (done) return;
    done = true;
    add_timer_source(poll_drive, [] { return g_busy && !g_completion_posted ? g_done_at : UINT64_MAX; });
}

void DVDConvertPathToEntrynum(Cpu& c) {
    c.r[3] = static_cast<uint32_t>(path_to_entry(reinterpret_cast<const char*>(rt::guest_ptr(c.r[3]))));
}

// The last file opened and when (steady clock, ns), for the watchdog's report of a game that
// stands still (dvd_last_open: any thread).
std::atomic<int32_t> g_last_opened{-1};
std::atomic<int64_t> g_last_opened_ns{0};
int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool open_entry(uint32_t n, uint32_t fi) {
    const auto& entries = fst();
    if (n >= entries.size() || entries[n].directory) return false;
    static const bool say = std::getenv("BILLY_DVD_LOG") != nullptr;  // development: which files the game opens, and when
    static const uint64_t first = time_base();
    if (say) rt::log("DVD: %.2f s: opens %s (%u bytes)", double(time_base() - first) / double(kTimerHz), entries[n].path.c_str(), entries[n].size);
    g_last_opened_ns.store(steady_ns(), std::memory_order_relaxed);
    g_last_opened.store(static_cast<int32_t>(n), std::memory_order_release);
    rt::poke32(fi + kFileStart, entries[n].offset);
    rt::poke32(fi + kFileLength, entries[n].size);
    rt::poke32(fi + kTransferred, 0);
    rt::poke32(fi + kFileCallback, 0);
    rt::poke32(fi + kState, kEnd);
    return true;
}
void DVDOpen(Cpu& c) {  // (path, fileInfo) -> TRUE, or FALSE if there's no such file
    const char* path = reinterpret_cast<const char*>(rt::guest_ptr(c.r[3]));
    const int32_t n = path_to_entry(path);
    if (n < 0) rt::log("DVDOpen: there's no %s on the disc", path);
    else if (fst()[static_cast<uint32_t>(n)].directory) rt::log("DVDOpen: %s is a folder on the disc, not a file", path);
    c.r[3] = n >= 0 && open_entry(static_cast<uint32_t>(n), c.r[4]);
}

// The drive's interrupt after DVDCancelAsync stopped the command running, as the SDK's
// (801DCECC): the block reads as cancelled, its callback hears -3, then the cancel's 0.
void stop_cancelled(Cpu& c) {
    const Command cmd = g_executing;
    const uint32_t cancel_callback = g_cancel_callback;
    g_busy = false;
    g_canceling = false;
    g_cancel_callback = 0;
    g_fetch->dropped.store(true, std::memory_order_relaxed);  // its bytes never reach the guest
    g_fetch.reset();
    finish(c, cmd, kCancelled, -3, true, cancel_callback);
}

// DVDCancel: take a command out of the queue, or stop the one running; its
// callback hears -3. Done at once, so there's nothing to wait for.
void cancel(Cpu& c, uint32_t block) {
    const uint32_t state = rt::peek32(block + kState);
    if (state == kWaiting) {
        for (auto it = g_waiting.begin(); it != g_waiting.end(); ++it)
            if (it->block == block) {
                const Command cmd = *it;
                g_waiting.erase(it);
                finish(c, cmd, kCancelled, -3, false);
                return;
            }
    } else if (g_busy && g_executing.block == block && !g_canceling) {  // (else DVDCancelAsync's stop ends it)
        // (Running, or held by a disc error: the SDK cancels one in an error state at once too.)
        const Command cmd = g_executing;
        g_busy = false;
        g_trouble = 0;
        g_fetch->dropped.store(true, std::memory_order_relaxed);  // its bytes never reach the guest
        g_fetch.reset();
        finish(c, cmd, kCancelled, -3, true);
    }
}
bool running(uint32_t block) { return g_busy && g_executing.block == block; }
void DVDCancel(Cpu& c) {  // (block) -> 0, or -1 while an asynchronous cancel of it is under way (801DEAE8)
    if (g_canceling && running(c.r[3])) {
        c.r[3] = 0xFFFFFFFFu;
        return;
    }
    cancel(c, c.r[3]);
    c.r[3] = 0;
}
// (block, callback(result, block)) -> TRUE. The read in flight is stopped at the drive's next
// interrupt (a moment later here): only then does its block read as cancelled, its callback hear
// -3 and the cancel's callback 0, in that order, as the SDK ends it (801DCECC); FALSE if a cancel of
// it is already under way (801DE8B8). Any other block at once, the callback hearing 0 interrupts
// off, as the game's DVDCancelAsync calls it (801DE898 for an ended, failed or cancelled block,
// 801DE928 after taking a waiting one out of the queue).
void DVDCancelAsync(Cpu& c) {
    const uint32_t block = c.r[3], callback = c.r[4];
    if (running(block) && !g_trouble) {  // (one held by a disc error ends at once, as below)
        if (g_canceling) {
            c.r[3] = 0;
            return;
        }
        g_canceling = true;
        g_cancel_callback = callback;
        run_after(1, [serial = g_serial](Cpu& cc) {
            if (g_busy && g_canceling && serial == g_serial) stop_cancelled(cc);
        });
        c.r[3] = 1;
        return;
    }
    cancel(c, block);
    if (callback) {
        const bool enabled = interrupts_enabled();
        set_interrupts_enabled(false);
        guest_callback(c, callback, 0, block);
        set_interrupts_enabled(enabled);
    }
    c.r[3] = 1;
}
// (block) -> the bytes moved so far. A read here moves its bytes at once when it's done, so
// what the block says (0 until then) is what the drive's length register would leave.
void DVDGetTransferredSize(Cpu& c) { c.r[3] = rt::peek32(c.r[3] + kTransferred); }
void DVDClose(Cpu& c) {  // (fileInfo) -> TRUE: cancels what the file still has going
    cancel(c, c.r[3]);
    c.r[3] = 1;
}

void DVDReadAsyncPrio(Cpu& c) {  // (fileInfo, addr, length, offset, callback, prio) -> TRUE
    const uint32_t fi = c.r[3];
    check_bounds(c, "DVDReadAsync", fi, c.r[5], c.r[6]);
    rt::poke32(fi + kFileCallback, c.r[7]);  // the SDK's own callback passes the result on to it: here it's called directly
    queue_read(fi, c.r[4], c.r[5], rt::peek32(fi + kFileStart) + c.r[6], c.r[7], static_cast<int32_t>(c.r[8]));
    c.r[3] = 1;
}

void DVDReadPrio(Cpu& c) {  // (fileInfo, addr, length, offset, prio) -> bytes read, -1 on a fatal error, -3 if cancelled
    const uint32_t fi = c.r[3];
    check_bounds(c, "DVDRead", fi, c.r[5], c.r[6]);
    queue_read(fi, c.r[4], c.r[5], rt::peek32(fi + kFileStart) + c.r[6], 0, static_cast<int32_t>(c.r[7]));
    for (;;) {
        const uint32_t state = rt::peek32(fi + kState);
        if (state == kEnd) {
            c.r[3] = rt::peek32(fi + kTransferred);
            return;
        }
        if (state == kFatal || state == kCancelled) {
            c.r[3] = state == kFatal ? 0xFFFFFFFFu : 0xFFFFFFFDu;
            return;
        }
        wait_on(c, kSyncQueue);
    }
}

void DVDGetCommandBlockStatus(Cpu& c) {
    status_poll(c, c.r[3]);  // a polling loop: let a pending completion arrive, or wait for it
    const uint32_t s = rt::peek32(c.r[3] + kState);
    c.r[3] = s == 3 ? 1 : s;  // DVD_STATE_COVER_CLOSED reads as busy
}

// The running command's state, as the SDK's (DVDGetCommandBlockStatus of the one executing): busy,
// or the disc error it is held by; idle (or between a command's end and the next) DVD_STATE_END.
// (Busy or not was all it said, and the game's disc message never came up.)
void DVDGetDriveStatus(Cpu& c) {
    status_poll(c);
    const uint32_t s = g_busy && !g_finishing ? rt::peek32(g_executing.block + kState) : kEnd;
    c.r[3] = s == kCoverClosed ? kBusy : s;
}
// FALSE while the running command is held by a disc error (the SDK's switch on its state), else the
// game's disc is in the drive.
void DVDCheckDisk(Cpu& c) { c.r[3] = g_busy && disc_error(rt::peek32(g_executing.block + kState)) ? 0 : 1; }
void DVDGetCurrentDiskID(Cpu& c) { c.r[3] = 0x80000000u; }  // where the boot ROM read it to

}  // namespace

std::string dvd_last_open() {
    const int32_t n = g_last_opened.load(std::memory_order_acquire);
    if (n < 0) return "the game has opened no file on the disc yet";
    char text[512];
    std::snprintf(text, sizeof text, "the last file the game opened: %s, %.1f s ago", fst()[static_cast<size_t>(n)].path.c_str(),
                  double(steady_ns() - g_last_opened_ns.load(std::memory_order_relaxed)) / 1e9);
    return text;
}

void log_dvd_state() {
    if (!g_busy) {
        rt::log("DVD: the drive is idle, %zu reads waiting", g_waiting.size());
        return;
    }
    const uint32_t b = g_executing.block;
    const uint64_t now = time_base();
    if (g_trouble) {
        rt::log("DVD: the drive's read of %u bytes at %08X waits for the disc (state %u told to the game); %zu more waiting",
                rt::peek32(b + kLength), rt::peek32(b + kOffset), g_trouble, g_waiting.size());
        return;
    }
    rt::log("DVD: the drive reads %u bytes at %08X, due %s%.3f s%s; %zu more waiting", rt::peek32(b + kLength), rt::peek32(b + kOffset),
            g_done_at >= now ? "in " : "", double(g_done_at >= now ? g_done_at - now : now - g_done_at) / double(kTimerHz),
            g_done_at >= now ? "" : " ago", g_waiting.size());
}

namespace {

const build::Native kReplacements[] = {
    // dvdfs.c
    {"DVDConvertPathToEntrynum", DVDConvertPathToEntrynum},
    {"DVDOpen", DVDOpen},
    {"DVDClose", DVDClose},
    {"DVDReadAsyncPrio", DVDReadAsyncPrio},
    {"DVDReadPrio", DVDReadPrio},
    // dvd.c
    {"DVDInit", DVDInit},
    {"DVDGetCommandBlockStatus", DVDGetCommandBlockStatus},
    {"DVDGetDriveStatus", DVDGetDriveStatus},
    {"DVDCancel", DVDCancel},
    {"DVDCancelAsync", DVDCancelAsync},
    {"DVDGetTransferredSize", DVDGetTransferredSize},
    {"DVDGetCurrentDiskID", DVDGetCurrentDiskID},
    {"DVDCheckDisk", DVDCheckDisk},
};

}  // namespace

std::span<const rt::Provided> dvd_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

}  // namespace billy
