// The names of texture packs made for Dolphin (pack_names.hpp): the hash's published values, and a
// texture found under the name such a pack gives it.
#include "pack_names.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) std::fprintf(stderr, "FAILED: %s\n", what), ++failures;
}
uint64_t hash(std::string_view s) { return billy::gx::xxh64(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
std::string hex(uint64_t v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}
}  // namespace

int main() {
    using namespace billy::gx;
    check(hash("") == 0xEF46DB3751D8E999ull && hash("abc") == 0x44BC2CF5AD770999ull &&
              hash("Nobody inspects the spammish repetition") == 0xFBCEA83C8A378BF1ull,
          "XXH64's known values, under and over 32 bytes");

    std::vector<uint8_t> texels(32 * 32);  // 32x32, C8, using entries 5 to 9
    for (size_t i = 0; i < texels.size(); ++i) texels[i] = uint8_t(5 + i % 5);
    std::vector<uint8_t> palette(512);
    for (size_t i = 0; i < palette.size(); ++i) palette[i] = uint8_t(i * 7);
    const std::string texture = hex(xxh64(texels.data(), texels.size())), colours = hex(xxh64(palette.data() + 10, 10));
    const PackId there = foreign_pack_id(9, 32, 32, texels.data(), texels.size(), palette.data(), palette.size());
    PackId id;
    check(parse_foreign_pack_name("tex1_32x32_" + texture + "_" + colours + "_9.png", id) && id == there, "a palette texture: only the entries used count");
    check(parse_foreign_pack_name("TEX1_32x32_m_" + texture + "_" + colours + "_9_arb.PNG", id) && id == there, "with mip levels, in any case");
    check(parse_foreign_pack_name("tex1_32x32_" + texture + "_$_9.png", id) && id == foreign_any_palette(there) && !(id == there), "any palette");

    std::vector<uint8_t> nibbles(32, 0x23);  // 8x8, C4, entries 2 and 3
    const PackId four = foreign_pack_id(8, 8, 8, nibbles.data(), nibbles.size(), palette.data(), 32);
    check(parse_foreign_pack_name("tex1_8x8_" + hex(xxh64(nibbles.data(), 32)) + "_" + hex(xxh64(palette.data() + 4, 4)) + "_8.png", id) && id == four, "C4");

    const PackId plain = foreign_pack_id(14, 32, 32, texels.data(), 512, nullptr, 0);
    check(parse_foreign_pack_name("tex1_32x32_" + hex(xxh64(texels.data(), 512)) + "_14.png", id) && id == plain && plain == foreign_any_palette(plain),
          "a texture without a palette");
    for (const std::string& bad : {"tex1_32x32_" + texture + "_9.png", "tex1_32x32_" + texture + "_" + colours + "_14.png",
                                   "tex1_32x32_" + texture + "_14_mip1.png", "tex1_0x32_" + texture + "_14.png", "tex1_32x32_" + texture + "_15.png",
                                   "tex1_32x32_" + texture.substr(1) + "_14.png", "tex1_32x32_" + texture + "_14.dds", std::string("tex1_.png"),
                                   "tex1_32x32_" + texture + "_14_.png"})
        check(!parse_foreign_pack_name(bad, id) && id == plain, bad.c_str());
    if (!failures) std::printf("texture packs' other names: every check passed\n");
    return failures ? 1 : 0;
}
