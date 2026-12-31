// What a disc image comes in (container.hpp). Runtime code: no std::format.
#include "container.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "file.hpp"
#include "qilin/disc/image_check.hpp"  // sha1
#include "unpack.hpp"
#include "zip_member.hpp"

namespace qilin::disc {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kFront = 48u << 20;    // of a packed image, kept in memory until more is asked for
constexpr uint64_t kSpare = 64u << 20;    // left free on the cache's drive
constexpr uint64_t kMaxImage = 16ull << 30;  // a size past this is damage
constexpr uint64_t kMostUnpacked = 4ull << 30;  // written to the disk: a GameCube disc is 1.4 GB
constexpr uint64_t kDiscSize = 1'459'978'240;
constexpr uint64_t kLookAgain = 64u << 20;    // between two looks at the room left
constexpr size_t kStep = 1u << 20;
constexpr int kDeepest = 4;               // an archive in an archive in ...
constexpr size_t kMaxParts = 999;

uint64_t be64(const uint8_t* p) { return uint64_t{be32(p)} << 32 | be32(p + 4); }
std::string megabytes(uint64_t n) { return std::to_string((n + (1u << 20) - 1) >> 20) + " MB"; }

using ImageRef = std::shared_ptr<const ImageFile>;

class HostImage final : public ImageFile {
public:
    explicit HostImage(File file) : file_(std::move(file)) {}
    uint64_t size() const override { return file_.size(); }
    Result<void> read_at(uint64_t offset, std::span<uint8_t> out) const override { return file_.read_at(offset, out); }

private:
    File file_;
};

// Files one after another.
class PartsImage final : public ImageFile {
public:
    explicit PartsImage(std::vector<File> files) : files_(std::move(files)) {
        for (const File& f : files_) starts_.push_back(size_), size_ += f.size();
    }
    std::span<const uint64_t> starts() const { return starts_; }
    uint64_t size() const override { return size_; }
    Result<void> read_at(uint64_t offset, std::span<uint8_t> out) const override {
        if (offset > size_ || out.size() > size_ - offset) return fail("a read past the end of the parts");
        for (size_t i = static_cast<size_t>(std::ranges::upper_bound(starts_, offset) - starts_.begin()) - 1; !out.empty(); ++i) {
            const uint64_t within = offset - starts_[i];
            const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size(), files_[i].size() - within));
            if (n)
                if (auto r = files_[i].read_at(within, out.first(n)); !r) return r;
            offset += n;
            out = out.subspan(n);
        }
        return {};
    }

private:
    std::vector<File> files_;
    std::vector<uint64_t> starts_;
    uint64_t size_ = 0;
};

class MemberImage final : public ImageFile {
public:
    MemberImage(compressed::ZipMember member, std::string archive) : member_(std::move(member)), archive_(std::move(archive)) {}
    uint64_t size() const override { return member_.size(); }
    Result<void> read_at(uint64_t offset, std::span<uint8_t> out) const override {
        if (auto r = member_.read(offset, out); !r) return fail(archive_ + ": " + r.error());
        return {};
    }

private:
    compressed::ZipMember member_;
    std::string archive_;
};

compressed::ReadFn reader(ImageRef image) {
    return [image = std::move(image)](uint64_t offset, std::span<uint8_t> out) { return image->read_at(offset, out).has_value(); };
}

// ---------------------------------------------------------------- the cache

// A new file, written from its start; removed again unless keep() was reached.
class NewFile {
public:
    explicit NewFile(fs::path path) : path_(std::move(path)) {
#if defined(_WIN32)
        if (_wfopen_s(&file_, native_path(path_).c_str(), L"wbx") != 0) file_ = nullptr;
#else
        file_ = std::fopen(path_.c_str(), "wbx");
#endif
        if (!file_) reason_ = std::error_code(errno, std::generic_category());
    }
    ~NewFile() {
        if (file_) std::fclose(file_);
        std::error_code ec;
        if (file_ || closed_) fs::remove(native_path(path_), ec);
    }
    NewFile(const NewFile&) = delete;
    NewFile& operator=(const NewFile&) = delete;
    bool write(std::span<const uint8_t> bytes) { return file_ && (std::fwrite(bytes.data(), 1, bytes.size(), file_) == bytes.size() || failed()); }
    // On the disk, then under its own name.
    bool keep(const fs::path& name) {
        if (!file_) return false;
        if (std::fflush(file_) != 0) return failed();
#if defined(_WIN32)
        if (_commit(_fileno(file_)) != 0) return failed();
#else
        if (::fsync(fileno(file_)) != 0) return failed();
#endif
        closed_ = true;
        if (std::fclose(std::exchange(file_, nullptr)) != 0) return failed();
        std::error_code ec;
        fs::rename(native_path(path_), native_path(name), ec);
        if (ec && !fs::is_regular_file(native_path(name))) {  // (there already: another program unpacked it meanwhile)
            reason_ = ec;
            return false;
        }
        closed_ = ec.operator bool();
        return true;
    }
    std::error_code reason() const { return reason_; }

private:
    bool failed() {
        reason_ = std::error_code(errno, std::generic_category());
        return false;
    }
    fs::path path_;
    std::FILE* file_ = nullptr;
    bool closed_ = false;
    std::error_code reason_;
};

std::string environment(const char* name) {
#if defined(_WIN32)
    const std::wstring wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    if (_wdupenv_s(&value, &size, wide.c_str()) != 0 || !value) return {};
    const std::string text = show(fs::path(value));
    std::free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}
fs::path utf8(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

long process_id() {
#if defined(_WIN32)
    return _getpid();
#else
    return static_cast<long>(::getpid());
#endif
}

constexpr std::string_view kWhole = ".image", kPartial = ".partial";

// An image that has to be unpacked. The front of it is kept in memory: that is all that telling
// which disc it is takes. A read further on, or complete(), unpacks all of it into a file.
class PackedImage final : public ImageFile {
public:
    using Make = std::function<Result<compressed::UnpackerRef>()>;
    // `to`: the file it goes into, or one that holds it already.
    PackedImage(Make make, std::optional<uint64_t> size, fs::path to, std::string archive)
        : make_(std::move(make)), size_(size), to_(std::move(to)), archive_(std::move(archive)) {}

    uint64_t size() const override { return size_.value_or(0); }  // (one whose size isn't known is completed before it is used)

    // Whether the file is there already.
    bool find() {
        auto there = File::open(to_);
        if (!there || there->size() == 0 || (size_ && there->size() != *size_)) return false;
        size_ = there->size();
        whole_.store(std::make_shared<const File>(std::move(*there)));
        return true;
    }

    Result<void> read_at(uint64_t offset, std::span<uint8_t> out) const override {
        if (const auto file = whole_.load()) return file->read_at(offset, out);
        const std::lock_guard lock(mutex_);
        if (!whole_.load()) {
            if (offset > size() || out.size() > size() - offset) return fail(archive_ + ": a read past the end of the image in it");
            const uint64_t end = offset + out.size();
            if (end <= std::min(kFront, size())) {
                if (auto r = front(end); !r) return r;
                std::copy_n(front_.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
                return {};
            }
            if (auto r = all({}); !r) return r;
        }
        return whole_.load()->read_at(offset, out);
    }

    // Its first bytes, `most` (no more than kFront) or all there are, whether its size is known or not.
    Result<std::vector<uint8_t>> peek(size_t most) const {
        const std::lock_guard lock(mutex_);
        std::vector<uint8_t> out(most);
        if (const auto file = whole_.load()) {
            out.resize(static_cast<size_t>(std::min<uint64_t>(most, file->size())));
            if (auto r = file->read_at(0, out); !r) return fail(r.error());
            return out;
        }
        if (auto r = begin(); !r) return fail(r.error());
        while (front_.size() < most) {
            const auto n = more_front(kFront);
            if (!n) return fail(n.error());
            if (!*n) break;
        }
        out.resize(std::min(most, front_.size()));
        std::copy_n(front_.begin(), out.size(), out.begin());
        return out;
    }

    Result<void> complete(const Progress& progress) const {
        const std::lock_guard lock(mutex_);
        return whole_.load() ? Result<void>{} : all(progress);
    }

private:
    std::unexpected<std::string> damaged(const std::string& why) const {
        failed_ = archive_ + ": it can't be unpacked: " + why;
        return fail(failed_);
    }
    Result<void> begin() const {
        if (!failed_.empty()) return fail(failed_);
        if (from_) return {};
        auto made = make_();
        if (!made) return damaged(made.error());
        from_ = std::move(*made);
        return {};
    }
    Result<size_t> more_front(uint64_t limit) const {
        const size_t at = front_.size();
        front_.resize(static_cast<size_t>(std::min<uint64_t>(at + kStep, limit)));
        const auto n = from_->next(std::span(front_).subspan(at));
        front_.resize(at + n.value_or(0));
        if (!n) return damaged(n.error());
        return *n;
    }
    Result<void> front(uint64_t end) const {
        if (auto r = begin(); !r) return r;
        while (front_.size() < end) {
            const auto n = more_front(std::min(kFront, size()));
            if (!n) return fail(n.error());
            if (!*n) return damaged("its packed data is cut short");
        }
        return {};
    }
    std::unexpected<std::string> no_room(uint64_t have) const {
        return fail(archive_ + ": it has to be unpacked first, which needs " + (size_ ? megabytes(*size_ + kSpare) : std::string("more room")) + " in " +
                    show(to_.parent_path()) + ", and there are " + std::to_string(have >> 20) + " MB free: free some space, or unpack it yourself and choose the image");
    }
    std::unexpected<std::string> too_large() const {
        return fail(archive_ + ": what is in it unpacks to more than " + megabytes(kMostUnpacked) + ", which no GameCube disc image is");
    }
    Result<void> all(const Progress& progress) const {
        if (auto r = begin(); !r) return r;
        if (size_.value_or(0) > kMostUnpacked) return too_large();
        const fs::path folder = to_.parent_path();
        std::error_code ec;
        fs::create_directories(native_path(folder), ec);
        // What an unpacking that was ended (a closed window, a power cut) left there.
        for (const UnpackedImage& old : unpacked_images())
            if (show(old.path).ends_with(kPartial)) delete_unpacked(old, ec);
        const auto room = [&] {
            std::error_code unknown;
            const fs::space_info space = fs::space(native_path(folder), unknown);
            return unknown ? std::numeric_limits<uint64_t>::max() : uint64_t{space.available};
        };
        if (const uint64_t have = room(); size_ && have < *size_ + kSpare) return no_room(have);
        static std::atomic<unsigned> count{0};
        fs::path partial = to_;
        partial += "." + std::to_string(process_id()) + "-" + std::to_string(++count) + std::string(kPartial);
        NewFile out(partial);
        uint64_t done = 0;
        const auto unwritten = [&]() -> std::unexpected<std::string> {
            if (out.reason() == std::errc::no_space_on_device) return no_room(room() + done);  // (what was written goes again)
            return fail(archive_ + ": it has to be unpacked first, and " + show(folder) + " can't be written (" + out.reason().message() + ")");
        };
        // (What fails from here on begins from the start again the next time.)
        compressed::UnpackerRef from = std::move(from_);
        const std::vector<uint8_t> front = std::exchange(front_, {});
        if (!out.write(front)) return unwritten();
        done = front.size();
        uint64_t looked = done;
        std::vector<uint8_t> buffer(kStep);
        for (;;) {
            const auto n = from->next(buffer);
            if (!n) return damaged(n.error());
            if (!*n) break;
            if (*n > size_.value_or(kMostUnpacked) - done) return size_ ? damaged("it unpacks to more than it should") : too_large();
            if (!out.write(std::span(buffer).first(*n))) return unwritten();
            done += *n;
            // (The drive isn't filled to its end: others write to it too, and not every archive says its size.)
            if (done - looked >= kLookAgain) {
                looked = done;
                if (const uint64_t have = room(); have < kSpare) return no_room(have + done);
            }
            if (progress) progress(done, size_.value_or(0));
        }
        if (done == 0 || (size_ && done != *size_)) return damaged("it unpacks to less than it should");
        if (!out.keep(to_)) return unwritten();
        auto file = File::open(to_);
        if (!file) return fail(file.error());
        if (file->size() != done) return fail(archive_ + ": it has to be unpacked first, and " + show(to_) + " is in the way: delete that");
        if (!size_) size_ = done;
        whole_.store(std::make_shared<const File>(std::move(*file)));
        return {};
    }

    // A shared_ptr read without the lock (std::atomic<std::shared_ptr> isn't in every library this is built with).
    class Whole {
    public:
        std::shared_ptr<const File> load() const {
            const std::lock_guard lock(mutex_);
            return file_;
        }
        void store(std::shared_ptr<const File> file) {
            const std::lock_guard lock(mutex_);
            file_ = std::move(file);
        }

    private:
        mutable std::mutex mutex_;
        std::shared_ptr<const File> file_;
    };

    Make make_;
    mutable std::optional<uint64_t> size_;  // (changed only while its size isn't known: before anyone else has it)
    fs::path to_;
    std::string archive_;
    mutable std::mutex mutex_;
    mutable compressed::UnpackerRef from_;
    mutable std::vector<uint8_t> front_;
    mutable std::string failed_;
    mutable Whole whole_;
};

// The cache's name for the image `name` in this archive. `dates`: of an archive with no checksum, whose
// damaged copy may unpack without a word and have the same ends: the files' own dates tell it apart.
Result<fs::path> unpacked_path(const ImageFile& archive, const std::string& name, std::span<const int64_t> dates) {
    constexpr uint64_t kEnds = 64 * 1024;
    std::vector<uint8_t> key;
    const uint64_t size = archive.size(), head = std::min(size, kEnds), tail = std::min(size - head, kEnds);
    key.resize(static_cast<size_t>(head + tail));
    if (auto r = archive.read_at(0, std::span(key).first(static_cast<size_t>(head))); !r) return fail(r.error());
    if (auto r = archive.read_at(size - tail, std::span(key).subspan(static_cast<size_t>(head))); !r) return fail(r.error());
    for (int i = 0; i < 8; ++i) key.push_back(static_cast<uint8_t>(size >> 8 * i));
    for (const int64_t date : dates)
        for (int i = 0; i < 8; ++i) key.push_back(static_cast<uint8_t>(static_cast<uint64_t>(date) >> 8 * i));
    key.insert(key.end(), name.begin(), name.end());
    const auto sum = sha1(key);
    std::string file;
    const size_t slash = name.find_last_of("/\\");
    for (const char c : slash == name.npos ? name : name.substr(slash + 1)) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '(' || c == ')' || c == ' ';
        if (file.size() < 60) file += plain ? c : '_';
    }
    file += '-';
    static constexpr char kDigits[] = "0123456789abcdef";
    for (size_t i = 0; i < 8; ++i) file += kDigits[sum[i] >> 4], file += kDigits[sum[i] & 15];
    return unpacked_folder() / (file + std::string(kWhole));
}

// ---------------------------------------------------------------- parts

bool digits(std::string_view text) { return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; }); }

// A part's name: what is before and after its number.
struct PartName {
    std::string before, after;
    size_t width = 0;  // the number's digits
    unsigned number = 0;
    std::string of(unsigned n) const {
        std::string text = std::to_string(n);
        if (text.size() < width) text.insert(0, width - text.size(), '0');
        return before + text + after;
    }
};
std::optional<PartName> part_name(const std::string& leaf) {
    const auto made = [&](size_t from, size_t to) {
        return PartName{leaf.substr(0, from), leaf.substr(to), to - from, static_cast<unsigned>(std::stoul(leaf.substr(from, to - from)))};
    };
    const std::string low = lower(leaf);
    const size_t dot = low.rfind('.');
    if (dot == low.npos || dot == 0) return std::nullopt;
    const std::string_view last = std::string_view(low).substr(dot + 1);
    if (digits(last) && (last.size() == 3 || last.size() == 2)) return made(dot + 1, low.size());                       // .iso.001
    if (last.starts_with("part") && digits(last.substr(4)) && last.size() <= 7) return made(dot + 5, low.size());         // .iso.part1
    const size_t before = low.rfind('.', dot - 1);
    if (before == low.npos || before == 0) return std::nullopt;
    const std::string_view middle = std::string_view(low).substr(before + 1, dot - before - 1);
    if (middle.starts_with("part") && digits(middle.substr(4)) && middle.size() <= 7) return made(before + 5, dot);        // .part1.iso
    return std::nullopt;
}

// Whether bytes begin as a disc image does, or as an archive read here.
bool begins_as_archive(std::span<const uint8_t> b) {
    return b.size() >= 0x20 && (compressed::is_zip(b) || compressed::is_7z(b) || compressed::is_xz(b) || compressed::is_gzip(b) ||
                                std::memcmp(b.data(), "BZh", 3) == 0 || std::memcmp(b.data(), "\x28\xB5\x2F\xFD", 4) == 0);
}
bool begins_as_image(std::span<const uint8_t> b) {
    return begins_as_archive(b) || (b.size() >= 0x20 && (be32(&b[0x1C]) == kMagic || compressed::detect(b) || std::memcmp(b.data(), "CISO", 4) == 0 ||
                                                        be32(b.data()) == kTgcMagic));
}
// Whether a file begins as a whole image or archive does: then it is no later part of another.
bool begins_as_one(const File& file) {
    uint8_t b[0x20] = {};
    if (file.size() < sizeof b || !file.read_at(0, b)) return false;
    return begins_as_image(b) || std::memcmp(b, "Rar!", 4) == 0;
}

bool is_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(native_path(path), ec);
}

// The files `path` is one part of, in their order: only itself if it is whole.
Result<std::vector<fs::path>> parts_of(const fs::path& path) {
    const std::string leaf = show(path.filename());
    const fs::path folder = path.parent_path();
    const auto beside = [&](const std::string& name) { return folder / utf8(name); };
    // A .zip in parts: .z01, .z02 and on, then the .zip.
    if (const std::string low = lower(leaf); low.size() > 4 && low[low.size() - 4] == '.' && low[low.size() - 3] == 'z') {
        const bool last = low.ends_with(".zip");
        if (last || digits(std::string_view(low).substr(low.size() - 2))) {
            const std::string stem = leaf.substr(0, leaf.size() - 3);
            for (const char z : {'z', 'Z'}) {  // (names differ by case on some systems)
                std::vector<fs::path> parts;
                for (unsigned n = 1; n <= kMaxParts; ++n) {
                    const fs::path part = beside(stem + z + (n < 10 ? "0" : "") + std::to_string(n));
                    if (!is_file(part)) break;
                    parts.push_back(part);
                }
                if (parts.empty()) continue;
                fs::path end = last ? path : beside(stem + "zip");
                if (!is_file(end)) end = beside(stem + "ZIP");
                if (!is_file(end)) return fail(show(path) + ": one part of a .zip in several: its last part, " + stem + "zip, isn't beside it");
                parts.push_back(end);
                return parts;
            }
            if (!last) return fail(show(path) + ": one part of a .zip in several: the first, " + stem + "z01, isn't beside it");
        }
    }
    const auto name = part_name(leaf);
    if (!name) return std::vector{path};
    const auto there = [&](unsigned n) { return is_file(beside(name->of(n))); };
    unsigned first = there(0) ? 0 : 1;
    std::vector<fs::path> parts;
    for (unsigned n = first; n <= kMaxParts && (n == name->number || there(n)); ++n) parts.push_back(n == name->number ? path : beside(name->of(n)));
    const size_t next = first + parts.size();
    if (name->number >= next || (parts.size() > 1 && there(static_cast<unsigned>(next) + 1))) {
        // A gap. (A name can end in a number for other reasons: only a file that begins as nothing known is a part.)
        const auto itself = File::open(path);
        if (parts.size() < 2 && (name->width == 2 || (itself && begins_as_one(*itself)))) return std::vector{path};
        return fail(show(path) + ": one part of an image in several, and " + name->of(static_cast<unsigned>(next)) + " isn't beside it: put all the parts in one folder");
    }
    if (parts.size() < 2) return std::vector{path};
    // Two discs of one game, or two copies, called part 1 and 2, are each whole.
    const auto second = File::open(parts[1]);
    if (second && begins_as_one(*second)) return std::vector{path};
    return parts;
}

// ---------------------------------------------------------------- what else a file is

bool has(std::span<const uint8_t> b, size_t at, std::string_view text) { return b.size() >= at + text.size() && std::memcmp(b.data() + at, text.data(), text.size()) == 0; }

const std::string kNoGdRom = "Its contents are encrypted for the arcade machine's security chip, and this project has no key and doesn't decrypt them: "
                             "it needs the game's disc as a GameCube disc image";

// A CHD's metadata says what kind of disc it is (the fields' places are libchdr's chd.h's).
bool chd_of_gdrom(std::span<const uint8_t> b, const ImageFile& file) {
    if (b.size() < 64) return false;
    const uint32_t version = be32(&b[12]);
    uint64_t at = version == 5 ? be64(&b[48]) : version == 3 || version == 4 ? be64(&b[36]) : 0;
    for (int i = 0; i < 16 && at; ++i) {
        uint8_t entry[16];  // the tag, flags and length, the next one's place
        if (at > file.size() || file.size() - at < sizeof entry || !file.read_at(at, entry)) break;
        if (has(entry, 0, "CHGD") || has(entry, 0, "CHGT")) return true;
        at = be64(entry + 8);
    }
    return false;
}

}  // namespace

std::string not_an_image(std::span<const uint8_t> b, const ImageFile& file) {
    if (has(b, 0, "Rar!")) return "a RAR archive, which isn't read here: unpack it first (7-Zip can), then choose the disc image that was in it";
    if (has(b, 0, "MComprHD"))
        return chd_of_gdrom(b, file) ? "a CHD image of a GD-ROM. " + kNoGdRom
                                     : "a CHD image, which isn't read here: turn it back into an ISO first (chdman extractraw, or extractdvd), then choose that";
    if (has(b, 0, "WBFS")) return "a WBFS image, which holds Wii discs: only GameCube discs are read here";
    if (has(b, 0, "WII\1DISC")) return "a WDF image, which isn't read here: turn it into an ISO first (wit copy --iso), then choose that";
    if (has(b, 0, "\x7F" "ELF")) return "a program alone (ELF), not a disc: choose the image of the whole disc";
    if (has(b, 257, "ustar")) return "a tar archive: unpack the disc image from it first";
    if (has(b, 0, std::string_view("CISO\x18\0\0\0", 8)))
        return "a CSO image as made for the PSP, not a GameCube's CISO: turn it back into an ISO first";
    if (has(b, 0, std::string_view("\0\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\0", 12)) || has(b, 0, "SEGA "))
        return "a track of a CD or GD-ROM, not a GameCube disc. If it is from an arcade machine: " + kNoGdRom;
    // A DOL has no mark of its own: its first section after its header, and where that and the start of the program load.
    if (b.size() >= 0x100 && be32(&b[0]) == 0x100 && be32(&b[0x1C]) != kMagic && (b[0x48] & 0xFE) == 0x80 && (b[0xE0] & 0xFE) == 0x80 && be32(&b[0x90]))
        return "a program alone (such as main.dol), not a disc: choose the image of the whole disc, or the folder that holds sys and files";
    // Text: a sheet that names a disc's tracks, or a web page saved in the download's place.
    const std::string_view text(reinterpret_cast<const char*>(b.data()), b.size());
    if (!b.empty() && std::ranges::none_of(b, [](uint8_t c) { return c < 9; })) {
        const std::string low = lower(text);
        if (low.contains("<html") || low.contains("<!doctype")) return "a web page, not a disc image: the download didn't work";
        if (low.contains("file \"") && low.contains("track ")) return "a CUE sheet, which only names a CD's tracks: GameCube discs have none. Choose the disc image itself";
        const size_t line = text.find('\n');
        std::string_view first = text.substr(0, line == text.npos ? 0 : line);
        while (first.ends_with('\r') || first.ends_with(' ')) first.remove_suffix(1);
        if (digits(first) && first.size() <= 2 && low.contains(" 2352 ")) return "a GDI sheet, which names the tracks of a GD-ROM. " + kNoGdRom;
    }
    return {};
}

fs::path unpacked_folder() {
    if (const std::string named = environment("BILLY_DISC_CACHE"); !named.empty()) return utf8(named);
#if defined(_WIN32)
    fs::path base = utf8(environment("LOCALAPPDATA"));
#elif defined(__APPLE__)
    fs::path base = environment("HOME");
    if (!base.empty()) base /= "Library/Caches";
#else
    fs::path base = environment("XDG_CACHE_HOME");
    if (base.empty() && !environment("HOME").empty()) base = fs::path(environment("HOME")) / ".cache";
#endif
    std::error_code ec;
    if (base.empty()) base = fs::temp_directory_path(ec);
    return base / "qilin" / "discs";
}

namespace {

// "name-0123456789abcdef.image", or that and ".<process>-<number>.partial": the process, 0 for a whole
// one, and nothing for a file that isn't the cache's.
std::optional<long> written_by(std::string_view name) {
    long process = 0;
    if (name.ends_with(kPartial)) {
        name.remove_suffix(kPartial.size());
        const size_t dot = name.rfind('.');
        if (dot == name.npos) return std::nullopt;
        const std::string_view who = name.substr(dot + 1);
        const size_t dash = who.find('-');
        if (dash == who.npos || dash > 10 || !digits(who.substr(0, dash)) || !digits(who.substr(dash + 1))) return std::nullopt;
        for (const char c : who.substr(0, dash)) process = process > 200'000'000 ? process : process * 10 + (c - '0');
        name = name.substr(0, dot);
    }
    constexpr size_t kSum = 16;
    if (!name.ends_with(kWhole)) return std::nullopt;
    name.remove_suffix(kWhole.size());
    if (name.size() <= kSum || name[name.size() - kSum - 1] != '-') return std::nullopt;
    if (!std::ranges::all_of(name.substr(name.size() - kSum), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return std::nullopt;
    return process;
}

}  // namespace

bool delete_unpacked(const UnpackedImage& image, std::error_code& why) {
    why.clear();
#if !defined(_WIN32)  // (Windows itself refuses to delete one that is being written)
    const long process = written_by(show(image.path.filename())).value_or(0);
    if (process > 0 && (::kill(static_cast<pid_t>(process), 0) == 0 || errno == EPERM)) {
        // The program is there: or another that got its number since, if nothing was written for long.
        const auto written = fs::last_write_time(image.path, why);
        if (!why && fs::file_time_type::clock::now() - written < std::chrono::minutes(10)) why = std::make_error_code(std::errc::device_or_resource_busy);
        if (why) return false;
    }
#endif
    return fs::remove(native_path(image.path), why) && !why;
}

std::vector<UnpackedImage> unpacked_images() {
    std::vector<UnpackedImage> found;
    std::error_code ec;
    const fs::path folder = unpacked_folder();
    for (fs::directory_iterator it(native_path(folder), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = show(it->path().filename());
        std::error_code entry;
        if (!written_by(name) || !it->is_regular_file(entry)) continue;
        found.push_back({folder / it->path().filename(), it->file_size(entry)});
    }
    std::ranges::sort(found, {}, &UnpackedImage::path);
    return found;
}

namespace {

// `to`: where to unpack it, if not into the cache.
Result<Container> open_in(const fs::path& path, const OpenOptions& options, const fs::path& to, std::string* told) {
    const auto parts = parts_of(path);
    if (!parts) return fail(parts.error());
    std::vector<File> files;
    for (const fs::path& part : *parts) {
        auto file = File::open(part);
        if (!file) return fail(file.error());
        files.push_back(std::move(*file));
    }
    Container c;
    c.parts = files.size();
    // All parts but the last are as long as the first. Nothing else tells an unfinished part, or one of
    // another set, in an image without checksums; the size of a whole disc does tell that they are right.
    if (files.size() > 2 || (files.size() == 2 && files[1].size() > files[0].size())) {
        uint8_t b[0x20] = {};
        uint64_t all = 0;
        for (const File& f : files) all += f.size();
        const bool archive = lower(show(parts->back().filename())).ends_with(".zip") || (files[0].size() >= sizeof b && files[0].read_at(0, b) && begins_as_archive(b));
        for (size_t i = 1; !archive && all != kDiscSize && i < files.size(); ++i)
            if (files[i].size() > files[0].size() || (i + 1 < files.size() && files[i].size() != files[0].size()))
                return fail(show(path) + ": an image in parts that don't belong together: " + show((*parts)[i].filename()) + " is " + std::to_string(files[i].size()) +
                            " bytes, and " + show((*parts)[0].filename()) + " " + std::to_string(files[0].size()) + " (is one unfinished, or of another copy?)");
    }
    std::vector<uint64_t> starts;  // of a .zip's parts
    if (files.size() == 1) {
        c.file = std::make_shared<const HostImage>(std::move(files.front()));
    } else {
        auto joined = std::make_shared<const PartsImage>(std::move(files));
        if (lower(show(parts->back().filename())).ends_with(".zip")) starts.assign(joined->starts().begin(), joined->starts().end());
        c.file = std::move(joined);
    }
    const std::string where = show(path);
    const auto bad = [&](const std::string& why) { return fail(where + ": " + why); };
    std::string name = show(path.filename());

    for (int depth = 0;; ++depth) {
        uint8_t first[kSniff];
        const std::span<uint8_t> b(first, static_cast<size_t>(std::min<uint64_t>(sizeof first, c.file->size())));
        if (auto r = c.file->read_at(0, b); !r) return fail(r.error());
        const bool zip = !starts.empty() || compressed::is_zip(b), gzip = compressed::is_gzip(b), seven = compressed::is_7z(b), xz = compressed::is_xz(b),
                   zstd = has(b, 0, "\x28\xB5\x2F\xFD"), bzip2 = has(b, 0, "BZh") && (has(b, 4, "1AY&SY") || has(b, 4, "\x17\x72\x45\x38\x50\x90"));
        if (has(b, 0, "PK\7\10") && starts.empty()) return bad("one part of a .zip in several: choose its last part (the .zip) with all the others (.z01, .z02, ...) beside it");
        if (!zip && !gzip && !seven && !xz && !zstd && !bzip2) {
            if (const std::string what = not_an_image(b, *c.file); !what.empty()) return bad(what);
            return c;
        }
        const std::string kind = zip ? ".zip" : gzip ? ".gz" : seven ? ".7z" : xz ? ".xz" : zstd ? ".zst" : ".bz2";
        if (c.kind.empty()) c.kind = kind;
        if (told) *told = c.kind;
        if (depth == kDeepest) return bad("archives inside archives: unpack the disc image first");
        const ImageRef archive = c.file;
        const compressed::ReadFn read = reader(archive);
        // The name without the archive's ending, for what holds no name.
        std::string inner = name;
        if (const size_t dot = inner.rfind('.'); dot != inner.npos && dot) inner.resize(dot);
        PackedImage::Make make;
        std::optional<uint64_t> size;
        c.crc.reset();
        if (zip || gzip) {
            auto member = zip ? compressed::ZipMember::open_disc(read, archive->size(), starts) : compressed::ZipMember::open_gzip(read, archive->size(), inner);
            starts.clear();
            if (!member) return bad(member.error());
            name = member->name();
            if (member->in_place()) {
                c.crc = member->crc32();
                c.file = std::make_shared<const MemberImage>(std::move(*member), where);
                continue;
            }
            size = member->size();
            c.checked = true;
            make = [member = std::make_shared<const compressed::ZipMember>(std::move(*member))] { return member->unpacker(); };
        } else if (seven) {
            const auto disc = compressed::open_7z(read, archive->size());
            if (!disc) return bad(disc.error());
            name = disc->name, size = disc->size;
            c.checked = disc->crc.has_value();
            make = [read, all = archive->size()]() -> Result<compressed::UnpackerRef> {
                auto again = compressed::open_7z(read, all);
                if (!again) return fail(again.error());
                return std::move(again->unpacker);
            };
        } else if (xz) {
            const auto whole = compressed::open_xz(read, 0, archive->size());
            if (!whole) return bad(whole.error());
            name = inner, size = whole->size;
            c.checked = whole->checked;
            make = [read, all = archive->size()]() -> Result<compressed::UnpackerRef> {
                auto again = compressed::open_xz(read, 0, all);
                if (!again) return fail(again.error());
                return std::move(again->unpacker);
            };
        } else {
            name = inner;
            c.checked = bzip2;
            const compressed::Packed in{read, 0, archive->size()};
            make = [in, zstd] { return zstd ? compressed::unpack_zstd(in) : compressed::unpack_bzip2(in); };
        }
        if (size && (*size == 0 || *size > kMaxImage)) return bad("the image in it would be " + std::to_string(*size) + " bytes: it is damaged");
        fs::path into = to;
        if (into.empty()) {
            // (A .zst says at its start whether it has a checksum.)
            std::vector<int64_t> dates;
            if (!c.checked && !(zstd && b.size() > 4 && (b[4] & 4)))
                for (const fs::path& part : *parts) {
                    std::error_code unknown;
                    const auto date = fs::last_write_time(native_path(part), unknown);
                    dates.push_back(unknown ? 0 : static_cast<int64_t>(date.time_since_epoch().count()));
                }
            auto cached = unpacked_path(*archive, name, dates);
            if (!cached) return fail(cached.error());
            into = std::move(*cached);
        }
        auto image = std::make_shared<PackedImage>(std::move(make), size, into, where);
        c.unpacked = true;
        if (to.empty() ? !image->find() && (options.whole || !size) : true) {
            // Only what begins as an image is worth the room and the time. What doesn't is told from its front.
            const auto front = image->peek(kSniff);
            if (!front) return fail(front.error());
            if (begins_as_image(*front)) {
                if (auto r = image->complete(options.progress); !r) return fail(r.error());
            } else if (!size) {
                if (const std::string what = not_an_image(*front, *image); !what.empty()) return bad("it holds " + what);
                return bad(front->size() >= 0x20 && be32(&(*front)[0x18]) == 0x5D1C9EA3u ? "it holds a Wii disc: only GameCube discs are read here"
                                                                                         : "what it holds isn't a GameCube disc image");
            } else if (!to.empty()) {
                c.unpacked = false;
                return c;
            }
        }
        c.file = std::move(image);
        if (!to.empty()) return c;
    }
}

}  // namespace

Result<Container> open_container(const fs::path& path, const OpenOptions& options, std::string* kind) {
    auto r = open_in(path, options, {}, kind);
    if (!r) return fail(or_missing_part(path, r.error()));
    return r;
}

std::string or_missing_part(const fs::path& path, std::string error) {
    if (!error.contains("cut short") && !error.contains("too short for a disc")) return error;
    const auto name = part_name(show(path.filename()));
    const auto parts = parts_of(path);
    if (!name || !parts) return error;
    const auto there = [&](unsigned n) { return is_file(path.parent_path() / utf8(name->of(n))); };
    const unsigned first = there(0) ? 0 : 1, next = first + static_cast<unsigned>(parts->size());
    // (One file alone, not the first: whole, or another thing whose name ends in a number.)
    if (name->number >= next || there(next)) return error;
    return show(path) + ": one part of an image in several, and " + name->of(next) + " isn't beside it: put all the parts in one folder (or, if there are no more, " +
           name->of(next - 1) + " is unfinished)";
}

Result<bool> unpack_container(const fs::path& path, const fs::path& to, const Progress& progress) {
    std::error_code ec;
    if (fs::exists(native_path(to), ec)) return fail(show(to) + ": is there already");
    const auto c = open_in(path, {progress, true}, fs::absolute(to, ec), nullptr);
    if (!c) return fail(c.error());
    return c->unpacked;
}

}  // namespace qilin::disc
