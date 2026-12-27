#include "save_history.hpp"
#include "file_time.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include <utility>
#include <cstdint>
#include <algorithm>
#include <map>
#include <atomic>
#include <array>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <stdexcept>
#include <system_error>
#include <ctime>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace billy {
namespace fs = std::filesystem;
namespace {
constexpr size_t kRestoreRequestBytes = 1024;

bool digits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// Existing histories use a timestamp and sequence. Merged card histories may
// also have numbered collision suffixes.
bool backup_name(const fs::path& path, int64_t* saved_at = nullptr) {
    if (path.extension() != ".bak") return false;
    const std::string name = qilin::utf8_path(path.stem());
    if (name.size() < 27 || name[20] != '-') return false;
    const auto first = std::string_view(name).substr(0, 20);
    if (!digits(first) || !digits(std::string_view(name).substr(21, 6))) return false;
    int64_t ticks = 0;
    const auto result = std::from_chars(first.data(), first.data() + first.size(), ticks);
    if (result.ec != std::errc{}) return false;
    std::string_view suffix(name.data() + 27, name.size() - 27);
    while (suffix.starts_with('-')) {
        suffix.remove_prefix(1);
        const auto next = std::min(suffix.find('-'), suffix.size());
        if (!digits(suffix.substr(0, next))) return false;
        suffix.remove_prefix(next);
    }
    if (!suffix.empty()) return false;
    if (saved_at) *saved_at = ticks;
    return true;
}

bool is_backup_entry(const fs::directory_entry& entry) {
    std::error_code ec;
    return backup_name(entry.path()) && fs::is_regular_file(entry.symlink_status(ec));
}

// Timestamp and sequence are fixed-width, but the collision suffixes from a
// merged history are not. Compare each such component as a decimal number.
bool backup_before(const fs::path& a, const fs::path& b) {
    const std::string a_stem = qilin::utf8_path(a.stem());
    const std::string b_stem = qilin::utf8_path(b.stem());
    constexpr size_t prefix_size = 27;
    std::string_view x = a_stem, y = b_stem;
    if (const int prefix = x.substr(0, prefix_size).compare(y.substr(0, prefix_size)); prefix)
        return prefix < 0;
    x.remove_prefix(prefix_size);
    y.remove_prefix(prefix_size);
    const auto next_number = [](std::string_view& tail) {
        tail.remove_prefix(1);  // a validated backup suffix starts with '-'
        auto number = tail.substr(0, tail.find('-'));
        tail.remove_prefix(number.size());
        const auto nonzero = number.find_first_not_of('0');
        return nonzero == number.npos ? std::string_view{} : number.substr(nonzero);
    };
    while (!x.empty() && !y.empty()) {
        const auto first = next_number(x), second = next_number(y);
        if (first.size() != second.size()) return first.size() < second.size();
        if (first != second) return first < second;
    }
    if (x.empty() != y.empty()) return x.empty();
    return a_stem < b_stem;
}

constexpr size_t kKeep = 5;
constexpr const char* kSuffix = ".history";
bool fail(std::string& error, const std::string& text, const std::error_code& ec = {}) {
    error = text + (ec ? ": " + ec.message() : ""); return false;
}
bool relative_safe(const fs::path& path) {
    if (path.empty() || path.is_absolute() || path.has_root_name()) return false;
    for (const auto& part : path)
        if (part == "." || part == ".." || qilin::utf8_path(part).find_first_of("\\:") != std::string::npos) return false;
    return true;
}
// Reject symlinks in either the history or the destination, not just '..'.
bool plain_path(const fs::path& root, const fs::path& relative) {
    if (!relative_safe(relative)) return false;
    std::error_code ec;
    fs::path at = root;
    const auto root_status = fs::symlink_status(root, ec);
    if (root_status.type() != fs::file_type::not_found && (ec || !fs::is_directory(root_status)))
        return false;
    for (const auto& part : relative) {
        at /= part;
        ec.clear();
        const auto status = fs::symlink_status(at, ec);
        if (fs::is_symlink(status)) return false;
        if (ec && ec != std::errc::no_such_file_or_directory) return false;
    }
    return true;
}
bool copy_flushed(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    // Waited for while another program holds it (a virus scanner, a sync client), and then kept open, so that
    // nothing takes it from under the copy: the copy failed, and the save or delete waiting on it with it.
    FILE* source = qilin::rt::open_file_waiting(from, "rb");
    if (!source) return fail(error, "cannot open the save to copy it (another program may have it open)");
    fs::copy_file(from, to, fs::copy_options::none, ec);
    std::fclose(source);
    if (ec) return fail(error, "cannot copy save", ec);
    // The copy is this program's to flush, whatever the save's own permissions: a read-only save (or
    // backup) was copied read-only and couldn't be opened to flush, so it could be neither kept (nor
    // then deleted by the game) nor restored.
    fs::permissions(to, fs::perms::owner_write, fs::perm_options::add, ec);
    FILE* f = qilin::rt::open_file_waiting(to, "r+b");
    if (!f) { fs::remove(to, ec); return fail(error, "cannot flush save copy"); }
    bool ok = qilin::rt::sync_file(f);
    ok = std::fclose(f) == 0 && ok;
    if (!ok) { fs::remove(to, ec); return fail(error, "save copy flush/close failed"); }
    return true;
}
// A save lives on a memory card: <folder>/card-a or card-b (card.cpp), one host file each.
bool on_a_card(const fs::path& relative) {
    const auto first = relative.begin();
    return first != relative.end() && (*first == "card-a" || *first == "card-b") && std::next(first) != relative.end();
}
bool backup_paths(const fs::path& folder, const fs::path& backup, fs::path& relative, fs::path& target, std::string& error, bool require_file = true) {
    const fs::path history = folder / "save-backups";
    relative = backup.lexically_relative(history);
    if (!plain_path(history, relative) || !backup_name(backup)) return fail(error, "invalid backup path");
    std::string parent = qilin::utf8_path(relative.parent_path().filename());
    if (!parent.ends_with(kSuffix)) return fail(error, "invalid backup directory");
    parent.resize(parent.size() - std::char_traits<char>::length(kSuffix));
    const fs::path destination = relative.parent_path().parent_path() / qilin::native_path(parent);
    if (!on_a_card(destination) || !plain_path(folder, destination)) return fail(error, "invalid save destination");
    target = folder / destination;
    std::error_code ec;
    if (require_file && !fs::is_regular_file(backup, ec)) return fail(error, "backup is missing", ec);
    return true;
}
struct RestorePreparation {
    std::string stage;
    bool had_save = false;
    bool has_expected = false;
    bool committed = false;
};

bool read_restore_backup(const fs::path& folder, const fs::path& request, fs::path& backup, std::string& error,
                         RestorePreparation* preparation = nullptr) {
    const bool applying = request.filename() == "restore-save.applying.txt";
    const size_t limit = kRestoreRequestBytes + (applying ? 96 : 0);
    std::string name;
    {
        std::ifstream input(request, std::ios::binary);
        if (!input) return fail(error, "cannot open the restore request");
        name.resize(limit + 1);
        input.read(name.data(), std::streamsize(name.size()));
        if (input.bad() || (!input && !input.eof())) return fail(error, "cannot read the restore request");
        name.resize(static_cast<size_t>(input.gcount()));
        if (name.size() > limit) return fail(error, "the restore request is too long");
    }
    if (name.starts_with("\xEF\xBB\xBF")) name.erase(0, 3);
    if (name.ends_with('\n')) name.pop_back();
    if (name.ends_with('\r')) name.pop_back();
    if (name.find('\0') != std::string::npos) return fail(error, "invalid restore request");
    if (const auto split = name.find('\n'); split != std::string::npos) {
        constexpr std::string_view prefix = "prepared ";
        std::string_view record(name.data() + split + 1, name.size() - split - 1);
        constexpr std::string_view commit_suffix = " committed", image_suffix = " image";
        const bool committed = record.ends_with(commit_suffix);
        const bool has_expected = committed || record.ends_with(image_suffix);
        if (has_expected) record.remove_suffix(committed ? commit_suffix.size() : image_suffix.size());
        if (!applying || !record.starts_with(prefix) || record.size() < prefix.size() + 3 ||
            record[record.size() - 2] != ' ' || (record.back() != '0' && record.back() != '1'))
            return fail(error, "invalid prepared restore request");
        const auto stage = record.substr(prefix.size(), record.size() - prefix.size() - 2);
        constexpr std::string_view stage_prefix = ".qilin-restore-";
        if (!stage.starts_with(stage_prefix)) return fail(error, "invalid prepared restore stage");
        const auto suffix = stage.substr(stage_prefix.size());
        const auto dash = suffix.find('-');
        if (dash == suffix.npos || !digits(suffix.substr(0, dash)) || !digits(suffix.substr(dash + 1)))
            return fail(error, "invalid prepared restore stage");
        if (preparation) *preparation = {std::string(stage), record.back() == '1', has_expected, committed};
        name.resize(split);
        if (name.ends_with('\r')) name.pop_back();
    }
    if (name.empty() || name.size() > kRestoreRequestBytes || name.find('\r') != std::string::npos)
        return fail(error, "invalid restore request");
    try {
        backup = folder / "save-backups" / qilin::native_path(name).make_preferred();  // (written with "/", which parts nothing in a card_data_folder)
    } catch (const std::system_error& e) {
        return fail(error, "invalid UTF-8 in restore request", e.code());
    } catch (const std::runtime_error&) {
        return fail(error, "invalid UTF-8 in restore request");
    }
    return true;
}

bool prune(const fs::path& folder, const fs::path& dir, std::string& error) {
    // The copies past the newest five go, as far as they can: the new copy is kept (or moved) already,
    // and an old one that can't be removed (held open by another program, say) mustn't refuse the
    // save it was made for (and every later one); it is tried again at the next.
    // A backup's staging directory (.qilin-backup-*) left by a run that ended inside one (a crash,
    // the power going) goes too, once it is an hour old: no copy still being made is that old.
    // Only the files a stage holds are removed, and then the directory if that left it empty.
    std::error_code ec;
    std::vector<fs::path> backups, stale_stages;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (is_backup_entry(*it)) {
            backups.push_back(it->path());
            continue;
        }
        std::error_code entry_ec;
        if (!it->path().filename().native().starts_with(fs::path(".qilin-backup-").native()) || !fs::is_directory(it->symlink_status(entry_ec))) continue;
        const auto written = fs::last_write_time(it->path(), entry_ec);
        if (!entry_ec && now - written > std::chrono::hours(1)) stale_stages.push_back(it->path());
    }
    for (const fs::path& stage : stale_stages) {
        std::error_code stage_ec;
        for (const char* name : {"save", "before", "expected"}) fs::remove(stage / name, stage_ec);
        fs::remove(stage, stage_ec);  // (not empty: something else's, left alone)
    }
    std::sort(backups.begin(), backups.end(), backup_before);
    if (backups.size() > kKeep) {
        // A save can rotate history between selection and the next startup.
        // Keep both requests while they wait to be consumed.
        fs::path selected[2];
        std::string ignored;
        const fs::path pending = folder / "restore-save.txt";
        const fs::path applying = folder / "restore-save.applying.txt";
        if (fs::is_regular_file(fs::symlink_status(pending, ec)))
            read_restore_backup(folder, pending, selected[0], ignored);
        if (fs::is_regular_file(fs::symlink_status(applying, ec)))
            read_restore_backup(folder, applying, selected[1], ignored);
        for (size_t i = 0; i + kKeep < backups.size(); ++i) {
            if (backups[i] != selected[0] && backups[i] != selected[1])
                fs::remove(backups[i], ec);
        }
    }
    error.clear(); return true;
}
// Compare in chunks because Wii saves can be much larger than a card entry.
bool same_save(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const auto size = fs::file_size(a, ec);
    if (ec || fs::file_size(b, ec) != size || ec) return false;
    std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    if (!left || !right) return false;
    std::array<char, 16384> x, y;
    for (;;) {
        left.read(x.data(), x.size());
        right.read(y.data(), y.size());
        const auto count = left.gcount();
        if (left.bad() || right.bad() || right.gcount() != count ||
            !std::equal(x.begin(), x.begin() + count, y.begin())) return false;
        if (left.eof() || right.eof()) return left.eof() && right.eof();
        if (!left || !right) return false;
    }
}

// Rename without replacing a name reserved by another writer.
void rename_save_exclusively(const fs::path& from, const fs::path& to, std::error_code& ec) {
    ec.clear();
#if defined(_WIN32)
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return;
        const DWORD error = GetLastError();
        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS || GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) {
            ec = std::make_error_code(std::errc::file_exists);
            return;
        }
        if (tries == 100 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION)) {
            ec.assign(static_cast<int>(error), std::system_category());
            return;
        }
        Sleep(10);
    }
#else
    bool moved = false;
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned rename_noreplace = 1;
    moved = syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), rename_noreplace) == 0;
    if (!moved && errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
        ec.assign(errno, std::generic_category());
        return;
    }
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    moved = renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0;
    if (!moved && errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) {
        ec.assign(errno, std::generic_category());
        return;
    }
#endif
    if (!moved && (link(from.c_str(), to.c_str()) != 0 || unlink(from.c_str()) != 0)) {
        ec.assign(errno, std::generic_category());
        return;
    }
    const int dir = open(to.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        (void)fsync(dir);
        close(dir);
    }
#endif
}

// Stage on the destination filesystem, in a private directory.
fs::path reserve_stage(const fs::path& parent, std::string_view kind, std::string& error) {
    static std::atomic<uint64_t> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string prefix = ".qilin-" + std::string(kind) + "-" + std::to_string(static_cast<uint64_t>(ticks)) + "-";
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto stage = parent /
            (prefix + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        std::error_code ec;
        if (fs::create_directory(stage, ec)) return stage;
        if (ec && ec != std::errc::file_exists) {
            fail(error, "cannot reserve save staging directory", ec);
            return {};
        }
    }
    fail(error, "cannot find an unused save staging directory");
    return {};
}

struct SaveStage {
    fs::path directory;
    ~SaveStage() {
        if (directory.empty()) return;
        std::error_code ec;
        if (!fs::is_directory(fs::symlink_status(directory, ec))) return;
        fs::remove(directory / "save", ec);
        fs::remove(directory / "before", ec);
        fs::remove(directory / "expected", ec);
        fs::remove(directory, ec);
    }
};

struct Snapshot {
    fs::path directory;
    fs::path created;
};

bool make_snapshot(const fs::path& folder, const fs::path& file, Snapshot& snapshot, std::string& error) {
    const fs::path relative = file.lexically_relative(folder);
    if (!on_a_card(relative) || !plain_path(folder, relative)) return fail(error, "invalid save path");
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return fail(error, "save is not a regular file", ec);
    const fs::path history_root = folder / "save-backups";
    fs::path history_relative = relative;
    history_relative += kSuffix;
    if (!plain_path(history_root, history_relative)) return fail(error, "invalid history path");
    const fs::path dir = history_root / history_relative;
    fs::create_directories(dir, ec);
    if (ec) return fail(error, "cannot create save history", ec);
    // Named by the time, so that the names sort in the order the copies were made and pruning takes
    // the oldest. A clock set back (by hand, a flat CMOS battery) would name a new copy before the
    // ones kept, and the pruning below would take it at once: it is named after the newest instead.
    long long ticks = std::max<long long>(
        0, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    fs::path latest;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!is_backup_entry(*it)) continue;
        if (latest.empty() || backup_before(latest, it->path())) latest = it->path();
        int64_t stamp = 0;
        if (backup_name(it->path(), &stamp) && stamp < std::numeric_limits<int64_t>::max())
            ticks = std::max(ticks, static_cast<long long>(stamp + 1));
    }
    if (ec) return fail(error, "cannot list the save's backups", ec);
    snapshot.directory = dir;
    if (!latest.empty() && same_save(file, latest)) {
        return true;
    }
    auto stage = reserve_stage(dir, "backup", error);
    if (stage.empty()) return false;
    const SaveStage staged{std::move(stage)};
    const auto temporary = staged.directory / "save";
    if (!copy_flushed(file, temporary, error)) return false;
    for (unsigned sequence = 0; sequence <= 999999; ++sequence) {
        char name[32];
        std::snprintf(name, sizeof name, "%020lld-%06u.bak", ticks, sequence);
        const auto destination = dir / name;
        rename_save_exclusively(temporary, destination, ec);
        if (!ec) {
            snapshot.created = destination;
            return true;
        }
        if (ec != std::errc::file_exists) return fail(error, "cannot commit save backup", ec);
    }
    return fail(error, "no free backup name");
}
}  // namespace

fs::path card_data_folder(const fs::path& folder) {
#if defined(_WIN32)
    // (120 characters are room for "save-backups", the card, a save's name, ".history" and a backup's own name.)
    const auto long_form = [](const fs::path& p) { return p.native().starts_with(L"\\\\?\\") || p.native().starts_with(L"\\\\.\\"); };
    if (long_form(folder)) return folder;
    std::error_code ec;
    fs::path whole = fs::absolute(folder, ec);
    if (ec) return folder;
    if (long_form(whole)) return whole;  // (libc++'s lexically_normal would take its beginning off)
    whole = whole.lexically_normal().make_preferred();
    const std::wstring& name = whole.native();
    if (name.size() < 140) return folder;
    return name.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + name.substr(2) : L"\\\\?\\" + name;
#else
    return folder;
#endif
}

namespace {
// `file`, named in the user folder as the caller gave it, in the one used here.
fs::path within(const fs::path& user, const fs::path& folder, const fs::path& file) {
    const fs::path relative = file.lexically_relative(user);
    if (user == folder || relative.empty() || *relative.begin() == "..") return file;  // (in it already, or somewhere else)
    return folder / relative;
}
}  // namespace

bool backup_save(const fs::path& user, const fs::path& its_file, std::string& error) {
    const fs::path folder = card_data_folder(user);
    const fs::path file = within(user, folder, its_file);
    Snapshot snapshot;
    return make_snapshot(folder, file, snapshot, error) && prune(folder, snapshot.directory, error);
}

std::vector<SaveBackup> save_backups(const fs::path& user) {
    const fs::path folder = card_data_folder(user);
    std::vector<SaveBackup> out;
    const fs::path root = folder / "save-backups";
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!is_backup_entry(*it)) continue;
        fs::path relative, target;
        std::string error;
        if (backup_paths(folder, it->path(), relative, target, error))
        {
            const std::string stamp = qilin::utf8_path(it->path().stem()).substr(0, 20);
            int64_t ticks = 0;
            const char* stamp_end = stamp.data() + stamp.size();
            const auto parsed = std::from_chars(stamp.data(), stamp_end, ticks);
            ticks = qilin::kept_at(it->path(), ticks);
            const char* label = "Unknown date";
            char formatted[64]{};
            if (parsed.ec == std::errc{} && parsed.ptr == stamp_end && ticks >= 0 && std::in_range<std::time_t>(ticks / 1000000)) {
                const auto seconds = static_cast<std::time_t>(ticks / 1000000);
                std::tm calendar{};
#if defined(_WIN32)
                const bool converted = localtime_s(&calendar, &seconds) == 0;
#else
                const bool converted = localtime_r(&seconds, &calendar) != nullptr;
#endif
                if (converted && std::strftime(formatted, sizeof formatted, "%Y-%m-%d %H:%M:%S", &calendar) != 0)
                    label = formatted;
            }
            const std::string kind = *target.lexically_relative(folder).begin() == "card-a" ? "Card A: " : "Card B: ";
            // The card file's name as the game gives it, not as the host's file name escapes it (%20 and
            // the like, card.cpp's host_name); and whether that save is still on the card: a deleted
            // one's copies looked like any other's, and a player looking for it couldn't tell.
            std::string shown = qilin::utf8_path(target.stem());
            for (size_t at = 0; (at = shown.find('%', at)) != std::string::npos; ++at) {
                unsigned value = 0;
                if (at + 2 < shown.size() && std::from_chars(shown.data() + at + 1, shown.data() + at + 3, value, 16).ptr == shown.data() + at + 3 &&
                    value >= 0x20 && value < 0x7F)
                    shown.replace(at, 3, 1, static_cast<char>(value));
            }
            std::error_code there_ec;
            const bool there = fs::exists(target, there_ec);
            out.push_back({it->path(), kind + shown + " / " + label + (there || there_ec ? "" : " (no longer on the card)")});
        }
    }
    std::sort(out.begin(), out.end(), [](const SaveBackup& a, const SaveBackup& b) {
        const auto a_name = a.file.filename();
        const auto b_name = b.file.filename();
        return a_name == b_name ? a.file > b.file : backup_before(b_name, a_name);
    });
    // Separate choices that have the same local time, including unknown dates.
    struct Position {
        size_t total = 0;
        size_t newest_first = 0;
    };
    std::map<std::string, Position> labels;
    for (const auto& backup : out) ++labels[backup.label].total;
    for (auto& backup : out) {
        auto& position = labels.at(backup.label);
        if (position.total > 1) {
            backup.label += " (" + std::to_string(++position.newest_first) + " of " +
                            std::to_string(position.total) + ")";
        }
    }
    return out;
}

bool request_save_restore(const fs::path& user, const fs::path& its_backup, std::string& error) {
    const fs::path folder = card_data_folder(user);
    const fs::path backup = within(user, folder, its_backup);
    std::error_code inspection;
    const auto applying = fs::symlink_status(folder / "restore-save.applying.txt", inspection);
    if (applying.type() != fs::file_type::not_found) {
        if (inspection) return fail(error, "Cannot inspect the previous restore request", inspection);
        return fail(error, "Cancel the unfinished restore before choosing another backup.");
    }
    fs::path relative, target;
    if (!backup_paths(folder, backup, relative, target, error)) return false;
    const std::u8string line = relative.generic_u8string();
    if (line.size() >= kRestoreRequestBytes || line.find_first_of(u8"\r\n") != line.npos)
        return fail(error, "the backup path cannot fit on one restore request line");
    // A card B save with no card B in (taken out from the menu: card-b.removed) made a new card B at
    // the restart, holding that one save, and the card taken out could then no longer go back in.
    if (std::error_code ec; !fs::is_directory(target.parent_path(), ec))
        return fail(error, "that save's card isn't in: put it in (Memory cards) and restore again");
    const std::string text = std::string(line.begin(), line.end()) + '\n';
    // On the disk before it is renamed in and the game restarts (as the settings and the saves are):
    // a power cut or a crash between could otherwise leave an empty request, set aside at the next
    // start as a failed one, and the chosen save never restored.
    std::error_code ec;
    if (!qilin::rt::write_file_atomically(folder / "restore-save.txt", text, &ec))
        return fail(error, "cannot commit restore request", ec);
    error.clear(); return true;
}

namespace {
// Keep the operation's request separate from new menu selections. A restart
// first resumes a request it had already claimed.
bool claim_restore(const fs::path& folder, fs::path& request, std::string& error) {
    request = folder / "restore-save.applying.txt";
    std::error_code ec;
    auto status = fs::symlink_status(request, ec);
    if (status.type() != fs::file_type::not_found) {
        if (ec) return fail(error, "cannot inspect the active restore request", ec);
        if (!fs::is_regular_file(status)) return fail(error, "active restore request is not a regular file");
        return true;
    }
    const auto pending = folder / "restore-save.txt";
    status = fs::symlink_status(pending, ec);
    if (status.type() == fs::file_type::not_found) {
        request.clear();
        return true;
    }
    if (ec) return fail(error, "cannot inspect restore request", ec);
    if (!fs::is_regular_file(status)) return fail(error, "restore request is not a regular file");
    rename_save_exclusively(pending, request, ec);
    return !ec || fail(error, "cannot claim restore request", ec);
}

bool apply_request(const fs::path& folder, const fs::path& request, bool& restored, bool& retry, fs::path& stage, std::string& error) {
    std::error_code ec;
    fs::path backup, relative, target;
    RestorePreparation preparation;
    if (!read_restore_backup(folder, request, backup, error, &preparation)) return false;
    const bool resuming = !preparation.stage.empty();
    if (!backup_paths(folder, backup, relative, target, error, !resuming)) return false;
    const auto live_save = fs::symlink_status(target, ec);
    const bool had_live_save = live_save.type() != fs::file_type::not_found;
    if (had_live_save && (ec || !fs::is_regular_file(live_save)))
        return fail(error, "the restore destination is not a regular file", ec);

    const auto finish_request = [&] {
        restored = true;
        // Clear the superseded request before discarding the in-progress proof.
        const auto queued = folder / "restore-save.txt";
        const auto status = fs::symlink_status(queued, ec);
        if (status.type() != fs::file_type::not_found) {
            if (ec) return fail(error, "the save was restored, but the older request couldn't be inspected", ec);
            if (!fs::is_regular_file(status)) return fail(error, "the save was restored, but the older request isn't a regular file");
            fs::remove(queued, ec);
            if (ec) return fail(error, "the save was restored, but the older request couldn't be removed", ec);
        }
        fs::remove(request, ec);
        if (ec) return fail(error, "save restored but restore request cannot be removed", ec);
        const SaveStage cleanup{std::move(stage)};
        stage.clear();
        if (fs::is_directory(backup.parent_path(), ec)) prune(folder, backup.parent_path(), error);
        error.clear();
        return true;
    };

    if (!resuming && had_live_save && same_save(backup, target)) {
        fs::last_write_time(target, fs::file_time_type::clock::now(), ec);  // (the copy of the save written last: below)
        return finish_request();
    }

    const auto write_record = [&](const fs::path& directory, std::string_view state) {
        const auto source = relative.generic_u8string();
        const std::string record = std::string(source.begin(), source.end()) + "\nprepared " +
                                   qilin::utf8_path(directory.filename()) +
                                   (preparation.had_save ? " 1 " : " 0 ") + std::string(state) + "\n";
        return qilin::rt::write_file_atomically(request, record, &ec);
    };

    if (resuming) {
        const auto candidate = target.parent_path() / preparation.stage;
        const auto status = fs::symlink_status(candidate, ec);
        if (status.type() == fs::file_type::not_found && preparation.committed && had_live_save)
            return finish_request();
        if (!fs::is_directory(status))
            return fail(error, "the prepared restore stage is missing or invalid", ec);
        stage = candidate;
    } else {
        fs::create_directories(target.parent_path(), ec);
        if (ec) return fail(error, "cannot create restore destination", ec);
        SaveStage cleanup{reserve_stage(target.parent_path(), "restore", error)};
        if (cleanup.directory.empty()) return false;
        const bool copied = copy_flushed(backup, cleanup.directory / "save", error);
        // The copy has the backup's time: beside another copy of the save (<name>~2.gci) the card uses the one
        // written last, which the one just restored is.
        if (copied) fs::last_write_time(cleanup.directory / "save", fs::file_time_type::clock::now(), ec);
        if (!copied ||
            !copy_flushed(cleanup.directory / "save", cleanup.directory / "expected", error)) return false;
        preparation.had_save = fs::exists(target, ec);
        if (ec) return fail(error, "cannot inspect the current save", ec);
        if (preparation.had_save && !copy_flushed(target, cleanup.directory / "before", error)) return false;
        preparation.has_expected = true;
        if (!write_record(cleanup.directory, "image")) return fail(error, "cannot prepare restore request", ec);
        stage.swap(cleanup.directory);
    }

    if (preparation.committed) return finish_request();

    const auto temporary = stage / "save";
    const auto expected = stage / "expected";
    const auto staged = fs::symlink_status(temporary, ec);
    const auto plain_file = [](const fs::path& file) {
        std::error_code status_error;
        return fs::is_regular_file(fs::symlink_status(file, status_error));
    };
    if (resuming && (staged.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory)) {
        const auto& proof = preparation.has_expected ? expected : backup;
        if (plain_file(proof) && plain_file(target) && same_save(proof, target)) return finish_request();
        return fail(error, "the staged save is missing and the live save doesn't match the restore");
    }
    if (!fs::is_regular_file(staged) || ec) return fail(error, "the prepared save is missing or invalid", ec);
    if (preparation.has_expected && (!plain_file(expected) || !same_save(expected, temporary)))
        return fail(error, "the staged save no longer matches the selected backup");

    const bool target_exists = fs::exists(target, ec);
    if (ec) return fail(error, "cannot inspect the current save", ec);
    if (preparation.had_save) {
        const auto before = stage / "before";
        if (!fs::is_regular_file(fs::symlink_status(before, ec)) || ec || !same_save(before, target))
            return fail(error, "the current save changed before the restore could commit");
    } else if (target_exists) {
        return fail(error, "a new save appeared before the restore could commit");
    }

    Snapshot snapshot;
    if (preparation.had_save && !make_snapshot(folder, target, snapshot, error))
        return false;
    // A read-only save is replaced too: Windows refuses to rename over one, and the restore failed at every start.
    if (preparation.had_save && (fs::status(target, ec).permissions() & fs::perms::owner_write) == fs::perms::none)
        fs::permissions(target, fs::perms::owner_write, fs::perm_options::add, ec);
    if (preparation.had_save)
        qilin::rt::rename_file(temporary, target, ec);
    else
        rename_save_exclusively(temporary, target, ec);
    if (ec) {
        const auto replacement_error = ec;
        if (!snapshot.created.empty()) fs::remove(snapshot.created, ec);
        retry = true;
        return fail(error, "cannot restore save", replacement_error);
    }
    // Keep proof of the rename if the request can't be removed. If recording
    // it fails too, recovery can still compare the live save with the copy.
    (void)write_record(stage, "committed");
    return finish_request();
}
// Clear interrupted stages left by this and older versions. Leave recent copies
// alone because a second process may still be writing one.
bool stage_name(const fs::path& directory, std::string_view prefix) {
    const std::string name = qilin::utf8_path(directory.filename());
    if (!name.starts_with(prefix)) return false;
    const auto suffix = std::string_view(name).substr(prefix.size());
    const auto split = suffix.find('-');
    return split != suffix.npos && digits(suffix.substr(0, split)) && digits(suffix.substr(split + 1));
}
void remove_cut_short_stages(const fs::path& root, bool backup_history, std::string_view active = {}) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(root, ec))) return;
    const std::string_view prefix = backup_history ? ".qilin-backup-" : ".qilin-restore-";
    const auto now = fs::file_time_type::clock::now();
    const auto old = [&](const fs::path& path) {
        std::error_code age_error;
        const auto written = fs::last_write_time(path, age_error);
        return !age_error && now - written > std::chrono::minutes(10);
    };
    std::vector<fs::path> leftovers, stages;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        std::error_code entry_ec;
        const auto status = it->symlink_status(entry_ec);
        if (entry_ec) continue;
        if (fs::is_directory(status) && (!backup_history || path.parent_path().extension() == ".history") &&
            stage_name(path, prefix)) {
            it.disable_recursion_pending();
            if (!old(path) || (!active.empty() && qilin::utf8_path(path.filename()) == active)) continue;
            for (const char* name : {"save", "before", "expected"}) {
                const auto file = path / name;
                if (fs::is_regular_file(fs::symlink_status(file, entry_ec)) && old(file)) leftovers.push_back(file);
            }
            stages.push_back(path);
        } else if (backup_history && fs::is_regular_file(status) && path.extension() == ".tmp" &&
                   path.parent_path().extension() == ".history" && backup_name(path.stem()) && old(path)) {
            leftovers.push_back(path);
        }
    }
    for (const fs::path& path : leftovers) fs::remove(path, ec);
    for (const fs::path& stage : stages) fs::remove(stage, ec);
}
// Earlier versions staged a restore in <save>.stage<n>.
void remove_old_restore_stages(const fs::path& folder) {
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    // A restore cut short leaves its staging folder beside the save (<save>.stage<n>, with the copy
    // it was putting back): the card's listing passes over folders, so they stayed for good, and
    // after 64 of them every restore failed for want of a free name. Those untouched for ten minutes go.
    for (const char* card : {"card-a", "card-b"}) {
        std::vector<fs::path> stages;
        for (fs::directory_iterator it(folder / card, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entry_ec;
            if (!fs::is_directory(it->symlink_status(entry_ec)) || entry_ec) continue;
            const std::string extension = qilin::utf8_path(it->path().extension());
            if (extension.size() <= 6 || !extension.starts_with(".stage") ||
                extension.find_first_not_of("0123456789", 6) != std::string::npos)
                continue;
            const auto written = fs::last_write_time(it->path(), entry_ec);
            if (!entry_ec && now - written > std::chrono::minutes(10)) stages.push_back(it->path());
        }
        ec.clear();
        for (const fs::path& stage : stages) {
            std::error_code gone;
            fs::remove(stage / "save", gone);
            fs::remove(stage, gone);
        }
    }
}
// Publish the original request directly so an interruption cannot leave an empty failure record.
std::string quarantine_request(const fs::path& request) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(request, ec))) return {};
    for (unsigned version = 0; version < 10000; ++version) {
        const std::string name = version ? "restore-save.failed." + std::to_string(version) + ".txt"
                                         : "restore-save.failed.txt";
        rename_save_exclusively(request, request.parent_path() / name, ec);
        if (!ec) return name;
        if (ec != std::errc::file_exists) break;
    }
    return {};
}

}  // namespace

bool save_restore_pending(const fs::path& user) {
    const fs::path folder = card_data_folder(user);
    std::error_code ec;
    return fs::is_regular_file(fs::symlink_status(folder / "restore-save.txt", ec)) ||
           fs::is_regular_file(fs::symlink_status(folder / "restore-save.applying.txt", ec));
}

bool cancel_save_restore(const fs::path& user, std::string& error) {
    const fs::path folder = card_data_folder(user);
    std::error_code ec;
    for (const char* filename : {"restore-save.txt", "restore-save.applying.txt"}) {
        const auto request = folder / filename;
        const auto status = fs::symlink_status(request, ec);
        if (status.type() == fs::file_type::not_found) continue;
        if (ec) return fail(error, "Cannot inspect the restore request", ec);
        if (!fs::is_regular_file(status)) return fail(error, "The restore request is not a regular file.");
        fs::path stage;
        if (request.filename() == "restore-save.applying.txt") {
            fs::path backup, relative, target;
            RestorePreparation preparation;
            std::string inspection;
            if (read_restore_backup(folder, request, backup, inspection, &preparation) && !preparation.stage.empty() &&
                backup_paths(folder, backup, relative, target, inspection, false))
                stage = target.parent_path() / preparation.stage;
        }
        fs::remove(request, ec);
        if (ec) return fail(error, "Cannot cancel the restore request", ec);
        const SaveStage cleanup{std::move(stage)};
    }
    error.clear();
    return true;
}

bool apply_save_restore(const fs::path& user, std::string& error) {
    const fs::path folder = card_data_folder(user);
    RestorePreparation preparation;
    std::string inspection;
    std::error_code request_error;
    const auto active_path = folder / "restore-save.applying.txt";
    const auto active = fs::symlink_status(active_path, request_error);
    fs::path backup;
    const bool can_clean = active.type() == fs::file_type::not_found ||
                           (fs::is_regular_file(active) &&
                            read_restore_backup(folder, active_path, backup, inspection, &preparation));
    remove_cut_short_stages(folder / "save-backups", true);
    remove_old_restore_stages(folder);
    if (can_clean) remove_cut_short_stages(folder / "card-a", false, preparation.stage);
    if (can_clean) remove_cut_short_stages(folder / "card-b", false, preparation.stage);
    fs::path request, stage;
    bool restored = false, retry = false;
    if (claim_restore(folder, request, error)) {
        if (request.empty() || apply_request(folder, request, restored, retry, stage, error)) {
            error.clear();
            return true;
        }
        if (!restored && !retry) {
            const auto saved = quarantine_request(request);
            if (!saved.empty()) {
                const SaveStage cleanup{std::move(stage)};
                error += " (the request was set aside as " + saved + ")";
            }
        }
    }
    return false;
}
}  // namespace billy
