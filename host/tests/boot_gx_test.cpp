#include "boot_gx.hpp"

#include <array>
#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* reason) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", reason);
    ++failures;
}
}

int main() {
    constexpr uint32_t pi = 0xCC003000u, cp = 0xCC000000u, pe = 0xCC001000u, pipe = 0xCC008000u;
    qilin::BootGx gx;
    std::array<uint8_t, 128> mem{};
    auto write = [&](uint32_t addr, unsigned count, uint32_t value) { return gx.write(addr, count, value, mem); };

    check(gx.read(cp, 2) == 0xCu && !gx.read(cp + 1, 2), "CP boots idle and rejects misaligned halfwords");
    check(write(cp + 0x20, 2, 0xFFFFu) && gx.read(cp + 0x20, 2) == 0xFFE0u &&
              write(cp + 0x22, 2, 0xFFFFu) && gx.read(cp + 0x22, 2) == 0x03FFu, "CP FIFO pointer fields mask alignment and width");
    check(write(pe + 0xA, 2, 0xFu) && gx.read(pe + 0xA, 2) == 3u, "PE control retains interrupt enables");
    check(write(pi + 0xC, 4, 32u) && write(pi + 0x10, 4, 64u) && write(pi + 0x14, 4, 32u),
          "PI FIFO points into synthetic MEM1");
    check(write(pipe, 4, 0xDEADBEEFu), "partial write-gather stores are accepted");
    gx.reset_gather();
    for (unsigned i = 0; i < 8; ++i) check(write(pipe, 4, 0x10123456u), "unlinked FIFO burst writes to MEM1");
    check(gx.read(pi + 0x14, 4) == 64u && mem[32] == 0x10u && mem[35] == 0x56u && gx.cp_state(0x50) == 0u,
          "unlinked bursts preserve big-endian data and bypass command decoding");

    check(write(cp + 2, 2, 0x11u), "link and enable the command processor");
    for (unsigned i = 0; i < 7; ++i) check(write(pipe, 4, 0u), "pad the first burst");
    check(write(pipe, 4, 0x00085012u) && gx.cp_state(0x50) == 0u &&
              gx.read(pi + 0x14, 4) == 0x04000020u && gx.read(cp + 0x38, 2) == 32u,
          "wrapping the FIFO preserves an incomplete CP command");
    constexpr std::array<uint8_t, 32> second{
        0x34, 0x56, 0x78,
        0x10, 0, 1, 0x10, 0, 0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44,
        0x61, 0x25, 0xA1, 0xB2, 0xC3,
        0x61, 0xFE, 0, 0xFF, 0,
        0x61, 0x25, 0xF0, 0xE1, 0xD2, 0,
    };
    for (const auto byte : second) check(write(pipe, 1, byte), "decode a setup burst without rendering");
    check(gx.cp_state(0x50) == 0x12345678u && gx.xf_state(0x1000) == 0xAABBCCDDu &&
              gx.xf_state(0x1001) == 0x11223344u && gx.bp_state(0x25) == 0xA1E1C3u,
          "CP, XF, and BP registers retain setup writes across bursts");
    constexpr std::array<uint8_t, 32> setup_copy{
        0x61, 0x49, 0, 0x08, 0x03, // x=3, y=2.
        0x61, 0x4A, 0, 0x7C, 0x3F, // 64 x 32.
        0x61, 0x4B, 0, 0, 0x10,
        0x61, 0x4D, 0, 0, 0x04,
    };
    for (const auto byte : setup_copy) check(write(pipe, 1, byte), "configure the framebuffer copy");
    check(write(pipe, 4, 0x61520048u), "begin an EFB copy command");
    for (unsigned i = 0; i < 6; ++i) check(write(pipe, 4, 0u), "buffer the rest of the burst");
    check(!write(pipe, 4, 0u) && gx.stop() && gx.stop()->opcode == 0x61 && gx.stop()->reg == 0x52 &&
              gx.stop()->stream_offset == 96u, "renderer-dependent commands stop with their FIFO location");

    const auto& copy = gx.framebuffer_copy();
    check(copy && copy->x == 3u && copy->y == 2u && copy->width == 64u && copy->height == 32u &&
              copy->destination == 512u && copy->stride == 128u && copy->to_xfb && copy->clear,
          "EFB copy captures the geometry, destination, flags, and byte stride");

    qilin::BootGx indexed_xf;
    check(indexed_xf.write(pi + 0x10, 4, 32u, mem) && indexed_xf.write(cp + 2, 2, 0x11u, mem),
          "configure indexed XF FIFO");
    const std::array<uint8_t, 8> matrix_words{0x11, 0x22, 0x33, 0x44, 0xBE, 0xEF, 0xCA, 0xFE};
    std::ranges::copy(matrix_words, mem.begin() + 80);
    for (unsigned op = 0; op < 4; ++op) {
        const std::array<uint8_t, 32> load{
            0x08, uint8_t(0xAC + op), 0, 0, 0, 64,
            0x08, uint8_t(0xBC + op), 0, 0, 0, 8,
            uint8_t(0x20 + op * 8), 0, 2, 0x10, uint8_t(0x20 + op * 2),
        };
        for (auto byte : load) check(indexed_xf.write(pipe, 1, byte, mem), "decode indexed XF load");
        check(indexed_xf.xf_state(0x20 + op * 2) == 0x11223344u &&
              indexed_xf.xf_state(0x21 + op * 2) == 0xBEEFCAFEu, "indexed XF loads words using the selected CP base and stride");
    }
    constexpr std::array<uint8_t, 32> invalid_xf{0x30, 0, 8, 0x00, 0x20};
    for (std::size_t i = 0; i + 1 < invalid_xf.size(); ++i)
        check(indexed_xf.write(pipe, 1, invalid_xf[i], mem), "buffer a truncated indexed XF load");
    check(!indexed_xf.write(pipe, 1, invalid_xf.back(), mem) && indexed_xf.stop() &&
          indexed_xf.stop()->opcode == 0x30 && indexed_xf.xf_state(0x20) == 0x11223344u,
          "indexed XF rejects an out-of-range source without changing the destination");

    qilin::BootGx palettes;
    check(palettes.write(pi + 0x10, 4, 32u, mem) && palettes.write(cp + 2, 2, 0x11u, mem),
          "configure GX palette FIFO");
    constexpr std::array<uint8_t, 32> load_palette{0x61, 0x64, 0, 0, 2, 0x61, 0x65, 0, 4, 1};
    mem[64] = 0x84;
    mem[65] = 0x17;
    for (auto byte : load_palette) check(palettes.write(pipe, 1, byte, mem), "load palette");
    mem[64] = mem[65] = 0;
    const auto uploaded = palettes.palette(1, 32);
    check(uploaded.size() == 32 && uploaded[0] == 0x84 && uploaded[1] == 0x17,
          "GX snapshots a palette before guest RAM changes");
    check(palettes.palette(1, 33).size() == 33 && palettes.palette(1, 33)[32] == 0 &&
              palettes.palette(1, 1024 * 1024).empty(),
          "GX palette reads honor the full zero-initialized TMEM range");

    qilin::BootGx with_backend;
    unsigned copy_count = 0;
    with_backend.set_copy_backend(&copy_count, [](void* context, const qilin::BootGx::EfbCopy& request,
                                                std::span<uint8_t> ram) -> const char* {
        ++*static_cast<unsigned*>(context);
        if (!request.to_xfb || request.destination != 512u || ram.size() != 128u)
            return "incorrect copy arguments";
        return nullptr;
    });
    check(with_backend.write(pi + 0x10, 4, 32u, mem) && with_backend.write(cp + 2, 2, 0x11u, mem),
          "configure the FIFO for the copy backend");
    for (const auto byte : setup_copy)
        check(with_backend.write(pipe, 1, byte, mem), "configure a rendered framebuffer copy");
    constexpr std::array<uint8_t, 32> rendered_copy{
        0x61, 0x52, 0, 0x48, 0,
        0x61, 0x25, 0xAB, 0xCD, 0xEF,
    };
    for (const auto byte : rendered_copy)
        check(with_backend.write(pipe, 1, byte, mem), "decode commands after a successful EFB copy");
    check(copy_count == 1 && with_backend.bp_state(0x52) == 0x4800u && with_backend.bp_state(0x25) == 0xABCDEFu,
          "successful copy commits the BP write and consumes the rest of the burst");

    qilin::BootGx with_draw;
    unsigned draw_count = 0;
    with_draw.set_draw_backend(&draw_count, [](void* context, const qilin::BootGx&, const qilin::BootGx::Draw& draw,
                                               std::span<const uint8_t> vertices, std::span<const uint8_t>) -> const char* {
        ++*static_cast<unsigned*>(context);
        if (draw.opcode != 0x90u || draw.stride != 8 || draw.count != 3 || vertices.size() != 24 ||
            vertices.front() != 0x80u || vertices.back() != 0x97u)
            return "incorrect draw payload";
        return nullptr;
    });
    check(with_draw.write(pi + 0x10, 4, 32u, mem) && with_draw.write(cp + 2, 2, 0x11u, mem),
          "link the FIFO for a synthetic draw");
    std::array<uint8_t, 64> draw_bursts{8, 0x50, 0, 0, 2, 0, 8, 0x70, 0, 0, 0, 8};
    draw_bursts[31] = 0x90;
    draw_bursts[33] = 3;
    for (unsigned i = 0; i < 24; ++i) draw_bursts[34 + i] = static_cast<uint8_t>(0x80u + i);
    draw_bursts[58] = 0x61;
    draw_bursts[59] = 0x25;
    draw_bursts[62] = 0x7F;
    for (const auto byte : draw_bursts)
        check(with_draw.write(pipe, 1, byte, mem), "consume a split draw header and its vertices");
    check(draw_count == 1 && with_draw.bp_state(0x25) == 0x7Fu,
          "a draw is submitted once and its opcode-like vertices never become commands");

    const auto submit_list = [&](qilin::BootGx& decoder, uint8_t size) {
        if (!decoder.write(pi + 0x10, 4, 32u, mem) || !decoder.write(cp + 2, 2, 0x11u, mem)) return false;
        const std::array<uint8_t, 32> burst{0x40, 0x80, 0, 0, 96, 0, 0, 0, size,
                                            0x61, 0x25, 0, 0, 7};
        for (const auto byte : burst)
            if (!decoder.write(pipe, 1, byte, mem)) return false;
        return true;
    };
    const auto list = std::span(mem).subspan(96);
    const std::array<uint8_t, 32> list_bp{0x61, 0xFE, 0, 0, 0xFF, 0x61, 0x24, 1, 2, 3};
    std::ranges::copy(list_bp, list.begin());
    qilin::BootGx list_ok;
    check(submit_list(list_ok, 32) && list_ok.bp_state(0x24) == 3u && list_ok.bp_state(0x25) == 7u,
          "GX calls a MEM1 list and resumes the FIFO with its state changes");

    list[31] = 0x08;
    qilin::BootGx list_short;
    check(!submit_list(list_short, 32) && list_short.stop() && list_short.stop()->stream_offset == 0 &&
              list_short.stop()->list_address == 96u && list_short.stop()->list_offset == 31u &&
              list_short.bp_state(0x25) == 0,
          "an incomplete list command reports both locations and cannot consume FIFO bytes");

    list[10] = 0x40;
    qilin::BootGx list_nested;
    check(!submit_list(list_nested, 32) && list_nested.stop() && list_nested.stop()->list_address == 96u &&
              list_nested.stop()->opcode == 0x40 && list_nested.stop()->list_offset == 10u,
          "nested GX list calls are rejected");
    qilin::BootGx list_oob;
    check(!submit_list(list_oob, 64) && list_oob.stop() && !list_oob.stop()->list_address,
          "the display-list byte count must fit in MEM1");

    qilin::BootGx invalid;
    check(invalid.write(pi + 0x10, 4, 128u, mem), "an invalid FIFO can be programmed");
    for (unsigned i = 0; i < 7; ++i) check(invalid.write(pipe, 4, 0u, mem), "buffer writes before validating the burst");
    check(!invalid.write(pipe, 4, 0u, mem) && invalid.stop(), "out-of-range FIFO bursts are rejected");
    return failures != 0;
}
