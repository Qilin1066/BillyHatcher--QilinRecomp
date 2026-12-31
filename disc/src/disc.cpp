#include "qilin/disc/disc.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "compressed_disc.hpp"
#include "container.hpp"
#include "file.hpp"

namespace qilin::disc {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kWiiMagic = 0x5D1C9EA3u;  // at 0x18 of a Wii disc's header
constexpr uint32_t kCisoHeaderSize = 0x8000, kCisoMapSize = kCisoHeaderSize - 8;
constexpr uint32_t kAbsent = 0xFFFFFFFFu;
constexpr char kNkit1[] = " v01";  // after "NKIT" at 0x200
constexpr uint32_t kApploaderHeaderSize = 0x20, kDolHeaderSize = 0x100;
// The console has 24 MB: nothing it loads whole can be larger.
constexpr uint32_t kMemorySize = 24u << 20;
constexpr size_t kMaxDepth = 64;      // directories within directories
constexpr size_t kOpenFiles = 48;     // a folder's files kept open at once
// A path from the root, in bytes. Each entry keeps its whole path: without a bound, a table of
// long names in deep directories (a damaged or made-up image) took gigabytes to open.
constexpr size_t kMaxPathBytes = 4096;
// And of all of them together: many entries can share one long name. (A disc's come to a megabyte or so.)
constexpr size_t kMaxPathsBytes = 64u << 20;
constexpr uint64_t kMaxImageDisc = 16ull << 30;  // the largest disc there is, a Wii's of two layers, is 8.5 GB

void zero(std::span<uint8_t> out) { std::ranges::fill(out, uint8_t{0}); }

// ---------------------------------------------------------------- sources

using ImageRef = std::shared_ptr<const ImageFile>;

// Where the disc's bytes come from. Bounds are Disc::read's business.
struct Source {
    virtual ~Source() = default;
    virtual Result<void> read(uint64_t offset, std::span<uint8_t> out) const = 0;
    virtual uint64_t extent() const = 0;  // the end of the last byte it holds
};

// .iso/.gcm: the disc's bytes from 0, possibly cut short after the last file.
struct PlainSource final : Source {
    explicit PlainSource(ImageRef f) : file(std::move(f)) {}
    ImageRef file;

    Result<void> read(uint64_t offset, std::span<uint8_t> out) const override {
        if (offset < file->size()) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), file->size() - offset));
            if (auto r = file->read_at(offset, out.first(n)); !r) return r;
            out = out.subspan(n);
        }
        zero(out);
        return {};
    }
    uint64_t extent() const override { return file->size(); }
};

// .ciso: the disc cut into blocks, the present ones stored in order after the header.
struct CisoSource final : Source {
    explicit CisoSource(ImageRef f) : file(std::move(f)) {}
    ImageRef file;
    uint32_t block_size = 0;
    std::vector<uint32_t> stored;  // by block: its place among the present ones, or kAbsent

    Result<void> read(uint64_t offset, std::span<uint8_t> out) const override {
        while (!out.empty()) {
            const uint64_t block = offset / block_size, within = offset % block_size;
            if (block >= stored.size()) {
                zero(out);
                return {};
            }
            // A run of present blocks lies in order in the file, and is read at once (a block may
            // be as small as a sector); a run of absent ones is zeroed at once.
            const bool present = stored[block] != kAbsent;
            uint64_t run = block_size - within;
            for (uint64_t next = block + 1; run < out.size() && next < stored.size() && (stored[next] != kAbsent) == present &&
                                            (!present || stored[next] == stored[next - 1] + 1);
                 ++next)
                run += block_size;
            const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), run));
            if (present) {
                const uint64_t at = kCisoHeaderSize + uint64_t{stored[block]} * block_size + within;
                if (auto r = file->read_at(at, out.first(n)); !r) return r;
            } else {
                zero(out.first(n));
            }
            offset += n;
            out = out.subspan(n);
        }
        return {};
    }
    uint64_t extent() const override { return uint64_t{stored.size()} * block_size; }
};

// Why the image file's last read on this thread failed (compressed_disc.hpp's read callback says
// only that it did): the system's reason, for the message. Taken (and cleared) by the one asking.
std::string& last_read_error() {
    thread_local std::string reason;
    return reason;
}
std::string take_read_error() {
    std::string reason = std::move(last_read_error());
    last_read_error().clear();
    return reason.empty() ? std::string() : " (" + reason + ")";
}

// .gcz, .wia, .rvz: decompressed a chunk at a time (compressed_disc.hpp keeps
// a few recent ones). Past the disc's size the image gives, zeros.
struct CompressedSource final : Source {
    CompressedSource(compressed::Image i, std::string n) : image(std::move(i)), name(std::move(n)) {}
    compressed::Image image;
    std::string name;  // for messages

    Result<void> read(uint64_t offset, std::span<uint8_t> out) const override {
        if (offset < image.disc_size()) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), image.disc_size() - offset));
            // An unreadable image (a failing drive, a file cut short since it was opened) says why,
            // not only "can't read 65536 bytes at 0x...".
            last_read_error().clear();
            if (auto r = image.read_disc(offset, out.first(n)); !r) return fail(name + ": " + r.error() + take_read_error());
            out = out.subspan(n);
        }
        zero(out);
        return {};
    }
    uint64_t extent() const override { return image.disc_size(); }
};

// .tgc: a disc inside a disc (a demo's), after a header of its own: its boot.bin and the areas after it
// as they are, then main.dol, the file table and the files closer together than they were. The table has
// the files where they lay before, the header where that is now. Read as a disc whose tables are right.
struct TgcSource final : Source {
    ImageRef file;
    uint32_t start = 0;              // of the disc inside, in the file
    std::vector<uint8_t> boot, fst;  // with the places as they are
    uint32_t fst_at = 0;             // on the disc inside

    static Result<std::unique_ptr<TgcSource>> open(ImageRef image) {
        const uint64_t length = image->size();
        uint8_t h[0x38];
        if (length < sizeof h) return fail("a .tgc cut short in its header");
        if (auto r = image->read_at(0, h); !r) return fail(r.error());
        const uint32_t start = be32(h + 0x08), fst_at = be32(h + 0x10), fst_size = be32(h + 0x14), dol_at = be32(h + 0x1C), files_at = be32(h + 0x24),
                       files_were = be32(h + 0x34);
        if (start < sizeof h || uint64_t{start} + kApploaderOffset + kApploaderHeaderSize > length || fst_at < start || dol_at < start || files_at < start ||
            fst_size > kMemorySize || uint64_t{fst_at} + fst_size > length)
            return fail("a .tgc whose header is damaged, or that is cut short");
        auto made = std::make_unique<TgcSource>();
        made->start = start, made->fst_at = fst_at - start;
        made->boot.resize(kBootSize), made->fst.resize(fst_size);
        if (auto r = image->read_at(start, made->boot); !r) return fail(r.error());
        if (auto r = image->read_at(fst_at, made->fst); !r) return fail(r.error());
        put_be32(&made->boot[0x420], dol_at - start), put_be32(&made->boot[0x424], fst_at - start), put_be32(&made->boot[0x428], fst_size);
        const uint64_t entries = fst_size >= kFstEntrySize ? std::min<uint64_t>(be32(&made->fst[8]), fst_size / kFstEntrySize) : 0;
        for (uint64_t i = 1; i < entries; ++i) {
            uint8_t* const e = &made->fst[static_cast<size_t>(i) * kFstEntrySize];
            if (e[0] != 0) continue;
            const uint64_t was = be32(e + 4);
            if (was < files_were && be32(e + 8) == 0) continue;  // (an empty file may be given no place)
            const uint64_t now = was - files_were + files_at - start;
            if (was < files_were || now > 0xFFFFFFFFu) return fail("a .tgc whose file table and header don't agree: it is damaged");
            put_be32(e + 4, static_cast<uint32_t>(now));
        }
        made->file = std::move(image);
        return made;
    }
    static void put_be32(uint8_t* p, uint32_t v) { p[0] = static_cast<uint8_t>(v >> 24), p[1] = static_cast<uint8_t>(v >> 16), p[2] = static_cast<uint8_t>(v >> 8), p[3] = static_cast<uint8_t>(v); }

    Result<void> read(uint64_t offset, std::span<uint8_t> out) const override {
        const std::span<uint8_t> whole = out;
        if (offset < extent()) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), extent() - offset));
            if (auto r = file->read_at(start + offset, out.first(n)); !r) return r;
            out = out.subspan(n);
        }
        zero(out);
        const auto over = [&](std::span<const uint8_t> table, uint64_t at) {
            const uint64_t from = std::max(offset, at), to = std::min(offset + whole.size(), at + table.size());
            if (from < to) std::memcpy(whole.data() + (from - offset), table.data() + (from - at), static_cast<size_t>(to - from));
        };
        over(boot, 0);
        over(fst, fst_at);
        return {};
    }
    uint64_t extent() const override { return file->size() - start; }
};

// An extracted folder: each disc offset mapped to the file that covers it.
struct FolderSource final : Source {
    struct Segment {
        uint64_t offset = 0, size = 0;
        const std::vector<uint8_t>* memory = nullptr;  // the header and tables, already loaded
        fs::path file;                                 // or a file, opened when first read
        std::string what;                              // for messages: "files/Course/Luigi.arc"
    };
    std::vector<Segment> segments;  // sorted by offset, none overlapping, none empty

    // Open files, the least recently read closed first once there are
    // kOpenFiles (a disc can hold more files than a process may have open).
    // A read in progress keeps its file through the shared_ptr.
    struct Slot {
        std::shared_ptr<const File> file;
        uint64_t used = 0;
    };
    mutable std::mutex mutex;
    mutable std::vector<Slot> slots;  // by segment
    mutable std::vector<size_t> open;
    mutable uint64_t tick = 0;

    Result<std::shared_ptr<const File>> acquire(size_t index) const {
        const std::lock_guard lock(mutex);
        Slot& slot = slots[index];
        if (!slot.file) {
            auto file = File::open(segments[index].file);
            if (!file) return fail(std::move(file.error()));
            if (file->size() != segments[index].size)
                return fail(show(segments[index].file) + ": is " + std::to_string(file->size()) + " bytes, not the " +
                            std::to_string(segments[index].size) + " the file system table gives it");
            if (open.size() >= kOpenFiles) {
                const auto oldest = std::ranges::min_element(open, {}, [&](size_t i) { return slots[i].used; });
                slots[*oldest].file.reset();
                open.erase(oldest);
            }
            slot.file = std::make_shared<const File>(std::move(*file));
            open.push_back(index);
        }
        slot.used = ++tick;
        return slot.file;
    }

    Result<void> read(uint64_t offset, std::span<uint8_t> out) const override {
        zero(out);
        const uint64_t end = offset + out.size();
        auto segment = std::ranges::upper_bound(segments, offset, {}, [](const Segment& s) { return s.offset + s.size; });
        for (; segment != segments.end() && segment->offset < end; ++segment) {
            const uint64_t from = std::max(offset, segment->offset), to = std::min(end, segment->offset + segment->size);
            const std::span<uint8_t> part = out.subspan(static_cast<size_t>(from - offset), static_cast<size_t>(to - from));
            const uint64_t within = from - segment->offset;
            if (segment->memory) {
                std::memcpy(part.data(), segment->memory->data() + within, part.size());
            } else {
                auto file = acquire(static_cast<size_t>(segment - segments.begin()));
                if (!file) return fail(std::move(file.error()));
                if (auto r = (*file)->read_at(within, part); !r) return r;
            }
        }
        return {};
    }
    uint64_t extent() const override { return segments.empty() ? 0 : segments.back().offset + segments.back().size; }
};

// ---------------------------------------------------------------- the header's parts

Result<Header> parse_header(std::span<const uint8_t> boot) {
    const uint8_t* b = boot.data();
    if (be32(b + 0x18) == kWiiMagic)
        return fail("a Wii disc (the magic " + hex(kWiiMagic) + " at 0x18): only GameCube discs are read here");
    if (std::memcmp(b + 0x200, "NKIT", 4) == 0 && std::memcmp(b + 0x204, kNkit1, 4) != 0)
        return fail("an NKit image of a format not known here: only NKit's first is read. Turn it back into an ISO with NKit, then choose that");
    Header h;
    h.magic = be32(b + 0x1C);
    if (h.magic != kMagic)
        return fail("not a GameCube disc: the magic at 0x1C is " + hex(h.magic) + ", not " + hex(kMagic));
    h.game_id.assign(reinterpret_cast<const char*>(b), 6);
    h.maker = h.game_id.substr(4);
    h.disc_number = b[6];
    h.revision = b[7];
    h.audio_streaming = b[8] != 0;
    h.stream_buffer_size = b[9];
    const char* title = reinterpret_cast<const char*>(b + 0x20);
    h.title.assign(title, std::find(title, title + 0x3E0, '\0'));
    h.dol_offset = be32(b + 0x420);
    h.fst_offset = be32(b + 0x424);
    h.fst_size = be32(b + 0x428);
    h.fst_max_size = be32(b + 0x42C);
    return h;
}

// apploader.img: a 0x20-byte header (the date, the entry point, the sizes of
// the code and of the trailer), then the code and the trailer.
Result<uint32_t> apploader_size(std::span<const uint8_t> header) {
    const uint64_t size = uint64_t{kApploaderHeaderSize} + be32(header.data() + 0x14) + be32(header.data() + 0x18);
    if (size > kMemorySize)
        return fail("the apploader's header gives it " + std::to_string(size) + " bytes: more than the console's memory");
    return static_cast<uint32_t>(size);
}

// A DOL's length isn't stored: it ends where its last section does.
Result<uint32_t> dol_size(std::span<const uint8_t> header) {
    uint64_t size = 0;
    for (unsigned slot = 0; slot < 18; ++slot) {
        const uint32_t length = be32(header.data() + 0x90 + 4 * slot);
        if (length) size = std::max(size, uint64_t{be32(header.data() + 4 * slot)} + length);
    }
    if (size <= kDolHeaderSize) return fail("the DOL has no sections beyond its header");
    if (size > uint64_t{kMemorySize} + kDolHeaderSize)
        return fail("the DOL's sections end at " + hex(size) + ": more than the console's memory");
    return static_cast<uint32_t>(size);
}

std::string describe(const Entry& file) {
    return "file " + file.path + " (at " + hex(file.offset) + ", " + std::to_string(file.size) + " bytes)";
}

}  // namespace

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

namespace {

// Index each folder once. Prefer its exact names, then accept a unique case-insensitive match.
class FolderNames {
public:
    Result<fs::path> child(const fs::path& parent, std::string_view name) {
        std::error_code ec;
        auto [position, inserted] = index_.try_emplace(parent);
        auto& entries = position->second;
        if (inserted) {
            for (fs::directory_iterator it(native_path(parent), ec), end; !ec && it != end; it.increment(ec)) {
                const auto filename = it->path().filename();
                const auto text = show(filename);
                entries.exact.emplace(text, filename);
                auto [entry, unique] = entries.folded.try_emplace(lower(text), filename);
                if (!unique) entry->second.clear();
            }
            if (ec && ec != std::errc::no_such_file_or_directory)
                return fail(show(parent) + ": cannot list this folder: " + ec.message());
        }
        if (const auto match = entries.exact.find(std::string(name)); match != entries.exact.end()) return parent / match->second;
        const auto match = entries.folded.find(lower(name));
        if (match == entries.folded.end()) return parent / name;
        if (match->second.empty()) return fail(show(parent / name) + ": more than one file or folder matches this name ignoring case");
        return parent / match->second;
    }

private:
    struct Directory {
        std::unordered_map<std::string, fs::path> exact;
        std::unordered_map<std::string, fs::path> folded;
    };
    std::unordered_map<fs::path, Directory> index_;
};

}  // namespace

Result<fs::path> extracted_boot_path(const fs::path& folder) {
    FolderNames names;
    auto sys = names.child(folder, "sys");
    if (!sys) return fail(std::move(sys.error()));
    return names.child(*sys, "boot.bin");
}

bool host_safe_name(std::string_view text) {
    if (text.empty() || text == "." || text == ".." || text.back() == ' ' || text.back() == '.') return false;
    if (std::ranges::any_of(text, [](char c) {
        return c < 0x20 || c > 0x7E || std::string_view("/\\:*?\"<>|").contains(c);
    })) return false;
    std::string stem = lower(text.substr(0, text.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "conin$" || stem == "conout$")
        return false;
    return !(stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
             stem.back() >= '0' && stem.back() <= '9');
}

std::string_view name(Format format) {
    switch (format) {
    case Format::iso: return "iso";
    case Format::ciso: return "ciso";
    case Format::folder: return "folder";
    case Format::gcz: return "gcz";
    case Format::wia: return "wia";
    case Format::rvz: return "rvz";
    case Format::tgc: return "tgc";
    }
    return "?";
}

// ---------------------------------------------------------------- the FST

Result<std::vector<Entry>> parse_fst(std::span<const uint8_t> fst) {
    if (fst.size() < kFstEntrySize)
        return fail("the file system table is " + std::to_string(fst.size()) + " bytes: shorter than its root entry");
    if (fst[0] != 1) return fail("the file system table's root entry is not a directory");
    const uint32_t count = be32(fst.data() + 8);
    if (count == 0 || uint64_t{count} * kFstEntrySize > fst.size())
        return fail("the file system table's root counts " + std::to_string(count) + " entries: its " +
                    std::to_string(fst.size()) + " bytes cannot hold them");
    const std::span<const uint8_t> names = fst.subspan(size_t{count} * kFstEntrySize);

    std::vector<Entry> entries(count);
    entries[0].directory = true;
    entries[0].end = count;
    std::vector<uint32_t> within{0};  // the directories entry i lies in, outermost first
    size_t paths = 0;                 // the bytes of all paths so far
    for (uint32_t i = 1; i < count; ++i) {
        // A directory's end is within its parent's, and the root's is the count: never empties.
        while (entries[within.back()].end == i) within.pop_back();
        const uint8_t* raw = fst.data() + size_t{i} * kFstEntrySize;
        const std::string which = "file system table entry " + std::to_string(i);
        if (raw[0] > 1) return fail(which + " is of type " + std::to_string(raw[0]) + ": neither file nor directory");
        const uint32_t name_at = be32(raw) & 0xFFFFFF;
        if (name_at >= names.size())
            return fail(which + ": its name is at " + hex(name_at) + ", outside the " + std::to_string(names.size()) +
                        " bytes of names");
        const char* text = reinterpret_cast<const char*>(names.data()) + name_at;
        const size_t available = names.size() - name_at;
        const void* terminator = std::memchr(text, 0, std::min(available, kMaxPathBytes + 1));
        if (!terminator && available > kMaxPathBytes)
            return fail(which + ": its name is longer than " + std::to_string(kMaxPathBytes) + " bytes");
        if (!terminator) return fail(which + ": its name is not terminated within the table");
        Entry& e = entries[i];
        e.name.assign(text, static_cast<const char*>(terminator));
        if (e.name.empty()) return fail(which + " has an empty name");
        e.parent = within.back();
        const Entry& parent = entries[e.parent];
        if (parent.path.size() + 1 + e.name.size() > kMaxPathBytes)
            return fail(which + ": its path from the root is longer than " + std::to_string(kMaxPathBytes) + " bytes");
        e.path = parent.path.empty() ? e.name : parent.path + "/" + e.name;
        paths += e.path.size();
        if (paths > kMaxPathsBytes)
            return fail("the file system table's paths come to more than " + std::to_string(kMaxPathsBytes) +
                        " bytes together: it is damaged");
        e.directory = raw[0] == 1;
        if (!e.directory) {
            e.offset = be32(raw + 4);
            e.size = be32(raw + 8);
            continue;
        }
        const uint32_t named_parent = be32(raw + 4);
        e.end = be32(raw + 8);
        if (named_parent != e.parent)
            return fail(which + " (directory " + e.path + ") names entry " + std::to_string(named_parent) +
                        " as its parent, but lies in entry " + std::to_string(e.parent));
        if (e.end <= i || e.end > parent.end)
            return fail(which + " (directory " + e.path + ") ends at entry " + std::to_string(e.end) +
                        ": it must end after itself and by entry " + std::to_string(parent.end) + ", where its parent does");
        if (within.size() >= kMaxDepth)
            return fail(which + " (directory " + e.path + ") is more than " + std::to_string(kMaxDepth) + " directories deep");
        within.push_back(i);
    }
    return entries;
}

// ---------------------------------------------------------------- Disc

struct Disc::Impl {
    fs::path path;
    Format format = Format::iso;
    Header header;
    uint64_t size = 0;
    std::vector<uint8_t> boot, bi2, apploader, fst;
    Range dol;
    std::vector<Entry> entries;
    uint32_t file_count = 0;
    uint64_t file_bytes = 0;
    std::unordered_map<std::string, uint32_t> by_path;  // lower case
    std::unique_ptr<Source> source;

    // After the FST's bytes and the source are in place.
    Result<void> index() {
        auto parsed = parse_fst(fst);
        if (!parsed) return fail(std::move(parsed.error()));
        entries = std::move(*parsed);
        size = std::max({kDiscSize, source->extent(), dol.end(), uint64_t{header.fst_offset} + fst.size(),
                         uint64_t{kApploaderOffset} + apploader.size()});
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const Entry& e = entries[i];
            by_path.try_emplace(lower(e.path), i);  // of two alike, the first: as a search from the top finds it
            if (e.directory) continue;
            ++file_count;
            file_bytes += e.size;
            size = std::max(size, uint64_t{e.offset} + e.size);
        }
        return {};
    }
};

struct Opener {
    static Result<Disc> image(const fs::path& path, const OpenOptions& options);
    static Result<Disc> folder(const fs::path& path);
};

Result<Disc> Opener::image(const fs::path& path, const OpenOptions& options) {
    const auto bad = [&](const std::string& message) { return fail(show(path) + ": " + message); };
    auto container = open_container(path, options);
    if (!container) return fail(std::move(container.error()));
    const ImageRef opened = container->file;
    const uint64_t length = opened->size();
    uint8_t magic[4] = {};
    if (length >= 4)
        if (auto r = opened->read_at(0, magic); !r) return fail(std::move(r.error()));
    const auto is = [&](const char* text) { return std::memcmp(magic, text, 4) == 0; };

    auto impl = std::make_unique<Disc::Impl>();
    impl->path = path;
    uint64_t limit = length;  // where the image's contents must end
    if (const auto compressed_format = compressed::detect(std::span(magic, length >= 4 ? 4 : 0))) {
        // GCZ, WIA, RVZ: read through compressed_disc.hpp, from any thread.
        const std::string kind(compressed::name(*compressed_format));
        last_read_error().clear();
        auto image = compressed::Image::open(
            [file = opened](uint64_t offset, std::span<uint8_t> out) {
                auto r = file->read_at(offset, out);
                if (!r) last_read_error() = std::move(r.error());
                return r.has_value();
            },
            length);
        if (!image) return bad((kind == "RVZ" ? "an " : "a ") + kind + " image that can't be read: " + image.error() + take_read_error());
        if (image->disc_type() == compressed::DiscType::wii)
            return bad((kind == "RVZ" ? "an " : "a ") + kind + " image of a Wii disc: only GameCube discs are read here");
        limit = image->disc_size();
        impl->format = *compressed_format == compressed::Format::gcz   ? Format::gcz
                       : *compressed_format == compressed::Format::wia ? Format::wia
                                                                       : Format::rvz;
        impl->source = std::make_unique<CompressedSource>(std::move(*image), show(path));
    } else if (is("CISO")) {
        if (length < kCisoHeaderSize)
            return bad("a CISO image of " + std::to_string(length) + " bytes: its block map is cut short (the header is " +
                       std::to_string(kCisoHeaderSize) + ")");
        std::vector<uint8_t> header(kCisoHeaderSize);
        if (auto r = opened->read_at(0, header); !r) return fail(std::move(r.error()));
        auto source = std::make_unique<CisoSource>(opened);
        // The one little-endian field in all of this.
        source->block_size = uint32_t{header[4]} | uint32_t{header[5]} << 8 | uint32_t{header[6]} << 16 | uint32_t{header[7]} << 24;
        if (source->block_size == 0 || source->block_size > (1u << 30))
            return bad("a CISO image with a block size of " + std::to_string(source->block_size) + " bytes");
        uint32_t present = 0;
        for (uint32_t block = 0; block < kCisoMapSize; ++block) {
            const uint8_t flag = header[8 + block];
            if (flag > 1)
                return bad("a CISO image whose block map holds " + std::to_string(flag) + " for block " +
                           std::to_string(block) + ": only 0 (absent) and 1 (present) mean anything");
            if (!flag) continue;
            source->stored.resize(block + 1, kAbsent);
            source->stored[block] = present++;
        }
        if (source->extent() > kMaxImageDisc)
            return bad("a CISO image of a disc of " + std::to_string(source->extent()) +
                       " bytes, more than any disc holds: its header is damaged");
        const uint64_t needed = kCisoHeaderSize + uint64_t{present} * source->block_size;
        if (length < needed)
            return bad("a CISO image cut short: its map lists " + std::to_string(present) + " blocks of " +
                       std::to_string(source->block_size) + " bytes (" + std::to_string(needed) +
                       " bytes with the header), the file has " + std::to_string(length));
        limit = uint64_t{kCisoMapSize} * source->block_size;
        impl->format = Format::ciso;
        impl->source = std::move(source);
    } else if (be32(magic) == kTgcMagic) {
        auto source = TgcSource::open(opened);
        if (!source) return bad(source.error());
        limit = (*source)->extent();
        impl->format = Format::tgc;
        impl->source = std::move(*source);
    } else {
        impl->format = Format::iso;
        impl->source = std::make_unique<PlainSource>(opened);
    }
    const Source& source = *impl->source;
    const auto outside = [&](const std::string& what, uint64_t offset, uint64_t size) {
        return bad(what + " (at " + hex(offset) + ", " + std::to_string(size) + " bytes) lies outside the image, which ends at " +
                   hex(limit) + (impl->format == Format::iso || impl->format == Format::tgc ? ": is it cut short?" : ""));
    };

    if (limit < kApploaderOffset + kApploaderHeaderSize) {
        // A compressed image's own size says nothing here: the disc it holds is what is too short.
        if (impl->format == Format::gcz || impl->format == Format::wia || impl->format == Format::rvz)
            return bad("the disc in this image is " + std::to_string(limit) + " bytes: too short for a disc's header");
        return bad(std::to_string(length) + " bytes: too short for a disc's header (not a disc image?)");
    }
    impl->boot.resize(kBootSize);
    if (auto r = source.read(0, impl->boot); !r) return fail(std::move(r.error()));
    auto header = parse_header(impl->boot);
    if (!header) return bad(header.error());
    impl->header = std::move(*header);
    const Header& h = impl->header;

    impl->bi2.resize(kBi2Size);
    if (auto r = source.read(kBi2Offset, impl->bi2); !r) return fail(std::move(r.error()));

    impl->apploader.resize(kApploaderHeaderSize);
    if (auto r = source.read(kApploaderOffset, impl->apploader); !r) return fail(std::move(r.error()));
    const auto apploader = apploader_size(impl->apploader);
    if (!apploader) return bad(apploader.error());
    if (kApploaderOffset + uint64_t{*apploader} > limit) return outside("the apploader", kApploaderOffset, *apploader);
    impl->apploader.resize(*apploader);
    if (auto r = source.read(kApploaderOffset, impl->apploader); !r) return fail(std::move(r.error()));
    impl->header.apploader_date.assign(impl->apploader.begin(), std::find(impl->apploader.begin(), impl->apploader.begin() + 0x10, uint8_t{0}));

    if (uint64_t{h.dol_offset} + kDolHeaderSize > limit) return outside("the DOL's header", h.dol_offset, kDolHeaderSize);
    uint8_t dol_header[kDolHeaderSize];
    if (auto r = source.read(h.dol_offset, dol_header); !r) return fail(std::move(r.error()));
    const auto dol = dol_size(dol_header);
    if (!dol) return bad(dol.error());
    impl->dol = {h.dol_offset, *dol};
    if (impl->dol.end() > limit) return outside("the DOL", h.dol_offset, *dol);

    if (uint64_t{h.fst_offset} + h.fst_size > limit) return outside("the file system table", h.fst_offset, h.fst_size);
    if (h.fst_size > kMemorySize)
        return bad("the file system table is " + std::to_string(h.fst_size) + " bytes: more than the console's memory");
    impl->fst.resize(h.fst_size);
    if (auto r = source.read(h.fst_offset, impl->fst); !r) return fail(std::move(r.error()));
    if (auto r = impl->index(); !r) return bad(r.error());
    for (const Entry& e : impl->entries)
        if (!e.directory && uint64_t{e.offset} + e.size > limit) return outside("file " + e.path, e.offset, e.size);
    return Disc(std::move(impl));
}

Result<Disc> Opener::folder(const fs::path& path) {
    const auto bad = [&](const std::string& message) { return fail(show(path) + ": " + message); };
    std::error_code ec;
    // Folder segments may first be opened long after this call.
    const fs::path absolute = fs::absolute(path, ec);
    if (ec) return bad("cannot resolve the folder's path: " + ec.message());
    FolderNames names;
    auto sys = names.child(absolute, "sys");
    if (!sys) return fail(std::move(sys.error()));
    if (!fs::is_directory(native_path(*sys), ec))
        return bad("not an extracted disc: it has no sys folder (expected sys/boot.bin, bi2.bin, apploader.img, "
                   "main.dol, fst.bin and files/)");
    // A whole small file; `size` if it must be exactly that long.
    const auto load = [&](const char* leaf, uint64_t size) -> Result<std::vector<uint8_t>> {
        const auto file = names.child(*sys, leaf);
        if (!file) return fail(std::move(file.error()));
        auto opened = File::open(*file);
        if (!opened) return fail(std::move(opened.error()));
        if (size ? opened->size() != size : opened->size() > kMemorySize)
            return fail(show(*file) + ": is " + std::to_string(opened->size()) + " bytes, not " +
                        (size ? std::to_string(size) : "at most " + std::to_string(kMemorySize)));
        std::vector<uint8_t> bytes(static_cast<size_t>(opened->size()));
        if (auto r = opened->read_at(0, bytes); !r) return fail(std::move(r.error()));
        return bytes;
    };

    auto impl = std::make_unique<Disc::Impl>();
    impl->path = path;
    impl->format = Format::folder;
    auto boot = load("boot.bin", kBootSize);
    if (!boot) return fail(std::move(boot.error()));
    impl->boot = std::move(*boot);
    auto header = parse_header(impl->boot);
    if (!header) return fail(show(path / "sys" / "boot.bin") + ": " + header.error());
    impl->header = std::move(*header);
    const Header& h = impl->header;

    auto bi2 = load("bi2.bin", kBi2Size);
    if (!bi2) return fail(std::move(bi2.error()));
    impl->bi2 = std::move(*bi2);

    auto apploader = load("apploader.img", 0);
    if (!apploader) return fail(std::move(apploader.error()));
    impl->apploader = std::move(*apploader);
    const std::string apploader_name = show(path / "sys" / "apploader.img");
    if (impl->apploader.size() < kApploaderHeaderSize)
        return fail(apploader_name + ": is " + std::to_string(impl->apploader.size()) + " bytes: shorter than its header");
    const auto apploader_bytes = apploader_size(std::span(impl->apploader).first(kApploaderHeaderSize));
    if (!apploader_bytes) return fail(apploader_name + ": " + apploader_bytes.error());
    if (*apploader_bytes != impl->apploader.size())
        return fail(apploader_name + ": is " + std::to_string(impl->apploader.size()) + " bytes, not the " +
                    std::to_string(*apploader_bytes) + " its header gives it");
    impl->header.apploader_date.assign(impl->apploader.begin(), std::find(impl->apploader.begin(), impl->apploader.begin() + 0x10, uint8_t{0}));

    auto fst = load("fst.bin", 0);
    if (!fst) return fail(std::move(fst.error()));
    impl->fst = std::move(*fst);
    const std::string fst_name = show(path / "sys" / "fst.bin");
    if (impl->fst.size() != h.fst_size)
        return fail(fst_name + ": is " + std::to_string(impl->fst.size()) + " bytes, not the " + std::to_string(h.fst_size) +
                    " boot.bin gives the file system table");

    auto dol_path = names.child(*sys, "main.dol");
    if (!dol_path) return fail(std::move(dol_path.error()));
    const fs::path& dol_file = *dol_path;
    {
        auto dol = File::open(dol_file);
        if (!dol) return fail(std::move(dol.error()));
        if (dol->size() < kDolHeaderSize)
            return fail(show(dol_file) + ": is " + std::to_string(dol->size()) + " bytes: shorter than a DOL's header");
        uint8_t dol_header[kDolHeaderSize];
        if (auto r = dol->read_at(0, dol_header); !r) return fail(std::move(r.error()));
        const auto size = dol_size(dol_header);
        if (!size) return fail(show(dol_file) + ": " + size.error());
        if (*size != dol->size())
            return fail(show(dol_file) + ": is " + std::to_string(dol->size()) + " bytes, but its sections end at " +
                        std::to_string(*size));
        impl->dol = {h.dol_offset, *size};
    }

    auto source = std::make_unique<FolderSource>();
    using Segment = FolderSource::Segment;
    source->segments.push_back(Segment{0, kBootSize, &impl->boot, {}, "sys/boot.bin"});
    source->segments.push_back(Segment{kBi2Offset, kBi2Size, &impl->bi2, {}, "sys/bi2.bin"});
    source->segments.push_back(Segment{kApploaderOffset, impl->apploader.size(), &impl->apploader, {}, "sys/apploader.img"});
    source->segments.push_back(Segment{h.dol_offset, impl->dol.size, nullptr, dol_file, "sys/main.dol"});
    source->segments.push_back(Segment{h.fst_offset, impl->fst.size(), &impl->fst, {}, "sys/fst.bin"});

    auto parsed = parse_fst(impl->fst);
    if (!parsed) return fail(fst_name + ": " + parsed.error());
    auto files = names.child(absolute, "files");
    if (!files) return fail(std::move(files.error()));
    // files/ (Dolphin's name), or root/ (an older extractor's).
    if (!fs::is_directory(native_path(*files), ec)) {
        const bool files_there = fs::exists(native_path(*files), ec);
        auto root = names.child(absolute, "root");
        if (!root) return fail(std::move(root.error()));
        if (fs::is_directory(native_path(*root), ec)) files = std::move(root);
        else if (files_there) return fail(show(*files) + ": is a file, not the folder of the disc's files");
        else if (parsed->size() > 1)
            return bad("not a whole extracted disc: it has no files folder (or root folder) beside sys, which the "
                       "file system table's " + std::to_string(parsed->size() - 1) + " entries are in");
    }
    std::vector<fs::path> folders{*files};  // by depth: the directory being walked
    std::vector<uint32_t> ends{static_cast<uint32_t>(parsed->size())};
    std::unordered_set<fs::path> used;
    for (uint32_t i = 1; i < parsed->size(); ++i) {
        const Entry& e = (*parsed)[i];
        while (ends.back() == i) ends.pop_back(), folders.pop_back();
        if (!host_safe_name(e.name))
            return fail(fst_name + ": entry " + std::to_string(i) + " is named \"" + e.name +
                        "\", which cannot be a file's name on every system: such a disc is read from its image only");
        auto resolved = names.child(folders.back(), e.name);
        if (!resolved) return fail(std::move(resolved.error()));
        fs::path file = std::move(*resolved);
        if (!used.insert(file).second)
            return fail(show(file) + ": two disc entries resolve to the same extracted path");
        if (e.directory) {
            if (fs::exists(native_path(file), ec) && !fs::is_directory(native_path(file), ec))
                return fail(show(file) + ": is a file, but the file system table lists it as a folder");
            folders.push_back(std::move(file));
            ends.push_back(e.end);
            continue;
        }
        const uint64_t size = fs::file_size(native_path(file), ec);
        if (ec) return fail(show(file) + ": missing or unreadable (" + ec.message() + "), though the file system table lists it");
        if (size != e.size)
            return fail(show(file) + ": is " + std::to_string(size) + " bytes, not the " + std::to_string(e.size) +
                        " the file system table gives it");
        if (e.size) source->segments.push_back(Segment{e.offset, e.size, nullptr, std::move(file), "files/" + e.path});
    }
    std::erase_if(source->segments, [](const Segment& s) { return s.size == 0; });
    std::ranges::stable_sort(source->segments, {}, &Segment::offset);
    for (size_t i = 1; i < source->segments.size(); ++i) {
        const Segment& a = source->segments[i - 1];
        const Segment& b = source->segments[i];
        if (b.offset < a.offset + a.size)
            return bad(a.what + " (at " + hex(a.offset) + ", " + std::to_string(a.size) + " bytes) and " + b.what + " (at " +
                       hex(b.offset) + ") overlap on the disc: a folder cannot say which one a read there means");
    }
    source->slots.resize(source->segments.size());
    impl->source = std::move(source);
    if (auto r = impl->index(); !r) return fail(fst_name + ": " + r.error());
    return Disc(std::move(impl));
}

Result<Disc> Disc::open(const fs::path& path, const OpenOptions& options) {
    std::error_code ec;
    const fs::file_status status = fs::status(native_path(path), ec);
    if (status.type() == fs::file_type::not_found) return fail(show(path) + ": no such file or folder");
    // There, perhaps, but not to be looked at (a folder without permission, a drive that doesn't
    // answer): the system's reason, not "no such file", which would send the player looking for it.
    if (!fs::exists(status)) return fail(show(path) + ": can't be looked at: " + (ec ? ec.message() : std::string("an unknown error")));
    if (fs::is_directory(status)) return Opener::folder(path);
    auto disc = Opener::image(path, options);
    if (!disc) return fail(or_missing_part(path, disc.error()));
    return disc;
}

Disc::Disc(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Disc::Disc(Disc&&) noexcept = default;
Disc& Disc::operator=(Disc&&) noexcept = default;
Disc::~Disc() = default;

Format Disc::format() const { return impl_->format; }
bool Disc::nkit() const { return std::memcmp(&impl_->boot[0x200], "NKIT", 4) == 0; }
const fs::path& Disc::path() const { return impl_->path; }
const Header& Disc::header() const { return impl_->header; }
uint64_t Disc::size() const { return impl_->size; }
std::span<const uint8_t> Disc::boot_bin() const { return impl_->boot; }
std::span<const uint8_t> Disc::bi2_bin() const { return impl_->bi2; }
std::span<const uint8_t> Disc::apploader() const { return impl_->apploader; }
std::span<const uint8_t> Disc::fst() const { return impl_->fst; }
Range Disc::apploader_range() const { return {kApploaderOffset, impl_->apploader.size()}; }
Range Disc::dol_range() const { return impl_->dol; }
Range Disc::fst_range() const { return {impl_->header.fst_offset, impl_->fst.size()}; }
const std::vector<Entry>& Disc::entries() const { return impl_->entries; }
uint32_t Disc::file_count() const { return impl_->file_count; }
uint64_t Disc::file_bytes() const { return impl_->file_bytes; }

Result<std::vector<uint8_t>> Disc::dol() const {
    std::vector<uint8_t> bytes(static_cast<size_t>(impl_->dol.size));
    if (auto r = read(impl_->dol.offset, bytes); !r) return fail(std::move(r.error()));
    return bytes;
}

const Entry* Disc::find(std::string_view path) const {
    while (path.starts_with('/')) path.remove_prefix(1);
    const auto found = impl_->by_path.find(lower(path));
    return found == impl_->by_path.end() ? nullptr : &impl_->entries[found->second];
}

Result<void> Disc::read(uint64_t offset, std::span<uint8_t> out) const {
    if (offset > impl_->size || out.size() > impl_->size - offset)
        return fail(show(impl_->path) + ": a read of " + std::to_string(out.size()) + " bytes at " + hex(offset) +
                    " runs past the end of the disc (" + hex(impl_->size) + ")");
    if (out.empty()) return {};
    return impl_->source->read(offset, out);
}

Result<void> Disc::read_file(const Entry& file, uint64_t offset, std::span<uint8_t> out) const {
    if (file.directory) return fail(show(impl_->path) + ": " + file.path + " is a directory, not a file");
    if (offset > file.size || out.size() > file.size - offset)
        return fail(show(impl_->path) + ": a read of " + std::to_string(out.size()) + " bytes at " + hex(offset) +
                    " runs past the end of " + describe(file));
    return read(file.offset + offset, out);
}

}  // namespace qilin::disc
