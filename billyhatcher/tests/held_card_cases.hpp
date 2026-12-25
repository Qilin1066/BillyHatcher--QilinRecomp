// The memory card with a save another program holds (a virus scanner, a sync client), and with the "~2" copy an
// earlier version made of such a save: card_test.cpp's, the game's calls given as functions.
#pragma once

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace held_cases {
namespace fs = std::filesystem;

// A file as another program holds it: nobody else may open it, though its name, size and times can be asked.
class Held {
public:
#if defined(_WIN32)
    explicit Held(const fs::path& file)
        : handle_(CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    bool ok() const { return handle_ != INVALID_HANDLE_VALUE; }
    void release() {
        if (ok()) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
#else
    // (There, a file it may not read; root may read any, so nothing is tried as root.)
    explicit Held(const fs::path& file) : file_(file) {
        std::error_code ec;
        fs::permissions(file_, fs::perms::none, ec);
        held_ = !ec && geteuid() != 0;
    }
    bool ok() const { return held_; }
    void release() {
        std::error_code ec;
        if (!file_.empty()) fs::permissions(file_, fs::perms::owner_read | fs::perms::owner_write, ec);
        file_.clear();
    }
#endif
    ~Held() { release(); }
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;

private:
#if defined(_WIN32)
    HANDLE handle_;
#else
    fs::path file_;
    bool held_ = false;
#endif
};

struct Card {
    fs::path folder;   // card-a
    std::string game;  // the disc's game and maker codes
    std::function<void()> unmount;
    std::function<int()> mount, open, create;  // the results; the save is called Held.sav
    std::function<int()> first_byte;           // of the save just opened (its files here are of one byte throughout)
    std::function<std::string()> said;         // take_card_problem
    std::function<bool(const fs::path&, std::string&)> import;  // card_import, without replacing
    std::function<std::string(const std::string&)> listed;  // how card_saves shows the file of that name: "only", "used", "left out", ""
};

inline void run(const Card& card, const std::function<void(bool, const char*)>& check) {
    using namespace std::chrono_literals;
    const fs::path away = card.folder.parent_path() / "held-cases";
    const fs::path save = card.folder / (card.game + "-Held.sav.gci"), second = card.folder / (card.game + "-Held.sav~2.gci");
    const auto file_of = [&](char fill) {
        std::string bytes(64 + 8192, fill);
        std::memset(bytes.data(), 0, 64);
        std::memcpy(bytes.data(), card.game.data(), 6);
        std::memcpy(bytes.data() + 8, "Held.sav", 8);
        bytes[0x34] = 4, bytes[0x39] = 1;
        std::memset(bytes.data() + 0x3C, 0xFF, 4);
        return bytes;
    };
    const auto put = [&](const fs::path& file, char fill, std::chrono::hours age) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << file_of(fill);
        fs::last_write_time(file, fs::file_time_type::clock::now() - age);
    };
    const auto bytes = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    // The card as a new start of the game finds it: nothing on it is known from before.
    const auto empty = [&] {
        card.unmount();
        fs::remove_all(card.folder);
        fs::create_directories(card.folder);
        card.mount();
        card.unmount();
        (void)card.said();
    };

#if defined(_WIN32)
    {  // held for a moment as the card is looked at
        empty();
        put(save, 'a', 1h);
        Held held(save);
        std::thread release([&] { std::this_thread::sleep_for(400ms); held.release(); });
        const bool seen = card.mount() == 0 && card.open() == 0 && card.first_byte() == 'a';
        release.join();
        check(seen && !fs::exists(second), "a save held for a moment as the card is mounted is waited for, and seen");
    }
#endif
    {  // held for longer than anything waits
        empty();
        put(save, 'a', 1h);
        Held held(save);
        if (held.ok()) {
            const auto from = std::chrono::steady_clock::now();
            card.mount();
            check(std::chrono::steady_clock::now() - from < 5s, "a mount doesn't wait without a limit");
            check(card.open() == -4 && card.create() == -5 && !fs::exists(second), "no second save is made beside one that can't be read");
            check(card.said().find("Held.sav") != std::string::npos, "and the player is told which file it is");
            fs::create_directories(away);
            std::string error;
            std::ofstream(away / "in.gci", std::ios::binary) << file_of('i');
            check(!card.import(away / "in.gci", error) && error.find("Held.sav") != std::string::npos && !fs::exists(second),
                  "nor is one imported beside it");
            const auto menu = std::chrono::steady_clock::now();
            (void)card.listed(save.filename().string());
            check(std::chrono::steady_clock::now() - menu < 1500ms, "the settings menu's list hardly waits");
            held.release();
            check(card.create() == -5 && !fs::exists(second), "nor once it is let go, before the card is looked at again");
            card.unmount();
            check(card.mount() == 0 && card.open() == 0 && card.first_byte() == 'a' && bytes(save) == file_of('a'),
                  "the next look at the card has the save, as it was");
        }
    }
    {  // the ~2 an earlier version made: the one written last is used, neither is touched
        empty();
        put(save, 'a', 48h);
        put(second, 'b', 1h);
        check(card.mount() == 0 && card.open() == 0 && card.first_byte() == 'b', "of a save and its ~2 copy, the newer is used: the ~2");
        const std::string said = card.said();
        check(said.find("Held.sav.gci") != std::string::npos && said.find("Held.sav~2.gci") != std::string::npos, "both files are named to the player");
        check(card.listed(second.filename().string()) == "used" && card.listed(save.filename().string()) == "left out", "the menu says which is which");
        check(bytes(save) == file_of('a') && bytes(second) == file_of('b'), "and both are left as they were");
        empty();
        put(save, 'a', 1h);
        put(second, 'b', 48h);
        check(card.mount() == 0 && card.open() == 0 && card.first_byte() == 'a' && card.listed(second.filename().string()) == "left out",
              "the first, where that was written last");
        empty();
        put(save, 'a', 1h);
        check(card.mount() == 0 && card.open() == 0 && card.said().empty() && card.listed(save.filename().string()) == "only",
              "a save on its own says nothing");
    }
    {  // one of the two held
        empty();
        put(save, 'a', 1h);
        put(second, 'b', 48h);
        Held held(save);
        if (held.ok()) {
            card.mount();
            check(card.open() == -4 && card.create() == -5, "the older copy isn't taken while the newer can't be read");
            held.release();
            empty();
            put(save, 'a', 48h);
            put(second, 'b', 1h);
            Held older(save);
            check(card.mount() == 0 && card.open() == 0 && card.first_byte() == 'b', "the newer is, while the older can't be");
        }
    }
    {  // a held file whose name doesn't say what it is, and one of another save
        empty();
        const fs::path elsewhere = card.folder / "from an emulator.gci", other = card.folder / (card.game + "-Other.gci");
        put(elsewhere, 'a', 1h);
        {
            Held held(elsewhere);
            if (held.ok()) {
                card.mount();
                check(card.create() == -5 && !fs::exists(save), "a held file that may be the save has no new one made beside it");
            }
        }
        empty();
        put(other, 'o', 1h);
        {
            Held held(other);
            if (held.ok()) {
                card.mount();
                check(card.create() == 0 && fs::exists(save), "one that by its name is another save doesn't stop a new save");
            }
        }
    }
    empty();
    fs::remove_all(away);
}

}  // namespace held_cases
