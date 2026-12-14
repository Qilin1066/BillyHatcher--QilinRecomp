#include "save_history.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/host/settings_save.hpp"
#include <algorithm>
#include <atomic>
#include <array>
#include <cstdint>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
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
constexpr size_t kKeep = 5;
constexpr size_t kRestoreRequestBytes = 1024;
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
    if (fs::is_symlink(fs::symlink_status(root, ec))) return false;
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
    fs::copy_file(from, to, fs::copy_options::none, ec);
    if (ec) return fail(error, "cannot copy save", ec);
    // The copy is this program's to flush, whatever the save's own permissions: a read-only save (or
    // backup) was copied read-only and couldn't be opened to flush, so it could be neither kept (nor
    // then deleted by the game) nor restored.
    fs::permissions(to, fs::perms::owner_write, fs::perm_options::add, ec);
    FILE* f = qilin::rt::open_file(to, "r+b");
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

bool backup_paths(const fs::path& folder, const fs::path& backup, fs::path& relative, fs::path& target, std::string& error) {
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
    if (!fs::is_regular_file(backup, ec)) return fail(error, "backup is missing", ec);
    return true;
}
bool is_backup_entry(const fs::directory_entry& entry) {
    std::error_code ec;
    return backup_name(entry.path()) && fs::is_regular_file(entry.symlink_status(ec));
}
bool read_restore_backup(const fs::path& folder, const fs::path& request, fs::path& backup, std::string& error) {
    std::string name;
    {
        // Closed before the request is removed at the end: Windows won't
        // delete a file that is still open. A request is one line of at most
        // 1024 bytes; one saved by a Windows editor may start with a UTF-8
        // byte-order mark and end with CR LF.
        std::ifstream in(request, std::ios::binary);
        if (!in) return fail(error, "cannot open the restore request");
        name.resize(kRestoreRequestBytes + 1);
        in.read(name.data(), std::streamsize(name.size()));
        if (in.bad()) return fail(error, "cannot read the restore request");
        name.resize(static_cast<size_t>(in.gcount()));
        if (name.size() > kRestoreRequestBytes) return fail(error, "the restore request is longer than 1024 bytes");
    }
    if (name.starts_with("\xEF\xBB\xBF")) name.erase(0, 3);
    if (name.ends_with('\n')) name.pop_back();
    if (name.ends_with('\r')) name.pop_back();
    if (name.empty() || name.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) return fail(error, "invalid restore request");
    try {
        backup = folder / "save-backups" / qilin::native_path(name);
    } catch (const std::system_error& e) {
        return fail(error, "invalid UTF-8 in restore request", e.code());
    }
    return true;
}

bool prune(const fs::path& folder, const fs::path& dir, std::string& error) {
    // The copies past the newest five go, as far as they can: the new copy is kept (or moved) already,
    // and an old one that can't be removed (held open by another program, say) mustn't refuse the
    // save it was made for (and every later one); it is tried again at the next.
    std::error_code ec;
    std::vector<fs::path> backups;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (is_backup_entry(*it)) backups.push_back(it->path());
    std::sort(backups.begin(), backups.end());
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
        std::error_code ec;
        fs::remove(directory / "save", ec);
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
        if (latest.empty() || it->path().filename() > latest.filename()) latest = it->path();
        int64_t stamp = 0;
        if (backup_name(it->path(), &stamp) && stamp < std::numeric_limits<int64_t>::max())
            ticks = std::max(ticks, static_cast<long long>(stamp + 1));
    }
    if (ec) return fail(error, "cannot list the save's backups", ec);
    snapshot.directory = dir;
    if (!latest.empty() && same_save(file, latest)) return true;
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

bool backup_save(const fs::path& folder, const fs::path& file, std::string& error) {
    Snapshot snapshot;
    return make_snapshot(folder, file, snapshot, error) && prune(folder, snapshot.directory, error);
}


std::vector<SaveBackup> save_backups(const fs::path& folder) {
    std::vector<SaveBackup> out;
    const fs::path root = folder / "save-backups";
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != ".bak") continue;
        fs::path relative, target;
        std::string error;
        if (backup_paths(folder, it->path(), relative, target, error))
        {
            const std::string stamp = qilin::utf8_path(it->path().stem()).substr(0, 20);
            const auto seconds = static_cast<std::time_t>(std::strtoll(stamp.c_str(), nullptr, 10) / 1000000);
            std::tm calendar{};
            // (The computer's own time, as the player knows it.)
#if defined(_WIN32)
            localtime_s(&calendar, &seconds);
#else
            localtime_r(&seconds, &calendar);
#endif
            char label[64]{};
            std::strftime(label, sizeof label, "%Y-%m-%d %H:%M:%S", &calendar);
            const std::string kind = *target.lexically_relative(folder).begin() == "card-a" ? "Card A: " : "Card B: ";
            out.push_back({it->path(), kind + qilin::utf8_path(target.stem()) + " / " + label});
        }
    }
    std::sort(out.begin(), out.end(), [](const SaveBackup& a, const SaveBackup& b) { return a.file.filename() > b.file.filename(); });
    return out;
}

bool request_save_restore(const fs::path& folder, const fs::path& backup, std::string& error) {
    fs::path relative, target;
    if (!backup_paths(folder, backup, relative, target, error)) return false;
    const std::u8string line = relative.generic_u8string();
    if (line.size() >= kRestoreRequestBytes || line.find_first_of(u8"\r\n") != line.npos)
        return fail(error, "the backup path cannot fit on one restore request line");
    const std::string contents = std::string(line.begin(), line.end()) + '\n';
    if (!qilin::settings_io::write_settings(folder / "restore-save.txt", contents, qilin::rt::rename_file))
        return fail(error, "cannot commit restore request");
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

bool apply_request(const fs::path& folder, const fs::path& request, bool& restored, std::string& error) {
    std::error_code ec;
    fs::path backup, relative, target;
    if (!read_restore_backup(folder, request, backup, error)) return false;
    if (!backup_paths(folder, backup, relative, target, error)) return false;
    const auto finish_request = [&] {
        restored = true;
        fs::remove(request, ec);
        return !ec || fail(error, "save restored but restore request cannot be removed", ec);
    };
    // A crash after replacing the save may have left the active request.
    if (same_save(backup, target)) {
        if (!finish_request()) return false;
        prune(folder, backup.parent_path(), error);
        return true;
    }
    // Stage the selected backup before snapshotting the present save: retention
    // may remove the selected old backup when the present copy is added.
    fs::create_directories(target.parent_path(), ec);
    if (ec) return fail(error, "cannot create restore destination", ec);
    fs::path stage = reserve_stage(target.parent_path(), "restore", error);
    if (stage.empty()) return false;
    const SaveStage cleanup{std::move(stage)};
    const fs::path temporary = cleanup.directory / "save";
    if (!copy_flushed(backup, temporary, error)) return false;
    Snapshot snapshot;
    const bool target_exists = fs::exists(target, ec);
    if (ec) return fail(error, "cannot inspect the current save", ec);
    if (target_exists && !make_snapshot(folder, target, snapshot, error)) return false;
    // A restarted child can reach this before the old process has finished closing its handles:
    // rename_file waits up to a second for a save held open. (A loop here retried it 25 times
    // more, which with that wait could hold the start for 26 s over a save another program keeps.)
    qilin::rt::rename_file(temporary, target, ec);
    if (ec) {
        const auto replacement_error = ec;
        if (!snapshot.created.empty()) fs::remove(snapshot.created, ec);
        return fail(error, "cannot restore save", replacement_error);
    }
    // Consume the active request before retention can remove its source backup.
    if (!finish_request()) return false;
    if (!snapshot.directory.empty()) prune(folder, snapshot.directory, error);
    error.clear(); return true;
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
void remove_cut_short_stages(const fs::path& root, bool backup_history) {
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
            if (!old(path)) continue;
            const auto save = path / "save";
            const auto partial = fs::symlink_status(save, entry_ec);
            if (fs::is_regular_file(partial) && old(save)) leftovers.push_back(save);
            if (fs::is_regular_file(partial) || partial.type() == fs::file_type::not_found) stages.push_back(path);
        } else if (backup_history && fs::is_regular_file(status) && path.extension() == ".tmp" &&
                   backup_name(path.stem()) && old(path)) {
            leftovers.push_back(path);
        }
    }
    for (const fs::path& path : leftovers) fs::remove(path, ec);
    for (const fs::path& stage : stages) fs::remove(stage, ec);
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

bool save_restore_pending(const fs::path& folder) {
    std::error_code ec;
    return fs::is_regular_file(fs::symlink_status(folder / "restore-save.txt", ec));
}

bool cancel_save_restore(const fs::path& folder, std::string& error) {
    const auto request = folder / "restore-save.txt";
    std::error_code ec;
    const auto status = fs::symlink_status(request, ec);
    if (status.type() != fs::file_type::not_found) {
        if (ec) return fail(error, "Cannot inspect the restore request", ec);
        if (!fs::is_regular_file(status)) return fail(error, "The restore request is not a regular file.");
        fs::remove(request, ec);
        if (ec) return fail(error, "Cannot cancel the restore request", ec);
    }
    error.clear();
    return true;
}

bool apply_save_restore(const fs::path& folder, std::string& error) {
    remove_cut_short_stages(folder / "save-backups", true);
    remove_cut_short_stages(folder / "card-a", false);
    remove_cut_short_stages(folder / "card-b", false);
    fs::path request;
    bool restored = false;
    if (claim_restore(folder, request, error)) {
        if (request.empty() || apply_request(folder, request, restored, error)) {
            error.clear();
            return true;
        }
        if (!restored) {
            const auto saved = quarantine_request(request);
            if (!saved.empty()) error += " (the request was set aside as " + saved + ")";
        }
    }
    return false;
}
}  // namespace billy
