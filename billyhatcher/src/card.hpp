// The memory card slots (card.cpp), for what else asks about them.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace billy {

// A card's size: the 251-block card (16 megabits in 8 KiB sectors, five of
// them the card's own).
inline constexpr uint32_t kCardMegabits = 16, kCardSectorSize = 8192, kCardBlocks = 251;

// Whether slot 0 (A) or 1 (B) holds a card.
bool card_present(uint32_t slot);
// The folder that is the card in a slot: <user folder>/card-a, card-b.
std::filesystem::path card_folder(uint32_t slot);
// The host disk's free bytes where a card's folder is, or none when it can't be told:
// std::filesystem::space's unless a test sets its own (nullptr: the system's again).
using DiskSpaceQuery = std::optional<uint64_t> (*)(const std::filesystem::path& folder);
void set_disk_space_query(DiskSpaceQuery query);

}  // namespace billy
