// The memory card slots (card.cpp), for what else asks about them.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace billy {

// A card's size: the 251-block card (16 megabits in 8 KiB sectors, five of
// them the card's own).
inline constexpr uint32_t kCardMegabits = 16, kCardSectorSize = 8192, kCardBlocks = 251;

// Whether slot 0 (A) or 1 (B) holds a card.
bool card_present(uint32_t slot);
// Whether a card is in the middle of a call (a write committed when its time is up): the game's
// thread's, as the cards are.
bool card_busy();
// The reset (OSResetSystem): every change a card has under way (a write, a create, a delete, a
// status) is made now, whole, rather than when the card's time is up, so that a reset that can't
// wait for it doesn't lose it; its callback still comes then, with the result it had. How many.
unsigned card_finish_now();
// Whether a call that changes a card (a write, a create, a delete) is under way, or the last one
// ended less than `quiet_ns` ago, so that more of the same save is likely to follow: any thread
// (main.cpp's quit lets a save finish first).
bool card_saving(uint64_t quiet_ns);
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

}  // namespace billy
