// Extraction in Dolphin's layout, and the structure checks.
#include <algorithm>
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

Result<void> write_dol(const Disc& disc, const fs::path& file) {
    return copy_out(disc, disc.dol_range().offset, disc.dol_range().size, file);
}

namespace {
Result<void> extract_into(const Disc& disc, const fs::path& folder, bool& owned);
}  // namespace

Result<void> extract(const Disc& disc, const fs::path& folder) {
    std::error_code ec;
    const bool existed = fs::exists(folder, ec), made_here = !existed && !ec;
    if (existed) {
        if (!fs::is_directory(folder, ec)) return fail(show(folder) + ": exists and is not a folder");
        if (!fs::is_empty(folder, ec) || ec) return fail(show(folder) + ": is not empty: extract into a new folder");
    }
    bool owned = false;  // this call made sys/: what is in the folder is its own
    auto done = extract_into(disc, folder, owned);
    if (!done && owned) {
        // Nothing half-extracted is left to be taken for the disc: what this call wrote goes, and
        // the folder too when it made it. (Not when another extraction took the folder first.)
        std::error_code ignored;
        fs::remove_all(folder / "sys", ignored);
        fs::remove_all(folder / "files", ignored);
        if (made_here) fs::remove(folder, ignored);
    }
    return done;
}

namespace {
Result<void> extract_into(const Disc& disc, const fs::path& folder, bool& owned) {
    std::error_code ec;
    // Names first: nothing is written for a disc that cannot be written whole.
    std::unordered_set<std::string> paths;
    for (const Entry& e : std::span(disc.entries()).subspan(1)) {
        if (!host_safe_name(e.name))
            return fail(show(disc.path()) + ": \"" + e.path + "\" cannot be a file's name on every system: not extracted");
        if (!paths.insert(lower(e.path)).second)
            return fail(show(disc.path()) + ": two entries are named " + e.path + " without regard to case: not extracted");
    }

    fs::create_directories(folder, ec);
    if (ec) return fail(show(folder) + ": cannot create: " + ec.message());
    const auto create = [&](const fs::path& path) -> Result<void> {
        if (fs::create_directory(path, ec)) return {};
        return fail(show(path) + (ec ? ": cannot create: " + ec.message() : ": already exists"));
    };
    const fs::path sys = folder / "sys";
    if (auto r = create(sys); !r) return r;
    owned = true;
    const Header& h = disc.header();
    if (auto r = copy_out(disc, 0, kBootSize, sys / "boot.bin"); !r) return r;
    if (auto r = copy_out(disc, kBi2Offset, kBi2Size, sys / "bi2.bin"); !r) return r;
    if (auto r = copy_out(disc, kApploaderOffset, disc.apploader_range().size, sys / "apploader.img"); !r) return r;
    if (auto r = write_dol(disc, sys / "main.dol"); !r) return r;
    if (auto r = copy_out(disc, h.fst_offset, h.fst_size, sys / "fst.bin"); !r) return r;

    std::vector<fs::path> folders{folder / "files"};  // by depth: the directory being walked
    std::vector<uint32_t> ends{static_cast<uint32_t>(disc.entries().size())};
    if (auto r = create(folders.back()); !r) return r;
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
    std::vector<Area> sections;
    const uint32_t entry = be32(dol + 0xE0);
    bool entry_in_text = false;
    for (unsigned slot = 0; slot < 18; ++slot) {
        const uint32_t offset = be32(dol + 4 * slot), address = be32(dol + 0x48 + 4 * slot), size = be32(dol + 0x90 + 4 * slot);
        if (!size) continue;
        const std::string what = "main.dol's " + std::string(slot < 7 ? "text" : "data") + std::to_string(slot < 7 ? slot : slot - 7);
        if (offset < sizeof dol) problems.push_back(what + " starts at " + hex(offset) + " in the file: inside the header");
        if (address < kMemoryBase || uint64_t{address} + size > kMemoryEnd)
            problems.push_back(what + " loads at " + hex(address) + " (" + std::to_string(size) + " bytes): outside the console's memory");
        if (slot < 7 && entry >= address && entry - address < size) entry_in_text = true;
        sections.push_back({offset, size, what});
    }
    if (!entry_in_text) problems.push_back("main.dol's entry point " + hex(entry) + " is in none of its text sections");
    std::ranges::stable_sort(sections, {}, &Area::offset);
    const Area* farthest = nullptr;
    for (const Area& section : sections) {
        if (farthest && section.offset < farthest->offset + farthest->size)
            problems.push_back(describe(*farthest) + " and " + describe(section) + " overlap in the file");
        if (!farthest || section.offset + section.size > farthest->offset + farthest->size) farthest = &section;
    }
    return problems;
}

}  // namespace qilin::disc
