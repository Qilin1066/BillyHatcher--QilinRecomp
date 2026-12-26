#include "save_history.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif
namespace fs = std::filesystem;
int main() {
    fs::path folder = fs::temp_directory_path() / u8"billy-history-セーブ-é-";  // a name outside the code page
    folder += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(std::random_device{}());
    const fs::path save = folder / "card-a" / "GEZE8P-save.gci";
    fs::create_directories(save.parent_path());
    int failures = 0;
    const auto check = [&](bool ok, const char* what) { std::printf("%s %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++failures; };
    const auto write = [&](const std::string& text) { std::ofstream out(save, std::ios::binary); out << text; };
    const auto read = [&](const fs::path& path) { std::ifstream in(path, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); };
    std::string error;
    for (int i = 0; i < 8; ++i) {
        write("version " + std::to_string(i));
        check(billy::backup_save(folder, save, error), "backup succeeds");
    }
#if defined(_WIN32)
    {
        // An old copy that can't be removed (held open by another program: an editor, a virus
        // scanner) doesn't refuse the save: the new copy is kept, and the old one goes at a later save.
        const fs::path history = folder / "save-backups/card-a/GEZE8P-save.gci.history";
        std::vector<fs::path> kept;
        for (const auto& e : fs::directory_iterator(history)) kept.push_back(e.path());
        std::sort(kept.begin(), kept.end());
        {
            std::ifstream held(kept.front(), std::ios::binary);  // (shared for reading and writing, not for deleting)
            write("while the oldest is held");
            check(held && billy::backup_save(folder, save, error), "a backup is made while the oldest copy can't be removed");
            check(fs::exists(kept.front()), "the held copy stays meanwhile");
        }
        write("after it is let go");
        check(billy::backup_save(folder, save, error) && !fs::exists(kept.front()) &&
                  std::distance(fs::directory_iterator(history), fs::directory_iterator()) == 5,
              "and goes at the next save");
    }
#endif
    {
        // A read-only save is kept (its copy made writable to flush it), not refused, so the game can
        // still delete it and a backup of it can be restored.
        write("read-only save");
        fs::permissions(save, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
        check(billy::backup_save(folder, save, error), "a read-only save is kept");
        fs::permissions(save, fs::perms::owner_write, fs::perm_options::add);
    }
    auto backups = billy::save_backups(folder);
    check(backups.size() == 5, "history bounded to five per save");
    {
        const auto root = folder / "merged-retention";
        const auto live = root / "card-a/shared.gci";
        const auto history = root / "save-backups/card-a/shared.gci.history";
        fs::create_directories(live.parent_path());
        fs::create_directories(history);
        const std::string stem = "00000000000000000001-000000";
        std::ofstream(history / (stem + ".bak")) << "copy 0";
        for (int i = 1; i <= 12; ++i)
            std::ofstream(history / (stem + "-" + std::to_string(i) + ".bak")) << "copy " << i;
        auto merged = billy::save_backups(root);
        check(merged.size() == 13 && read(merged.front().file) == "copy 12",
              "merged backups sort by numerical collision suffix");
        std::ofstream(live) << "copy 12";
        check(billy::backup_save(root, live, error), "unchanged save rotates merged history");
        merged = billy::save_backups(root);
        check(merged.size() == 5 && read(merged.front().file) == "copy 12" &&
                  read(merged.back().file) == "copy 8" && merged.front().file.filename() == stem + "-12.bak",
              "retention keeps the newest numeric suffixes without duplicating the latest save");
    }
    const auto check_retention = [&](const char* fixture, bool restore) {
        const auto home = folder / fixture;
        const auto root = home;
        const auto live = root / "card-a/shared.gci";
        fs::create_directories(live.parent_path());
        const auto write_live = [&](const std::string& data) { std::ofstream(live, std::ios::binary) << data; };
        const std::string prefix(16401, 'a');
        bool saved = true;
        for (int i = 0; i < 5; ++i) {
            write_live(prefix + std::to_string(i));
            saved = billy::backup_save(root, live, error) && saved;
        }
        const auto original = billy::save_backups(home);
        check(saved && original.size() == 5 && read(original.back().file) == prefix + "0",
              "distinct saves spanning multiple comparison chunks fill the history");
        if (original.size() != 5) return;
        const auto selected = original.back().file;
        if (!restore) {
            for (int i = 0; i < 7; ++i)
                saved = billy::backup_save(root, live, error) && saved;
            const auto kept = billy::save_backups(home);
            check(saved && kept.size() == 5 && read(selected) == prefix + "0",
                  "identical writes preserve distinct restore points");
            return;
        }
#ifdef _WIN32
        write_live("current save before refused restore");
        check(billy::request_save_restore(home, selected, error), "queue the oldest backup before a refused restore");
        const HANDLE locked = CreateFileW(live.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(locked != INVALID_HANDLE_VALUE, "lock the restore destination without delete sharing");
        if (locked != INVALID_HANDLE_VALUE) {
            check(!billy::apply_save_restore(home, error) && error.find("cannot restore save") != std::string::npos,
                  "locked destination makes restore fail at replacement");
            CloseHandle(locked);
            check(read(live) == "current save before refused restore" &&
                  read(selected) == prefix + "0" && billy::save_backups(home).size() == 5,
                  "a failed restore preserves the live save and all previous restore points");
            check(billy::save_restore_pending(home), "the interrupted restore remains pending");
            check(billy::apply_save_restore(home, error) && read(live) == prefix + "0" &&
                  !billy::save_restore_pending(home), "unlocking the live save lets the pending restore finish");
        }
#endif
    };
    check_retention("repeat-fixture", false);
#ifdef _WIN32
    check_retention("restore-fixture", true);
#endif

    {
        const auto fixture = folder / "occupied-stages";
        const auto root = fixture;
        const auto live = root / "card-a/shared.gci";
        fs::create_directories(live.parent_path());
        std::ofstream(live, std::ios::binary) << "backup";
        const bool backed_up = billy::backup_save(root, live, error);
        const auto history = billy::save_backups(fixture);
        std::ofstream(live, std::ios::binary) << "current";
        auto old_stage = live;
        old_stage += ".restore.tmp";
        std::ofstream(old_stage, std::ios::binary) << "neighbor";
        for (int i = 0; i < 64; ++i) {
            auto occupied = live;
            occupied += ".stage" + std::to_string(i);
            fs::create_directory(occupied);
        }
        const bool restored = backed_up && history.size() == 1 &&
            billy::request_save_restore(fixture, history.front().file, error) &&
            billy::apply_save_restore(fixture, error);
        auto last_stage = live;
        last_stage += ".stage63";
        bool leaked = false;
        for (const auto& entry : fs::directory_iterator(live.parent_path()))
            leaked |= entry.path().filename().string().starts_with(".qilin-restore-");
        check(restored && read(live) == "backup" && read(old_stage) == "neighbor" &&
              fs::is_directory(last_stage) && !leaked,
              "restore reserves a fresh stage without touching old staging paths");
    }
    {
        const auto fixture = folder / "failure-records";
        const auto request = fixture / "restore-save.txt";
        const auto first = fixture / "restore-save.failed.txt";
        const auto second = fixture / "restore-save.failed.1.txt";
        fs::create_directories(fixture);
        std::ofstream(first, std::ios::binary) << "earlier failure";
        fs::create_directory(second);
        std::ofstream(second / "note", std::ios::binary) << "neighbor";
        std::ofstream(request, std::ios::binary) << "next invalid request";
        const bool failed = !billy::apply_save_restore(fixture, error);
        check(failed && !fs::exists(request) && read(first) == "earlier failure" &&
              read(second / "note") == "neighbor" &&
              read(fixture / "restore-save.failed.2.txt") == "next invalid request",
              "quarantine preserves prior failed requests and occupied paths");
    }
    const auto selected = backups.back().file; // oldest retained: exercises pruning during restore
    const std::string selected_data = read(selected);
    write("current save");
    const fs::path old_temporary = folder / "restore-save.txt.tmp";
    fs::create_directory(old_temporary);
    const auto pending_request_path = folder / "restore-save.txt";
    check(billy::request_save_restore(folder, backups.front().file, error), "queue a backup to supersede");
    const auto superseded_request = read(pending_request_path);
    check(billy::request_save_restore(folder, selected, error), "restore request queued");
    fs::rename(pending_request_path, folder / "restore-save.applying.txt");
    std::ofstream(pending_request_path, std::ios::binary) << superseded_request;
    check(read(save) == "current save", "queued restore leaves running game's save untouched");
    fs::path neighboring_save = save;
    neighboring_save += ".restore.tmp";
    std::ofstream(neighboring_save, std::ios::binary) << "another save";
    fs::path occupied_stage = save;
    occupied_stage += ".stage0";
    fs::create_directory(occupied_stage);
    std::ofstream(occupied_stage / "save", std::ios::binary) << "already there";
    fs::path occupied_file = save;
    occupied_file += ".stage1";
    std::ofstream(occupied_file, std::ios::binary) << "also there";
    check(billy::apply_save_restore(folder, error) && read(save) == selected_data, "restore applied before next boot");
    check(!fs::exists(pending_request_path), "a completed restore clears the superseded request");
    fs::remove(pending_request_path);
    fs::path owned_stage = save;
    owned_stage += ".stage2";
    check(read(neighboring_save) == "another save" && read(occupied_stage / "save") == "already there" &&
              read(occupied_file) == "also there" && !fs::exists(owned_stage),
          "restore preserves neighboring files and removes only its own stage");
    bool current_preserved = false;
    for (const auto& item : billy::save_backups(folder)) current_preserved |= read(item.file) == "current save";
    check(current_preserved, "pre-restore save can be recovered");
    check(!fs::exists(folder / "restore-save.txt"), "completed restore request removed");
    check(fs::is_directory(old_temporary), "queueing a restore leaves a pre-existing staging path alone");
    check(!billy::request_save_restore(folder, folder / "../outside.bak", error), "outside path rejected");
    { std::ofstream invalid(folder / "restore-save.txt"); invalid << "../../outside.bak\n"; }
    check(!billy::apply_save_restore(folder, error) && read(save) == selected_data, "bad request cannot modify current save");
    check(!fs::exists(folder / "restore-save.txt") && fs::exists(folder / "restore-save.failed.txt") &&
              billy::apply_save_restore(folder, error),
          "a failed request is set aside: the next start isn't stopped by it again");
    // A request edited on Windows: a byte-order mark and CR LF.
    write("current again");
    const auto second = billy::save_backups(folder).front().file;
    const std::string second_data = read(second);
    check(billy::request_save_restore(folder, second, error), "second restore request queued");
    {
        const std::string line = read(folder / "restore-save.txt");
        std::ofstream edited(folder / "restore-save.txt", std::ios::binary);
        edited << "\xEF\xBB\xBF" << line.substr(0, line.size() - 1) << "\r\n";
    }
    check(billy::apply_save_restore(folder, error) && read(save) == second_data, "request with a byte-order mark and CR LF applied");
    { std::ofstream huge(folder / "restore-save.txt", std::ios::binary); huge << std::string(2000, 'a') << '\n'; }
    check(!billy::apply_save_restore(folder, error), "oversized request refused");
#if !defined(__APPLE__)
    {
        fs::path long_root = folder / "long-restore";
#if defined(_WIN32)
        long_root = std::wstring(L"\\\\?\\") + fs::absolute(long_root).make_preferred().native();
#endif
        fs::path history = long_root / "save-backups" / "card-a";
        for (char part = 'a'; part < 'g'; ++part) history /= std::string(190, part);
        history /= "long.gci.history";
        fs::create_directories(history);
        const fs::path long_backup = history / "00000000000000000001-000000.bak";
        { std::ofstream(long_backup, std::ios::binary) << "save"; }
        check(!billy::request_save_restore(long_root, long_backup, error) &&
                  error == "the backup path cannot fit on one restore request line" && !fs::exists(long_root / "restore-save.txt"),
              "queueing refuses a backup path the startup reader cannot accept");
        fs::remove_all(long_root);
    }
#endif  // The path limit on macOS is shorter than a restore request line.
#if defined(_WIN32)
    { std::ofstream malformed(folder / "restore-save.txt", std::ios::binary); malformed << "\xC3\x28\n"; }
    check(!billy::apply_save_restore(folder, error) && !fs::exists(folder / "restore-save.txt"),
          "a restore request with an invalid UTF-8 path is set aside");
#endif
    fs::remove(folder / "restore-save.txt");
    // A stale staging file from an interrupted operation is never offered as a backup.
    { fs::path tmp = backups.front().file; tmp += ".tmp"; std::ofstream partial(tmp); partial << "partial"; }
    check(billy::save_backups(folder).size() == 5, "incomplete backups ignored");
    fs::create_directories(folder / "save-backups/card-a/blocked.gci.history");
    const fs::path blocked = folder / "card-a" / "blocked.gci";
    fs::create_directory(blocked);
    check(!billy::backup_save(folder, blocked, error), "non-file destination reports failure");
    // Only the memory cards' files have a history, and only they can be restored over.
    { std::ofstream settings(folder / "settings.ini"); settings << "x"; }
    check(!billy::backup_save(folder, folder / "settings.ini", error), "a file outside the cards is refused");
    fs::create_directories(folder / "save-backups/elsewhere/file.history");
    { std::ofstream stray(folder / "save-backups/elsewhere/file.history/00000000000000000001-000000.bak"); stray << "x"; }
    check(billy::save_backups(folder).size() == 5, "a backup that would restore outside the cards is not offered");
    check(!billy::request_save_restore(folder, folder / "save-backups/elsewhere/file.history/00000000000000000001-000000.bak", error),
          "nor accepted");
    check(billy::save_backups(folder).front().label.starts_with("Card A: GEZE8P-save / "), "labels name the card and the file");
    {
        // Only regular backups count toward retention, even if a link's name looks like a backup.
        const auto saved = billy::save_backups(folder);
        const fs::path link = saved.front().file.parent_path() / "00007258118400001000-000000.bak";
        std::error_code ec;
        fs::create_symlink(saved.front().file, link, ec);
        if (!ec) {
            write("while a backup link exists");
            check(billy::backup_save(folder, save, error) && billy::save_backups(folder).size() == 5 && fs::is_symlink(link),
                  "links in the history do not count as real backups during retention");
            fs::remove(link);
        }
    }
    {
        // The clock set back: a new copy is named after the newest kept, so the pruning doesn't take it at once.
        for (int i = 0; i < 5; ++i)
            std::ofstream(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" /
                          ("00007258118400000000-00000" + std::to_string(i) + ".bak"), std::ios::binary) << "from 2200";
        write("after the clock went back");
        check(billy::backup_save(folder, save, error), "a backup with the clock set back");
        bool kept = false;
        for (const auto& item : billy::save_backups(folder)) kept |= read(item.file) == "after the clock went back";
        check(kept, "is kept, not pruned at once as the oldest");
        const auto by_clock = billy::save_backups(folder);
        check(!by_clock.empty() && read(by_clock.front().file) == "after the clock went back" && by_clock.front().label.find("2200-") == std::string::npos,
              "is offered first, under the date it was made at and not the one it is named by");
        // A copy cut short by a crash left its .tmp under the name the set-back clock gives next.
        std::ofstream(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" / "00007258118400000002-000000.bak.tmp", std::ios::binary) << "cut short";
        write("after a copy was cut short");
        check(billy::backup_save(folder, save, error), "a backup where a crash left a copy under its name");
        check(fs::exists(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" / "00007258118400000002-000000.bak.tmp"), "a new snapshot leaves a recent legacy temporary alone");
    }
    {
        // A backup's staging directory left by a run that ended inside it goes at a later save once
        // it is an hour old; a newer one (a copy perhaps still being made) stays.
        const fs::path history = folder / "save-backups/card-a/GEZE8P-save.gci.history";
        const fs::path stale = history / ".qilin-backup-1-0", fresh = history / ".qilin-backup-2-0";
        fs::create_directories(stale), fs::create_directories(fresh);
        std::ofstream(stale / "save", std::ios::binary) << "left by a crash";
        std::ofstream(fresh / "save", std::ios::binary) << "being made";
        std::error_code ec;
        fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(3), ec);
        write("after a crash left a stage");
        check(!ec && billy::backup_save(folder, save, error), "a backup where a crash left a staging directory");
        check(!fs::exists(stale) && fs::exists(fresh / "save"), "the stale stage is swept, a recent one left alone");
        fs::remove_all(fresh, ec);
    }
    {
        // Copies cut short under names that never come round again go at the next start, unless recent.
        const fs::path history = folder / "save-backups" / "card-a/GEZE8P-stale.gci.history";
        const fs::path stale = history / "00000000000000000001-000000.bak.tmp", recent = history / "00000000000000000002-000000.bak.tmp";
        const fs::path other = history / "notes.tmp";
        fs::create_directories(history);
        for (const fs::path& path : {stale, recent, other}) std::ofstream(path, std::ios::binary) << "cut short";
        fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(1));
        fs::last_write_time(other, fs::file_time_type::clock::now() - std::chrono::hours(1));
        const size_t before = billy::save_backups(folder).size();
        check(billy::apply_save_restore(folder, error), "a start with no restore request");
        check(!fs::exists(stale), "an old copy cut short is removed at the start");
        check(fs::exists(recent), "a recent one stays (it may be being written)");
        check(fs::exists(other), "a file that isn't a backup copy stays");
        check(billy::save_backups(folder).size() == before, "the backups themselves stay");
    }
    {
        const auto home = folder / "restore-journal";
        const auto live = home / "card-a/file.gci";
        const auto history = home / "save-backups/card-a/file.gci.history";
        const auto backup = history / "00000000000000000001-000000.bak";
        const auto request = home / "restore-save.applying.txt";
        const auto stage = live.parent_path() / ".qilin-restore-7-1";
        fs::create_directories(history);
        fs::create_directories(stage);
        std::ofstream(backup, std::ios::binary) << "backup";
        std::ofstream(live, std::ios::binary) << "before restore";
        std::ofstream(stage / "save", std::ios::binary) << "backup";
        std::ofstream(stage / "expected", std::ios::binary) << "backup";
        std::ofstream(stage / "before", std::ios::binary) << "before restore";
        constexpr std::string_view selected_path = "card-a/file.gci.history/00000000000000000001-000000.bak";
        std::ofstream(request, std::ios::binary) << selected_path << "\r\nprepared .qilin-restore-7-1 1 image\r\n";
        check(billy::apply_save_restore(home, error) && read(live) == "backup" && !fs::exists(stage),
              "a prepared restore journal with CRLF resumes and cleans up");

        std::ofstream(live, std::ios::binary) << "later save";
        std::ofstream(request, std::ios::binary) << selected_path << "\nprepared .qilin-restore-7-1 1 committed\n";
        check(billy::apply_save_restore(home, error) && read(live) == "later save" && !fs::exists(request),
              "a committed restore with a missing stage clears its journal without restoring again");
    }
    {
        const auto home = folder / "stale-cleanup";
        const auto misc = home / "save-backups" / "notes" / "00000000000000000001-000000.bak.tmp";
        fs::create_directories(misc.parent_path());
        std::ofstream(misc, std::ios::binary) << "keep";
        fs::last_write_time(misc, fs::file_time_type::clock::now() - std::chrono::hours(1));
        check(billy::apply_save_restore(home, error) && read(misc) == "keep",
              "stale backup cleanup leaves matching filenames outside history directories alone");
    }
    {
        const fs::path request = folder / "restore-save.txt";
        const fs::path failed = folder / "restore-save.failed.txt";
        const std::string earlier_failure = "previous failure";
        std::ofstream(failed, std::ios::binary) << earlier_failure;
        fs::create_directory(request);
        std::ofstream(request / "notes", std::ios::binary) << "keep";
        check(!billy::apply_save_restore(folder, error) && error == "restore request is not a regular file" &&
                  read(request / "notes") == "keep" && read(failed) == earlier_failure,
              "a directory at the request path stays in place");
        fs::remove(request / "notes");
        fs::remove(request);
        fs::remove(failed);

        fs::create_directory(failed);
        std::ofstream(request, std::ios::binary) << "invalid request";
        check(!billy::apply_save_restore(folder, error) && fs::is_directory(failed) &&
                  (!fs::exists(request) || read(request) == "invalid request"),
              "a directory at the first failure-record path stays in place");
        fs::remove(request);
        fs::remove(failed);

        check(billy::apply_save_restore(folder, error) && error.empty(),
              "a start with no request clears earlier restore errors");
    }
    {
        const fs::path home = folder / "destination-types";
        const fs::path history = home / "save-backups";
        const fs::path backup = history / "card-a/file.gci.history/00000000000000000001-000000.bak";
        fs::create_directories(backup.parent_path());
        std::ofstream(backup, std::ios::binary) << "backup";
        const fs::path live = home / "card-a/file.gci";
        fs::create_directories(live);
        std::ofstream(live / "note") << "keep";
        check(billy::request_save_restore(home, backup, error) &&
                  !billy::apply_save_restore(home, error) &&
                  error.find("restore destination is not a regular file") != error.npos &&
                  read(live / "note") == "keep",
              "restore refuses a non-file destination before staging its data");

        const fs::path active = home / "restore-save.applying.txt";
        const fs::path stale = home / "card-a/.qilin-restore-8-1";
        fs::create_directory(stale);
        std::ofstream(stale / "save") << "staged";
        const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
        fs::last_write_time(stale / "save", old);
        fs::last_write_time(stale, old);
        std::error_code link_error;
        fs::create_symlink(backup, active, link_error);
        if (!link_error) {
            check(!billy::apply_save_restore(home, error) &&
                      error == "active restore request is not a regular file" && fs::exists(stale / "save"),
                  "an active restore symlink leaves old recovery data alone");
        }
    }
    {
        // A read-only save (copied from read-only media, set so by a backup tool) is replaced by a restore too.
        const fs::path home = folder / "read-only";
        const fs::path backup = home / "save-backups/card-a/file.gci.history/00000000000000000001-000000.bak";
        fs::create_directories(backup.parent_path());
        std::ofstream(backup, std::ios::binary) << "earlier";
        const fs::path live = home / "card-a/file.gci";
        fs::create_directories(live.parent_path());
        std::ofstream(live, std::ios::binary) << "now";
        fs::permissions(live, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
        check(billy::request_save_restore(home, backup, error) && billy::apply_save_restore(home, error) && read(live) == "earlier" &&
                  !fs::exists(home / "restore-save.applying.txt"),
              "a restore replaces a read-only save");
        fs::permissions(live, fs::perms::owner_write, fs::perm_options::add);
    }
    {
        const fs::path test_folder = folder / "ordering";
        const fs::path history = test_folder / "save-backups" / "card-a";
        const fs::path a = history / "a.history" / "00000000000000000001-000000.bak";
        const fs::path z = history / "z.history" / a.filename();
        fs::create_directories(a.parent_path());
        fs::create_directories(z.parent_path());
        std::ofstream(a, std::ios::binary) << "first";
        std::ofstream(z, std::ios::binary) << "second";
        const auto sorted = billy::save_backups(test_folder);
        check(sorted.size() == 2 && sorted[0].file == z && sorted[1].file == a,
              "backups with matching timestamps have a stable path order");
    }
    {
        // A save written again unchanged (each session that writes the card keeps a copy) doesn't
        // push the history out with copies of the same bytes.
        const fs::path test_folder = folder / "unchanged";
        const fs::path file = test_folder / "card-a" / "GEZE8P-save.gci";
        fs::create_directories(file.parent_path());
        for (int i = 0; i < 5; ++i) {
            std::ofstream(file, std::ios::binary) << "version " << i;
            billy::backup_save(test_folder, file, error);
        }
        const auto before = billy::save_backups(test_folder);
        for (int i = 0; i < 3; ++i) check(billy::backup_save(test_folder, file, error), "a backup of an unchanged save succeeds");
        const auto after = billy::save_backups(test_folder);
        check(before.size() == 5 && after.size() == 5 && after.back().file == before.back().file,
              "an unchanged save makes no new copy, and the oldest is kept");
#if defined(_WIN32)
        // A restore that fails (the save held open by another program) takes its copy of the present
        // save back out and prunes nothing: the history is as it was.
        std::ofstream(file, std::ios::binary) << "the present save";
        check(billy::request_save_restore(test_folder, after[2].file, error), "a restore is queued");
        {
            std::ifstream held(file, std::ios::binary);  // (shared for reading and writing, not for deleting)
            check(held && !billy::apply_save_restore(test_folder, error), "a restore over a save held open fails");
        }
        const auto later = billy::save_backups(test_folder);
        bool same = later.size() == after.size();
        for (size_t i = 0; same && i < later.size(); ++i) same = later[i].file == after[i].file;
        check(same, "a failed restore leaves the history as it was");
#endif
    }
    {
        // A restore chosen, then a save made before the restart (the reset lets a write finish): the
        // chosen copy, the oldest, isn't pruned by that save's backup, and the restore finds it.
        const fs::path test_folder = folder / "pending";
        const fs::path file = test_folder / "card-a" / "GEZE8P-save.gci";
        fs::create_directories(file.parent_path());
        for (int i = 0; i < 5; ++i) {
            std::ofstream(file, std::ios::binary) << "pending " << i;
            billy::backup_save(test_folder, file, error);
        }
        const fs::path chosen = billy::save_backups(test_folder).back().file;
        const std::string chosen_data = read(chosen);
        check(billy::request_save_restore(test_folder, chosen, error), "the oldest copy is chosen");
        std::ofstream(file, std::ios::binary) << "saved before the restart";
        check(billy::backup_save(test_folder, file, error) && fs::exists(chosen), "a save meanwhile keeps the chosen copy");
        check(billy::apply_save_restore(test_folder, error) && read(file) == chosen_data, "and the restore puts it back");
        check(billy::save_backups(test_folder).size() == 5, "the history is five copies again once it's done");
    }
    {
        // A restore's staging folder that a crash left beside the save goes at a later start, once old.
        const fs::path test_folder = folder / "stages";
        const fs::path file = test_folder / "card-a" / "GEZE8P-save.gci";
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "the save";
        fs::path stale = file, recent = file, other = test_folder / "card-a" / "keep.stagehand";
        stale += ".stage3";
        recent += ".stage4";
        for (const fs::path& stage : {stale, recent, other}) {
            fs::create_directories(stage);
            std::ofstream(stage / "save", std::ios::binary) << "staged";
        }
        fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(1));
        fs::last_write_time(other, fs::file_time_type::clock::now() - std::chrono::hours(1));
        check(billy::apply_save_restore(test_folder, error), "a start with no request");
        check(!fs::exists(stale) && fs::exists(recent / "save") && fs::exists(other / "save") && read(file) == "the save",
              "an old staging folder is removed; a recent one, another folder and the save stay");
    }
    fs::remove_all(folder);
    return failures ? 1 : 0;
}
