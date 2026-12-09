#include "save_history.hpp"
#include <chrono>
#include <fstream>
#include <iterator>
#include <cstdio>
namespace fs = std::filesystem;
int main() {
    fs::path folder = fs::temp_directory_path() / u8"billy-history-セーブ-é-";  // a name outside the code page
    folder += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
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
    auto backups = billy::save_backups(folder);
    check(backups.size() == 5, "history bounded to five per save");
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
    }
    fs::remove_all(folder);
    return failures ? 1 : 0;
}
