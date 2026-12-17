// Compressed GameCube and Wii disc images, read in place: GCZ, WIA and RVZ.
//
// One self-contained reader, the same file in every project that reads such
// images (a planned shared sync group): the Wii recompilers' `qilin extract`
// and the GameCube disc libraries' Sources. It reads the image through a
// callback, so each project keeps its own file class.
//
//   GCZ  a 32-byte little-endian header (magic 0xB10BC001, sub-type, the
//        compressed and uncompressed sizes, the block size and count), a
//        pointer per block (the top bit set: stored as it is), an Adler-32
//        per block, then the blocks, each a zlib stream. The disc's bytes as
//        an ISO holds them: a Wii disc's partitions stay encrypted, so only
//        read_disc() reads one.
//   WIA  wit's format (Dolphin's docs/WiaAndRvz.md describes it): the disc
//   RVZ  cut into chunks ("groups"), each compressed on its own (WIA: none,
//        purge, bzip2, LZMA, LZMA2; RVZ: none, bzip2, LZMA, LZMA2, zstd, and
//        RVZ's packing of the discs' pseudo-random padding). A Wii disc's
//        partitions are stored decrypted and without their hashes, so
//        read_partition() reads their data with no key at all; the encrypted
//        form is not reconstructed (read_disc() refuses those bytes).
//
// bzip2 is not read: such an image gets a message saying to convert it to RVZ.
// No key, no decryption, no SHA-1 checks (the images' own hashes are not
// verified: a damaged chunk shows up as a decompression error or wrong bytes).
//
// Runtime code (the GameCube games read their discs through it): no
// std::format, nothing throws on purpose (errors come back as a message;
// memory exhaustion is the one exception, as everywhere). One Image serves
// any number of threads: it keeps a few decompressed chunks in a cache behind
// a mutex, and the callback is called from several threads at once.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::compressed {

template <class T>
using Result = std::expected<T, std::string>;

// Fills all of `out` with the image file's bytes from `offset`: false if it
// can't (a read error, or past the end of the file). Called from several
// threads at once: it must keep no seek state of its own.
using ReadFn = std::function<bool(uint64_t offset, std::span<uint8_t> out)>;

enum class Format { gcz, wia, rvz };
enum class DiscType { unknown, gamecube, wii };

std::string_view name(Format format);  // "GCZ", "WIA", "RVZ"

// The format an image's first four bytes name, if they name one of these.
std::optional<Format> detect(std::span<const uint8_t> first_bytes);

inline constexpr size_t kHeaderSize = 0x80;  // the disc header kept in the image's own
inline constexpr uint32_t kWiiMagic = 0x5D1C9EA3u;  // at 0x18 of a Wii disc's header
inline constexpr uint32_t kGameCubeMagic = 0xC2339F3Du;  // at 0x1C of a GameCube disc's

// A Wii disc's partition, from the partition table at 0x40000.
struct Partition {
    uint64_t offset = 0;       // on the disc: its header (ticket, TMD, certificates, H3 table)
    uint32_t type = 0;         // 0 the game (DATA), 1 an update, 2 a channel
    uint64_t data_offset = 0;  // on the disc: where its encrypted data starts
    uint64_t data_size = 0;    // on the disc, hashes included (0x8000 bytes a block)
    bool readable = false;     // its data is stored decrypted (WIA, RVZ): read_partition() reads it
    // The decrypted data's size: 0x7C00 bytes of each 0x8000-byte block.
    uint64_t size() const { return data_size / 0x8000 * 0x7C00; }
};

class Image {
public:
    // The format comes from the file's first bytes. `file_size` is the
    // image file's length (what `read` can reach).
    static Result<Image> open(ReadFn read, uint64_t file_size);

    Image(Image&&) noexcept;
    Image& operator=(Image&&) noexcept;
    ~Image();

    Format format() const;
    DiscType disc_type() const;  // from the header's magic words
    std::span<const uint8_t> header() const;  // the disc's first kHeaderSize bytes
    uint64_t disc_size() const;  // the size of the ISO the image stands for

    // The disc's bytes from `offset`, as a plain ISO holds them; bytes the
    // image doesn't cover (beyond the last chunk, between a WIA's areas) read
    // as zero. An error past disc_size(), when the image can't be read or is
    // damaged, and on a WIA or RVZ Wii disc for the partitions' encrypted
    // data, which those formats don't keep (read_partition() reads it).
    Result<void> read_disc(uint64_t offset, std::span<uint8_t> out) const;

    // A Wii disc's partitions in the partition table's order (none on a
    // GameCube disc), and the first one of type 0, the game's.
    const std::vector<Partition>& partitions() const;
    std::optional<size_t> data_partition() const;

    // A partition's decrypted data from `offset` (0 is its boot.bin): an
    // error past the partition's size() or for one that isn't readable.
    Result<void> read_partition(size_t index, uint64_t offset, std::span<uint8_t> out) const;

private:
    struct Impl;
    explicit Image(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace qilin::compressed
