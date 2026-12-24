// A check of a whole disc image: `qilin-disc verify`. Every byte is read, and what the image's
// format can prove about itself is checked:
//
//   GCZ        an Adler-32 of every block, as stored
//   WIA, RVZ   the SHA-1s of the headers, and the file's own size; the disc's contents only as far
//              as they still decompress (neither format keeps a hash of a GameCube disc's contents),
//              but for a WIA whose chunks are "purged": each of those has a SHA-1
//   CISO, ISO  nothing but the sizes
//   .zip, .gz  the CRC-32 of the image inside
//   .7z, .xz   the image's checksum, looked at as it is unpacked
//   NKit       the CRC-32 its header gives the whole image file
//
// It holds no list of known discs, so it can't say that an undamaged image is a good copy of a disc.
//
// Like the rest of this library: no std::format, nothing throws, errors come back as text.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "qilin/disc/disc.hpp"

namespace qilin::disc {

struct ImageCheck {
    std::vector<std::string> problems;  // what is wrong; empty: no damage was found
    std::vector<std::string> checked;   // what was checked and is right
    std::vector<std::string> unproved;  // what this format can't show
};

// `progress` is told the bytes gone through and all there are to go through.
// An error if the image can't be opened as a disc at all.
Result<ImageCheck> check_image(const std::filesystem::path& path, const Progress& progress = {});

std::array<uint8_t, 20> sha1(std::span<const uint8_t> bytes);  // (FIPS 180-4)

}  // namespace qilin::disc
