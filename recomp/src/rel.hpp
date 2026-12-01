#pragma once

#include "dol.hpp"

#include <array>
#include <map>

namespace qilin {

// Flatten a REL at a known guest placement for the ahead-of-time lifter.
// The running guest still owns allocation, zeroing, and dynamic linking.
struct RelImage {
    std::vector<uint8_t> file;
    std::vector<DolSection> sections;
    std::array<uint32_t, 3> entries{}; // prolog, epilog, unresolved handler
    // The addis instructions in the module's text that take the high half of an address in
    // the module itself (0) or in its BSS (1). The game links the module wherever its heap
    // has room, so the lifted code adds the distance from this placement at run time there
    // (qilin::rt::g_rel_delta); the low halves, added to those registers, then follow.
    std::map<uint32_t, uint8_t> ha_relocations;
    uint8_t bss_section = 0;

    static std::expected<RelImage, std::string> link(std::span<const uint8_t> bytes, uint32_t address, uint32_t bss);
};

namespace movie_rel {
inline constexpr std::string_view path = "movie_module.rel";
inline constexpr std::string_view disc_sha256 = "975f22daf14337f79133478412659a4f4b5f863c79a33181f3e50d685fbbaf46";
inline constexpr uint32_t address = 0x80EE2600u;
inline constexpr uint32_t bss = 0x808BF520u;
inline constexpr uint32_t prolog = 0x80EE2BA4u;
}

} // namespace qilin
