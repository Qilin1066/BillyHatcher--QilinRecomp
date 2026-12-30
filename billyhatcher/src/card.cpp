// The memory card library's replacements (dolphin/card): the cards in slots A
// and B, each a folder under this port's user folder (host/paths.hpp):
// <user folder>/card-a and card-b. Slot A always holds a card (its folder is
// made at the first start); slot B holds one while a card-b folder exists.
//
// A card is the 251-block one: 16 megabits in 8 KiB sectors, five of them the
// card's own, 127 files at most: the commonest card of its day, with 8 KiB
// sectors as the game asks.
//
// Each file on the card is one host file in the standard .gci form, so it can
// be given to an emulator or a card manager as it is, and one from there can
// be dropped into the folder: the file's 64-byte directory entry as the card
// stores it (below), then its blocks. The host file's name is the game code,
// the maker code and the card file's name (bytes a host name can't hold as
// %XX), but only the entry inside says what the file is.
//
// Every change is written whole to a copy beside the file, flushed, and
// swapped in with one rename, so a crash or power cut leaves the save as it
// was. The first change after a file is opened, and a delete or format, first
// keep the old file in the save history (save_history.hpp). Copies left by a
// stop mid-write are deleted when the card is next looked at.
//
// The API is the SDK's, results and all. A call that would use the card
// takes the time a card takes (rough figures, below): the asynchronous forms
// (all of Billy Hatcher's card calls that use the card) return and call back
// as an interrupt; the synchronous ones sleep the calling thread. A read
// fills the guest's buffer when the call is made; a change reaches the host
// file when the card's time is over, and only if the card is still in: one
// pulled out meanwhile ends the call with NOCARD, as the SDK's does, and the
// files stay as they were (a real card would hold the sectors written so far).
#include <algorithm>
#include <exception>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "build.hpp"
#include "boot.hpp"
#include "card.hpp"
#include "card_copies.hpp"
#include "later.hpp"
#include "os.hpp"
#include "save_history.hpp"
#include "threads.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/writes_under_way.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;
namespace fs = std::filesystem;
namespace copies = qilin::card_copies;

namespace {

// CARD_RESULT_* (card.h).
constexpr int32_t kReady = 0, kBusy = -1, kNoCard = -3, kNoFile = -4, kIoError = -5, kExist = -7, kNoEnt = -8,
                  kInsSpace = -9, kNoPerm = -10, kLimit = -11, kNameTooLong = -12, kFatal = -128;
constexpr uint32_t kSlots = 2, kMaxFiles = 127, kNameLength = 32, kSegment = 512;
constexpr uint32_t kDiscId = 0x80000000u;  // the disc's game code (4 bytes) and maker code (2)
constexpr uint32_t kWaitKey = 0x00CA4D00u;  // + slot: where a synchronous call's thread sleeps (threads.hpp)

// A file's directory entry, as the card and a .gci file hold it (big-endian).
constexpr size_t kEntrySize = 64;
constexpr size_t kGame = 0x00, kBannerFormat = 0x07, kName = 0x08, kTime = 0x28, kIconAddr = 0x2C, kIconFormat = 0x30,
                 kIconSpeed = 0x32, kPermission = 0x34, kFirstBlock = 0x36, kBlocks = 0x38,  // (0x35: how often it was copied)
                 kCommentAddr = 0x3C;
constexpr uint8_t kPublic = 0x04;  // CARD_ATTR_PUBLIC
constexpr const char* kSuffix = ".gci";
constexpr const char* kTempSuffix = ".tmp";

// CARDStat (0x6C bytes): what CARDGetStatus fills and CARDSetStatusAsync takes.
constexpr uint32_t kStatLength = 0x20, kStatTime = 0x24, kStatGame = 0x28, kStatBannerFormat = 0x2E, kStatIconAddr = 0x30,
                   kStatIconFormat = 0x34, kStatIconSpeed = 0x36, kStatCommentAddr = 0x38, kStatOffsetBanner = 0x3C,
                   kStatOffsetBannerTlut = 0x40, kStatOffsetIcon = 0x44, kStatOffsetIconTlut = 0x64, kStatOffsetData = 0x68;
// CARDFileInfo: chan, fileNo, offset, length, iBlock.
constexpr uint32_t kInfoChan = 0, kInfoFile = 4, kInfoOffset = 8, kInfoLength = 12, kInfoBlock = 16;

// How long the card takes. Rough: a sector is read in about 5 ms; writing one
// (an erase, then 64 pages) takes about 150 ms, and so does each of the
// card's own sectors a change rewrites (the directory, the block map);
// mounting unlocks the card and reads its five system sectors. Not measured.
uint64_t ms(uint64_t n) { return ticks_from_us(n * 1000); }
uint64_t read_ticks(uint32_t bytes) { return ms(1) + ticks_from_us(uint64_t{bytes} * 5000 / kCardSectorSize); }
uint64_t write_ticks(uint32_t sectors) { return ms(150) * sectors; }
uint64_t mount_ticks() { return ms(300); }

struct Entry {
    fs::path host;
    std::array<uint8_t, kEntrySize> e{};
    bool kept = false;  // its old contents are in the save history since it was last opened
};
struct Card {
    bool mounted = false, busy = false;
    bool writing = false;  // the card's own thread is at its files (post_to_card): its directory is that thread's
    int32_t result = kReady;  // what CARDGetResultCode answers: BUSY while a call is under way
    uint64_t probe_busy_until = 0;  // a probe says BUSY until the mount has read the card's ID; then it answers
    bool mount_done = false;  // the last mount has ended READY: only then is a card pulled out told to the detach callback
    uint32_t detach = 0;
    std::array<std::optional<Entry>, kMaxFiles> dir;
    // Files in its folder the last look couldn't read as another program held them (or they may not be
    // read): each may be a save the game doesn't see, so no new one is made in its place (do_create).
    std::vector<fs::path> held;
};
std::array<Card, kSlots> g_cards;
fs::path g_user;
// For the main thread's quit (card_saving): the calls that change a card under way, and when the
// last of them ended, by the game's clock. (By the host's, a game parked by the menu between two
// writes of one save was taken for done with it half a second later.)
std::atomic<unsigned> g_changes_under_way{0};
constexpr uint64_t kNoChange = ~uint64_t{0};
std::atomic<uint64_t> g_last_change{kNoChange};
void change_begins() { g_changes_under_way.fetch_add(1); }
void change_ends() {
    g_last_change.store(time_base());
    g_changes_under_way.fetch_sub(1);
}

std::string lower_ascii(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

uint16_t get16(const Entry& f, size_t at) { return static_cast<uint16_t>(f.e[at] << 8 | f.e[at + 1]); }
uint32_t get32(const Entry& f, size_t at) { return uint32_t{get16(f, at)} << 16 | get16(f, at + 2); }
void put16(Entry& f, size_t at, uint16_t v) { f.e[at] = static_cast<uint8_t>(v >> 8), f.e[at + 1] = static_cast<uint8_t>(v); }
void put32(Entry& f, size_t at, uint32_t v) { put16(f, at, static_cast<uint16_t>(v >> 16)), put16(f, at + 2, static_cast<uint16_t>(v)); }
uint32_t blocks_of(const Entry& f) { return get16(f, kBlocks); }

const fs::path& user() {
    if (g_user.empty()) g_user = card_data_folder(qilin::host::user_folder());
    return g_user;
}

// What went wrong with a save on the host (a full disk, a file held open), for the player: the game
// itself only says its save failed, and the reason was in billy.log alone (take_card_problem).
std::mutex g_problem_lock;
std::string g_problem;  // under g_problem_lock
// Added to what is still to be shown: two in one go (a save and its delete failing, two saves
// dropped in) showed the last alone. Kept to a few lines, the newest.
void tell_player(const std::string& text) {
    const std::lock_guard l(g_problem_lock);
    if (g_problem.find(text) != std::string::npos) return;
    g_problem = g_problem.empty() ? text : g_problem + "\n" + text;
    for (size_t lines = std::count(g_problem.begin(), g_problem.end(), '\n'); lines >= 4; --lines) g_problem.erase(0, g_problem.find('\n') + 1);
}
// Said once a run for each file and reason: a save dropped into the folder that the card can't take
// is looked at again at every mount, and the game mounts its card at every save.
std::mutex g_told_lock;
std::vector<std::string> g_told;  // under g_told_lock
bool first_time(const std::string& what) {
    const std::lock_guard hold(g_told_lock);
    if (std::find(g_told.begin(), g_told.end(), what) != g_told.end()) return false;
    g_told.push_back(what);
    return true;
}

FILE* open_file(const fs::path& p, const char* mode) {
#if defined(_WIN32)
    const std::wstring wide(mode, mode + std::strlen(mode));
    return _wfopen(p.c_str(), wide.c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}
bool read_whole(const fs::path& p, std::vector<uint8_t>& out) {
    FILE* f = rt::open_file_waiting(p, "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out.insert(out.end(), buf, buf + n);
    const bool ok = !std::ferror(f);
    return std::fclose(f) == 0 && ok;
}
// A card file is this program's to replace or delete whatever its own permissions: a save copied in
// read-only (from a disc, an archive, another computer's share) couldn't be saved over on Windows,
// whose rename and delete refuse a read-only file, and the game said only that the save failed.
void make_writable(const fs::path& file) {
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (!ec && fs::is_regular_file(status) && (status.permissions() & fs::perms::owner_write) == fs::perms::none)
        fs::permissions(file, fs::perms::owner_write, fs::perm_options::add, ec);
}
bool remove_file(const fs::path& file, std::error_code& ec) {
    make_writable(file);
    return fs::remove(file, ec) && !ec;
}
// `image` becomes the file at `target`: complete, or not at all.
bool replace_file(const fs::path& target, const std::vector<uint8_t>& image) {
    rt::write_posted();
    const rt::WriteRunning running;  // (a crash on another thread waits for it)
    fs::path temporary = target;
    temporary += kTempSuffix;
    std::error_code ec;
    make_writable(target);
    FILE* f = open_file(temporary, "wb");
    if (!f) return false;
    bool ok = std::fwrite(image.data(), 1, image.size(), f) == image.size();
    ok = rt::sync_file(f) && ok;
    ok = std::fclose(f) == 0 && ok;
    if (ok) rt::rename_file(temporary, target, ec);
    if (!ok || ec) {
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

// The files that are this game's: the disc's game and maker codes, or another region's release
// of the same game (the build's card_game_codes: GEZE, GEZP, GEZJ), so one save serves every
// release; a file of the disc's own region is preferred where both are there (find). The game
// sees such a file as its own (CARDGetStatus), and it keeps its code when written to.
bool own_region(const Entry& f) { return std::memcmp(f.e.data(), rt::guest_ptr(kDiscId), 6) == 0; }
bool own(const Entry& f) {
    if (own_region(f)) return true;
    const auto* disc = reinterpret_cast<const char*>(rt::guest_ptr(kDiscId));
    return build::current().shares_card_file(f.e.data(), std::string_view(disc + 4, 2));
}
// As the SDK compares a name (__CARDCompareFileName): byte for byte up to the name's end, 32 bytes at
// most. What an entry holds after its name's NUL isn't compared: a .gci from another card manager can
// have anything there, and its save was never found by name. A name of more than 32 bytes matches none.
bool name_is(const Entry& f, const std::string& name) {
    for (size_t i = 0; i < kNameLength; ++i) {
        const auto asked = static_cast<uint8_t>(i < name.size() ? name[i] : '\0');
        if (f.e[kName + i] != asked) return false;
        if (asked == 0) return true;
    }
    return name.size() == kNameLength;
}
// Two entries naming the same file, by the same rule.
bool same_name(const Entry& a, const Entry& b) {
    for (size_t i = 0; i < kNameLength; ++i) {
        if (a.e[kName + i] != b.e[kName + i]) return false;
        if (a.e[kName + i] == 0) return true;
    }
    return true;
}
std::string host_name(const Entry& f) {
    std::string raw(reinterpret_cast<const char*>(f.e.data()), 6);
    raw += '-';
    for (size_t i = 0; i < kNameLength && f.e[kName + i]; ++i) raw += static_cast<char>(f.e[kName + i]);
    std::string out;
    for (const char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        const bool plain = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') ||
                           std::strchr(" !#$&'()+,-.;=@[]^_`{}~", ch) != nullptr;
        if (plain && ch != 0) {
            out += ch;
        } else {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", u);
            out += hex;
        }
    }
    return out;
}

// A card file's entry, read from its host file, or why it isn't one: one that can't be read, or
// whose size isn't what its entry says (cut short by a download, or another format with a header
// of its own), for a player who dropped a save in. A file another program holds is waited for as long as
// `patience` lasts; `unread` says why one that is there still gave no entry, so that nobody can tell what
// save it is.
std::optional<Entry> read_entry(const fs::path& p, std::string& why, copies::Patience& patience, copies::Unread& unread) {
    Entry f;
    f.host = p;
    FILE* in = patience.open(p);
    const bool read = in && std::fread(f.e.data(), 1, kEntrySize, in) == kEntrySize;
    const bool failed = !in || std::ferror(in) != 0;
    if (in) std::fclose(in);
    std::error_code ec;
    const uintmax_t size = fs::file_size(p, ec);
    unread = copies::Unread::no;
    if ((failed || ec) && ec != std::errc::no_such_file_or_directory)
        unread = rt::held_for_now(p) ? copies::Unread::held : copies::Unread::refused;
    const uint32_t blocks = blocks_of(f);
    if (read && !ec && f.e[kGame] != 0xFF && f.e[kGame] != 0 && blocks != 0 && size == kEntrySize + uintmax_t{blocks} * kCardSectorSize)
        return f;
    if (unread == copies::Unread::held) why = "another program has it open";
    else if (unread == copies::Unread::refused) why = "it can't be read (no right to, or a damaged disk): move it out of the folder";
    else if (!read && !ec && size < kEntrySize) why = "it is " + std::to_string(size) + " bytes, shorter than the entry";
    else if (!read || ec) why = "it can't be read";
    else if (f.e[kGame] == 0xFF || f.e[kGame] == 0 || blocks == 0) why = "its entry names no game, or no blocks";
    else
        why = "its entry says " + std::to_string(blocks) + " blocks, " + std::to_string(kEntrySize + uintmax_t{blocks} * kCardSectorSize) +
              " bytes with the entry, but it is " + std::to_string(size) + " bytes";
    return std::nullopt;
}
void say_not_a_card_file(const fs::path& p, const std::string& why) {
    if (!first_time("not a card file " + qilin::utf8_path(p) + why)) return;
    rt::log("saves: %s isn't a card file (.gci: a 64-byte entry and its 8 KiB blocks; %s): left alone", qilin::utf8_path(p).c_str(),
            why.c_str());
    tell_player("The memory card doesn't read " + qilin::utf8_path(p.filename()) + " (" + why + "): it is left in the folder as it is.");
}
// A save in the card's folder that the card leaves out (another copy of a save there, no room): in
// the log, and once on screen, where the game simply doesn't show it and it looked like a lost save.
void say_left_out(const fs::path& p, const std::string& why) {
    if (!first_time("left out " + qilin::utf8_path(p) + why)) return;
    rt::log("saves: %s %s: left out", qilin::utf8_path(p).c_str(), why.c_str());
    tell_player("The save " + qilin::utf8_path(p.filename()) + " isn't on the card: it " + why + ". The file is left as it is.");
}

bool import_dropped(uint32_t slot, const fs::path& p, fs::path& made);

// Two entries of one save: the game, the maker and the name.
bool same_save(const Entry& a, const Entry& b) { return std::memcmp(a.e.data() + kGame, b.e.data() + kGame, 6) == 0 && same_name(a, b); }
bool own_name(const Entry& f) { return copies::named_here(f.host, host_name(f)); }
// Of two copies of one save, whether `a` was written after `b`: by the files' times, or the times in their
// entries where the files' are the same (a folder copied whole).
bool newer(const Entry& a, const Entry& b) {
    const auto by = copies::written_after(a.host, b.host);
    return by != 0 ? by > 0 : get32(a, kTime) > get32(b, kTime);
}
// The files of a card in the order they take their place on it: of two copies of one save, the first has it.
// A file under the name this program gives it comes before one named elsewhere (a download beside the game's
// own). Between <name>.gci and <name>~2.gci, both this program's (an earlier version made a second when the
// first was held as the game started, and took the older one from then on), the one written last is it.
void order_copies(std::vector<Entry>& files) {
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.host < b.host; });
    const auto end = std::stable_partition(files.begin(), files.end(), own_name);
    std::stable_partition(files.begin(), end, [](const Entry& f) { return f.host.filename() == fs::path(host_name(f) + kSuffix); });
    for (auto f = files.begin(); f != end; ++f)
        for (auto other = std::next(f); other != end; ++other)
            if (same_save(*f, *other) && newer(*other, *f)) std::swap(*f, *other);
}
// What to say of a file that can't be read: once a run on screen, in the log each time.
void say_held(uint32_t slot, const fs::path& p) {
    rt::log("saves: %s can't be read (another program has it open?): the game doesn't see it, and no new save is made in its place",
            qilin::utf8_path(p).c_str());
    if (first_time("held " + qilin::utf8_path(p)))
        tell_player("Memory card " + std::string(1, char('A' + slot)) + ": the save " + qilin::utf8_path(p.filename()) +
                    " can't be opened (a virus scanner or cloud program may have it). It is safe, but the game doesn't see it "
                    "now: close the game and start it again in a moment. If it stays so, move that file out of the card's folder.");
}
// One that no waiting makes readable: the card goes on without it, as it could be anything.
void say_refused(uint32_t slot, const fs::path& p) {
    rt::log("saves: %s can't be read (no right to, or a damaged disk): the card is used without it", qilin::utf8_path(p).c_str());
    if (first_time("refused " + qilin::utf8_path(p)))
        tell_player("Memory card " + std::string(1, char('A' + slot)) + ": " + qilin::utf8_path(p.filename()) +
                    " can't be read (this program has no right to, or the disk is damaged), so the game plays without it. Move it out of " +
                    qilin::utf8_path(p.parent_path()) + ", or give yourself the right to read it if it is a save you want.");
}
// A file held just now that may be the save `f` would be made or taken as: nothing takes its place. `asked`: the
// name says it is that save, not only that it could be.
const fs::path* held_in_place(const std::vector<fs::path>& held, const Entry& f, bool asked) {
    const std::string name = host_name(f);
    for (const fs::path& p : held)
        if (asked ? copies::names_save(p, name) : copies::may_be_save(p, name)) return &p;
    return nullptr;
}

// What is in the folder now, as the card's directory. A file known from
// before keeps its number; a new one takes the lowest free. Files another program holds are waited
// for, `wait` for all of them together.
constexpr std::chrono::milliseconds kGameWaits{2000}, kMenuWaits{250};  // (the menu's is the thread that draws)
void scan(uint32_t slot, std::chrono::milliseconds wait = kGameWaits) {
    Card& k = g_cards[slot];
    const fs::path folder = card_folder(slot);
    std::error_code ec;
    std::vector<fs::path> found, foreign;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry;  // (one entry that can't be looked at mustn't end the listing: the saves after it would vanish)
        if (!it->is_regular_file(entry)) continue;
        // The extension in any case: a save exported by a card manager or copied from another system
        // can be SAVE.GCI, which was passed over without a word.
        const std::string extension = lower_ascii(qilin::utf8_path(it->path().extension()));
        if (it->path().extension() == kTempSuffix) {
            // Only this program's own copies (<file>.gci.tmp, replace_file): another .tmp a player or
            // another program keeps in the folder isn't ours to delete.
            if (lower_ascii(qilin::utf8_path(it->path().stem().extension())) != kSuffix) continue;
            rt::log("saves: a write to %s was cut short last time: the file before it is kept",
                    qilin::utf8_path(it->path().stem()).c_str());
            std::error_code gone;
            fs::remove(it->path(), gone);
        } else if (extension == kSuffix) {
            found.push_back(it->path());
        } else if (extension == ".gcs" || extension == ".sav") {
            // Other card managers' save formats (a header of their own before the .gci's): made a .gci
            // beside it, below, once the listing is done (the original renamed, kept).
            foreign.push_back(it->path());
        }
    }
    if (ec) {
        // The card would read as empty (or as missing the saves listed after the error), and the
        // game would offer a new save in place of the ones it can't see: the card is kept as last seen.
        rt::log("saves: the card folder %s can't be listed (%s): its saves are kept as last seen", qilin::utf8_path(folder).c_str(),
                ec.message().c_str());
        return;
    }
    std::sort(foreign.begin(), foreign.end());
    for (const fs::path& p : foreign)
        if (fs::path made; import_dropped(slot, p, made)) found.push_back(made);
    std::sort(found.begin(), found.end());
    std::array<bool, kMaxFiles> changed{};
    copies::Patience patience{k.held.empty() ? wait : std::min(wait, kMenuWaits)};  // (held at the last look too: no long wait each time)
    k.held.clear();
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        auto& f = k.dir[i];
        if (!f) continue;
        if (std::find(found.begin(), found.end(), f->host) == found.end()) {
            f.reset();
            continue;
        }
        // A file known from before is read again: one replaced while the card was out (another copy
        // of the save dropped in under the same name, a restore) was used with its old entry, whose
        // size no longer matched, and every read and write of it failed.
        std::string why;
        auto unread = copies::Unread::no;
        std::optional<Entry> now = read_entry(f->host, why, patience, unread);
        if (!now && unread != copies::Unread::no) {
            // Held by another program (a virus scanner, a sync client): it stays on the card as last seen.
            rt::log("saves: %s can't be read just now: its entry is kept as last seen", qilin::utf8_path(f->host).c_str());
        } else if (!now) {
            say_not_a_card_file(f->host, why);
            f.reset();
        } else if (now->e != f->e) {
            f->e = now->e;
            f->kept = false;
            changed[i] = true;
        }
    }
    // A file replaced so is checked as a new one is (below), against the files that stayed as they
    // were: one that now names another's save (a copy of it dropped over a different file) was
    // opened, written and deleted in place of it by turns, and one grown past the card's room left
    // a card holding more than its 251 blocks.
    uint32_t kept_blocks = 0;
    for (uint32_t i = 0; i < kMaxFiles; ++i)
        if (k.dir[i] && !changed[i]) kept_blocks += blocks_of(*k.dir[i]);
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        if (!changed[i]) continue;
        const Entry& f = *k.dir[i];
        const auto same_file = [&](const auto& other) {
            return other && &*other != &f && std::memcmp(other->e.data() + kGame, f.e.data() + kGame, 6) == 0 && same_name(*other, f);
        };
        bool left_out = false;
        for (uint32_t j = 0; j < kMaxFiles && !left_out; ++j)
            if (j != i && !changed[j] && same_file(k.dir[j])) {
                say_left_out(f.host, "is now the same save as " + qilin::utf8_path(k.dir[j]->host.filename()) +
                                         " (a card holds one file of a name for each game)");
                left_out = true;
            }
        if (!left_out && kept_blocks + blocks_of(f) > kCardBlocks) {
            say_left_out(f.host, std::string("no longer fits on the card in slot ") + char('A' + slot) + " (251 blocks)");
            left_out = true;
        }
        if (left_out) {
            k.dir[i].reset();
            continue;
        }
        kept_blocks += blocks_of(f);
        changed[i] = false;  // (one of those that stay, for the next one's check)
    }
    uint32_t used = 0;
    for (const auto& f : k.dir)
        if (f) used += blocks_of(*f);
    std::vector<Entry> fresh;
    for (const fs::path& p : found) {
        if (std::any_of(k.dir.begin(), k.dir.end(), [&](const auto& f) { return f && f->host == p; })) continue;
        std::string why;
        auto unread = copies::Unread::no;
        std::optional<Entry> f = read_entry(p, why, patience, unread);
        if (!f && unread == copies::Unread::held) {
            say_held(slot, p);
            k.held.push_back(p);
            continue;
        }
        if (!f && unread == copies::Unread::refused) {
            say_refused(slot, p);
            continue;
        }
        if (!f) {
            say_not_a_card_file(p, why);
            continue;
        }
        fresh.push_back(std::move(*f));
    }
    order_copies(fresh);
    // A save whose other copy is held, and may be the newer, waits for it: an older one was taken instead.
    std::erase_if(fresh, [&](const Entry& f) {
        const fs::path* held = held_in_place(k.held, f, true);
        if (!held || copies::written_after(f.host, *held) > 0) return false;
        rt::log("saves: %s is left out while %s can't be read: that may be the newer copy of the save", qilin::utf8_path(f.host).c_str(),
                qilin::utf8_path(held->filename()).c_str());
        k.held.push_back(f.host);  // (nor is a new save made beside it)
        return true;
    });
    for (Entry& f : fresh) {
        const fs::path& p = f.host;
        const uint32_t blocks = blocks_of(f);
        // A card holds one file of a name for each game and maker; a second would be opened,
        // written and deleted in place of the first by turns.
        const auto same_file = [&](const auto& other) {
            return other && std::memcmp(other->e.data() + kGame, f.e.data() + kGame, 6) == 0 && same_name(*other, f);
        };
        if (const auto first = std::find_if(k.dir.begin(), k.dir.end(), same_file); first != k.dir.end()) {
            const std::string used_name = qilin::utf8_path((*first)->host.filename()), other = qilin::utf8_path(p.filename());
            if (!own(f)) {
                say_left_out(p, "is the same save as " + used_name + " (a card holds one file of a name for each game)");
            } else if (first_time("copy " + qilin::utf8_path(p) + used_name)) {
                rt::log("saves: %s is the same save as %s (a card holds one file of a name for each game): left out", qilin::utf8_path(p).c_str(),
                        used_name.c_str());
                tell_player("Memory card " + std::string(1, char('A' + slot)) + " has two copies of one save. The game uses " + used_name + "; " +
                            other + " is left as it is. To use that one, delete " + used_name +
                            " in the settings menu's Memory cards (a copy of it is kept).");
            }
            continue;
        }
        const auto free = std::find(k.dir.begin(), k.dir.end(), std::nullopt);
        if (free == k.dir.end() || used + blocks > kCardBlocks) {
            say_left_out(p, std::string("doesn't fit on the card in slot ") + char('A' + slot) + " (251 blocks, 127 files)");
            continue;
        }
        used += blocks;
        *free = std::move(f);
    }
}

// The free space of the host disk a card's folder is on (std::filesystem::space's available
// bytes), or none when it can't be told.
std::optional<uint64_t> host_disk_space(const fs::path& folder) {
    std::error_code ec;
    const fs::space_info room = fs::space(folder, ec);
    if (ec) return std::nullopt;
    return room.available;
}
DiskSpaceQuery g_disk_space = host_disk_space;

// Whether a card is in its slot, and the room on its disk, as the game's thread sees them. The game asks
// for both slots every frame, and the answer is on the disk: asked for on the game's thread, it held the
// game, its picture and its sound for as long as a busy disk, a drive asleep or a network folder took. A
// thread of its own looks instead, a quarter of a second after the last look, and the game has the last
// answer meanwhile: a card pulled out or put in is seen that much later (one the menu puts in or takes
// out, at once). (As Mario Kart: Double Dash!! QilinRecomp's.)
struct Look {
    std::mutex lock;
    uint32_t changes = 0;  // under lock: by the menu, whose answer is newer than a look under way
    std::atomic<bool> present{false}, looking{false}, known{false};
    std::atomic<uint64_t> room{UINT64_MAX};  // UINT64_MAX: can't be told
    uint64_t again_at = 0;                   // the game's threads'
};
Look g_looks[kSlots];
void look_at_card(uint32_t slot) {
    Look& l = g_looks[slot];
    uint32_t changes;
    {
        const std::lock_guard hold(l.lock);
        changes = l.changes;
    }
    const bool present = card_present(slot);
    const std::optional<uint64_t> room = present ? g_disk_space(card_folder(slot)) : std::nullopt;
    const std::lock_guard hold(l.lock);
    if (changes != l.changes) return;
    l.present.store(present, std::memory_order_relaxed);
    l.room.store(room.value_or(UINT64_MAX), std::memory_order_relaxed);
    l.known.store(true, std::memory_order_release);
}
// Never destroyed, as the writer below: the program ends without destructors.
qilin::host::FileWorker& card_looker() {
    static qilin::host::FileWorker& w = *new qilin::host::FileWorker;
    return w;
}
}  // namespace
bool card_in(uint32_t slot) {
    if (slot >= kSlots) return false;
    if (!g_card_off_thread) return card_present(slot);
    Look& l = g_looks[slot];
    if (!l.known.load(std::memory_order_acquire)) look_at_card(slot);
    else if (const uint64_t now = time_base(); now >= l.again_at && !l.looking.exchange(true)) {
        l.again_at = now + kTimerHz / 4;
        card_looker().post([slot, &l] {
            look_at_card(slot);
            l.looking.store(false);
            return std::string();
        });
    }
    return l.present.load(std::memory_order_relaxed);
}
namespace {
std::optional<uint64_t> card_room(uint32_t slot) {
    if (!g_card_off_thread) return g_disk_space(card_folder(slot));
    const uint64_t room = g_looks[slot].room.load(std::memory_order_relaxed);
    return room == UINT64_MAX ? std::nullopt : std::optional(room);
}

// The card's free blocks, and no more than the host disk can take: a full disk is a full card
// (CARDFreeBlocks's count, CARDCreate's INSSPACE), so the game says so before a save, rather
// than an I/O error partway through it. (The disk wasn't looked at.) Each block needs room twice
// there while it's written (the copy swapped in for the file, replace_file), and a sector is kept
// for the entries and the file system's rounding.
// A host disk that makes the card fuller than it is is said on screen, once a run: the game says only
// that the card is full (or that there isn't room for its save), and the player looked for other
// saves to delete on a card that had room.
uint32_t free_blocks(const Card& k) {
    uint32_t used = 0;
    for (const auto& f : k.dir)
        if (f) used += blocks_of(*f);
    const uint32_t card = used < kCardBlocks ? kCardBlocks - used : 0;  // (a file grown while the card was out can overfill it)
    const fs::path folder = card_folder(static_cast<uint32_t>(&k - g_cards.data()));
    const std::optional<uint64_t> disk = card_room(static_cast<uint32_t>(&k - g_cards.data()));
    if (!disk) return card;
    const uint64_t host = *disk > kCardSectorSize ? (*disk - kCardSectorSize) / (2 * uint64_t{kCardSectorSize}) : 0;
    if (host < card && first_time("disk full " + qilin::utf8_path(folder))) {
        char room[32];
        std::snprintf(room, sizeof room, "%.1f MB", double(*disk) / (1024.0 * 1024.0));
        rt::log("saves: the disk holding %s has %s free: the card in it shows %u free blocks rather than %u", qilin::utf8_path(folder).c_str(),
                room, unsigned(host), unsigned(card));
        tell_player("The disk holding the memory card (" + qilin::utf8_path(folder) + ") has only " + room +
                    " free, so the game sees a fuller card than it is. Free some disk space to save.");
    }
    return static_cast<uint32_t>(std::min<uint64_t>(card, host));
}

// The OS's clock in seconds, as the card stamps its files (from 2000): now, or `later` ticks from
// now, where the SDK stamps a file once part of the call is done (a write's sectors, a new file's
// block map: WriteCallback, CreateCallbackFat).
// The stamp is the calendar's, as the console's clock chip keeps it: the game's clock less the time
// it stood still (the settings menu open, the PC asleep: calendar_lag_ticks). A save written after
// a night with the PC asleep said it was written the evening before, in a card manager or Dolphin.
uint32_t now_seconds(Cpu& c, uint64_t later = 0) {
    rt::call(c, build::at("OSGetTime"));
    return static_cast<uint32_t>(((uint64_t{c.r[3]} << 32 | c.r[4]) + later + calendar_lag_ticks()) / kTimerHz);
}

std::string guest_string(uint32_t a) { return reinterpret_cast<const char*>(rt::guest_ptr(a)); }

// A host name for a new file in `folder` that no file has yet: <base>.gci, else <base>~2.gci and on.
// (One that can't be looked at is passed over, as taken.)
fs::path free_host_name(const fs::path& folder, const std::string& base) {
    fs::path p = folder / (base + kSuffix);
    std::error_code ec;
    for (unsigned n = 2; (fs::exists(p, ec) || ec) && n < 100000; ++n) p = folder / (base + "~" + std::to_string(n) + kSuffix);
    return p;
}

// The old file into the save history, once per opening.
bool keep(Entry& f) {
    if (f.kept) return true;
    std::string error;
    if (!backup_save(user(), f.host, error)) {
        rt::log("saves: %s", error.c_str());
        tell_player("The save wasn't written: its previous version couldn't be kept in save-backups (" + error +
                    "). The save on the card is as it was.");
        return false;
    }
    return f.kept = true;
}

// ---- saves from elsewhere: a .gci, or another card manager's form of one. A .gcs (GameShark, Action
// Replay) is a 0x110-byte header of its own, then the .gci's 64-byte entry and blocks. A .sav
// (MaxDrive) is a 0x80-byte header, then the entry with the bytes of its two-byte fields swapped
// (the pair at 0x06, the unused byte and the banner's format, and each pair from the icon's address
// at 0x2C to the end), then the blocks; its game and maker codes, name and time are as a .gci's.
constexpr size_t kGcsHeader = 0x110, kSavHeader = 0x80;
constexpr uintmax_t kLargestSave = kGcsHeader + kEntrySize + uintmax_t{kCardBlocks} * kCardSectorSize;

struct Save {
    std::vector<uint8_t> gci;  // as a .gci holds it: the entry, then the blocks
    Entry entry;
    const char* form = ".gci";
};

// `bytes` as a .gci, read as the form `extension` names; or why it can't be. A file of the .gci's own
// layout under another extension (a download renamed) is taken as the .gci it is.
std::optional<Save> as_gci(const std::vector<uint8_t>& bytes, const std::string& extension, std::string& why) {
    const auto as = [&](size_t header, bool swapped, const char* form) -> std::optional<Save> {
        if (bytes.size() < header + kEntrySize) {
            why = "as a " + std::string(form) + " it would have a " + std::to_string(header) + "-byte header and a 64-byte entry, but it is " +
                  std::to_string(bytes.size()) + " bytes";
            return std::nullopt;
        }
        Save out;
        out.form = form;
        std::memcpy(out.entry.e.data(), bytes.data() + header, kEntrySize);
        if (swapped) {
            std::swap(out.entry.e[0x06], out.entry.e[kBannerFormat]);
            for (size_t at = kIconAddr; at < kEntrySize; at += 2) std::swap(out.entry.e[at], out.entry.e[at + 1]);
        }
        const uint32_t blocks = blocks_of(out.entry);
        const uintmax_t size = header + kEntrySize + uintmax_t{blocks} * kCardSectorSize;
        if (out.entry.e[kGame] == 0 || out.entry.e[kGame] == 0xFF) {
            why = "as a " + std::string(form) + " its entry names no game";
        } else if (blocks == 0 || blocks > kCardBlocks) {
            why = "as a " + std::string(form) + " its entry says " + std::to_string(blocks) + " blocks (a card has 251)";
        } else if (bytes.size() != size) {
            why = "as a " + std::string(form) + " (" + (header ? std::to_string(header) + "-byte header, " : std::string()) + "64-byte entry, " +
                  std::to_string(blocks) + (blocks == 1 ? " block" : " blocks") + ") it would be " + std::to_string(size) + " bytes, but it is " + std::to_string(bytes.size());
        } else {
            out.gci.assign(bytes.begin() + std::ptrdiff_t(header), bytes.end());
            std::memcpy(out.gci.data(), out.entry.e.data(), kEntrySize);
            return out;
        }
        return std::nullopt;
    };
    std::optional<Save> save;
    if (extension == ".gcs") save = as(kGcsHeader, false, ".gcs");
    else if (extension == ".sav") save = as(kSavHeader, true, ".sav");
    if (save) return save;
    const std::string named = why;
    if ((save = as(0, false, ".gci"))) return save;
    if (!named.empty()) why = named;
    return std::nullopt;
}
// A save's file read whole, if it is no larger than a card holds; else why not.
bool read_save_file(const fs::path& p, std::vector<uint8_t>& bytes, std::string& why) {
    std::error_code ec;
    const uintmax_t size = fs::file_size(p, ec);
    if (ec) why = "it can't be looked at (" + ec.message() + ")";
    else if (size > kLargestSave) why = "it is " + std::to_string(size) + " bytes, more than a whole card holds";
    else if (!read_whole(p, bytes)) why = "it can't be read";
    else return true;
    return false;
}

// The saves in a card's folder as the card reads them (its directory is these, once mounted).
// `held` gets the files another program holds just now.
std::vector<Entry> folder_entries(uint32_t slot, std::vector<std::string>* problems, std::vector<fs::path>* held = nullptr,
                                  bool directory = true) {  // (`directory`: the card's own may be read here)
    std::vector<Entry> out;
    copies::Patience patience{kMenuWaits};
    std::error_code ec;
    for (fs::directory_iterator it(card_folder(slot), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry;
        if (!it->is_regular_file(entry) || lower_ascii(qilin::utf8_path(it->path().extension())) != kSuffix) continue;
        std::string why;
        auto unread = copies::Unread::no;
        if (std::optional<Entry> f = read_entry(it->path(), why, patience, unread)) {
            out.push_back(std::move(*f));
            continue;
        }
        if (problems) problems->push_back(qilin::utf8_path(it->path().filename()) + ": " + why);
        if (unread == copies::Unread::held && held) held->push_back(it->path());
    }
    if (ec && problems) problems->push_back("the folder can't be listed: " + ec.message());
    // The copy the card uses first: the one the game has mounted, else the one it would take.
    order_copies(out);
    if (!directory) return out;
    std::stable_partition(out.begin(), out.end(), [&](const Entry& f) {
        return std::any_of(g_cards[slot].dir.begin(), g_cards[slot].dir.end(), [&](const auto& used) { return used && used->host == f.host; });
    });
    return out;
}

// `save` onto the card in `slot` as a .gci, `written`. A save of the same name for the same game
// there already is refused, or with `replace` kept in the save history and written over (`replaced`).
// The card's room is the folder's as it is now: 251 blocks, 127 files, and the host disk's.
bool put_on_card(uint32_t slot, const Save& save, bool replace, fs::path& written, bool& replaced, std::string& error) {
    const fs::path folder = card_folder(slot);
    std::vector<fs::path> held;
    const std::vector<Entry> there = folder_entries(slot, nullptr, &held);
    const Entry* same = nullptr;
    uint32_t used = 0;
    for (const Entry& f : there) {
        if (!same && same_save(f, save.entry)) same = &f;
        else used += blocks_of(f);
    }
    const uint32_t blocks = blocks_of(save.entry);
    const std::optional<uint64_t> disk = g_disk_space(folder);
    replaced = false;
    if (const fs::path* p = held_in_place(held, save.entry, false)) {
        error = qilin::utf8_path(p->filename()) + ", on the card already, can't be opened to see what it is (another program has it open): try again in a moment, or move that file out of the card's folder";
        return false;
    }
    if (same && !replace) {
        error = "the card has that game's save of that name already (" + qilin::utf8_path(same->host.filename()) + "): export or delete it first";
        return false;
    }
    if (!same && there.size() >= kMaxFiles) {
        error = "the card holds 127 files, all it can";
        return false;
    }
    if (used + blocks > kCardBlocks) {
        error = "it takes " + std::to_string(blocks) + " blocks and the card has " + std::to_string(kCardBlocks - std::min(used, kCardBlocks)) + " free";
        return false;
    }
    if (disk && *disk < 2 * uint64_t{save.gci.size()} + kCardSectorSize) {
        error = "the disk holding " + qilin::utf8_path(folder) + " is full";
        return false;
    }
    fs::path target;
    if (same) {
        if (std::string why; !backup_save(user(), same->host, why)) {
            error = "the save it would replace couldn't be kept in save-backups (" + why + ")";
            return false;
        }
        target = same->host;
    } else {
        target = free_host_name(folder, host_name(save.entry));
    }
    if (!replace_file(target, save.gci)) {
        error = "it couldn't be written to " + qilin::utf8_path(target) + " (a full disk, or a folder that can't be written?)";
        return false;
    }
    written = target;
    replaced = same != nullptr;
    return true;
}

// A .gcs or .sav dropped into a card's folder, found as the card is mounted: made a .gci beside it
// (`made`), the original renamed <name>.gcs.imported, kept. A save that can't be taken is left as it is,
// said once a run.
bool import_dropped(uint32_t slot, const fs::path& p, fs::path& made) {
    const std::string extension = lower_ascii(qilin::utf8_path(p.extension()));
    const std::string shown = qilin::utf8_path(p.filename());
    std::vector<uint8_t> bytes;
    std::string why;
    std::optional<Save> save;
    if (read_save_file(p, bytes, why)) save = as_gci(bytes, extension, why);
    const auto refuse_it = [&](const std::string& reason) {
        if (!first_time("import " + qilin::utf8_path(p) + reason)) return false;
        rt::log("saves: %s (another card manager's %s save) can't be put on the card: %s; left as it is", qilin::utf8_path(p).c_str(),
                extension.c_str() + 1, reason.c_str());
        tell_player(shown + " couldn't be put on the memory card: " + reason + ". It is left in the folder as it is.");
        return false;
    };
    if (!save) return refuse_it(why);
    fs::path written;
    bool replaced = false;
    if (!put_on_card(slot, *save, false, written, replaced, why)) return refuse_it(why);
    // Renamed so it isn't taken again at the next mount, and kept (nothing a player put in is lost).
    std::error_code ec;
    fs::path kept;
    for (unsigned n = 1; n < 1000; ++n) {
        kept = p;
        kept += n == 1 ? std::string(".imported") : ".imported-" + std::to_string(n);
        if (!fs::exists(kept, ec) && !ec) break;
    }
    rt::rename_file(p, kept, ec);
    if (ec) {
        // (Taken back: left, the original would be imported again at the next mount, and refused as the same save.)
        std::error_code gone;
        remove_file(written, gone);
        return refuse_it("it couldn't be renamed once copied (" + ec.message() + ")");
    }
    rt::log("saves: %s (a %s save from another card manager) is now on the card as %s; the original is kept as %s", qilin::utf8_path(p).c_str(),
            extension.c_str() + 1, qilin::utf8_path(written.filename()).c_str(), qilin::utf8_path(kept.filename()).c_str());
    tell_player("Imported " + shown + " onto memory card " + char('A' + slot) + " as " + qilin::utf8_path(written.filename()) +
                " (the original is kept as " + qilin::utf8_path(kept.filename()) + ").");
    made = written;
    return true;
}
// The file with a new entry and, from `data`, new contents at `offset`.
bool rewrite(Entry& f, const std::array<uint8_t, kEntrySize>& entry, const uint8_t* data = nullptr, uint32_t offset = 0,
             uint32_t length = 0) {
    std::vector<uint8_t> image;
    if (!read_whole(f.host, image) || image.size() != kEntrySize + size_t{blocks_of(f)} * kCardSectorSize) {
        // (Said on screen too: the file changed or went outside the game since the card was mounted,
        // and the game said only that its save failed.)
        rt::log("saves: %s can't be read back", qilin::utf8_path(f.host).c_str());
        tell_player("The save couldn't be written: " + qilin::utf8_path(f.host) +
                    " can't be read back (changed, removed or held by another program since the game looked at the card).");
        return false;
    }
    std::memcpy(image.data(), entry.data(), kEntrySize);
    if (length) std::memcpy(image.data() + kEntrySize + offset, data, length);
    if (!replace_file(f.host, image)) {
        rt::log("saves: %s couldn't be written: the one before it is kept", qilin::utf8_path(f.host).c_str());
        tell_player("The save couldn't be written to " + qilin::utf8_path(f.host) +
                    " (a full disk, or the file held by another program?): the save before it is kept.");
        return false;
    }
    f.e = entry;
    return true;
}

// ---- how a call ends: at once with `result` (a refusal, or something that
// needs no transfer), or after the card has worked for `ticks`; then, with
// the card still in, `commit` makes the change on the host and gives the
// result.
struct Outcome {
    int32_t result;
    uint64_t ticks = 0;
    bool transfer = false;
    std::function<int32_t()> commit;
    bool held = true;  // false: refused before the SDK takes the card's control block
    bool mount = false;  // a mount: its end, READY, makes the card's pulling out the detach callback's to hear
    bool reads = false;  // (commit only fills the game's buffer: no change to the card)
    // The host files looked at for the call, begun with it and over before it ends: on the card's own
    // thread (begin_call). It touches nothing of the game's; a failure is the call's result.
    std::function<int32_t()> ahead = {};
    bool changes() const { return commit && !reads; }
};
Outcome refuse(int32_t result) { return {result, 0, false, {}}; }
// A refusal before __CARDGetControlBlock (801EA28C) has taken the card, or by it (NOCARD, BUSY):
// CARDGetResultCode's answer stays as it was, where a later refusal is stored by
// __CARDPutControlBlock (801EA344).
Outcome refuse_early(int32_t result) { return {result, 0, false, {}, false}; }
Outcome after(uint64_t ticks, int32_t result = kReady) { return {result, ticks, true, {}}; }
Outcome after(uint64_t ticks, std::function<int32_t()> commit) { return {kReady, ticks, true, std::move(commit)}; }
// The file a change was asked of, if its card has stayed in since.
Entry* entry_at(uint32_t slot, uint32_t no) {
    auto& f = g_cards[slot].dir[no];
    return g_cards[slot].mounted && f ? &*f : nullptr;
}

// Development (BILLY_CARD_PULL_AT=<n>[:<seconds>]): the card is pulled out
// halfway through the nth CARDWriteAsync of the run, its folder renamed to
// card-a.pulled (or card-b.pulled) so that what it holds can be looked at;
// with seconds, it goes back in (renamed back) that long after.
uint32_t g_pull_at = 0, g_writes = 0;
std::optional<uint64_t> g_reinsert_ticks;

void configure_card_pull(const char* option) {
    g_pull_at = g_writes = 0;
    g_reinsert_ticks.reset();
    if (!option) return;
    const std::string_view text(option);
    const size_t colon = text.find(':');
    const auto at = rt::parse_integer<uint32_t>(text.substr(0, colon));
    const auto seconds = colon == text.npos ? std::optional{0.0} : rt::parse_finite_real(text.substr(colon + 1));
    // ticks_from_us multiplies the microseconds by the clock rate.
    constexpr auto max_us = UINT64_MAX / kTimerHz;
    if (!at || !seconds || *seconds < 0.0 || *seconds > double(max_us) / 1e6) {
        rt::log("BILLY_CARD_PULL_AT: expected a write count and an optional nonnegative delay in seconds");
        return;
    }
    g_pull_at = *at;
    if (*seconds > 0.0) g_reinsert_ticks = ticks_from_us(static_cast<uint64_t>(*seconds * 1e6));
}
void pull_card(uint32_t slot) {
    fs::path to = card_folder(slot);
    to += ".pulled";
    std::error_code ec;
    fs::remove_all(to, ec);
    fs::rename(card_folder(slot), to, ec);
    rt::log("card: slot %c pulled out mid-write (BILLY_CARD_PULL_AT): it is now %s%s", 'A' + slot, qilin::utf8_path(to).c_str(),
            ec ? (": " + ec.message()).c_str() : "");
    if (ec || !g_reinsert_ticks) return;
    run_after(*g_reinsert_ticks, [slot, to](Cpu&) {
        std::error_code back;
        fs::rename(to, card_folder(slot), back);
        rt::log("card: slot %c put back in%s", 'A' + slot, back ? (": " + back.message()).c_str() : "");
    });
}

// The card is pulled out, as the SDK's EXI handler takes it (__CARDExtHandler): the result code says
// NOCARD unless a call is under way (whose own end says it), and the detach callback is told only
// once the mount was done; a mount under way hears NOCARD from its own callback alone.
void detach(uint32_t slot) {
    Card& k = g_cards[slot];
    if (k.writing) return;  // (seen again once the change under way has ended, failed)
    k.mounted = false;
    for (auto& f : k.dir) f.reset();
    if (!k.busy) k.result = kNoCard;
    const uint32_t cb = std::exchange(k.detach, 0);
    if (cb && std::exchange(k.mount_done, false))
        post_interrupt([cb, slot](Cpu& c) { guest_callback(c, cb, slot, static_cast<uint32_t>(kNoCard)); });
}
// The mounted card in a slot for a call, or why not.
int32_t card_for(uint32_t slot, Card*& out) {
    if (slot >= kSlots) return kFatal;
    Card& k = g_cards[slot];
    if (k.mounted && !card_in(slot)) detach(slot);  // pulled out: its folder is gone
    if (!k.mounted) return kNoCard;
    if (k.busy) return kBusy;
    out = &k;
    return kReady;
}
// The file a CARDFileInfo names, or why not.
std::optional<Outcome> file_for(uint32_t info, Card*& k, Entry*& f) {
    const uint32_t slot = rt::peek32(info + kInfoChan), no = rt::peek32(info + kInfoFile);
    if (slot >= kSlots) return refuse_early(kFatal);
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (no >= kMaxFiles) return refuse(kFatal);
    if (!k->dir[no]) return refuse(kNoFile);
    f = &*k->dir[no];
    return std::nullopt;
}
int32_t readable(const Entry& f) { return own(f) || (f.e[kPermission] & kPublic) ? kReady : kNoPerm; }
int32_t writable(const Entry& f) { return own(f) ? kReady : kNoPerm; }
int32_t find(Card& k, const std::string& name) {
    int32_t shared = -1;  // another region's, if the disc's own region has none
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        if (!k.dir[i] || !own(*k.dir[i]) || !name_is(*k.dir[i], name)) continue;
        if (own_region(*k.dir[i])) return static_cast<int32_t>(i);
        if (shared < 0) shared = static_cast<int32_t>(i);
    }
    return shared;
}
void fill_info(uint32_t info, uint32_t slot, uint32_t no, const Entry& f) {
    rt::poke32(info + kInfoChan, slot);
    rt::poke32(info + kInfoFile, no);
    rt::poke32(info + kInfoOffset, 0);
    rt::poke32(info + kInfoLength, blocks_of(f) * kCardSectorSize);
    rt::poke16(info + kInfoBlock, get16(f, kFirstBlock));
}

// ---- the operations
Outcome do_probe(uint32_t slot, uint32_t mem_size, uint32_t sector_size) {
    if (slot >= kSlots) return refuse(kFatal);
    if (!card_in(slot)) {
        if (g_cards[slot].mounted) detach(slot);
        return refuse(kNoCard);
    }
    if (g_cards[slot].busy && time_base() < g_cards[slot].probe_busy_until) return refuse(kBusy);
    if (mem_size) rt::poke32(mem_size, kCardMegabits);
    if (sector_size) rt::poke32(sector_size, kCardSectorSize);
    return refuse(kReady);
}
Outcome do_mount(uint32_t slot, uint32_t detach_cb) {
    if (slot >= kSlots) return refuse(kFatal);
    Card& k = g_cards[slot];
    if (k.busy) return refuse_early(kBusy);
    if (!card_in(slot)) {
        if (k.mounted) detach(slot);
        return refuse(kNoCard);
    }
    k.mounted = true;
    k.detach = detach_cb;
    // The SDK's probe is BUSY only until the mount's first step has read the card's ID (a
    // fraction of a millisecond); Billy Hatcher probes in a tight loop of 1,000 tries after a
    // mount and takes a BUSY that outlasts it for a missing card (801A1620).
    k.probe_busy_until = time_base() + ms(1);
    k.mount_done = false;
    Outcome o = after(mount_ticks());
    o.mount = true;
    o.ahead = [slot] {
        scan(slot);
        return kReady;
    };
    return o;
}
Outcome do_unmount(uint32_t slot) {
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    k->mounted = false;
    k->detach = 0;
    return refuse(kReady);
}
Outcome do_check(uint32_t slot, uint32_t transferred) {
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (transferred) rt::poke32(transferred, 0);
    return after(0);  // the directory and block map are sound: nothing to repair, nothing transferred
}
Outcome do_free_blocks(uint32_t slot, uint32_t bytes, uint32_t files) {
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (bytes) rt::poke32(bytes, free_blocks(*k) * kCardSectorSize);
    if (files) rt::poke32(files, static_cast<uint32_t>(std::count(k->dir.begin(), k->dir.end(), std::nullopt)));
    return refuse(kReady);
}
Outcome do_format(uint32_t slot) {
    if (slot >= kSlots) return refuse(kFatal);
    Card& k = g_cards[slot];
    if (k.mounted && !card_in(slot)) detach(slot);
    if (!k.mounted) return refuse_early(kNoCard);
    if (k.busy) return refuse_early(kBusy);
    return after(write_ticks(5), [slot] {
        int32_t result = kReady;
        for (auto& f : g_cards[slot].dir) {
            if (!f) continue;
            std::error_code ec;
            f->kept = false;  // what it holds now is what is lost
            if (!keep(*f) || !remove_file(f->host, ec)) {
                rt::log("saves: %s couldn't be removed to format the card: it stays", qilin::utf8_path(f->host).c_str());
                tell_player("Formatting the card left " + qilin::utf8_path(f->host.filename()) + " on it (held by another program?).");
                result = kIoError;
                continue;
            }
            f.reset();
        }
        return result;
    });
}
Outcome do_open(uint32_t slot, const std::string& name, uint32_t info) {
    rt::poke32(info + kInfoChan, 0xFFFFFFFFu);  // as the SDK's CARDOpen first does: a file not opened names no card
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    const int32_t no = find(*k, name);
    if (no < 0) return refuse(kNoFile);
    Entry& f = *k->dir[static_cast<uint32_t>(no)];
    f.kept = false;
    fill_info(info, slot, static_cast<uint32_t>(no), f);
    return refuse(kReady);
}
Outcome do_close(uint32_t info) {
    Card* k = nullptr;
    if (const int32_t r = card_for(rt::peek32(info + kInfoChan), k); r < 0) return refuse_early(r);
    rt::poke32(info + kInfoChan, 0xFFFFFFFFu);
    return refuse(kReady);
}
Outcome do_create(Cpu& c, uint32_t slot, const std::string& name, uint32_t size, uint32_t info) {
    if (name.size() > kNameLength) return refuse_early(kNameTooLong);
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (size == 0 || size % kCardSectorSize != 0) return refuse(kFatal);
    if (find(*k, name) >= 0) return refuse(kExist);
    const auto free = std::find(k->dir.begin(), k->dir.end(), std::nullopt);
    if (free == k->dir.end()) return refuse(kNoEnt);
    if (uint64_t{free_blocks(*k)} * kCardSectorSize < size) return refuse(kInsSpace);
    // As the SDK makes a new file: public, no banner or icon yet, no comment.
    Entry f;
    std::memcpy(f.e.data(), rt::guest_ptr(kDiscId), 6);
    f.e[0x06] = 0xFF;
    std::memcpy(f.e.data() + kName, name.data(), name.size());
    put32(f, kTime, now_seconds(c, write_ticks(1)));  // once the block map is written, before the directory
    put32(f, kIconAddr, 0xFFFFFFFFu);
    put16(f, kIconSpeed, 1);
    f.e[kPermission] = kPublic;
    put16(f, kFirstBlock, 5);  // the first block past the card's own; a .gci's reader places the file itself
    put16(f, kBlocks, static_cast<uint16_t>(size / kCardSectorSize));
    put16(f, 0x3A, 0xFFFF);
    put32(f, kCommentAddr, 0xFFFFFFFFu);
    // A save the look at the card couldn't read may be this one, though the file can be read by now: a second,
    // "~2", was made beside it, and the next start took the older of the two.
    if (const fs::path* held = held_in_place(k->held, f, false)) {
        rt::log("saves: no new %s is made: %s couldn't be read when the card was looked at, and may be it", host_name(f).c_str(),
                qilin::utf8_path(*held).c_str());
        tell_player("No new save is made: " + qilin::utf8_path(held->filename()) +
                    ", on the card already, couldn't be opened. Close the game and start it again to use it, or move that file out of the card's folder.");
        return refuse(kIoError);
    }
    const auto unreadable = [slot](const Entry& made) {  // (held since)
        const fs::path first = card_folder(slot) / (host_name(made) + kSuffix);
        std::string why;
        auto unread = copies::Unread::no;
        copies::Patience patience{kMenuWaits};
        if (std::error_code ec; !fs::exists(first, ec) && !ec) return false;
        if (read_entry(first, why, patience, unread) || unread != copies::Unread::held) return false;
        say_held(slot, first);
        return true;
    };
    if (unreadable(f)) return refuse(kIoError);
    f.host = free_host_name(card_folder(slot), host_name(f));
    f.kept = true;  // nothing before it to keep
    const auto no = static_cast<uint32_t>(free - k->dir.begin());
    fill_info(info, slot, no, f);
    return after(write_ticks(2), [slot, no, size, unreadable, f = std::move(f)]() mutable {  // the block map, then the directory
        if (!g_cards[slot].mounted) return kNoCard;
        // The name is looked at again: a file dropped into the folder under it while the card worked
        // (a save copied in by hand) was written over by the new, empty one.
        if (std::error_code ec; fs::exists(f.host, ec) || ec) {
            if (unreadable(f)) return kIoError;
            f.host = free_host_name(card_folder(slot), host_name(f));
        }
        std::vector<uint8_t> image(kEntrySize + size, 0xFF);  // its blocks as a formatted card's: erased
        std::memcpy(image.data(), f.e.data(), kEntrySize);
        if (!replace_file(f.host, image)) {
            rt::log("saves: %s couldn't be created", qilin::utf8_path(f.host).c_str());
            tell_player("A new save couldn't be made at " + qilin::utf8_path(f.host) + " (a full disk, or a folder that can't be written?).");
            return kIoError;
        }
        g_cards[slot].dir[no] = f;
        return kReady;
    });
}
// CARDReadAsync works in 512-byte segments, CARDWriteAsync in whole sectors.
Outcome do_read(uint32_t info, uint32_t buffer, uint32_t length, uint32_t offset) {
    if (offset % kSegment || length % kSegment) return refuse_early(kFatal);
    Card* k = nullptr;
    Entry* f = nullptr;
    if (auto no = file_for(info, k, f)) return std::move(*no);
    const uint32_t size = blocks_of(*f) * kCardSectorSize;
    if (size <= offset || size < uint64_t{offset} + length) return refuse(kLimit);
    if (const int32_t r = readable(*f); r < 0) return refuse(r);
    // Into a host buffer, then guest memory: the C library may have the kernel write a large read
    // straight to its destination, and the kernel can't write a page the texture cache has
    // write-protected (texture.cpp's watch), where a store from this thread just faults and goes on.
    const auto bytes = std::make_shared<std::vector<uint8_t>>(length);
    rt::poke32(info + kInfoOffset, offset + length);
    Outcome read = after(read_ticks(length), [target = rt::guest_ptr(buffer), bytes] {
        std::memcpy(target, bytes->data(), bytes->size());
        return kReady;
    });
    read.reads = true;
    read.ahead = [host = f->host, offset, bytes] {
        FILE* in = rt::open_file_waiting(host, "rb");
        bool ok = in && rt::seek_file(in, static_cast<int64_t>(kEntrySize + offset), SEEK_SET) &&
                  std::fread(bytes->data(), 1, bytes->size(), in) == bytes->size();
        if (in) ok = std::fclose(in) == 0 && ok;
        if (!ok) rt::log("saves: %s can't be read", qilin::utf8_path(host).c_str());
        return ok ? kReady : kIoError;
    };
    return read;
}
// The SDK's CARDWriteAsync looks for the file and its bounds first (__CARDSeek, LIMIT), and only then
// at whole sectors, with the card taken: that FATAL_ERROR is CARDGetResultCode's too.
Outcome do_write(Cpu& c, uint32_t info, uint32_t buffer, uint32_t length, uint32_t offset) {
    Card* k = nullptr;
    Entry* f = nullptr;
    if (auto no = file_for(info, k, f)) return std::move(*no);
    const uint32_t size = blocks_of(*f) * kCardSectorSize;
    if (size <= offset || size < uint64_t{offset} + length) return refuse(kLimit);
    if (offset % kCardSectorSize || length % kCardSectorSize) return refuse(kFatal);
    if (const int32_t r = writable(*f); r < 0) return refuse(r);
    const uint64_t ticks = write_ticks(length / kCardSectorSize + 1);  // its sectors, then the directory (the time)
    // Stamped as the last sector is done, before the directory goes back (WriteCallback): a long write
    // ended a second or more after the time it was stamped with.
    const uint32_t slot = rt::peek32(info + kInfoChan), no = rt::peek32(info + kInfoFile),
                   time = now_seconds(c, write_ticks(length / kCardSectorSize));
    std::vector<uint8_t> data(rt::guest_ptr(buffer), rt::guest_ptr(buffer) + length);
    rt::poke32(info + kInfoOffset, offset + length);
    if (g_pull_at && ++g_writes == g_pull_at) run_after(ticks / 2, [slot](Cpu&) { pull_card(slot); });
    return after(ticks, [slot, no, offset, time, data = std::move(data)] {
        Entry* entry = entry_at(slot, no);
        if (!entry) return kNoCard;
        Entry stamped;
        stamped.e = entry->e;
        put32(stamped, kTime, time);
        return keep(*entry) && rewrite(*entry, stamped.e, data.data(), offset, static_cast<uint32_t>(data.size())) ? kReady : kIoError;
    });
}
Outcome do_delete(Card& k, uint32_t no) {
    if (const int32_t r = writable(*k.dir[no]); r < 0) return refuse(r);
    const auto slot = static_cast<uint32_t>(&k - g_cards.data());
    return after(write_ticks(2), [slot, no] {  // the directory, then the block map
        Entry* f = entry_at(slot, no);
        if (!f) return kNoCard;
        f->kept = false;
        std::error_code ec;
        if (!keep(*f) || !remove_file(f->host, ec)) {
            rt::log("saves: %s couldn't be deleted", qilin::utf8_path(f->host).c_str());
            tell_player(qilin::utf8_path(f->host) + " couldn't be deleted (held by another program?): it is still on the card.");
            return kIoError;
        }
        g_cards[slot].dir[no].reset();
        return kReady;
    });
}
Outcome do_delete_name(uint32_t slot, const std::string& name) {
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    const int32_t no = find(*k, name);
    return no < 0 ? refuse(kNoFile) : do_delete(*k, static_cast<uint32_t>(no));
}

// Where a file's banner, icons and their palettes lie in its data, from the
// formats: an 8-bit banner is 96x32 bytes and a 256-colour palette, a 16-bit
// one 96x32 words; an icon 32x32 bytes or words; the 8-bit icons share one
// palette after the last icon. As the SDK's UpdateIconOffsets: from the
// entry's formats, even where it has no pictures (no icon address), when the
// status shows no formats but the offsets still follow the entry's.
void write_offsets(uint32_t stat, const Entry& f) {
    uint32_t at = get32(f, kIconAddr);
    if (at == 0xFFFFFFFFu) {
        rt::poke8(stat + kStatBannerFormat, 0);
        rt::poke16(stat + kStatIconFormat, 0);
        rt::poke16(stat + kStatIconSpeed, 0);
        at = 0;
    }
    const uint32_t none = 0xFFFFFFFFu;
    switch (f.e[kBannerFormat] & 3) {
    case 1:
        rt::poke32(stat + kStatOffsetBanner, at);
        rt::poke32(stat + kStatOffsetBannerTlut, at + 3072);
        at += 3072 + 512;
        break;
    case 2:
        rt::poke32(stat + kStatOffsetBanner, at);
        rt::poke32(stat + kStatOffsetBannerTlut, none);
        at += 6144;
        break;
    default:
        rt::poke32(stat + kStatOffsetBanner, none);
        rt::poke32(stat + kStatOffsetBannerTlut, none);
        break;
    }
    bool palette = false;
    const uint32_t formats = get16(f, kIconFormat);
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t format = formats >> (2 * i) & 3;
        rt::poke32(stat + kStatOffsetIcon + 4 * i, format == 1 || format == 2 ? at : none);
        if (format == 1) at += 1024, palette = true;
        if (format == 2) at += 2048;
    }
    rt::poke32(stat + kStatOffsetIconTlut, palette ? at : none);
    if (palette) at += 512;
    rt::poke32(stat + kStatOffsetData, at);
}
Outcome do_get_status(uint32_t slot, uint32_t no, uint32_t stat) {
    if (no >= kMaxFiles) return refuse_early(kFatal);
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (!k->dir[no]) return refuse(kNoFile);
    const Entry& f = *k->dir[no];
    if (const int32_t r = readable(f); r < 0) return refuse(r);
    std::memcpy(rt::guest_ptr(stat), f.e.data() + kName, kNameLength);
    rt::poke32(stat + kStatLength, blocks_of(f) * kCardSectorSize);
    rt::poke32(stat + kStatTime, get32(f, kTime));
    std::memcpy(rt::guest_ptr(stat + kStatGame), own(f) ? rt::guest_ptr(kDiscId) : f.e.data(), 6);  // (a shared file: as the game's own)
    rt::poke8(stat + kStatBannerFormat, f.e[kBannerFormat]);
    rt::poke32(stat + kStatIconAddr, get32(f, kIconAddr));
    rt::poke16(stat + kStatIconFormat, get16(f, kIconFormat));
    rt::poke16(stat + kStatIconSpeed, get16(f, kIconSpeed));
    rt::poke32(stat + kStatCommentAddr, get32(f, kCommentAddr));
    write_offsets(stat, f);
    return refuse(kReady);
}
Outcome do_set_status(Cpu& c, uint32_t slot, uint32_t no, uint32_t stat) {
    const uint32_t icon = rt::peek32(stat + kStatIconAddr), comment = rt::peek32(stat + kStatCommentAddr);
    if (no >= kMaxFiles || (icon != 0xFFFFFFFFu && icon >= 512) ||
        (comment != 0xFFFFFFFFu && comment % kCardSectorSize > kCardSectorSize - 64))
        return refuse_early(kFatal);
    Card* k = nullptr;
    if (const int32_t r = card_for(slot, k); r < 0) return refuse_early(r);
    if (!k->dir[no]) return refuse(kNoFile);
    Entry& f = *k->dir[no];
    if (const int32_t r = writable(f); r < 0) return refuse(r);
    Entry next;
    next.e = f.e;
    next.e[kBannerFormat] = *rt::guest_ptr(stat + kStatBannerFormat);
    put32(next, kIconAddr, icon);
    put16(next, kIconFormat, rt::peek16(stat + kStatIconFormat));
    put16(next, kIconSpeed, rt::peek16(stat + kStatIconSpeed));
    put32(next, kCommentAddr, comment);
    write_offsets(stat, next);
    if (icon == 0xFFFFFFFFu) put16(next, kIconSpeed, static_cast<uint16_t>((get16(next, kIconSpeed) & ~3u) | 1));
    put32(next, kTime, now_seconds(c));
    return after(write_ticks(1), [slot, no, e = next.e] {
        Entry* entry = entry_at(slot, no);
        if (!entry) return kNoCard;
        return keep(*entry) && rewrite(*entry, e) ? kReady : kIoError;
    });
}

// ---- ending a call
void begin_transfer(Card& k, const Outcome&) { k.busy = true; }
void end_transfer(Card& k) { k.busy = false; }
// A transfer's result once the card's time is over: NOCARD if it was pulled out
// meanwhile (and the detach callback told), else the change made. `looked`: what the
// look at its files came to (Outcome::ahead).
int32_t settle(uint32_t slot, const Outcome& o, int32_t looked = kReady) {
    if (slot >= kSlots) return kFatal;  // (callers pass a valid slot; this tells GCC's bounds check so)
    Card& k = g_cards[slot];
    const bool present = card_in(slot);
    if (k.mounted && !present) detach(slot);
    if (!present || (o.commit && !k.mounted)) return kNoCard;
    if (looked != kReady) return looked;
    const int32_t result = o.commit ? o.commit() : o.result;
    if (o.mount && result == kReady && k.mounted) k.mount_done = true;
    return result;
}
// A call under way, until its time is up; a change in it may be made sooner (card_finish_now), its
// result then kept for the callback, or for the thread asleep in a synchronous one.
struct UnderWay {
    uint32_t slot = 0;
    Outcome o{kReady, 0, false, {}};
    bool settled = false;
    int32_t result = kReady;
    bool posted = false;            // its change, or its look at the files, is made on the card's own thread...
    std::atomic<bool> made{false};  // ...and is made, its result in `result`
};
qilin::host::FileWorker& card_writer() {
    static qilin::host::FileWorker& w = *new qilin::host::FileWorker;
    return w;
}
std::vector<std::shared_ptr<UnderWay>> g_under_way;
void post_to_card(const std::shared_ptr<UnderWay>& u, std::function<int32_t()> Outcome::* work) {
    u->posted = true;
    g_cards[u->slot].writing = true;
    card_writer().post([u, work] {
        try {
            u->result = (u->o.*work)();
        } catch (const std::exception& e) {
            rt::log("saves: the memory card's files failed: %s", e.what());
            u->result = kIoError;
        }
        look_at_card(u->slot);  // (pulled out meanwhile? and the room it left)
        u->made.store(true, std::memory_order_release);
        return std::string();
    });
}
// A mount reads the head of every file in the card's folder, and a read its file: begun on the card's
// own thread with the call, inside the time the card takes anyway. (On the game's thread, a disk that
// had gone to sleep, a network folder or a virus scanner held the picture and the sound for it.)
std::shared_ptr<UnderWay> begin_call(uint32_t slot, Outcome o) {
    begin_transfer(g_cards[slot], o);
    g_cards[slot].result = kBusy;
    if (o.changes()) change_begins();
    auto u = std::make_shared<UnderWay>();
    u->slot = slot, u->o = std::move(o);
    g_under_way.push_back(u);
    if (u->o.ahead) {
        if (g_card_off_thread) post_to_card(u, &Outcome::ahead);
        else u->result = u->o.ahead();
    }
    return u;
}
int32_t settle_once(UnderWay& u) {
    if (!u.settled) {
        if (u.posted) {
            if (!u.made.load(std::memory_order_acquire)) (void)card_writer().wait();
            g_cards[u.slot].writing = false;
        }
        if (!u.posted || u.o.ahead) u.result = settle(u.slot, u.o, u.o.ahead ? u.result : kReady);
        u.settled = true;
        if (u.o.changes()) change_ends();
    }
    return u.result;
}
// The card's time is up: the call ends, and `then` is given its result. A change to the card's files is
// written whole and flushed to the disk twice (the save history's copy, then the save), 10 to 150 ms
// on a hard disk and more on a busy one: made on the game's thread, the picture and the sound stood
// still for it at every save. It is made on a thread of its own, with the card busy meanwhile as it
// has been, and looked at again each half millisecond until it is done.
// (The change is made as the card's time ends, not once a sleeping thread runs again: a reset waits for
// the card with the other threads stopped, and a thread ended in its sleep left its change under way.)
void complete(Cpu& c, const std::shared_ptr<UnderWay>& u, std::function<void(Cpu&, int32_t)> then) {
    if (g_card_off_thread && !u->settled && !u->posted && u->o.changes() && g_cards[u->slot].mounted && card_in(u->slot))
        post_to_card(u, &Outcome::commit);
    if (u->posted && !u->settled && !u->made.load(std::memory_order_acquire)) {
        run_after(kTimerHz / 2000, [u, then = std::move(then)](Cpu& cc) { complete(cc, u, then); });
        return;
    }
    end_transfer(g_cards[u->slot]);
    const int32_t result = settle_once(*u);
    std::erase(g_under_way, u);
    g_cards[u->slot].result = result;
    then(c, result);
}
void finish(Cpu& c, uint32_t slot, Outcome o, const char* who) {
    int32_t result = o.result;
    const bool waited = o.transfer && o.ticks, held = o.held;
    if (waited) {
        if (in_interrupt()) rt::fatal(&c, "%s from an interrupt: it would wait for the card there for ever", who);
        const uint64_t ticks = o.ticks;
        // (Its own call's end: another thread may have the card again by the time this one runs.)
        const auto ended = std::make_shared<std::optional<int32_t>>();
        run_after(ticks, [slot, u = begin_call(slot, std::move(o)), ended](Cpu& cc) {
            complete(cc, u, [slot, ended](Cpu& at, int32_t made) {
                *ended = made;
                wake_all(at, kWaitKey + slot);
            });
        });
        while (!*ended) wait_on(c, kWaitKey + slot);
        result = **ended;
    } else if (o.transfer) {
        result = settle(slot, o, o.ahead ? o.ahead() : kReady);
    }
    // CARDGetResultCode's answer: what the SDK keeps in the control block, which CARDProbeEx leaves alone.
    if (slot < kSlots && held && std::strcmp(who, "CARDProbeEx") != 0) g_cards[slot].result = result;
    if (devices_log()) {
        // (The game probes both slots every frame: only a change of answer is worth a line.)
        static int32_t probed[kSlots] = {1, 1};
        const bool probe = std::strcmp(who, "CARDProbeEx") == 0 && slot < kSlots;
        if (!probe || probed[slot] != result)
            rt::log("card: %s (slot %u) = %d%s", who, slot, result, waited ? ", after the card's time" : "");
        if (probe) probed[slot] = result;
    }
    c.r[3] = static_cast<uint32_t>(result);
}
// The asynchronous forms: a refusal is returned; otherwise READY, and the
// result goes to callback(slot, result) when the card is done.
void finish_async(Cpu& c, uint32_t slot, Outcome o, uint32_t callback) {
    if (!o.transfer) {
        if (devices_log()) rt::log("card: an asynchronous call (slot %u) = %d", slot, o.result);
        if (slot < kSlots && o.held) g_cards[slot].result = o.result;
        c.r[3] = static_cast<uint32_t>(o.result);
        return;
    }
    const uint64_t ticks = o.ticks;
    run_after(ticks, [slot, u = begin_call(slot, std::move(o)), callback](Cpu& cc) {
        complete(cc, u, [slot, callback](Cpu& at, int32_t result) {
            if (devices_log()) rt::log("card: an asynchronous call (slot %u) = %d, by callback", slot, result);
            wake_all(at, kWaitKey + slot);
            if (callback) guest_callback(at, callback, slot, static_cast<uint32_t>(result));
        });
    });
    c.r[3] = static_cast<uint32_t>(kReady);
}
uint32_t info_slot(uint32_t info) { return std::min(rt::peek32(info + kInfoChan), kSlots - 1); }  // for an outcome that waits: a valid one

// ---- the API
void CARDInit(Cpu&) {
    configure_card_pull(std::getenv("BILLY_CARD_PULL_AT"));
    std::error_code ec;
    fs::create_directories(card_folder(0), ec);
    if (ec)
        rt::fatal(nullptr, "can't create the memory card's folder %s: %s. The game keeps its saves there: make the data folder "
                  "writable (a read-only or full drive, or a file called card-a in its place), or set QILIN_SAVE_DIR to another folder",
                  qilin::utf8_path(card_folder(0)).c_str(), ec.message().c_str());
    rt::log("saves: memory card A is %s%s", qilin::utf8_path(card_folder(0)).c_str(),
            card_present(1) ? ", and there is a card B beside it" : "");
    for (uint32_t slot = 0; slot < kSlots; ++slot) look_at_card(slot);
}
void CARDProbeEx(Cpu& c) { finish(c, c.r[3], do_probe(c.r[3], c.r[4], c.r[5]), "CARDProbeEx"); }  // (slot, memSize*, sectorSize*)
void CARDMountAsync(Cpu& c) { finish_async(c, c.r[3], do_mount(c.r[3], c.r[5]), c.r[6]); }       // (..., attach)
// (The SDK's DoUnmount leaves NOCARD as the result code, while CARDUnmount itself returns READY.)
void CARDUnmount(Cpu& c) {
    const uint32_t slot = c.r[3];
    finish(c, slot, do_unmount(slot), "CARDUnmount");
    if (slot < kSlots && c.r[3] == static_cast<uint32_t>(kReady)) g_cards[slot].result = kNoCard;
}
void CARDCheckExAsync(Cpu& c) { finish_async(c, c.r[3], do_check(c.r[3], c.r[4]), c.r[5]); }     // (slot, transferred*, cb)
void CARDFreeBlocks(Cpu& c) { finish(c, c.r[3], do_free_blocks(c.r[3], c.r[4], c.r[5]), "CARDFreeBlocks"); }
// Billy Hatcher's SDK: CARDCheckAsync(slot, cb) and CARDFormatAsync(slot, cb) wrap the two above
// (801ECFD4, 801EE210); CARDGetResultCode(slot) reads the control block's result (801EA3A8).
void CARDCheckAsync(Cpu& c) { finish_async(c, c.r[3], do_check(c.r[3], 0), c.r[4]); }
void CARDFormatAsync(Cpu& c) { finish_async(c, c.r[3], do_format(c.r[3]), c.r[4]); }
void CARDGetResultCode(Cpu& c) {
    c.r[3] = static_cast<uint32_t>(c.r[3] < kSlots ? g_cards[c.r[3]].result : kFatal);
}
void CARDFormatRegionAsync(Cpu& c) { finish_async(c, c.r[3], do_format(c.r[3]), c.r[5]); }       // (slot, encoding, cb)
void CARDOpen(Cpu& c) { finish(c, c.r[3], do_open(c.r[3], guest_string(c.r[4]), c.r[5]), "CARDOpen"); }
void CARDClose(Cpu& c) {
    const uint32_t slot = info_slot(c.r[3]);
    finish(c, slot, do_close(c.r[3]), "CARDClose");
}
// (Those that stamp the file's time call the OS's clock, which leaves its answer in r3: the slot is read first.)
void CARDCreateAsync(Cpu& c) {  // (slot, name, size, info, cb)
    const uint32_t slot = c.r[3], cb = c.r[7];
    finish_async(c, slot, do_create(c, slot, guest_string(c.r[4]), c.r[5], c.r[6]), cb);
}
void CARDReadAsync(Cpu& c) {
    const uint32_t slot = info_slot(c.r[3]), cb = c.r[7];
    finish_async(c, slot, do_read(c.r[3], c.r[4], c.r[5], c.r[6]), cb);
}
void CARDWriteAsync(Cpu& c) {
    const uint32_t slot = info_slot(c.r[3]), cb = c.r[7];
    finish_async(c, slot, do_write(c, c.r[3], c.r[4], c.r[5], c.r[6]), cb);
}
void CARDDeleteAsync(Cpu& c) { finish_async(c, c.r[3], do_delete_name(c.r[3], guest_string(c.r[4])), c.r[5]); }
void CARDGetStatus(Cpu& c) { finish(c, c.r[3], do_get_status(c.r[3], c.r[4], c.r[5]), "CARDGetStatus"); }
void CARDSetStatusAsync(Cpu& c) {  // (slot, fileNo, stat, cb)
    const uint32_t slot = c.r[3], cb = c.r[6];
    finish_async(c, slot, do_set_status(c, slot, c.r[4], c.r[5]), cb);
}

const build::Native kReplacements[] = {
    {"CARDInit", CARDInit},
    {"CARDFreeBlocks", CARDFreeBlocks},
    {"CARDCheckExAsync", CARDCheckExAsync},
    {"CARDCheckAsync", CARDCheckAsync},
    {"CARDGetResultCode", CARDGetResultCode},
    {"CARDProbeEx", CARDProbeEx},
    {"CARDMountAsync", CARDMountAsync},
    {"CARDUnmount", CARDUnmount},
    {"__CARDFormatRegionAsync", CARDFormatRegionAsync},
    {"CARDFormatAsync", CARDFormatAsync},
    {"CARDOpen", CARDOpen},
    {"CARDClose", CARDClose},
    {"CARDCreateAsync", CARDCreateAsync},
    {"CARDReadAsync", CARDReadAsync},
    {"CARDWriteAsync", CARDWriteAsync},
    {"CARDDeleteAsync", CARDDeleteAsync},
    {"CARDGetStatus", CARDGetStatus},
    {"CARDSetStatusAsync", CARDSetStatusAsync},
};

}  // namespace

fs::path card_folder(uint32_t slot) { return user() / (slot == 0 ? "card-a" : "card-b"); }
void set_disk_space_query(DiskSpaceQuery query) { g_disk_space = query ? query : host_disk_space; }
bool card_present(uint32_t slot) {
    std::error_code ec;
    return slot < kSlots && fs::is_directory(card_folder(slot), ec);
}
bool card_busy() {
    return std::any_of(g_cards.begin(), g_cards.end(), [](const Card& k) { return k.busy; });
}

unsigned card_finish_now() {
    unsigned made = 0;
    for (const auto& u : std::vector(g_under_way))
        if (u->o.changes() && !u->settled) {
            settle_once(*u);
            ++made;
        }
    return made;
}

std::string take_card_problem() {
    const std::lock_guard l(g_problem_lock);
    return std::exchange(g_problem, {});
}

bool card_saving(uint64_t quiet_ns) {
    if (g_changes_under_way.load() != 0) return true;
    const uint64_t last = g_last_change.load();
    if (last == kNoChange) return false;
    const uint64_t now = time_base();  // (another thread may have ended one since the load)
    return (now > last ? now - last : 0) < ticks_from_us(quiet_ns / 1000);
}

bool card_in_use() { return card_busy() || card_saving(kCardQuietNs); }

// ---- the settings menu's card manager (card.hpp)
namespace {
// What the card manager can't do now, if anything: a card in a call has a change on its way to
// the folder (made when the game's thread runs again), which a change from here would cross; and
// between the calls of one save, the rest of it would go into a save changed from here.
bool manager_refuses(uint32_t slot, std::string& error) {
    if (slot >= kSlots) error = "there is no such slot";
    else if (card_in_use()) error = "the game is using the memory card: close the menu a moment, then try again";
    else if (!card_present(slot)) error = std::string("there is no card in slot ") + char('A' + slot);
    else return false;
    return true;
}
// A card the game has mounted sees the change at once, as a card taken out and put back would be.
void manager_changed(uint32_t slot) {
    if (g_cards[slot].mounted) scan(slot, kMenuWaits);
}
// Whether `file` is a file of the card in `slot`'s folder.
bool in_card(uint32_t slot, const fs::path& file) {
    std::error_code ec;
    return fs::equivalent(file.parent_path(), card_folder(slot), ec) && !ec;
}
// A card file's bytes as text to show: printable ASCII, anything else '?', up to a NUL.
std::string shown_text(const uint8_t* bytes, size_t most) {
    std::string out;
    for (size_t i = 0; i < most && bytes[i]; ++i) out += bytes[i] >= 0x20 && bytes[i] < 0x7F ? static_cast<char>(bytes[i]) : '?';
    return out;
}
}  // namespace

std::vector<CardSave> card_saves(uint32_t slot, std::vector<std::string>* problems) {
    std::vector<CardSave> out;
    if (slot >= kSlots || !card_present(slot)) return out;
    const std::vector<Entry> files = folder_entries(slot, problems, nullptr, !g_cards[slot].writing);  // (a mount or a change may be under way on the card's thread)
    for (size_t i = 0; i < files.size(); ++i) {
        const Entry& f = files[i];
        CardSave s;
        // (The first of a save's copies is the one the card uses: folder_entries.)
        for (size_t j = 0; j < files.size(); ++j)
            if (j != i && same_save(files[j], f)) s.copy = j < i ? CardSave::Copy::left_out : s.copy == CardSave::Copy::left_out ? s.copy : CardSave::Copy::used;
        s.file = f.host;
        s.game = shown_text(f.e.data() + kGame, 6);
        s.name = shown_text(f.e.data() + kName, kNameLength);
        s.blocks = blocks_of(f);
        s.time = get32(f, kTime);
        s.this_game = own(f);
        // Its comment: the first of the two 32-byte lines at the comment's address in its data.
        if (const uint32_t at = get32(f, kCommentAddr); at != 0xFFFFFFFFu && uint64_t{at} + 32 <= uint64_t{s.blocks} * kCardSectorSize) {
            uint8_t line[32] = {};
            if (FILE* in = open_file(f.host, "rb")) {  // (not waited for: its words only)
                if (rt::seek_file(in, static_cast<int64_t>(kEntrySize + at), SEEK_SET) && std::fread(line, 1, sizeof line, in) == sizeof line)
                    s.comment = shown_text(line, sizeof line);
                std::fclose(in);
            }
        }
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const CardSave& a, const CardSave& b) {
        return a.this_game != b.this_game ? a.this_game : a.game != b.game ? a.game < b.game : a.name != b.name ? a.name < b.name : a.copy < b.copy;
    });
    return out;
}

uint32_t card_blocks_used(uint32_t slot) {
    uint32_t used = 0;
    if (slot < kSlots && card_present(slot))
        for (const Entry& f : folder_entries(slot, nullptr, nullptr, !g_cards[slot].writing)) used += blocks_of(f);
    return used;
}

fs::path card_export_folder() { return user() / "exported-saves"; }

bool card_export(const fs::path& file, const fs::path& folder, fs::path& written, std::string& error) {
    std::string why;
    copies::Patience patience{kMenuWaits};
    auto unread = copies::Unread::no;
    const std::optional<Entry> f = read_entry(file, why, patience, unread);
    std::vector<uint8_t> bytes;
    if (!f || !read_whole(file, bytes)) {
        error = qilin::utf8_path(file.filename()) + " can't be read" + (why.empty() ? std::string() : " (" + why + ")");
        return false;
    }
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) {
        error = "the folder " + qilin::utf8_path(folder) + " can't be made (" + ec.message() + ")";
        return false;
    }
    // Under its own name, or <name>~2.gci and on: an export never writes over a file already there.
    const std::string stem = qilin::utf8_path(file.stem());
    fs::path target = folder / file.filename();
    for (unsigned n = 2; (fs::exists(target, ec) || ec) && n < 1000; ++n) target = folder / qilin::native_path(stem + "~" + std::to_string(n) + kSuffix);
    if (fs::exists(target, ec) || ec) {
        error = "there is no free name for it in " + qilin::utf8_path(folder);
        return false;
    }
    if (!rt::write_file_atomically(target, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), &ec)) {
        error = "it couldn't be written to " + qilin::utf8_path(target) + (ec ? " (" + ec.message() + ")" : std::string());
        return false;
    }
    written = target;
    rt::log("saves: %s exported to %s", qilin::utf8_path(file).c_str(), qilin::utf8_path(target).c_str());
    return true;
}

bool card_import(uint32_t slot, const fs::path& from, bool replace, std::string& said, std::string& error) {
    if (manager_refuses(slot, error)) return false;
    const std::string extension = lower_ascii(qilin::utf8_path(from.extension()));
    if (extension != kSuffix && extension != ".gcs" && extension != ".sav") {
        error = "only .gci, .gcs and .sav saves can be imported";
        return false;
    }
    if (extension == kSuffix && in_card(slot, from)) {
        error = qilin::utf8_path(from.filename()) + " is on this card already";
        return false;
    }
    std::vector<uint8_t> bytes;
    std::string why;
    std::optional<Save> save;
    if (read_save_file(from, bytes, why)) save = as_gci(bytes, extension, why);
    if (!save) {
        error = qilin::utf8_path(from.filename()) + " isn't a save the card can take: " + why;
        return false;
    }
    fs::path written;
    bool replaced = false;
    if (!put_on_card(slot, *save, replace, written, replaced, why)) {
        error = qilin::utf8_path(from.filename()) + " wasn't imported: " + why;
        return false;
    }
    manager_changed(slot);
    said = "Imported " + qilin::utf8_path(from.filename()) + " onto card " + char('A' + slot) + " as " + qilin::utf8_path(written.filename()) +
           (replaced ? " (the save it replaced is in the previous saves)." : ".");
    rt::log("saves: %s imported onto card %c as %s%s", qilin::utf8_path(from).c_str(), 'A' + slot, qilin::utf8_path(written).c_str(),
            replaced ? " (the save it replaced kept in save-backups)" : "");
    return true;
}

bool card_delete(uint32_t slot, const fs::path& file, std::string& error) {
    if (manager_refuses(slot, error)) return false;
    if (!in_card(slot, file)) {
        error = qilin::utf8_path(file.filename()) + " isn't on that card";
        return false;
    }
    std::string why;
    if (!backup_save(user(), file, why)) {
        error = "it couldn't be kept in save-backups first (" + why + "): not deleted";
        return false;
    }
    std::error_code ec;
    if (!remove_file(file, ec)) {
        error = qilin::utf8_path(file.filename()) + " couldn't be deleted" + (ec ? " (" + ec.message() + ")" : std::string());
        return false;
    }
    manager_changed(slot);
    rt::log("saves: %s deleted from the settings menu (kept in save-backups)", qilin::utf8_path(file).c_str());
    return true;
}

bool set_card_inserted(uint32_t slot, bool in, std::string& error) {
    if (slot != 1) {
        error = "slot A always holds a card";
        return false;
    }
    if (card_in_use()) {
        error = "the game is using the memory card: close the menu a moment, then try again";
        return false;
    }
    if (in == card_present(slot)) return true;
    // (What the game is told of the slot is new at once, and a look under way is out of date.)
    struct Changed {
        ~Changed() {
            {
                const std::lock_guard hold(g_looks[1].lock);
                ++g_looks[1].changes;
            }
            look_at_card(1);
        }
    };
    const Changed changed;
    fs::path removed = card_folder(slot);
    removed += ".removed";
    std::error_code ec;
    if (!in) {
        // Taken out as a card is pulled out: the game hears it at its next look at the slot.
        if (fs::exists(removed, ec) || ec) {
            error = qilin::utf8_path(removed) + " is there already: move it away first";
            return false;
        }
        fs::rename(card_folder(slot), removed, ec);
    } else if (fs::is_directory(removed, ec)) {
        fs::rename(removed, card_folder(slot), ec);
    } else {
        ec.clear();
        fs::create_directories(card_folder(slot), ec);  // a new, empty card
    }
    if (ec) {
        error = std::string("card B couldn't be ") + (in ? "put in" : "taken out") + " (" + ec.message() + ")";
        return false;
    }
    rt::log("saves: card B %s from the settings menu", in ? "put in" : "taken out");
    return true;
}

std::span<const rt::Provided> card_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

}  // namespace billy
