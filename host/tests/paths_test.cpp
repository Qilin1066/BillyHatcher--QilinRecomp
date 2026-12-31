// The data folder when its name has characters outside the system's code page, as %LOCALAPPDATA%
// has for a Japanese or accented Windows user name: BILLY_SAVE_DIR set to such a folder is the one
// used and created, and a file in it is written and read back. This test has no UTF-8 manifest (as
// on Windows before 10 version 1903, which ignores it): a narrow getenv would give the name in the
// ANSI code page, with '?' for what it lacks. (From Mario Kart: Double Dash!! QilinRecomp.)
#include "qilin/host/paths.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/start_mark.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
#if defined(_WIN32)
    // --profile: an environment without LOCALAPPDATA (a program that starts the game with one of its
    // own): the profile's AppData\Local, from USERPROFILE, rather than stopping at once.
    if (argc > 1 && std::string(argv[1]) == "--profile") {
        fs::path profile = fs::temp_directory_path() / u8"qilin-profile-プロファイル-";
        profile += std::to_string(std::random_device{}());
        if (_wputenv_s(L"BILLY_SAVE_DIR", L"") != 0 || _wputenv_s(L"QILIN_SAVE_DIR", L"") != 0 ||
            _wputenv_s(L"LOCALAPPDATA", L"") != 0 || _wputenv_s(L"USERPROFILE", profile.c_str()) != 0)
            return 2;
        const fs::path got = qilin::host::user_folder();
        const bool ok = got == profile / "AppData" / "Local" / "qilin" / "billy" && fs::is_directory(got);
        std::printf("%s the data folder is USERPROFILE's AppData\\Local without LOCALAPPDATA\n", ok ? "ok" : "FAIL");
        std::error_code ec;
        fs::remove_all(profile, ec);
        return ok ? 0 : 1;
    }
#else
    (void)argc, (void)argv;
#endif
    fs::path want = fs::temp_directory_path() / u8"qilin-paths-データ-Ærøskøbing-";
    want += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(std::random_device{}());
#if defined(_WIN32)
    if (_wputenv_s(L"BILLY_SAVE_DIR", want.c_str()) != 0) return 2;
#else
    if (setenv("BILLY_SAVE_DIR", want.c_str(), 1) != 0) return 2;
#endif
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const fs::path got = qilin::host::user_folder();
    check(got == want, "the data folder is the one BILLY_SAVE_DIR names");
    std::error_code ec;
    check(fs::is_directory(want, ec), "and it is created");
    const fs::path file = got / u8"セーブ.gci";
    if (FILE* f = qilin::rt::open_file(file, "wb")) {
#if !defined(_WIN32)
        check((fcntl(fileno(f), F_GETFD) & FD_CLOEXEC) != 0, "a file opened isn't kept across an exec (a reset)");
#endif
        std::fputs("saved", f);
        check(std::fclose(f) == 0, "a file in it is written");
    } else {
        check(false, "a file in it is written");
    }
    std::ifstream in(want / u8"セーブ.gci", std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(in), {}) == "saved", "and read back");
    in.close();
    // A start that never showed a picture is known at the next one, and only then.
    if (!std::getenv("QILIN_VULKAN_LAYERS")) {
        const fs::path mark = got / "billy.starting";
        check(qilin::host::begin_start(got).empty() && fs::exists(mark, ec), "a first start leaves its mark, and changes nothing");
        check(!qilin::host::begin_start(got).empty() && fs::exists(mark, ec), "after a start that showed no picture, other programs' overlays are left out");
        const auto first = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        qilin::host::start_shows(first);
        qilin::host::start_shows(first + std::chrono::seconds(59));
        check(fs::exists(mark, ec) && !qilin::host::begin_start(got).empty(), "a window closed within a minute may have been black: the next start leaves them out");
        qilin::host::start_shows(first);
        qilin::host::start_shows(first + std::chrono::seconds(60));
        check(!fs::exists(mark, ec) && qilin::host::begin_start(got).empty(), "pictures for a minute take the mark away");
        qilin::host::start_done();
    }
    {
        bool soon = true;
        check(!qilin::host::quit_requested(&soon) && !soon, "nobody has asked the program to end");
        qilin::host::request_quit();
        check(qilin::host::quit_requested(&soon) && !soon, "a request to end is seen");
        qilin::host::request_quit(true);
        check(qilin::host::quit_requested(&soon) && soon, "and that the system ends the program itself soon");
    }
#if defined(_WIN32)
    check(qilin::utf8_path(fs::path(L"odd\xD83D.sav")) == "odd\xEF\xBF\xBD.sav", "half a UTF-16 pair in a name (Windows allows it) is shown, not an exception");
    check(qilin::utf8_path(fs::path(L"\xD83D\xDE00 \x4FDD")) == "\xF0\x9F\x98\x80 \xE4\xBF\x9D", "and every other name as it is");
#endif
    std::printf("data folder: %s\n", qilin::utf8_path(got).c_str());
    fs::remove_all(want, ec);
    return failures ? 1 : 0;
}
