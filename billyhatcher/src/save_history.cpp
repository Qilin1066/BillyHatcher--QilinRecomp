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
    if (ec) { const auto reason = ec; fs::remove(to, ec); return fail(error, "cannot copy save", reason); }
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
bool backup_paths(const fs::path& folder, const fs::path& backup, fs::path& relative, fs::path& target, std::string& error) {
    const fs::path history = folder / "save-backups";
    relative = backup.lexically_relative(history);
    if (!plain_path(history, relative) || backup.extension() != ".bak") return fail(error, "invalid backup path");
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
    return entry.path().extension() == ".bak" && fs::is_regular_file(entry.symlink_status(ec));
}
bool prune(const fs::path& dir, std::string& error) {
    // The copies past the newest five go, as far as they can: the new copy is kept (or moved) already,
    // and an old one that can't be removed (held open by another program, say) mustn't refuse the
    // save it was made for (and every later one); it is tried again at the next.
    std::error_code ec;
    std::vector<fs::path> backups;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (is_backup_entry(*it)) backups.push_back(it->path());
    std::sort(backups.begin(), backups.end());
    for (size_t i = 0; i + kKeep < backups.size(); ++i) fs::remove(backups[i], ec);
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
        const std::string kept = qilin::utf8_path(it->path().filename());
        long long stamp = 0;
        if (kept.size() <= 20) continue;
        const auto read = std::from_chars(kept.data(), kept.data() + 20, stamp);
        if (read.ec == std::errc() && read.ptr == kept.data() + 20 && stamp < std::numeric_limits<long long>::max())
            ticks = std::max(ticks, stamp + 1);
    }
    if (ec) return fail(error, "cannot list the save's backups", ec);
    snapshot.directory = dir;
    if (!latest.empty() && same_save(file, latest)) return true;
    fs::path destination, temporary;
    for (unsigned sequence = 0;; ++sequence) {
        if (sequence > 999999) return fail(error, "no free backup name");
        char name[32];
        std::snprintf(name, sizeof name, "%020lld-%06u.bak", static_cast<long long>(ticks), sequence);
        destination = dir / name;
        const bool exists = fs::exists(destination, ec);
        if (ec) return fail(error, "cannot inspect a backup name", ec);
        if (exists) continue;
        // A copy cut short (a crash, a power cut) leaves its .tmp, which copy_file won't write over:
        // with the clock set back the same name comes round again. The leftover goes; if it can't
        // (held open), the next name is taken.
        temporary = destination; temporary += ".tmp";
        fs::remove(temporary, ec);
        if (!ec) break;
    }
    if (!copy_flushed(file, temporary, error)) return false;
    qilin::rt::rename_file(temporary, destination, ec);
    if (ec) { const auto reason = ec; fs::remove(temporary, ec); return fail(error, "cannot commit save backup", reason); }
    snapshot.created = destination;
    return true;
}
}  // namespace

bool backup_save(const fs::path& folder, const fs::path& file, std::string& error) {
    Snapshot snapshot;
    return make_snapshot(folder, file, snapshot, error) && prune(snapshot.directory, error);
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
// Keep the staged copy beside the destination so the final rename can be
// atomic. A short, fresh name avoids old stages and long save filenames.
fs::path reserve_restore_stage(const fs::path& target, std::string& error) {
    static std::atomic<uint64_t> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string prefix = ".qilin-restore-" + std::to_string(ticks) + "-";
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto stage = target.parent_path() /
            (prefix + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        std::error_code ec;
        if (fs::create_directory(stage, ec)) return stage;
        if (ec && ec != std::errc::file_exists) {
            fail(error, "cannot reserve restore staging directory", ec);
            return {};
        }
    }
    fail(error, "cannot find an unused restore staging directory");
    return {};
}

struct RestoreStage {
    fs::path directory;
    ~RestoreStage() {
        std::error_code ec;
        fs::remove(directory / "save", ec);
        fs::remove(directory, ec);
    }
};

bool apply_request(const fs::path& folder, std::string& error) {
    const fs::path request = folder / "restore-save.txt";
    std::error_code ec;
    const auto status = fs::symlink_status(request, ec);
    if (status.type() == fs::file_type::not_found) return true;
    if (ec) return fail(error, "cannot inspect restore request", ec);
    if (!fs::is_regular_file(status)) return fail(error, "restore request is not a regular file");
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
    fs::path relative, target;
    fs::path backup;
    try {
        backup = folder / "save-backups" / qilin::native_path(name);
    } catch (const std::system_error& e) {
        return fail(error, "invalid UTF-8 in restore request", e.code());
    }
    if (!backup_paths(folder, backup, relative, target, error)) return false;
    // Stage the selected backup before snapshotting the present save: retention
    // may remove the selected old backup when the present copy is added.
    fs::create_directories(target.parent_path(), ec);
    if (ec) return fail(error, "cannot create restore destination", ec);
    fs::path stage = reserve_restore_stage(target, error);
    if (stage.empty()) return false;
    const RestoreStage cleanup{std::move(stage)};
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
    if (!snapshot.directory.empty()) prune(snapshot.directory, error);
    fs::remove(request, ec);
    if (ec) return fail(error, "save restored but restore request cannot be removed", ec);
    error.clear(); return true;
}
// A backup cut short (a crash, a power cut) leaves its <name>.bak.tmp. backup_save removes one only
// when its name comes round again, which with a clock running forwards it never does: they stayed in
// the history for good. Removed at the start, before any save is written (the folder is this copy's,
// locked): only ones untouched for ten minutes, as a copy takes seconds and a scripted run (which
// takes no lock) may be making one, and not one another program holds open (Windows refuses it; it
// goes at a later start).
void remove_cut_short_backups(const fs::path& folder) {
    std::error_code ec;
    const fs::path root = folder / "save-backups";
    if (!fs::is_directory(root, ec)) return;
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> leftovers;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        std::error_code entry_ec;
        if (path.extension() != ".tmp" || path.stem().extension() != ".bak" || !fs::is_regular_file(it->symlink_status(entry_ec))) continue;
        const auto written = fs::last_write_time(path, entry_ec);
        if (!entry_ec && now - written > std::chrono::minutes(10)) leftovers.push_back(path);
    }
    for (const fs::path& path : leftovers) fs::remove(path, ec);
}
// Reserve a distinct name before moving the failed request. The first
// failure keeps the familiar name; later failures never replace it.
std::string quarantine_request(const fs::path& request) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(request, ec))) return {};
    for (unsigned version = 0; version < 10000; ++version) {
        const std::string name = version ? "restore-save.failed." + std::to_string(version) + ".txt"
                                         : "restore-save.failed.txt";
        const auto destination = request.parent_path() / name;
#if defined(_WIN32)
        std::FILE* reserved = _wfopen(destination.c_str(), L"wbx");
#else
        std::FILE* reserved = std::fopen(destination.c_str(), "wbx");
#endif
        if (!reserved) {
            const int reason = errno;
            const auto status = fs::symlink_status(destination, ec);
            if (reason == EEXIST || (!ec && fs::exists(status))) continue;
            return {};
        }
        if (std::fclose(reserved) == 0) {
            qilin::rt::rename_file(request, destination, ec);
            if (!ec) return name;
        }
        fs::remove(destination, ec);
        return {};
    }
    return {};
}

}  // namespace

bool apply_save_restore(const fs::path& folder, std::string& error) {
    remove_cut_short_backups(folder);
    if (apply_request(folder, error)) return true;
    // A request that can't be carried out is set aside, so the next start plays the current save
    // rather than stopping at the same request every time.
    const auto saved = quarantine_request(folder / "restore-save.txt");
    if (!saved.empty()) error += " (the request was set aside as " + saved + "; the next start plays the current save)";
    return false;
}
}  // namespace billy
