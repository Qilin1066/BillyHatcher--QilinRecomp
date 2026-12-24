// What a disc image may be packed in besides a .zip's own deflate (zip_member.hpp): streams that can
// only be decoded from their start to their end, and the .7z and .xz files made of them.
//
//   LZMA, LZMA2   .7z, .xz, a .zip's methods 14 and 95
//   bzip2         .bz2, a .zip's method 12
//   Zstandard     .zst, a .zip's methods 93 and 20, some .7z
//   deflate64     a .zip's method 9 (and deflate, for the .7z that hold it)
//
// Nothing here can be read in place: container.hpp unpacks such an image once, into a file.
// Written from the formats' descriptions: the LZMA SDK's 7zFormat.txt (public domain), the .xz file
// format (public domain), RFC 1951 and APPNOTE.TXT. The decoders of LZMA, bzip2 and Zstandard are the
// libraries compressed_disc.cpp uses.
//
// Runtime code: no std::format, errors come back as a message.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "compressed_disc.hpp"  // Result, ReadFn

namespace qilin::compressed {

// A packed stream, unpacked from its start on.
class Unpacker {
public:
    virtual ~Unpacker() = default;
    // The next bytes, as many as fit or are at hand: 0 at the end.
    virtual Result<size_t> next(std::span<uint8_t> out) = 0;
};
using UnpackerRef = std::unique_ptr<Unpacker>;

// The packed bytes: `size` of them from `at` of what `read` reads.
struct Packed {
    ReadFn read;
    uint64_t at = 0, size = 0;
};

// `unpacked`: the size it unpacks to, where that is known. The LZMA decoders keep no larger a
// dictionary than that, and stop there.
Result<UnpackerRef> stored(Packed in);
Result<UnpackerRef> unpack_lzma(Packed in, std::span<const uint8_t> props, std::optional<uint64_t> unpacked);
Result<UnpackerRef> unpack_lzma2(Packed in, uint8_t dictionary, std::optional<uint64_t> unpacked);
Result<UnpackerRef> unpack_bzip2(Packed in);
Result<UnpackerRef> unpack_zstd(Packed in);
Result<UnpackerRef> unpack_deflate(Packed in, bool deflate64);
// A .zip member's LZMA: its properties come first.
Result<UnpackerRef> unpack_zip_lzma(Packed in, uint64_t unpacked);

// `size` bytes of `from` after its first `skip`; more or fewer, or another CRC-32, is an error.
UnpackerRef exactly(UnpackerRef from, uint64_t skip, uint64_t size, std::optional<uint32_t> crc);

// ---------------------------------------------------------------- archives

// Of an archive's files, the one that is a disc image: by its name's extension, or, with none of
// those, the one file most of the archive is. An error, as "a .7z with ...", for none and several.
struct ArchiveFile {
    std::string name;
    uint64_t size = 0;
};
Result<size_t> pick_disc(const std::string& archive, std::span<const ArchiveFile> files);
// A name for a message: control characters and bytes outside ASCII as '?'.
std::string plain_name(std::string_view text);

// The one disc image in a .7z.
struct SevenZipDisc {
    std::string name;
    uint64_t size = 0;
    std::optional<uint32_t> crc;
    UnpackerRef unpacker;
};
bool is_7z(std::span<const uint8_t> first_bytes);
Result<SevenZipDisc> open_7z(const ReadFn& read, uint64_t file_size);

// An .xz file: all its streams and blocks.
struct XzFile {
    uint64_t size = 0;     // unpacked, by its index
    bool checked = false;  // each block's CRC is looked at
    UnpackerRef unpacker;
};
bool is_xz(std::span<const uint8_t> first_bytes);
Result<XzFile> open_xz(const ReadFn& read, uint64_t at, uint64_t file_size);

}  // namespace qilin::compressed
