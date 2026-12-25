// The other names a texture pack's files may have: those of the packs made for Dolphin, so that a ready
// pack loads as it is. Written from the names' published form alone:
//
//   tex1_<width>x<height>[_m]_<texture>[_<palette>]_<format>[_arb].png
//
// <texture> is the XXH64 (seed 0) of the first level's bytes as they lie in the console's memory, <palette>
// that of the palette's entries from the lowest the texture uses to the highest ("$": any palette), both in
// 16 hexadecimal digits; <format> is GX's number for the format; _m says that the texture has mip levels.
// Those levels' own files (_mip1 ...) aren't read: they are made from the first, as for any replacement.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "texture.hpp"

namespace billy::gx {

uint64_t xxh64(const uint8_t* data, size_t bytes);

// What such a name says, as an identity of its own (not one of pack_id's).
bool parse_foreign_pack_name(std::string_view file_name, PackId& id);
// A texture's, to look for: `first_level` its first level's bytes; `palette` its entries, 2 bytes each,
// `palette_bytes` of them there (null for a format without one).
PackId foreign_pack_id(unsigned format, uint32_t width, uint32_t height, const uint8_t* first_level, size_t bytes,
                       const uint8_t* palette, size_t palette_bytes);
// The same texture under any palette (the "$").
PackId foreign_any_palette(PackId id);

}  // namespace billy::gx
