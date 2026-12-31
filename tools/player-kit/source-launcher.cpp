// The downloads' launcher (tools/player-kit/launcher, unchanged) over this
// source checkout, as Wind Waker HD QilinRecomp's: "Play Billy Hatcher.bat"
// builds it (billyhatcher_launcher, billyhatcher.cmake) and opens it. What a
// download does with its kit is done here with the checkout instead: the
// build is tools/build-billy.ps1 (Clang in build-clang, or Visual Studio's
// compiler in build-game), the disc is checked by that build's qilin (the
// launcher's own check, input.cpp, through game.txt's identify, which
// billyhatcher.cmake points at it), and an update is a fast-forward of the
// checkout's branch. This file defines what launcher/build.cpp and update.cpp
// do for a download, so those stay out of the link (nothing else in the
// program needs them).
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

// The checkout's commit: a new one means a new build.
std::expected<std::string, std::string> build_identity(const Kit& kit, const std::atomic<bool>*) {
    if (line(kit.disc_file()).empty()) {
        const fs::path disc = remembered_disc(kit);
        std::error_code ec;
        if (!disc.empty() && fs::is_regular_file(disc, ec))
            if (const auto saved = write_file(kit.disc_file(), show(disc)); !saved) return std::unexpected(saved.error());
    }
    return git(kit, {"rev-parse", "HEAD"});
}

// Built from the remembered disc, at this commit (a build made by the script alone counts).
bool up_to_date(const Kit& kit, const std::string& identity, const fs::path& input, const std::atomic<bool>*) {
    const fs::path disc = input.empty() ? remembered_disc(kit) : input;
    const auto recorded = read_file(kit.work / "source-revision.txt");
    return !disc.empty() && !built_game(disc).empty() && (!recorded || trim(*recorded) == identity);
}

// The game built last from this disc, whatever commit it was built at.
bool built_from(const Kit&, const fs::path& input) { return !built_game(input).empty(); }

// The script's build says nothing of how far it is.
std::optional<double> BuildProgress::time_left() const { return std::nullopt; }

std::string failure_report(const Kit&, const std::string& error, const BuildProgress&) { return error; }

std::string_view launcher_version() { return QILIN_LAUNCHER_VERSION; }

// The commit build_game recorded.
std::optional<std::string> built_with(const Kit& kit) {
    const auto recorded = read_file(kit.work / "source-revision.txt");
    if (!recorded) return std::nullopt;
    return std::string(trim(*recorded));
}

// kit/ is this build's own here: nothing to unpack again.
std::string unreadable_kit_file(const fs::path& path, std::string_view why) {
    return "Can't read " + show(path) + ": " + std::string(why) + ". Run tools/build-billy.ps1 -Launcher to build the launcher again.";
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

std::uintmax_t folder_size(const fs::path& root) {
    std::uintmax_t size = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file;
        const auto bytes = it->is_regular_file(file) ? it->file_size(file) : 0;
        if (!file) size += bytes;
    }
    return size;
}

std::string show_bytes(std::uintmax_t bytes) {
    return std::to_string(bytes / (1024 * 1024)) + " MB";
}

// A disc image's identity, for disc_image.cpp's extraction (from launcher 20 on): its contents'
// digest, as launcher/build.cpp's for an image file. Defined here, or that build.cpp would come
// into the link with it and clash with the definitions above.
std::expected<std::string, std::string> build_input_identity(const fs::path& input, const std::atomic<bool>* cancel, FileDigests*,
                                                             std::atomic<std::uint64_t>* read, std::string_view) {
    auto digest = sha256_file(input, cancel);
    std::error_code ec;
    if (const auto size = fs::file_size(input, ec); read && !ec) *read += size;
    return digest;
}

// Digests of the files read: nothing is remembered from one start to the next here.
FileDigests::FileDigests(fs::path file, bool reuse) : file_(std::move(file)), reuse_(reuse) {}
std::expected<std::string, std::string> FileDigests::digest(const fs::path& path, const std::atomic<bool>* cancel,
                                                            std::atomic<std::uint64_t>* read) {
    return build_input_identity(path, cancel, nullptr, read, {});
}
void FileDigests::save() const { (void)reuse_; }

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit, const std::atomic<bool>*) {
    if (const auto fetched = git(kit, {"fetch", "--quiet"}); !fetched) return std::unexpected(fetched.error());
    const auto head = git(kit, {"rev-parse", "HEAD"});
    if (!head) return std::unexpected(head.error());
    // A checkout on a tag or a commit (no branch), or on a branch of its own that follows none on
    // GitHub, has nothing to update from: said so, not as git's "fatal: no upstream configured".
    if (const auto branch = git(kit, {"symbolic-ref", "--quiet", "--short", "HEAD"}); !branch)
        return std::unexpected("The checkout isn't on a branch (a tag or a commit is checked out), so there is nothing to update it "
                               "from. Check out main with Git (git checkout main), then check for updates again.");
    const auto upstream = git(kit, {"rev-parse", "@{upstream}"});
    if (!upstream)
        return std::unexpected("The checkout's branch follows no branch on GitHub, so there is nothing to update it from. Switch to "
                               "main with Git (git checkout main), or set the branch's upstream (git branch -u origin/main).");
    if (*head == *upstream) return UpdateCheck{std::nullopt, "Your checkout is up to date."};
    const auto base = git(kit, {"merge-base", "HEAD", *upstream});
    if (!base || *base != *head) return std::unexpected("The checkout can't be fast-forwarded: it has commits of its own. Update it with Git.");
    Release next;
    next.tag = *upstream;
    return UpdateCheck{next, "Newer code is on GitHub. The launcher builds the game again after taking it."};
}

// Git has the earlier versions, and this one.
std::expected<Release, std::string> find_release(const Kit&, OtherRelease, const std::atomic<bool>*) {
    return std::unexpected("This is the source checkout: go to another version with Git (git checkout v<version>), then open this again.");
}

std::expected<fs::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                   const std::atomic<bool>& cancel, const Downloader&) {
    progress.stopped = false;
    if (cancel) {
        progress.stopped = true;
        return std::unexpected("The update was stopped.");
    }
    progress.unpacking = true;
    if (const auto merged = git(kit, {"merge", "--ff-only", release.tag}); !merged) return std::unexpected(merged.error());
    if (const auto marked = write_file(kit.work / "source-revision.txt", "rebuild"); !marked) return std::unexpected(marked.error());
    return kit.launcher;
}

void clean_after_update(const Kit&) {}
bool restore_cut_off_update(const fs::path&) { return false; }  // (nothing is swapped here)
std::vector<fs::path> update_leftovers(const Kit&) { return {}; }  // (nor left beside it)
std::string remove_update_leftovers(const Kit&) { return {}; }

// The relaunch after an update: build-billy.ps1 waits for this launcher to
// close, builds the launcher again from the new code and opens it.
// (`game` needs nothing: the source launcher has one game.)
std::expected<void, std::string> start_detached(const fs::path& launcher, std::string_view) {
    auto command = build_script({"-Launcher", "-WaitFor", std::to_string(GetCurrentProcessId())},
                                launcher.parent_path() / "launcher-update.log");
    command.build_tool = false;
    auto started = Process::start(command);
    if (!started) return std::unexpected(started.error());
    return {};
}

}  // namespace qilin::launcher
