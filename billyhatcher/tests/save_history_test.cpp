#include "save_history.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <random>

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
    {
        const auto fixture = folder / "bad-request";
        const auto request = fixture / "restore-save.txt";
        fs::create_directories(request);
        std::ofstream(request / "note", std::ios::binary) << "neighbor";
        check(!billy::apply_save_restore(fixture, error) && read(request / "note") == "neighbor",
              "a non-file request path is left untouched");
#ifdef _WIN32
        const auto malformed = folder / "invalid-utf8";
        fs::create_directories(malformed);
        std::ofstream(malformed / "restore-save.txt", std::ios::binary) << "\xff";
        bool stopped_safely = false;
        try {
            stopped_safely = !billy::apply_save_restore(malformed, error) &&
                             fs::exists(malformed / "restore-save.failed.txt");
        } catch (const std::system_error&) {}
        check(stopped_safely, "invalid UTF-8 in a restore request is reported without aborting startup");
#endif
        const auto staged = folder / "restore-save.txt.tmp";
        std::ofstream(staged, std::ios::binary) << "neighbor";
        check(billy::request_save_restore(folder, backups.back().file, error) && read(staged) == "neighbor",
              "queueing a restore does not overwrite an occupied staging path");
        fs::remove(folder / "restore-save.txt");
    }
    const auto selected = backups.back().file; // oldest retained: exercises pruning during restore
    const std::string selected_data = read(selected);
    write("current save");
    check(billy::request_save_restore(folder, selected, error), "restore request queued");
    check(read(save) == "current save", "queued restore leaves running game's save untouched");
    check(billy::apply_save_restore(folder, error) && read(save) == selected_data, "restore applied before next boot");
    bool current_preserved = false;
    for (const auto& item : billy::save_backups(folder)) current_preserved |= read(item.file) == "current save";
    check(current_preserved, "pre-restore save can be recovered");
    check(!fs::exists(folder / "restore-save.txt"), "completed restore request removed");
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
        // The clock set back: a new copy is named after the newest kept, so the pruning doesn't take it at once.
        for (int i = 0; i < 5; ++i)
            std::ofstream(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" /
                          ("00007258118400000000-00000" + std::to_string(i) + ".bak"), std::ios::binary) << "from 2200";
        write("after the clock went back");
        check(billy::backup_save(folder, save, error), "a backup with the clock set back");
        bool kept = false;
        for (const auto& item : billy::save_backups(folder)) kept |= read(item.file) == "after the clock went back";
        check(kept, "is kept, not pruned at once as the oldest");
        // A copy cut short by a crash left its .tmp under the name the set-back clock gives next.
        std::ofstream(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" / "00007258118400000002-000000.bak.tmp", std::ios::binary) << "cut short";
        write("after a copy was cut short");
        check(billy::backup_save(folder, save, error), "a backup where a crash left a copy under its name");
        check(fs::exists(folder / "save-backups" / "card-a/GEZE8P-save.gci.history" / "00007258118400000002-000000.bak.tmp"), "a new snapshot leaves a recent legacy temporary alone");
    }
    {
        // Copies cut short under names that never come round again go at the next start, unless recent.
        const fs::path history = folder / "save-backups" / "card-a/GEZE8P-save.gci.history";
        const fs::path stale = history / "00000000000000000001-000000.bak.tmp", recent = history / "00000000000000000002-000000.bak.tmp";
        const fs::path other = history / "notes.tmp";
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
    fs::remove_all(folder);
    return failures ? 1 : 0;
}
