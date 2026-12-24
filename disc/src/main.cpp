// qilin-disc: a GameCube disc image (.iso, .gcm, .ciso, .gcz, .wia, .rvz, .tgc, or one of these in parts or in an archive: container.hpp)
// or extracted folder, inspected and unpacked.
//
//   qilin-disc info    <image|folder> [--json]    id, title, revision, the DOL's size and SHA-256, the file counts
//   qilin-disc list    <image|folder>             every entry: offset, size, path (directories end in '/')
//   qilin-disc extract <image|folder> <folder>    Dolphin's layout: sys/ and files/
//   qilin-disc dol     <image|folder> <file>      just main.dol
//   qilin-disc file    <image|folder> <path on the disc> <file>    one of its files
//   qilin-disc verify  <image|folder>             reads all of it: is the image damaged? (image_check.hpp), and structure checks
//   qilin-disc unpack  <archive> <file>           the disc image in it, as it is; nothing (exit 3) if it is read without unpacking, or holds none
//   qilin-disc unpacked [--delete]                the images unpacked from archives so far: where they are, how large; or deletes them
//
// Exit status: 0, 1 on an error or a failed check (the message on stderr), 2 for a wrong command line.
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <print>
#include <string>
#include <vector>

#include "container.hpp"
#include "dol.hpp"
#include "file.hpp"
#include "qilin/disc/disc.hpp"
#include "qilin/disc/image_check.hpp"
#include "sha256.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <io.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

using namespace qilin;
namespace fs = std::filesystem;

namespace {

int usage(std::FILE* to = stderr) {
    std::print(to, "usage:\n"
                       "  qilin-disc info    <image|folder> [--json]\n"
                       "  qilin-disc list    <image|folder>\n"
                       "  qilin-disc extract <image|folder> <new folder>\n"
                       "  qilin-disc dol     <image|folder> <main.dol to write>\n"
                       "  qilin-disc file    <image|folder> <path on the disc> <file to write>\n"
                       "  qilin-disc verify  <image|folder>        (reads all of it and says whether it is damaged)\n"
                       "  qilin-disc unpack  <archive> <file to write>\n"
                       "  qilin-disc unpacked [--delete]           (the images unpacked from archives: lists or deletes them)\n"
                       "An image is a GameCube .iso, .gcm, .ciso, .gcz, .wia, .rvz or .tgc, alone, in parts (.001) or in an archive (.zip, .7z, .gz, .xz, .zst, .bz2);\n"
                       "a folder is one extracted in Dolphin's layout.\n"
                       "Put -- before a path that starts with a hyphen.\n");
    return to == stderr ? 2 : 0;
}

int error(const std::string& message) {
    std::println(stderr, "qilin-disc: {}", message);
    return 1;
}

// A JSON string; the disc's text is bytes, so anything outside ASCII is shown as '?'.
std::string json_text(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\', out += c;
        else if (c < 0x20 || c > 0x7E) out += '?';
        else out += c;
    }
    return out + '"';
}

std::string plain(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c < 0x20 || c > 0x7E) c = '?';
    return out;
}

int cmd_info(const disc::Disc& d, bool json) {
    const auto dol = d.dol();
    if (!dol) return error(dol.error());
    const std::string sha = sha256_hex(*dol);
    const disc::Header& h = d.header();
    const size_t entries = d.entries().size(), directories = entries - 1 - d.file_count();
    if (json) {
        std::println("{{");
        std::println("  \"format\": {},", json_text(disc::name(d.format())));
        std::println("  \"id\": {},", json_text(h.game_id));
        std::println("  \"maker\": {},", json_text(h.maker));
        std::println("  \"disc\": {},", h.disc_number);
        std::println("  \"revision\": {},", h.revision);
        std::println("  \"title\": {},", json_text(h.title));
        std::println("  \"apploader_date\": {},", json_text(h.apploader_date));
        std::println("  \"apploader_size\": {},", d.apploader_range().size);
        std::println("  \"dol_offset\": {},", d.dol_range().offset);
        std::println("  \"dol_size\": {},", d.dol_range().size);
        std::println("  \"dol_sha256\": {},", json_text(sha));
        std::println("  \"fst_offset\": {},", h.fst_offset);
        std::println("  \"fst_size\": {},", h.fst_size);
        std::println("  \"fst_entries\": {},", entries);
        std::println("  \"files\": {},", d.file_count());
        std::println("  \"directories\": {},", directories);
        std::println("  \"file_bytes\": {}", d.file_bytes());
        std::println("}}");
        return 0;
    }
    std::println("format      {}{}", disc::name(d.format()), d.nkit() ? " (NKit)" : "");
    std::println("id          {} (maker {}, disc {}, revision {})", plain(h.game_id), plain(h.maker), h.disc_number, h.revision);
    std::println("title       {}", plain(h.title));
    std::println("apploader   {}, {} bytes", plain(h.apploader_date), d.apploader_range().size);
    std::println("main.dol    {} bytes at {}", d.dol_range().size, disc::hex(d.dol_range().offset));
    std::println("  SHA-256   {}", sha);
    std::println("FST         {} bytes at {}: {} entries ({} files, {} directories)", h.fst_size, disc::hex(h.fst_offset), entries,
                 d.file_count(), directories);
    std::println("file bytes  {} ({:.1f} MB)", d.file_bytes(), static_cast<double>(d.file_bytes()) / 1e6);
    return 0;
}

int cmd_list(const disc::Disc& d) {
    for (const disc::Entry& e : std::span(d.entries()).subspan(1)) {
        if (e.directory) std::println("{:>10} {:>10} {}/", "", "", plain(e.path));
        else std::println("{:>10} {:>10} {}", disc::hex(e.offset), e.size, plain(e.path));
    }
    return 0;
}

bool terminal() {
#if defined(_WIN32)
    return _isatty(_fileno(stderr)) != 0;
#else
    return isatty(fileno(stderr)) != 0;
#endif
}

// An archive being unpacked: a line that counts where someone is there to see it, else (the launcher's log) one line.
disc::Progress unpacking(const std::string& what, const std::string& where) {
    return [what, where, last = -1, live = terminal()](uint64_t done, uint64_t total) mutable {
        const int percent = total ? static_cast<int>(done * 100 / total) : 0;
        if (last < 0) std::println(stderr, "unpacking {} into {}, this once", what, where);
        if (live && percent != last && total) std::print(stderr, "\r{:3}%{}", percent, done == total ? "\n" : ""), std::fflush(stderr);
        last = percent;
    };
}

int cmd_unpacked(bool remove) {
    const auto images = disc::unpacked_images();
    if (images.empty()) std::println("nothing is unpacked in {}", disc::show(disc::unpacked_folder()));
    int code = 0;
    for (const disc::UnpackedImage& image : images) {
        std::error_code ec;
        if (remove) disc::delete_unpacked(image, ec);
        if (ec) code = error(disc::show(image.path) + ": can't be deleted: " + ec.message());
        else std::println("{}{} ({} MB)", remove ? "deleted " : "", disc::show(image.path), image.size >> 20);
    }
    return code;
}

int cmd_verify(const disc::Disc& d) {
    std::vector<std::string> problems = disc::verify(d);
    // And the DOL as the recompiler will load it.
    if (const auto dol = d.dol(); !dol) problems.push_back(dol.error());
    else if (const auto parsed = Dol::parse(*dol); !parsed) problems.push_back("main.dol: " + parsed.error());
    // How far it is, where someone is there to see it.
    const bool live = terminal();
    int shown = -1;
    const auto check = disc::check_image(d.path(), [&](uint64_t done, uint64_t total) {
        const int percent = total ? static_cast<int>(done * 100 / total) : 100;
        if (live && percent != shown) std::print(stderr, "\rreading: {:3}%", shown = percent), std::fflush(stderr);
    });
    if (shown >= 0) std::print(stderr, "\r              \r");
    const std::string file = disc::show(d.path());
    if (!check) return error(check.error());
    problems.insert(problems.end(), check->problems.begin(), check->problems.end());
    for (const std::string& problem : problems) std::println(stderr, "qilin-disc: {}: {}", file, plain(problem));
    std::println("{}: {}", file, problems.empty() ? "no damage found" : "DAMAGED, or not a whole copy of the disc: make or fetch the image again");
    std::println("  {} files in {} entries{}", d.file_count(), d.entries().size(), problems.empty() ? ", none overlapping" : "");
    for (const std::string& line : check->checked) std::println("  checked: {}", plain(line));
    for (const std::string& line : check->unproved) std::println("  can't be told: {}", plain(line));
    return problems.empty() ? 0 : 1;
}

int run(const std::vector<fs::path>& args) {
    if (args.empty()) return usage();
    const std::string command = disc::show(args[0]);
    if (args.size() == 1 && (command == "--help" || command == "-h")) return usage(stdout);
    std::vector<fs::path> paths;
    bool json = false, options = true, remove = false;
    for (size_t i = 1; i < args.size(); ++i) {
        // A mistyped option (--jsno) was taken for a path and reported as a missing disc.
        const std::string arg = disc::show(args[i]);
        if (options && arg == "--") options = false;
        else if (options && arg == "--json") json = true;
        else if (options && arg == "--delete") remove = true;
        else if (options && arg.size() > 1 && arg.starts_with('-')) {
            std::println(stderr, "qilin-disc: unknown option {}", arg);
            return usage();
        } else paths.push_back(args[i]);
    }
    if (command == "unpacked" && paths.empty() && !json) return cmd_unpacked(remove);
    if (remove) return usage();
    if (command == "unpack" && paths.size() == 2 && !json) {
        const auto done = disc::unpack_container(paths[0], paths[1], unpacking(disc::show(paths[0]), disc::show(paths[1])));
        if (!done) return error(done.error());
        if (*done) std::println("{}: unpacked", disc::show(paths[1]));
        return *done ? 0 : 3;
    }
    const bool three = command == "file";
    const bool two = command == "extract" || command == "dol";
    const bool one = command == "info" || command == "list" || command == "verify";
    if ((!one && !two && !three) || paths.size() != (three ? 3u : two ? 2u : 1u) || (json && command != "info")) return usage();

    const auto d = disc::Disc::open(paths[0], {unpacking(disc::show(paths[0]), disc::show(disc::unpacked_folder())), true});
    if (!d) return error(d.error());
    if (command == "info") return cmd_info(*d, json);
    if (command == "list") return cmd_list(*d);
    if (command == "verify") return cmd_verify(*d);
    if (three) {
        const disc::Entry* entry = d->find(disc::show(paths[1]));
        if (!entry) return error(disc::show(paths[0]) + ": there's no " + disc::show(paths[1]) + " on the disc");
        if (const auto done = disc::write_file(*d, *entry, paths[2]); !done) return error(done.error());
        std::println("{}: {} bytes", disc::show(paths[2]), entry->size);
        return 0;
    }
    const auto done = command == "dol" ? disc::write_dol(*d, paths[1]) : disc::extract(*d, paths[1]);
    if (!done) return error(done.error());
    if (command == "dol") std::println("{}: {} bytes", disc::show(paths[1]), d->dol_range().size);
    else std::println("{}: sys/ and files/ ({} files, {} bytes)", disc::show(paths[1]), d->file_count(), d->file_bytes());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<fs::path> args;
#if defined(_WIN32)
    // The wide command line: argv has gone through the ANSI code page, which loses characters.
    (void)argc, (void)argv;
    int count = 0;
    if (wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i < count; ++i) args.emplace_back(wide[i]);
        LocalFree(wide);
    }
#else
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
    int code = 1;
    try {
        code = run(args);
    } catch (const std::exception& e) {
        // std::print throws when its stream can't be written (a full disk, a closed pipe), as
        // does an allocation a damaged image asks for: said, exit 1, not an abort.
        std::fprintf(stderr, "qilin-disc: %s\n", e.what());
        return 1;
    }
    // What is still buffered is written at exit, where a failure went unsaid and the exit
    // status was 0: `qilin-disc info --json > full-disk/info.json` left a cut-short file that
    // the caller took as whole. Written now, and a failure is an error.
    errno = 0;
    if (std::fflush(stdout) != 0 || std::ferror(stdout)) {
        std::fprintf(stderr, "qilin-disc: can't write its output: %s\n", errno ? std::strerror(errno) : "write error");
        return 1;
    }
    return code;
}
