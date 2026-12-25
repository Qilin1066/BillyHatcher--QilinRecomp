// The files of a memory card's folder that may be the same save (card.cpp): one another program holds just
// now, whose entry can't be read, and the "<name>~2.gci" copies this program made of a save it couldn't see.
#pragma once

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

namespace qilin::card_copies {

// The waiting one look at a card's folder may do for files other programs hold, all of them together:
// the look can be the game's, or the settings menu's on the thread that draws.
struct Patience {
    std::chrono::milliseconds left;
    std::FILE* open(const std::filesystem::path& file) {
        const auto from = std::chrono::steady_clock::now();
        std::FILE* opened = rt::open_file_waiting(file, "rb", left);
        const auto taken = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from);
        left = taken < left ? left - taken : std::chrono::milliseconds{0};
        return opened;
    }
};

// Why a file that is there gave no entry: another program holds it just now, so that it may be any save, or it
// can't be read at all (rights, a damaged disk), which no waiting changes: that one stops nothing.
enum class Unread { no, held, refused };

inline std::string lower(std::string text) {
    for (char& ch : text)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return text;
}
// A file's name without its extension and the ~<number> a second copy's has, in small letters (Windows
// takes a name in either).
inline std::string plain_stem(const std::filesystem::path& file) {
    std::string stem = lower(qilin::utf8_path(file.stem()));
    const size_t mark = stem.rfind('~');
    if (mark != stem.npos && mark + 1 < stem.size() && stem.find_first_not_of("0123456789", mark + 1) == stem.npos) stem.resize(mark);
    return stem;
}
// Whether `file` has a name this program gives the save `base` ("<game and maker>-<name>"): its own or a ~N copy's.
inline bool named_here(const std::filesystem::path& file, const std::string& base) {
    const std::string name = lower(base);
    return lower(qilin::utf8_path(file.stem())) == name || plain_stem(file) == name;
}
// Whether a name is of the form this program gives saves: six characters of game and maker, then '-'.
inline bool has_own_form(std::string_view stem) {
    if (stem.size() < 7 || stem[6] != '-') return false;
    for (const char ch : stem.substr(0, 6))
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z'))) return false;
    return true;
}
// Whether `file`, which can't be read, is by its name the save `base`, of any region's release.
inline bool names_save(const std::filesystem::path& file, const std::string& base) {
    const std::string stem = plain_stem(file), name = lower(base);
    return named_here(file, base) || (has_own_form(stem) && has_own_form(name) && stem.substr(6) == name.substr(6));
}
// Whether it may be: a name from elsewhere (an emulator's, a download's) doesn't say.
inline bool may_be_save(const std::filesystem::path& file, const std::string& base) {
    return names_save(file, base) || !has_own_form(plain_stem(file));
}

// How much later `a` was written than `b`, in seconds by the files' times (which can be asked of a file
// another program holds); 0 where they are as good as the same (copied together) or can't be told.
inline long long written_after(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec, other;
    const auto first = std::filesystem::last_write_time(a, ec), second = std::filesystem::last_write_time(b, other);
    if (ec || other) return 0;
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(first - second).count();
    return seconds > -10 && seconds < 10 ? 0 : seconds;
}

}  // namespace qilin::card_copies
