// Bounded save history, stored beside the memory cards' folders (card.cpp):
// <folder>/save-backups/card-a/<file>.history/<time>.bak.
#pragma once
#include <filesystem>
#include <string>
#include <vector>
namespace billy {
struct SaveBackup { std::filesystem::path file; std::string label; };
// The user folder as these functions and the memory cards use it: on Windows, one so deep in others that a
// save's or a backup's whole name could pass the usual limit of 260 characters is given in the form that has none.
std::filesystem::path card_data_folder(const std::filesystem::path& folder);
// Keep the five most recent pre-write copies per card file. `folder` is the
// user folder, `file` a file in its card-a or card-b.
bool backup_save(const std::filesystem::path& folder, const std::filesystem::path& file, std::string& error);
std::vector<SaveBackup> save_backups(const std::filesystem::path& folder);
// A restore is applied on the next start, before any guest file is opened; apply_save_restore also
// removes backup copies a crash cut short (<name>.bak.tmp untouched for ten minutes).
// Cancel any unfinished restore before choosing another backup.
bool request_save_restore(const std::filesystem::path& folder, const std::filesystem::path& backup, std::string& error);
bool apply_save_restore(const std::filesystem::path& folder, std::string& error);
// Pending selections live beside the save history (restore-save.txt). A
// restore already claimed by startup but not finished is kept separately
// (restore-save.applying.txt) and resumed on the next start; cancelling
// removes both, and the claimed one's staged copy with it.
bool save_restore_pending(const std::filesystem::path& folder);
bool cancel_save_restore(const std::filesystem::path& folder, std::string& error);
}  // namespace billy
