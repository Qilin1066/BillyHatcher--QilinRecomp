// Booting the game (boot.cpp).
#pragma once

#include <filesystem>
#include <span>
#include <string>

#include "qilin/rt/system.hpp"

namespace qilin::disc {
class Disc;  // qilin/disc/disc.hpp
}

namespace billy {

// Open the game's disc (an image: .iso, .gcm, .ciso, .gcz, .wia or .rvz; or an extracted folder
// with sys/ and files/), put its main.dol (checked against the supported
// build) into MEM1, and the boot information in low memory.
void load_game(const std::filesystem::path& disc);
// The disc load_game opened: everything the drive reads comes from it (dvd.cpp).
const qilin::disc::Disc& game_disc();

// __start, natively: registers, data, DBInit, OSInit, constructors, main, exit.
[[noreturn]] void start_game();

// Each library's replacements (os.cpp, ...).
std::span<const qilin::rt::Provided> os_replacements();
std::span<const qilin::rt::Provided> dvd_replacements();
// For the log of a game that stands still (dvd.cpp): the last file it opened and how long ago
// (any thread), and the drive's state (the guest's running thread only).
std::string dvd_last_open();
void log_dvd_state();
std::span<const qilin::rt::Provided> vi_replacements();
// The console settings the game reads from SRAM (os.cpp), from the settings
// file; after main.dol has chosen the build, before the game starts. `language`
// is SRAM's: 0 English, 1 German, 2 French, 3 Spanish, 4 Italian, 5 Dutch (one
// the disc hasn't reads as its default); `progressive` counts on an NTSC
// build, `eurgb60` (60 Hz) on a PAL one.
void set_console(unsigned language, bool stereo, bool progressive, bool eurgb60);
std::span<const qilin::rt::Provided> pad_replacements();
std::span<const qilin::rt::Provided> card_replacements();
std::span<const qilin::rt::Provided> exi_replacements();
std::span<const qilin::rt::Provided> ar_replacements();
std::span<const qilin::rt::Provided> rel_replacements();  // rel_module.cpp: OSLink, OSUnlink

}  // namespace billy
