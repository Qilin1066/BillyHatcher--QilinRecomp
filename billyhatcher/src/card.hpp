// The memory card slots (card.cpp), for what else asks about them.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace billy {

// A card's size: the 251-block card (16 megabits in 8 KiB sectors, five of
// them the card's own).
inline constexpr uint32_t kCardMegabits = 16, kCardSectorSize = 8192, kCardBlocks = 251;

// The card's files are written, and looked at, on a thread of the card's own, as in play (main.cpp); off,
// on the caller's (the tests).
inline bool g_card_off_thread = false;
// Whether slot 0 (A) or 1 (B) holds a card: a look at the disk, now.
bool card_present(uint32_t slot);
// The same for the game's threads, which ask every frame: the last look's answer, made on the card's own
// thread, up to a quarter of a second old (with g_card_off_thread off, a look now).
bool card_in(uint32_t slot);
// Whether a card is in the middle of a call (a write committed when its time is up): the game's
// thread's, as the cards are.
bool card_busy();
// The reset (OSResetSystem): every change a card has under way (a write, a create, a delete, a
// status) is made now, whole, rather than when the card's time is up, so that a reset that can't
// wait for it doesn't lose it; its callback still comes then, with the result it had. How many.
unsigned card_finish_now();
// Whether a call that changes a card (a write, a create, a delete) is under way, or the last one
// ended less than `quiet_ns` of the game's time ago, so that more of the same save is likely to follow: any thread
// (main.cpp's quit lets a save finish first).
bool card_saving(uint64_t quiet_ns);
// How long a card is quiet, by the game's clock, before a save made of several calls is taken as done.
inline constexpr uint64_t kCardQuietNs = 500'000'000;
// Whether the game is in the middle of a save, as far as can be told: a call under way, or one that
// changed a card just ended (the menu's changes to the cards, and its restarts, wait for it).
bool card_in_use();
// Why the last save, new save or delete the host couldn't carry out failed (a full disk, a file held
// open), in words for the player, once; empty when nothing has since it was last asked: any thread
// (main.cpp shows it on screen, as the game itself says only that the save failed).
std::string take_card_problem();
// The folder that is the card in a slot: <user folder>/card-a, card-b.
std::filesystem::path card_folder(uint32_t slot);
// The host disk's free bytes where a card's folder is, or none when it can't be told:
// std::filesystem::space's unless a test sets its own (nullptr: the system's again).
using DiskSpaceQuery = std::optional<uint64_t> (*)(const std::filesystem::path& folder);
void set_disk_space_query(DiskSpaceQuery query);

// ---- the memory card manager in the settings menu (menu.cpp). Only while the game is parked (the
// menu open: its thread is stopped), and refused while the game is saving (card_in_use): what it
// changes on a card the game has mounted is in the card's directory at once, as if the card had
// been taken out and put back.
struct CardSave {
    std::filesystem::path file;  // its .gci in the card's folder
    std::string game;            // the game and maker codes: GEZE8P
    std::string name;            // the card file's name, as the game gives it (a byte past ASCII as '?')
    std::string comment;         // its comment's first line, where it has one
    uint32_t blocks = 0;
    uint32_t time = 0;           // when last written: seconds since 2000-01-01 on the console's calendar
    bool this_game = false;      // Billy Hatcher's (any region's)
    // Where the card's folder has several files of this one save: the one the game uses, or one left as it is.
    enum class Copy { only, used, left_out } copy = Copy::only;
};
// The saves on the card in a slot, by name; `problems` (if given) gets a line for each file in
// its folder the card doesn't read, and why.
std::vector<CardSave> card_saves(uint32_t slot, std::vector<std::string>* problems = nullptr);
// A card's saves' blocks in use, and the files it can still take.
uint32_t card_blocks_used(uint32_t slot);
// Where the menu offers to export saves to: <user folder>/exported-saves.
std::filesystem::path card_export_folder();
// A copy of the save `file` as a .gci in `folder` (made if missing), under a name no file there
// has; `written` is the copy. False, and why in `error`, if it couldn't be.
bool card_export(const std::filesystem::path& file, const std::filesystem::path& folder, std::filesystem::path& written,
                 std::string& error);
// A save in a .gci, or another card manager's .gcs or .sav, put on the card in `slot` as a .gci
// (the source is left as it is). A save of the same name for the same game already there is
// refused, or with `replace` kept in the save history and replaced. `said`: what was done, for the
// player; false and why in `error` if nothing was.
bool card_import(uint32_t slot, const std::filesystem::path& from, bool replace, std::string& said, std::string& error);
// The save `file` off the card in `slot`, kept first in the save history (save_history.hpp).
bool card_delete(uint32_t slot, const std::filesystem::path& file, std::string& error);
// Slot B's card in or out: out, its folder is renamed card-b.removed (nothing in it is lost), and
// back in is that folder renamed back (or a new, empty card).
bool set_card_inserted(uint32_t slot, bool in, std::string& error);

}  // namespace billy
