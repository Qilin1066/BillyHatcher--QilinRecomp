// `qilin identify` (identify.hpp). Developer tool code: std::format is fine here.
#include "identify.hpp"
#include "path.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <system_error>
#include <vector>

#include "compressed_disc.hpp"
#include "qilin/disc/disc.hpp"
#include "builds.hpp"
#include "container.hpp"
#include "sha256.hpp"

namespace qilin {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kWiiMagic = 0x5D1C9EA3u;  // at 0x18 of a Wii disc's header
constexpr uint64_t kCisoHeader = 0x8000;      // a CISO's block map; the disc's first block follows

// Up to `count` bytes from `offset` of a file; fewer at its end, nothing if it can't be read.
std::optional<std::vector<uint8_t>> read_bytes(const fs::path& file, uint64_t offset, size_t count) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return std::nullopt;
    f.seekg(static_cast<std::streamoff>(offset));
    if (!f) return std::vector<uint8_t>{};
    std::vector<uint8_t> bytes(count);
    f.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(count));
    if (f.bad()) return std::nullopt;
    bytes.resize(static_cast<size_t>(f.gcount()));
    return bytes;
}

uint32_t be32(const std::vector<uint8_t>& b, size_t at) {
    return b.size() < at + 4 ? 0 : uint32_t{b[at]} << 24 | uint32_t{b[at + 1]} << 16 | uint32_t{b[at + 2]} << 8 | uint32_t{b[at + 3]};
}

bool starts(const std::vector<uint8_t>& b, size_t at, std::string_view text) {
    return b.size() >= at + text.size() && std::memcmp(b.data() + at, text.data(), text.size()) == 0;
}

std::string shown(const fs::path& p) {
    return qilin::utf8_path(p);
}

// The disc's text as the player can read it: its bytes are ASCII on Western
// discs and may be Shift-JIS on Japanese ones, which isn't UTF-8.
std::string printable(std::string_view text) {
    std::string out;
    for (const char c : text) out += c >= 0x20 && c < 0x7F ? c : '?';
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// What a disc header (boot.bin's first 0x60 bytes) says: its ID and title.
struct Named {
    std::string id, title;
    unsigned revision = 0;
};
std::optional<Named> named(const std::vector<uint8_t>& header) {
    if (header.size() < 0x60) return std::nullopt;
    Named n;
    for (size_t i = 0; i < 6; ++i) {
        const char c = static_cast<char>(header[i]);
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return std::nullopt;  // not a disc ID
        n.id += c;
    }
    n.revision = header[7];
    std::string title;
    for (size_t i = 0x20; i < 0x60 && header[i]; ++i) title += static_cast<char>(header[i]);
    n.title = printable(title);
    return n;
}

// "Mario Kart: Double Dash!! (USA), disc GM4E01 revision 0"
std::string describe(const KnownBuild& b) { return std::format("{}, disc {} revision {}", b.title, b.disc_id, b.revision); }

// "Mario Kart: Double Dash!!": a build's title without its region.
std::string game_name(const KnownBuild& b) {
    const std::string_view t = b.title;
    const size_t paren = t.find(" (");
    return std::string(paren == std::string_view::npos ? t : t.substr(0, paren));
}

// The region a GameCube disc ID's fourth letter names.
std::string_view region_name(char c) {
    switch (c) {
    case 'E': return "North America";
    case 'P': return "Europe and Australia";
    case 'J': return "Japan";
    case 'K': return "Korea";
    case 'D': return "Germany";
    case 'F': return "France";
    case 'S': return "Spain";
    case 'I': return "Italy";
    case 'U': return "Australia";
    case 'X': case 'Y': case 'Z': return "Europe";
    default: return "";
    }
}

Identity answer(int code, std::string message) {
    Identity i;
    i.code = code;
    i.ok = code == 0;
    i.message = std::move(message);
    return i;
}

// The disc reader's reason, without the file's path (the player knows which
// file they chose), and ending with one full stop.
std::string reason(std::string text, const fs::path& input) {
    const std::string path = shown(input);
    if (!path.empty() && text.starts_with(path + ": ")) text.erase(0, path.size() + 2);
    const std::string leaf = shown(input.filename());
    if (!path.empty() && path != leaf)
        for (size_t at = 0; (at = text.find(path, at)) != std::string::npos; at += leaf.size()) text.replace(at, path.size(), leaf);
    // (The sentence after it says what a cut or damaged image needs: the reader's own question isn't repeated.)
    if (constexpr std::string_view question = ": is it cut short?"; text.ends_with(question)) text.resize(text.size() - question.size());
    while (!text.empty() && (text.back() == '.' || text.back() == ' ')) text.pop_back();
    return text + ".";
}

std::string json_string(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (u < 0x20) {
            out += std::format("\\u{:04x}", u);
        } else {
            out += c;  // UTF-8 as it is
        }
    }
    return out + "\"";
}

}  // namespace

Identity identify(const fs::path& input, std::string_view want, std::span<const KnownBuild> builds) {
    const KnownBuild* wanted = nullptr;
    if (!want.empty()) {
        for (const KnownBuild& b : builds)
            if (b.title == want) wanted = &b;
        // Another release's title (builds.hpp: "Billy Hatcher and the Giant Egg (Europe)"): that game's download.
        for (const Build& r : qilin::builds())
            for (const KnownBuild& b : builds)
                if (!wanted && r.title == want && r.disc_id.substr(0, 3) == std::string_view(b.disc_id).substr(0, 3)) wanted = &b;
        if (!wanted) return answer(2, std::format("This recompiler knows no build called {}.", want));
    } else if (builds.size() == 1) {
        wanted = &builds.front();
    }
    const std::string for_text = wanted ? " This download is for " + describe(*wanted) + "." : std::string();
    const std::string choose = " Choose your disc image (.iso, .gcm, .ciso, .gcz, .wia or .rvz; a .zip or .7z may hold it), or its extracted folder with sys/ and files/.";

    std::error_code ec;
    const bool there = fs::exists(input, ec);
    // There, perhaps, but not to be looked at (in a folder this account may not open, on a drive
    // that doesn't answer): the system's reason, rather than "moved or deleted", which sent the
    // player looking for a file that is where they left it.
    if (!there && ec && ec != std::errc::no_such_file_or_directory)
        return answer(2, "Can't look at " + shown(input.filename()) + " (" + ec.message() +
                             "): it may be in a folder you aren't allowed to open, or on a drive that isn't answering.");
    if (!there) return answer(2, "Can't find " + shown(input.filename()) + ": it may have been moved or deleted.");
    const bool extracted = fs::is_directory(input, ec);
    fs::path boot_path = input;
    if (extracted) {
        auto boot = disc::extracted_boot_path(input);
        if (!boot) return answer(2, "This extracted disc can't be read: " + reason(boot.error(), input));
        if (!fs::is_regular_file(*boot, ec)) return answer(2, "This folder has no readable sys/boot.bin." + choose);
        boot_path = std::move(*boot);
    }
    // A named pipe, socket or device (a script's FIFO in the disc's place): reading it waited for a
    // writer, forever. Not a disc image file, said so.
    if (const auto type = fs::status(input, ec).type();
        type == fs::file_type::fifo || type == fs::file_type::socket || type == fs::file_type::character)
        return answer(2, "This is a pipe or a device, not a disc image file." + choose);

    // The container, from its first bytes (not its name): what the disc
    // reader refuses gets a sentence of its own.
    const auto start = read_bytes(boot_path, 0, disc::kBootSize);
    if (!start) return answer(2, "Can't read " + shown(input.filename()) + ": it may be in use, or not yours to read.");
    // A copy or download that never finished: nothing in it yet, said so rather than "not a disc".
    const std::string unfinished = " It may be a copy or download that didn't finish: copy it again, or make the image from your disc again.";
    if (start->empty()) return answer(2, "This file is empty (0 bytes)." + unfinished);
    if (starts(*start, 0, "WBFS")) return answer(3, "This is a WBFS image, which holds a Wii game." + for_text);
    // Out of its archive or its parts, but for what no disc can be read from (container.hpp). Only its
    // front is unpacked, where the header and main.dol are.
    const disc::OpenOptions look{{}, false};
    std::string kind_of;
    const auto container = extracted ? disc::Result<disc::Container>{} : disc::open_container(input, look, &kind_of);
    // Of an image in parts, the next part missing: said alone, not as a damaged image.
    const auto part = [&](const std::string& error) {
        const std::string why = reason(error, input);
        return why.starts_with("one part ") ? "This is " + why : std::string();
    };
    if (!container) {
        if (const std::string missing = part(container.error()); !missing.empty()) return answer(2, missing);
        if (!kind_of.empty()) return answer(2, "This " + kind_of + " can't be read as a disc: " + reason(container.error(), input));
        const std::string why = reason(container.error(), input);  // ("a RAR archive, ...", "one part of ..." or what went wrong)
        if (why.starts_with("a ") || why.starts_with("one part ")) return answer(2, "This is " + why);
        return answer(2, "This file can't be read: " + why);
    }
    // The disc header: a GCZ, WIA or RVZ image's from the image (a GCZ's
    // decompressed), a CISO's after its block map, a plain image's at its start.
    std::optional<std::vector<uint8_t>> header;
    std::string as = extracted ? ", in an extracted folder" : "";  // ", as an RVZ image" and the like
    if (extracted) {
        header = start;
    } else if (!container->kind.empty() || container->parts > 1 || be32(*start, 0) == disc::kTgcMagic) {
        // The one disc image in an archive, or cut in parts, whatever its format; or a disc in a disc's file.
        const std::string what = !container->kind.empty() ? container->kind : container->parts > 1 ? "image in parts" : ".tgc";
        as = container->parts > 1 && container->kind.empty() ? ", in parts" : ", in a " + what;
        const auto inside = disc::Disc::open(input, look);
        if (!inside && !part(inside.error()).empty()) return answer(2, part(inside.error()));
        if (!inside) return answer(2, "This " + what + " can't be read as a disc: " + reason(inside.error(), input));
        header.emplace(inside->boot_bin().begin(), inside->boot_bin().end());
    } else if (const auto format = compressed::detect(*start)) {
        const std::string kind(compressed::name(*format));
        as = std::string(", as ") + (kind == "RVZ" ? "an " : "a ") + kind + " image";
        std::error_code size_ec;
        const uint64_t size = fs::file_size(input, size_ec);
        const auto image = compressed::Image::open(
            [&input](uint64_t offset, std::span<uint8_t> out) {
                const auto bytes = read_bytes(input, offset, out.size());
                if (!bytes || bytes->size() != out.size()) return false;
                std::memcpy(out.data(), bytes->data(), out.size());
                return true;
            },
            size_ec ? 0 : size);
        if (!image)
            if (const auto again = disc::Disc::open(input, look); !again && !part(again.error()).empty()) return answer(2, part(again.error()));
        if (!image) return answer(2, "This " + kind + " image can't be read: " + image.error() + "." + unfinished);
        header.emplace(image->header().begin(), image->header().end());
    } else if (starts(*start, 0, "CISO")) {
        header = read_bytes(input, kCisoHeader, disc::kBootSize);
        if (header && header->size() < 0x60) return answer(2, "This CISO image is cut short: it ends before the disc's header." + unfinished);
    } else {
        header = start;
    }
    if (!header) return answer(2, "Can't read " + shown(input.filename()) + ": it may be in use, or not yours to read.");
    // Zeros where the disc's header belongs: space a download or copy set aside and never filled.
    if (header->size() >= 0x60 && std::all_of(header->begin(), header->end(), [](uint8_t b) { return b == 0; }))
        return answer(2, "This file holds only zeros where a disc image starts with its header." + unfinished);
    if (starts(*header, 0x200, "NKIT") && !starts(*header, 0x204, " v01"))
        return answer(2, "This is an NKit image of a format not known here: turn it back into an ISO with NKit, then choose that.");
    const std::optional<Named> says = named(*header);
    if (says && be32(*header, 0x18) == kWiiMagic) {
        Identity i = answer(3, std::format("This is {} ({}), a Wii disc{}.{}", says->title.empty() ? "a game" : says->title, says->id, as,
                                           for_text));
        i.title = says->title;
        i.id = says->id;
        i.version = std::to_string(says->revision);
        return i;
    }
    if (!says || be32(*header, 0x1C) != disc::kMagic)
        return answer(2, (extracted ? "This folder's sys/boot.bin isn't a GameCube disc header." : "This isn't a GameCube disc image.") + choose);

    // A GameCube disc: opened as the game will open it.
    auto disc = disc::Disc::open(input, look);
    if (!disc && !part(disc.error()).empty()) return answer(2, part(disc.error()));
    if (!disc)
        return answer(2, std::string(extracted ? "This extracted disc can't be read: " : "This disc image can't be read: ") + reason(disc.error(), input) +
                             " It may be cut short or damaged: make the image from your disc again.");
    const auto dol = disc->dol();
    if (!dol)
        return answer(2, "This disc's main.dol can't be read: " + reason(dol.error(), input) +
                             " It may be cut short or damaged: make the image from your disc again.");
    const std::string sha = sha256_hex(*dol);
    const disc::Header& h = disc->header();
    const std::string id = printable(h.game_id), title = printable(h.title);

    const KnownBuild* build = nullptr;
    const KnownBuild* known_dol = nullptr;
    for (const KnownBuild& b : builds) {
        if (b.sha256 != sha) continue;
        known_dol = &b;
        if (id == b.disc_id && h.revision == b.revision) {
            build = &b;
            if (build == wanted) break;
        }
    }
    if (!build && known_dol && id != known_dol->disc_id) {
        Identity i = answer(3, std::format("The disc header says {} revision {}, but main.dol belongs to {}. Make the image from your disc again.",
                                           id, h.revision, describe(*known_dol)));
        i.title = title;
        i.id = id;
        i.version = std::to_string(h.revision);
        return i;
    }
    if (!build) {
        Identity i = answer(3, "");
        i.title = title;
        i.id = id;
        i.version = std::to_string(h.revision);
        const bool same_game = !wanted || (id.size() == 6 && std::string_view(id).substr(0, 3) == std::string_view(wanted->disc_id).substr(0, 3));
        // Another release the port describes without a map (builds.hpp): its places are found in its
        // main.dol by the shape of the pinned build's code, as the lift and the game will find them.
        const auto shaped = same_game ? candidate_for(id, h.revision) : std::nullopt;
        if (shaped && !shaped->checked()) {
            const auto parsed = Dol::parse(*dol);
            if (!parsed) {
                i.message = std::format("This is {}, disc {} revision {}, but its main.dol can't be read: {}. Make the image from your disc "
                                        "again.",
                                        shaped->title, id, h.revision, parsed.error());
                return i;
            }
            const FoundBuild found = find_by_shape(*shaped, *parsed);
            i.title = std::string(shaped->title);
            if (!found.ok()) {
                i.message = std::format("This is {}, disc {} revision {} (main.dol SHA-256 {}): this port has no map of it, and finds its "
                                        "places by the shape of {}'s code, but not all of them: {}. It can't be built. Please report it "
                                        "with its SHA-256.",
                                        shaped->title, id, h.revision, sha, pinned_build().disc_id, describe_missing(found));
                return i;
            }
            i.code = 0;
            i.ok = true;
            i.message = std::format("This is {}, disc {} revision {}: experimental. This port has no map of it: every place it needs was "
                                    "found in its main.dol by the shape of {}'s code, and anything found "
                                    "wrong stops with a message. Please report how it goes, with its main.dol's SHA-256, {}.",
                                    shaped->title, id, h.revision, pinned_build().disc_id, sha);
            return i;
        }
        if (wanted && id == wanted->disc_id) {
            if (h.revision != wanted->revision)
                i.message = std::format("This is {}, disc {} revision {}. This download is for revision {} of that disc.", wanted->title,
                                        id, h.revision, wanted->revision);
            else
                i.message = std::format("This is disc {} revision {}, but its main.dol isn't that disc's (SHA-256 {}): it may have been "
                                        "changed or damaged. Make the image from your disc again.",
                                        id, h.revision, sha);
        } else if (wanted && id.size() == 6 && std::string_view(id).substr(0, 3) == std::string_view(wanted->disc_id).substr(0, 3)) {
            const std::string_view region = region_name(id[3]);
            i.message = std::format("This is {} for {} ({} revision {}), main.dol SHA-256 {}: a release this port doesn't know. Please report "
                                    "it with its SHA-256.{}",
                                    game_name(*wanted), region.empty() ? "another region" : region, id, h.revision, sha, for_text);
        } else {
            i.message = std::format("This is {} ({}), another game.{}", title.empty() ? "a disc" : title, id, for_text);
        }
        return i;
    }

    Identity i = answer(0, "This is " + describe(*build) + ": the right disc.");
    i.checked = true;
    i.title = std::string(build->title);
    i.id = std::string(build->disc_id);
    i.version = std::to_string(build->revision);
    if (wanted && wanted != build) {
        i.code = 3;
        i.ok = false;
        i.message = "This is " + describe(*build) + "." + for_text;
    }
    return i;
}

std::string to_json(const Identity& i) {
    return std::string("{\"ok\": ") + (i.ok ? "true" : "false") + ", \"title\": " + json_string(i.title) + ", \"id\": " + json_string(i.id) +
           ", \"version\": " + json_string(i.version) + ", \"checked\": " + (i.checked ? "true" : "false") + ", \"message\": " +
           json_string(i.message) + "}\n";
}

}  // namespace qilin
