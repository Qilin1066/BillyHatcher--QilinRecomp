// The downloads' launcher (tools/player-kit/launcher, unchanged) over this
// source checkout, as Wind Waker HD QilinRecomp's: "Play Billy Hatcher.bat"
// builds it (billyhatcher_launcher, billyhatcher.cmake) and opens it. What a
// download does with its kit is done here with the checkout instead: the
// build is tools/build-billy.ps1 (Clang in build-clang, or Visual Studio's
// compiler in build-game), the disc is checked by that build's qilin, and an
// update is a fast-forward of the checkout's branch. This file defines what
// launcher/build.cpp, input.cpp and update.cpp do for a download, so those
// stay out of the link (nothing else in the program needs them).
#include "build.hpp"
#include "input.hpp"
#include "json.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "update.hpp"

#include <windows.h>

#include <array>
#include <cstring>

namespace qilin::launcher {
namespace fs = std::filesystem;

namespace {

const fs::path source = from_utf8(BILLY_LAUNCHER_SOURCE_DIR);
constexpr const char* kBuilds[] = {"build-clang", "build-game"};  // build-billy.ps1's, Clang's first

fs::path powershell() {
    return from_utf8(environment("SystemRoot")) / "System32/WindowsPowerShell/v1.0/powershell.exe";
}

Command build_script(std::vector<std::string> args, const fs::path& out) {
    std::vector<std::string> all = {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
                                    show(source / "tools/build-billy.ps1")};
    all.insert(all.end(), args.begin(), args.end());
    return tool(powershell(), std::move(all), source, out);
}

// A file's first line (Windows PowerShell writes UTF-8 with a byte-order mark).
std::string line(const fs::path& file) {
    const auto text = read_file(file);
    if (!text) return {};
    std::string_view value = *text;
    if (value.starts_with("\xEF\xBB\xBF")) value.remove_prefix(3);
    value = value.substr(0, value.find('\n'));  // (no line end: all of it)
    return std::string(trim(value));
}

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

// The launcher's own choice, else the disc the build script used last.
fs::path remembered_disc(const Kit& kit) {
    if (const std::string chosen = line(kit.disc_file()); !chosen.empty()) return from_utf8(chosen);
    for (const char* name : kBuilds)
        if (const std::string used = line(source / name / "disc-image.txt"); !used.empty()) return from_utf8(used);
    return {};
}

// The game built from this disc (build-billy.ps1 remembers the disc once the game is built from it).
fs::path built_game(const fs::path& disc) {
    for (const char* name : kBuilds) {
        const fs::path dir = source / name;
        if (!same_file(from_utf8(line(dir / "disc-image.txt")), disc)) continue;
        std::error_code ec;
        for (const fs::path& game : {dir / "billyhatcher.exe", dir / "Release/billyhatcher.exe"})
            if (fs::is_regular_file(game, ec)) return game;
    }
    return {};
}

fs::path git_exe() {
    std::array<wchar_t, 32768> path{};
    const DWORD size = SearchPathW(nullptr, L"git.exe", nullptr, static_cast<DWORD>(path.size()), path.data(), nullptr);
    if (size > 0 && size < path.size()) return fs::path(path.data());
    return from_utf8(environment("ProgramFiles")) / "Git/cmd/git.exe";
}

std::expected<std::string, std::string> git(const Kit& kit, std::vector<std::string> args) {
    std::error_code ec;
    fs::create_directories(kit.work, ec);
    if (ec) return std::unexpected("Can't create " + show(kit.work) + ".");
    auto command = tool(git_exe(), std::move(args), source, kit.work / "git-output.txt");
    command.err = kit.work / "git-errors.txt";
    const auto result = run(command);
    if (!result) return std::unexpected("Git could not start: " + result.error() + ".");
    if (*result != 0) return std::unexpected("Git failed: " + tail(command.err, 6));
    return line(command.out);
}

}  // namespace

bool input_name_ok(const Kit& kit, const fs::path& input) {
    std::string extension = show(input.extension());
    if (!extension.empty()) extension.erase(0, 1);
    for (const std::string& wanted : kit.input_extensions)
        if (_stricmp(extension.c_str(), wanted.c_str()) == 0) return true;
    return false;
}

// qilin identify, from the build next to this launcher (the identify contract, ADOPTING.md).
InputCheck check_input(const Kit& kit, const fs::path& input) {
    InputCheck result;
    std::error_code ec;
    if (!fs::is_regular_file(input, ec) || !input_name_ok(kit, input)) {
        result.message = "That's not your " + kit.input_noun + ". " + kit.input_hint;
        return result;
    }
    fs::create_directories(kit.work, ec);
    if (ec) {
        result.message = "Can't create " + show(kit.work) + ".";
        return result;
    }
    auto command = tool(from_utf8(BILLY_LAUNCHER_QILIN), {"identify", show(input), "--json", "--build", kit.build}, source,
                        kit.work / "identify.json");
    command.err = kit.work / "identify.log";
    const auto status = run(command);
    const auto parsed = json::parse(read_file(command.out).value_or(""));
    if (!status || !parsed || (*status != 0 && *status != 2 && *status != 3) || parsed->bool_or("ok", *status != 0) != (*status == 0)) {
        result.message = "The disc check failed. See identify.log in " + show(kit.work) + ".";
        return result;
    }
    result.ok = *status == 0;
    result.message = std::string(parsed->string_or("message", kit.title));
    result.title = std::string(parsed->string_or("title", ""));
    result.id = std::string(parsed->string_or("id", ""));
    result.version = std::string(parsed->string_or("version", ""));
    return result;
}

// The checkout's commit: a new one means a new build.
std::expected<std::string, std::string> build_identity(const Kit& kit) {
    if (line(kit.disc_file()).empty()) {
        const fs::path disc = remembered_disc(kit);
        std::error_code ec;
        if (!disc.empty() && fs::is_regular_file(disc, ec))
            if (const auto saved = write_file(kit.disc_file(), show(disc)); !saved) return std::unexpected(saved.error());
    }
    return git(kit, {"rev-parse", "HEAD"});
}

// Built from the remembered disc, at this commit (a build made by the script alone counts).
bool up_to_date(const Kit& kit, const std::string& identity) {
    const fs::path disc = remembered_disc(kit);
    const auto recorded = read_file(kit.work / "source-revision.txt");
    return !disc.empty() && !built_game(disc).empty() && (!recorded || trim(*recorded) == identity);
}

std::expected<void, std::string> build_game(const Kit& kit, const fs::path& input, BuildProgress& progress,
                                            const std::atomic<bool>& cancel, const BuildOptions& options) {
    if (cancel) return std::unexpected("The build was stopped.");
    std::error_code ec;
    fs::create_directories(kit.work, ec);
    progress.stage = Stage::Recompiling;
    progress.total = 1;
    auto command = build_script({"-Disc", show(input)}, kit.build_log());
    if (!options.use_cache) command.args.push_back("-Clean");
    command.low_priority = true;
    const auto status = run(command);
    if (cancel) return std::unexpected("The build was stopped.");
    if (!status || *status != 0 || built_game(input).empty())
        return std::unexpected("Building Billy Hatcher failed. See build.log in " + show(kit.work) + ".");
    const auto revision = build_identity(kit);
    if (!revision) return std::unexpected(revision.error());
    if (const auto recorded = write_file(kit.work / "source-revision.txt", *revision); !recorded) return recorded;
    progress.done = 1;
    progress.stage = Stage::Done;
    return {};
}

std::expected<Command, std::string> game_command(const Kit& kit, const fs::path& input) {
    const fs::path game = built_game(input);
    if (game.empty()) return std::unexpected("Build the game from this disc first.");
    Command command = tool(game, {show(input)}, game.parent_path(), kit.run_log());
    command.err = kit.run_errors();
    command.build_tool = false;
    return command;
}

std::string show_bytes(std::uintmax_t bytes) {
    return std::to_string(bytes / (1024 * 1024)) + " MB";
}

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit) {
    if (const auto fetched = git(kit, {"fetch", "--quiet"}); !fetched) return std::unexpected(fetched.error());
    const auto head = git(kit, {"rev-parse", "HEAD"});
    if (!head) return std::unexpected(head.error());
    const auto upstream = git(kit, {"rev-parse", "@{upstream}"});
    if (!upstream) return std::unexpected(upstream.error());
    if (*head == *upstream) return UpdateCheck{std::nullopt, "Your checkout is up to date."};
    const auto base = git(kit, {"merge-base", "HEAD", *upstream});
    if (!base || *base != *head) return std::unexpected("The checkout can't be fast-forwarded: it has commits of its own. Update it with Git.");
    Release next;
    next.tag = *upstream;
    return UpdateCheck{next, "Newer code is on GitHub. The launcher builds the game again after taking it."};
}

std::expected<fs::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                   const std::atomic<bool>& cancel) {
    if (cancel) return std::unexpected("The update was stopped.");
    progress.unpacking = true;
    if (const auto merged = git(kit, {"merge", "--ff-only", release.tag}); !merged) return std::unexpected(merged.error());
    if (const auto marked = write_file(kit.work / "source-revision.txt", "rebuild"); !marked) return std::unexpected(marked.error());
    return kit.launcher;
}

void clean_after_update(const Kit&) {}

// The relaunch after an update: build-billy.ps1 waits for this launcher to
// close, builds the launcher again from the new code and opens it.
bool start_detached(const fs::path& launcher, const fs::path& cwd) {
    auto command = build_script({"-Launcher", "-WaitFor", std::to_string(GetCurrentProcessId())},
                                launcher.parent_path() / "launcher-update.log");
    command.cwd = cwd;
    command.build_tool = false;
    return Process::start(command).has_value();
}

}  // namespace qilin::launcher
