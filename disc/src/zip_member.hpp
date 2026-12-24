// One file inside a .zip, read in place at any offset: a disc image kept in the archive it was
// downloaded or backed up in needs no unpacking (and no second copy's space).
//
// A stored file is the archive's own bytes. A deflated one can only be decoded from its start, so
// the first read that reaches a part decodes up to it and notes the decoder's state every few
// megabytes (about 43 KB each); a later read starts from the nearest state before it. A pass over
// the whole file also checks the archive's CRC-32: a mismatch is reported by every read after it.
//
// The other methods (deflate64, bzip2, LZMA, Zstandard, xz) have no such short state: unpacker() goes
// through such a member once, from its start (container.hpp unpacks it into a file). A .gz is read
// as a .zip of one deflated file is. Encrypted archives and other methods are refused by name.
// Runtime code: no std::format, errors come back as a message. One ZipMember serves any number of
// threads (a deflated file's decoders are behind a mutex).
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "compressed_disc.hpp"  // Result, ReadFn
#include "unpack.hpp"

namespace qilin::compressed {

// Whether a file starting with these bytes is a .zip.
bool is_zip(std::span<const uint8_t> first_bytes);

// And a .gz.
bool is_gzip(std::span<const uint8_t> first_bytes);

class ZipMember {
public:
    // The archive's one disc image (pick_disc, unpack.hpp). `parts`: where each part of an archive in
    // several (.z01, .z02, ..., .zip, read as one file one after another) starts; empty for a whole one.
    static Result<ZipMember> open_disc(ReadFn read, uint64_t file_size, std::span<const uint64_t> parts = {});
    // The file in a .gz; `name` is what to call it.
    static Result<ZipMember> open_gzip(ReadFn read, uint64_t file_size, std::string name);

    ZipMember(ZipMember&&) noexcept;
    ZipMember& operator=(ZipMember&&) noexcept;
    ~ZipMember();

    const std::string& name() const;  // as the archive has it
    uint64_t size() const;            // unpacked
    uint32_t crc32() const;           // of the unpacked file, as the archive's directory gives it
    bool in_place() const;            // read() works: stored or deflated
    // All of `out` from `offset` of the unpacked file.
    Result<void> read(uint64_t offset, std::span<uint8_t> out) const;
    // The whole file from its start, its size and CRC-32 checked, whatever its method.
    Result<UnpackerRef> unpacker() const;

private:
    struct Impl;
    explicit ZipMember(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace qilin::compressed
