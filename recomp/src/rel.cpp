#include "rel.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace qilin {
namespace {
constexpr uint8_t addr32 = 1, addr16_lo = 4, addr16_ha = 6, rel24 = 10;
constexpr uint8_t nop = 201, change_section = 202, end_stream = 203;

bool fits(uint64_t offset, uint64_t bytes, uint64_t size) {
    return offset <= size && bytes <= size - offset;
}

bool in_mem1(uint32_t address, uint32_t size) {
    return address >= kMem1Base && fits(address - kMem1Base, size, kMem1Size);
}

void put_be(uint8_t* out, uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) out[i] = static_cast<uint8_t>(value >> (8 * (bytes - i - 1)));
}
} // namespace

std::expected<RelImage, std::string> RelImage::link(std::span<const uint8_t> bytes, uint32_t address, uint32_t bss) {
    constexpr uint32_t header_size = 0x4C;
    if (bytes.size() < header_size || bytes.size() > kMem1Size)
        return std::unexpected("REL header or file size is invalid");
    const auto word = [&](std::size_t offset) { return read_be32(bytes.data() + offset); };
    const auto id = word(0), version = word(0x1C), section_count = word(0x0C), bss_size = word(0x20);
    const auto section_table = word(0x10), imports = word(0x28), imports_size = word(0x2C);
    if (version != 3 || !id || !section_count || section_count > 256)
        return std::unexpected("unsupported REL version, module ID, or section count");
    if ((section_table & 3u) || (imports & 3u) || imports_size % 8 || section_table < header_size ||
        !fits(section_table, section_count * 8, bytes.size()) || !fits(imports, imports_size, bytes.size()))
        return std::unexpected("REL section or import table is outside the file");
    const auto alignment = word(0x40), bss_alignment = word(0x44);
    if (!std::has_single_bit(alignment) || address % alignment ||
        (bss_size && (!std::has_single_bit(bss_alignment) || bss % bss_alignment || !in_mem1(bss, bss_size))) ||
        !in_mem1(address, static_cast<uint32_t>(bytes.size())))
        return std::unexpected("REL placement is misaligned or outside MEM1");
    if (bss_size && bss < uint64_t{address} + bytes.size() && address < uint64_t{bss} + bss_size)
        return std::unexpected("REL BSS overlaps the loaded file");

    RelImage image;
    image.file.assign(bytes.begin(), bytes.end());
    image.sections.resize(section_count);
    bool found_bss = false;
    for (unsigned i = 0; i < section_count; ++i) {
        const auto descriptor = word(section_table + i * 8);
        const auto offset = descriptor & ~3u, size = word(section_table + i * 8 + 4);
        const bool text = descriptor & 1u;
        if (!size) continue;
        if ((descriptor & 2u) || (offset && (offset < header_size || !fits(offset, size, bytes.size()))) ||
            (text && (!offset || size % 4)))
            return std::unexpected("REL section has invalid file bounds or alignment");
        if (!offset) {
            image.bss_section = static_cast<uint8_t>(i);
            if (found_bss || (bytes[0x33] && i != bytes[0x33]) || size != bss_size)
                return std::unexpected("unsupported REL BSS layout");
            found_bss = true;
        }
        DolSection section{text, i, offset, offset ? address + offset : bss, size};
        for (const auto& previous : std::span{image.sections}.first(i))
            if (previous.size && section.address < previous.end() && previous.address < section.end())
                return std::unexpected("REL sections overlap");
        image.sections[i] = section;
    }
    if (bss_size && !found_bss) return std::unexpected("REL BSS section is missing");

    for (unsigned i = 0; i < image.entries.size(); ++i) {
        const auto index = bytes[0x30 + i];
        const auto offset = word(0x34 + i * 4);
        if (!index && !offset) continue;
        if (index >= section_count || !image.sections[index].text || offset % 4 || offset >= image.sections[index].size)
            return std::unexpected("REL entry point is outside an executable section");
        image.entries[i] = image.sections[index].address + offset;
    }

    std::set<uint32_t> seen_modules;
    for (uint32_t imp = imports; imp < imports + imports_size; imp += 8) {
        const auto module = word(imp);
        if ((module && module != id) || !seen_modules.insert(module).second)
            return std::unexpected("REL import module is missing or repeated");
        const auto start = word(imp + 4);
        if (start < header_size || start % 4)
            return std::unexpected("REL relocation stream starts at an invalid offset");
        const DolSection* patch_section = nullptr;
        uint64_t offset = 0;
        bool ended = false;
        for (std::size_t r = start; fits(r, 8, bytes.size()); r += 8) {
            const uint8_t type = bytes[r + 2], index = bytes[r + 3];
            if (type == end_stream) {
                ended = true;
                break;
            }
            if (type == change_section) {
                if (index >= section_count || !image.sections[index].offset)
                    return std::unexpected("REL relocation selects a section without file data");
                patch_section = &image.sections[index];
                offset = 0;
                continue;
            }
            if (!patch_section) return std::unexpected("REL relocation precedes its section");
            offset += (uint32_t{bytes[r]} << 8) | bytes[r + 1];
            if (type == nop || type == 0) continue;
            const unsigned width = type == addr16_lo || type == addr16_ha ? 2 : 4;
            if (!fits(offset, width, patch_section->size) || offset % width)
                return std::unexpected("REL relocation patch is outside or misaligned in its section");

            uint32_t target = word(r + 4);
            if (module) {
                if (index >= section_count || !image.sections[index].size || target > image.sections[index].size)
                    return std::unexpected("REL relocation target is outside its section");
                target += image.sections[index].address;
            }
            auto* out = image.file.data() + patch_section->offset + offset;
            switch (type) {
            case addr32: put_be(out, target, 4); break;
            case addr16_lo: put_be(out, target, 2); break;
            case addr16_ha:
                put_be(out, (target + 0x8000u) >> 16, 2);
                if (module && patch_section->text)
                    image.ha_relocations[(patch_section->address + static_cast<uint32_t>(offset)) & ~3u] =
                        image.sections[index].offset ? 0 : 1;
                break;
            case rel24: {
                const auto delta = int64_t{target} - (int64_t{patch_section->address} + static_cast<int64_t>(offset));
                const auto insn = read_be32(out);
                if (delta < -0x02000000 || delta > 0x01FFFFFC || delta % 4 || (insn & 0xFC000002u) != 0x48000000u)
                    return std::unexpected("REL24 relocation is out of range or does not target a relative branch");
                put_be(out, (insn & 0xFC000003u) | (static_cast<uint32_t>(delta) & 0x03FFFFFCu), 4);
                break;
            }
            default: return std::unexpected("unsupported REL relocation type " + std::to_string(type));
            }
        }
        if (!ended) return std::unexpected("REL relocation stream is missing its end marker");
    }
    return image;
}

} // namespace qilin
