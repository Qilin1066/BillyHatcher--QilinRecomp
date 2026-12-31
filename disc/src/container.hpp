// What a disc image comes in: a file, a file cut in parts, or either in an archive. open_container()
// gives the image's bytes, whatever holds them, for disc.cpp to tell the format of; what no image can
// be read from is refused by name, with what to do about it. All of it is told by content; a name only
// finds a part's neighbours.
//
//   in place        a file; its parts (.001, .part1, .z01) one after another; a .zip's stored or
//                   deflated member; a .gz
//   unpacked once   .7z, .xz, .zst, .bz2, and a .zip packed by one of their methods, into the cache
//
// The cache is one folder, shared by the recompiler, qilin-disc and the games: $BILLY_DISC_CACHE, or
//   Windows   %LOCALAPPDATA%\qilin\discs
//   macOS, iOS ~/Library/Caches/qilin/discs
//   others    $XDG_CACHE_HOME/qilin/discs or ~/.cache/qilin/discs
// A file there gets its name only once it is whole, its checksum right and on the disk. It is found
// again by the archive's size and both its ends, wherever the archive is moved; and by its date, where the
// archive has no checksum a changed one would differ in. `qilin-disc unpacked` lists them, and deletes them.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "qilin/disc/disc.hpp"

namespace qilin::disc {

// The image's bytes. Any number of threads.
class ImageFile {
public:
    virtual ~ImageFile() = default;
    virtual uint64_t size() const = 0;
    virtual Result<void> read_at(uint64_t offset, std::span<uint8_t> out) const = 0;
};

struct Container {
    std::shared_ptr<const ImageFile> file;
    std::string kind;               // what it was in: ".zip", ".7z"; "" for a file as it is
    std::optional<uint32_t> crc;    // a .zip's or .gz's CRC-32 of it, not looked at yet
    bool unpacked = false;          // it came out of the cache, or goes through it
    bool checked = false;           // unpacking it checked its checksum
    size_t parts = 1;
};
// `kind`, where given, is told what it is in even if it can't be read.
Result<Container> open_container(const std::filesystem::path& path, const OpenOptions& options = {}, std::string* kind = nullptr);

// What to say of an image that ends too soon (`error`, which names the file first): that its next part isn't beside it, where
// the file is one of an image in parts (.001, .part1). Any other error, and any other file's, is given back as it is.
std::string or_missing_part(const std::filesystem::path& path, std::string error);
// Unpacks the image into `to` (a new file) rather than the cache. False: it needs no unpacking, or what
// is in it begins as no disc image (opening it says what that is); nothing was written.
Result<bool> unpack_container(const std::filesystem::path& path, const std::filesystem::path& to, const Progress& progress);

// What a file that isn't a disc image is, and what to do about it ("a RAR archive: ..."); "" if it isn't
// known. `first`: its first bytes, up to kSniff.
inline constexpr size_t kSniff = 1024;
std::string not_an_image(std::span<const uint8_t> first, const ImageFile& file);

std::filesystem::path unpacked_folder();
struct UnpackedImage {
    std::filesystem::path path;
    uint64_t size = 0;
};
// Those whose names are the cache's own (and what an interrupted unpacking left): the folder may be one
// the player named, with other files in it.
std::vector<UnpackedImage> unpacked_images();
// An image another program has open stays readable for it. One that is still being written is left
// (false, with the reason).
bool delete_unpacked(const UnpackedImage& image, std::error_code& why);

}  // namespace qilin::disc
