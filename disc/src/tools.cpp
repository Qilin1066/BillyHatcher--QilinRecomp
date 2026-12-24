// Extraction in Dolphin's layout, and the structure checks.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "file.hpp"
#include "qilin/disc/disc.hpp"

namespace qilin::disc {

namespace fs = std::filesystem;

namespace {

// `size` bytes of the disc from `offset`, into a new file. A copy that fails partway (a read
// error in a damaged image, a full drive) takes its file with it: a main.dol cut short must not
// be left where the next step (the lift) would take it for the whole one.
Result<void> copy_out(const Disc& disc, uint64_t offset, uint64_t size, const fs::path& file) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) return fail(show(file) + ": cannot create");
    const auto discard = [&](std::string message) {
        out.close();
        std::error_code ec;
        fs::remove(file, ec);
        return fail(std::move(message));
    };
    std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(size, 1u << 20)));
    while (size) {
        const std::span<uint8_t> part = std::span(buffer).first(static_cast<size_t>(std::min<uint64_t>(size, buffer.size())));
        if (auto r = disc.read(offset, part); !r) return discard(std::move(r.error()));
        out.write(reinterpret_cast<const char*>(part.data()), static_cast<std::streamsize>(part.size()));
        if (!out) break;
        offset += part.size();
        size -= part.size();
    }
    out.close();
    if (!out) return discard(show(file) + ": cannot write (is the drive full?)");
    return {};
}

struct Area {
    uint64_t offset, size;
    std::string what;
};

std::string describe(const Area& a) {
    return a.what + " (" + hex(a.offset) + " to " + hex(a.offset + a.size) + ")";
}

}  // namespace

namespace {
// Whether writing `target` would write over what the disc is read from: its image (by any name:
// a link, another spelling), or a file in an extracted folder's sys/ or files/.
bool is_input(const Disc& disc, const fs::path& target) {
    std::error_code ec;
    const fs::path input = native_path(disc.path());
    if (fs::equivalent(target, input, ec)) return true;
    if (disc.format() != Format::folder) return false;
    const fs::path where = fs::weakly_canonical(target, ec);
    if (ec) return false;
    for (const char* part : {"sys", "files", "root"}) {
        const fs::path inside = fs::weakly_canonical(input / part, ec);
        if (ec) continue;
        if (std::mismatch(inside.begin(), inside.end(), where.begin(), where.end()).first == inside.end()) return true;
    }
    return false;
}
}  // namespace

Result<void> write_dol(const Disc& disc, const fs::path& file) {
    if (file.empty()) return fail("no file named for main.dol");
    std::error_code ec;
    const fs::path absolute = fs::absolute(file, ec);
    if (ec) return fail(show(file) + ": cannot resolve: " + ec.message());
    const fs::path target = native_path(absolute);
    // Written over the image it was read from, the image was cut to nothing as the copy began.
    if (is_input(disc, target))
        return fail(show(file) + ": is the disc's own " + (disc.format() == Format::folder ? "folder's file" : "image") +
                    ": write main.dol somewhere else");
    if (fs::is_directory(target, ec)) return fail(show(file) + ": is a folder: name the file main.dol is to be written to");
    // Into a file of its own beside it, then put in its place: a copy that fails leaves an
    // earlier main.dol as it was, and a reader never sees one half written.
    static std::atomic<uint64_t> serial{0};
    const auto ticks = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path staged = target.parent_path() / (".qilin-dol-" + std::to_string(ticks) + "-" +
                                                    std::to_string(serial.fetch_add(1, std::memory_order_relaxed)) + ".partial");
    if (auto r = copy_out(disc, disc.dol_range().offset, disc.dol_range().size, staged); !r) return r;
    fs::rename(staged, target, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return fail(show(file) + ": cannot put main.dol in place: " + ec.message());
    }
    return {};
}

Result<void> write_file(const Disc& disc, const Entry& entry, const fs::path& file) {
    if (entry.directory) return fail(entry.path + ": is a folder on the disc, not a file");
    return copy_out(disc, entry.offset, entry.size, file);
}

namespace {
struct Made {
    bool folder = false, sys = false, files = false;  // what this call created
    fs::path outermost;  // the outermost folder create_directories made for `folder` (itself, or a parent)
};
Result<void> extract_into(const Disc& disc, const fs::path& folder, Made& made);
}  // namespace

Result<void> extract(const Disc& disc, const fs::path& given) {
    if (given.empty()) return fail("no folder named to extract into");
    std::error_code ec;
    // The long form on Windows: a disc's deepest files pass 260 characters in a deep folder.
    const fs::path absolute = fs::absolute(given, ec);
    if (ec) return fail(show(given) + ": cannot resolve: " + ec.message());
    const fs::path folder = native_path(absolute);
    const bool existed = fs::exists(folder, ec);
    if (ec) return fail(show(given) + ": cannot be looked at: " + ec.message());
    if (existed) {
        if (!fs::is_directory(folder, ec)) return fail(show(given) + ": exists and is not a folder");
        const bool empty = fs::is_empty(folder, ec);
        if (ec) return fail(show(given) + ": cannot be looked at: " + ec.message());
        if (!empty) return fail(show(given) + ": is not empty: extract into a new folder");
    }
    Made made;
    auto done = extract_into(disc, folder, made);
    if (!done) {
        // Nothing half-extracted is left to be taken for the disc: what this call made goes, the
        // folder too when it made it. (Not what another extraction made there first.)
        std::error_code ignored;
        if (made.sys) fs::remove_all(folder / "sys", ignored);
        if (made.files) fs::remove_all(folder / "files", ignored);
        // And the parents it made for it ("extract disc.iso new/games/billy"): left behind, empty.
        if (made.folder)
            for (fs::path at = folder; !at.empty(); at = at.parent_path()) {
                if (!fs::remove(at, ignored) || at == made.outermost || at == at.parent_path()) break;
            }
    }
    return done;
}

namespace {
Result<void> extract_into(const Disc& disc, const fs::path& folder, Made& made) {
    std::error_code ec;
    // Names first: nothing is written for a disc that cannot be written whole.
    std::unordered_set<std::string> paths;
    for (const Entry& e : std::span(disc.entries()).subspan(1)) {
        if (!host_safe_name(e.name))
            return fail(show(disc.path()) + ": \"" + e.path + "\" cannot be a file's name on every system: not extracted");
        if (!paths.insert(lower(e.path)).second)
            return fail(show(disc.path()) + ": two entries are named " + e.path + " without regard to case: not extracted");
    }

    for (fs::path at = folder; !at.empty() && at != at.parent_path(); at = at.parent_path()) {
        std::error_code missing;
        if (fs::exists(at, missing) || missing) break;
        made.outermost = at;
    }
    made.folder = fs::create_directories(folder, ec);
    if (ec) return fail(show(folder) + ": cannot create: " + ec.message());
    const auto create = [&](const fs::path& path) -> Result<void> {
        if (fs::create_directory(path, ec)) return {};
        return fail(show(path) + (ec ? ": cannot create: " + ec.message() : ": already exists"));
    };
    const fs::path sys = folder / "sys";
    if (auto r = create(sys); !r) return r;
    made.sys = true;
    const Header& h = disc.header();
    if (auto r = copy_out(disc, 0, kBootSize, sys / "boot.bin"); !r) return r;
    if (auto r = copy_out(disc, kBi2Offset, kBi2Size, sys / "bi2.bin"); !r) return r;
    if (auto r = copy_out(disc, kApploaderOffset, disc.apploader_range().size, sys / "apploader.img"); !r) return r;
    if (auto r = write_dol(disc, sys / "main.dol"); !r) return r;
    if (auto r = copy_out(disc, h.fst_offset, h.fst_size, sys / "fst.bin"); !r) return r;

    std::vector<fs::path> folders{folder / "files"};  // by depth: the directory being walked
    std::vector<uint32_t> ends{static_cast<uint32_t>(disc.entries().size())};
    if (auto r = create(folders.back()); !r) return r;
    made.files = true;
    for (uint32_t i = 1; i < disc.entries().size(); ++i) {
        const Entry& e = disc.entries()[i];
        while (ends.back() == i) ends.pop_back(), folders.pop_back();
        fs::path target = folders.back() / e.name;
        if (!e.directory) {
            if (auto r = copy_out(disc, e.offset, e.size, target); !r) return r;
            continue;
        }
        if (auto r = create(target); !r) return r;
        folders.push_back(std::move(target));
        ends.push_back(e.end);
    }
    return {};
}
}  // namespace

std::vector<std::string> verify(const Disc& disc) {
    std::vector<std::string> problems;
    const Header& h = disc.header();

    std::vector<Area> areas{{0, kBootSize, "boot.bin"},
                            {kBi2Offset, kBi2Size, "bi2.bin"},
                            {kApploaderOffset, disc.apploader_range().size, "the apploader"},
                            {disc.dol_range().offset, disc.dol_range().size, "main.dol"},
                            {h.fst_offset, h.fst_size, "the file system table"}};
    std::unordered_set<std::string> paths;
    for (const Entry& e : std::span(disc.entries()).subspan(1)) {
        if (!paths.insert(lower(e.path)).second)
            problems.push_back("two entries are named " + e.path + " (the console compares without regard to case)");
        if (!e.directory && e.size) areas.push_back({e.offset, e.size, "file " + e.path});
    }
    std::ranges::stable_sort(areas, {}, &Area::offset);
    const Area* last = nullptr;  // the one reaching furthest so far
    for (const Area& a : areas) {
        if (a.offset + a.size > kDiscSize)
            problems.push_back(describe(a) + " runs past the end of a GameCube disc (" + hex(kDiscSize) + ")");
        if (last && a.offset < last->offset + last->size) problems.push_back(describe(*last) + " and " + describe(a) + " overlap");
        if (!last || a.offset + a.size > last->offset + last->size) last = &a;
    }
    if (h.fst_size > h.fst_max_size)
        problems.push_back("the file system table is " + std::to_string(h.fst_size) + " bytes, more than the maximum the header gives (" +
                           std::to_string(h.fst_max_size) + ")");

    // The DOL: 7 text and 11 data slots (file offset, address, size), then BSS and the entry point.
    uint8_t dol[0x100];
    if (auto r = disc.read(disc.dol_range().offset, dol); !r) {
        problems.push_back(r.error());
        return problems;
    }
    constexpr uint64_t kMemoryBase = 0x80000000u, kMemoryEnd = kMemoryBase + (24u << 20);
    const auto in_memory = [&](uint32_t address, uint32_t size) {
        return address >= kMemoryBase && uint64_t{address} + size <= kMemoryEnd;
    };
    std::vector<Area> sections, loads;
    const uint32_t entry = be32(dol + 0xE0);
    bool entry_in_text = false;
    for (unsigned slot = 0; slot < 18; ++slot) {
        const uint32_t offset = be32(dol + 4 * slot), address = be32(dol + 0x48 + 4 * slot), size = be32(dol + 0x90 + 4 * slot);
        if (!size) continue;
        const std::string what = "main.dol's " + std::string(slot < 7 ? "text" : "data") + std::to_string(slot < 7 ? slot : slot - 7);
        if (offset < sizeof dol) problems.push_back(what + " starts at " + hex(offset) + " in the file: inside the header");
        if (!in_memory(address, size))
            problems.push_back(what + " loads at " + hex(address) + " (" + std::to_string(size) + " bytes): outside the console's memory");
        // Instructions are words: a text section off a word boundary can't be what the CPU runs.
        if (slot < 7 && (address % 4 || size % 4)) problems.push_back(what + " is not on whole words in memory");
        if (slot < 7 && entry >= address && entry - address < size) entry_in_text = true;
        sections.push_back({offset, size, what});
        loads.push_back({address, size, what});
    }
    if (!entry_in_text) problems.push_back("main.dol's entry point " + hex(entry) + " is in none of its text sections");
    if (entry % 4) problems.push_back("main.dol's entry point " + hex(entry) + " is not on a word");
    const uint32_t bss = be32(dol + 0xD8), bss_size = be32(dol + 0xDC);
    if (bss_size && !in_memory(bss, bss_size))
        problems.push_back("main.dol's BSS at " + hex(bss) + " (" + std::to_string(bss_size) + " bytes) is outside the console's memory");
    // Two sections in one place of the file, or loaded over each other: one of them is lost.
    const auto overlaps = [&](std::vector<Area>& ranges, const char* where) {
        std::ranges::stable_sort(ranges, {}, &Area::offset);
        const Area* farthest = nullptr;
        for (const Area& range : ranges) {
            if (farthest && range.offset < farthest->offset + farthest->size)
                problems.push_back(describe(*farthest) + " and " + describe(range) + " overlap " + where);
            if (!farthest || range.offset + range.size > farthest->offset + farthest->size) farthest = &range;
        }
    };
    overlaps(sections, "in the file");
    overlaps(loads, "in memory");
    return problems;
}

}  // namespace qilin::disc
