#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace qilin {

// Synchronous GX front end for the boot probe. The probe can consume setup
// commands and stops when a command needs a backend to execute it.
class BootGx {
public:
    struct EfbCopy {
        uint32_t x, y, width, height;
        uint32_t destination, stride;
        bool to_xfb, clear;
        uint32_t control, y_scale, pixel_format, blend, depth_mode, clear_ar, clear_gb, clear_z;
        uint32_t filter_low = 0, filter_high = 0;
    };

    struct Draw {
        uint16_t count, stride;
        uint8_t opcode;
    };

    struct Stop {
        uint64_t stream_offset = 0;
        uint8_t opcode = 0;
        uint8_t reg = 0;
        const char* reason = nullptr;
        std::optional<uint32_t> list_address;
        uint32_t list_offset = 0;
    };

    using CopyBackend = const char* (*)(void*, const EfbCopy&, std::span<uint8_t>);
    using DrawBackend = const char* (*)(void*, const BootGx&, const Draw&,
                                        std::span<const uint8_t>, std::span<const uint8_t>);

private:
    CopyBackend copy_backend_ = nullptr;
    void* copy_context_ = nullptr;
    DrawBackend draw_backend_ = nullptr;
    void* draw_context_ = nullptr;
    static constexpr uint32_t kAddressMask = 0x03FFFFE0u;
    static constexpr uint32_t kWrapped = 0x04000000u;
    static constexpr uint16_t kFifoLink = 1u << 4;
    static constexpr uint32_t kPiBase = 0xCC00300Cu;
    static constexpr uint32_t kPiEnd = 0xCC003010u;
    static constexpr uint32_t kPiWrite = 0xCC003014u;
    static constexpr uint32_t kPiReset = 0xCC003018u;
    static constexpr uint32_t kPeBase = 0xCC001000u;
    static constexpr uint32_t kCpBase = 0xCC000000u;
    static constexpr unsigned kBurst = 32;

    std::array<uint16_t, 32> cp_io_{};
    std::array<uint16_t, 8> pe_io_{};
    uint16_t pe_events_ = 0;
    uint32_t fifo_base_ = 0, fifo_end_ = 0, fifo_write_ = 0;
    std::array<uint8_t, kBurst> gather_{};
    unsigned gathered_ = 0;

    std::array<uint32_t, 256> cp_{}, bp_{};
    std::array<std::array<uint32_t, 8>, 2> tev_{};
    static constexpr unsigned kTlutBytes = 1024u * 1024u;
    std::vector<uint8_t> tlut_;
    std::array<uint32_t, 0x1058> xf_{};
    uint32_t bp_mask_ = 0xFFFFFFu;
    // The longest supported command is a direct XF write of 16 words.
    std::array<uint8_t, 5 + 16 * 4> command_{};
    unsigned command_size_ = 0;
    uint64_t decoded_ = 0;
    std::optional<uint32_t> list_address_;
    uint32_t list_decoded_ = 0;
    Stop stop_;
    std::optional<EfbCopy> copy_;
    std::optional<Draw> draw_;
    std::vector<uint8_t> vertex_bytes_;
    std::size_t draw_bytes_ = 0;

    static uint32_t be32(const uint8_t* p) {
        return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
    }

    bool fail(const char* reason, uint8_t reg = 0) {
        stop_ = {decoded_, command_[0], reg, reason, list_address_, list_decoded_};
        return false;
    }

    // The CP's vertex descriptor picks direct attributes or 8/16-bit
    // indices. The VAT supplies the component counts and encodings.
    unsigned vertex_stride(unsigned vat) const {
        const auto lo = cp_[0x50], hi = cp_[0x60];
        const auto a = cp_[0x70 + vat], b = cp_[0x80 + vat], c = cp_[0x90 + vat];
        constexpr unsigned color_bytes[8]{2, 3, 4, 2, 3, 4, 0, 0};
        const auto component = [](unsigned format) { return format < 2 ? 1u : format < 4 ? 2u : 4u; };
        const auto part = [](unsigned mode, unsigned direct) { return mode < 2 ? mode * direct : mode - 1; };
        auto stride = static_cast<unsigned>(std::popcount(lo & 0x1FFu));
        stride += part((lo >> 9) & 3u, (2u + (a & 1u)) * component((a >> 1) & 7u));
        const auto normals = (a >> 9) & 1u;
        const auto normal_mode = (lo >> 11) & 3u;
        const auto normal_indices = normals && (a >> 31) ? 3u : 1u;
        stride += normal_mode <= 1 ? normal_mode * (3u + 6u * normals) * component((a >> 10) & 7u)
                                   : normal_indices * (normal_mode - 1u);
        stride += part((lo >> 13) & 3u, color_bytes[(a >> 14) & 7u]);
        stride += part((lo >> 15) & 3u, color_bytes[(a >> 18) & 7u]);
        const unsigned tex_fields[8]{a >> 21, b, b >> 9, b >> 18, b >> 27, c >> 5, c >> 14, c >> 23};
        for (unsigned i = 0; i < 8; ++i) {
            const auto field = tex_fields[i];
            stride += part((hi >> (2 * i)) & 3u, (1u + (field & 1u)) * component((field >> 1) & 7u));
        }
        return stride;
    }

    void finish_command(std::size_t size) {
        if (list_address_) list_decoded_ += static_cast<uint32_t>(size);
        else decoded_ += size;
        command_size_ = 0;
    }

    bool call_list(std::span<uint8_t> mem1) {
        if (list_address_) return fail("GX display list calls another display list");
        const auto address = be32(command_.data() + 1) & kAddressMask;
        const auto size = be32(command_.data() + 5) & ~(kBurst - 1u);
        if (address > mem1.size() || size > mem1.size() - address)
            return fail("GX display list range is outside MEM1");

        command_size_ = 0;
        list_address_ = address;
        for (const auto byte : mem1.subspan(address, size))
            if (!consume_byte(byte, mem1)) return false;
        if (command_size_ || draw_bytes_) return fail("GX display list ends inside a command");
        list_address_.reset();
        list_decoded_ = 0;
        finish_command(9);
        return true;
    }

    bool finish_draw(std::span<const uint8_t> mem1) {
        if (const char* error = draw_backend_(draw_context_, *this, *draw_, vertex_bytes_, mem1)) return fail(error);
        finish_command(3 + draw_bytes_);
        draw_bytes_ = 0;
        return true;
    }

    bool consume_byte(uint8_t byte, std::span<uint8_t> mem1) {
        if (draw_bytes_) {
            vertex_bytes_.push_back(byte);
            return vertex_bytes_.size() < draw_bytes_ || finish_draw(mem1);
        }
        command_[command_size_++] = byte;
        if ((command_[0] & 0xC0u) == 0x80u) {
            if (command_size_ < 3) return true;
            const auto count = static_cast<uint16_t>((uint16_t{command_[1]} << 8) | command_[2]);
            const auto stride = static_cast<uint16_t>(vertex_stride(command_[0] & 7u));
            draw_ = Draw{count, stride, command_[0]};
            if (!count) {
                finish_command(3);
                return true;
            }
            if (!stride) return fail("GX draw has an empty vertex format");
            if (!draw_backend_) return fail("GX draw needs a graphics backend");
            draw_bytes_ = std::size_t{count} * stride;
            vertex_bytes_.clear();
            vertex_bytes_.reserve(draw_bytes_);
            return true;
        }
        unsigned size;
        switch (command_[0]) {
        case 0x00: case 0x48:
            size = 1;
            break;
        case 0x08:
            size = 6;
            if (command_size_ == size) cp_[command_[1]] = be32(command_.data() + 2);
            break;
        case 0x10: {
            if (command_size_ < 5) return true;
            const auto header = be32(command_.data() + 1);
            const auto count = ((header >> 16) & 15u) + 1u;
            const auto addr = header & 0xFFFFu;
            size = 5 + count * 4;
            if (command_size_ == size)
                for (unsigned i = 0; i < count && addr + i < xf_.size(); ++i)
                    xf_[addr + i] = be32(command_.data() + 5 + 4 * i);
            break;
        }
        case 0x20: case 0x28: case 0x30: case 0x38: {
            size = 5;
            if (command_size_ < size) return true;
            const unsigned array = 12u + (command_[0] - 0x20u) / 8u;
            const auto field = be32(command_.data() + 1);
            const auto count = ((field >> 12) & 15u) + 1u;
            const auto dest = field & 0xFFFu;
            constexpr uint32_t ram_mask = 0x03FFFFFFu;
            const auto base = cp_[0xA0 + array] & ram_mask;
            const auto source = (base + (field >> 16) * (cp_[0xB0 + array] & 255u)) & ram_mask;
            if (dest + count > 0x1000u || source > mem1.size() || count * 4u > mem1.size() - source)
                return fail("GX indexed XF transfer exceeds its source or destination");
            for (unsigned i = 0; i < count; ++i) xf_[dest + i] = be32(mem1.data() + source + 4u * i);
            break;
        }
        case 0x40:
            return command_size_ < 9 || call_list(mem1);
        case 0x61: {
            size = 5;
            if (command_size_ < size) return true;
            const auto reg = command_[1];
            const auto value = be32(command_.data() + 1) & 0xFFFFFFu;
            if (reg == 0xFE) bp_mask_ = value;
            else {
                const auto next = (bp_[reg] & ~bp_mask_) | (value & bp_mask_);
                if (reg == 0x52) {
                    constexpr uint32_t coordinate_mask = 0x3FFu;
                    const auto source = bp_[0x49];
                    const auto dimensions = bp_[0x4A];
                    copy_ = EfbCopy{source & coordinate_mask, (source >> 10) & coordinate_mask,
                                    (dimensions & coordinate_mask) + 1u, ((dimensions >> 10) & coordinate_mask) + 1u,
                                    (bp_[0x4B] & 0x1FFFFFu) << 5, (bp_[0x4D] & coordinate_mask) << 5,
                                    (next & (1u << 14)) != 0, (next & (1u << 11)) != 0,
                                    next, bp_[0x4E], bp_[0x43] & 7u, bp_[0x41], bp_[0x40],
                                    bp_[0x4F], bp_[0x50], bp_[0x51], bp_[0x53], bp_[0x54]};
                    if (!copy_backend_) return fail("EFB copy needs a graphics backend", reg);
                    if (const char* error = copy_backend_(copy_context_, *copy_, mem1)) return fail(error, reg);
                }
                if (reg == 0x65) {
                    const auto source = (bp_[0x64] & 0x1FFFFFu) << 5;
                    const auto destination = (next & 0x3FFu) << 9;
                    const auto bytes = ((next >> 10) & 0x7FFu) << 5;
                    if (bytes) {
                        if (source > mem1.size() || bytes > mem1.size() - source)
                            return fail("GX palette load is outside MEM1", reg);
                        if (tlut_.empty()) tlut_.resize(kTlutBytes);
                        std::ranges::copy(mem1.subspan(source, bytes), tlut_.begin() + destination);
                    }
                }
                // FIFO state is consumed in order. The backend makes GPU
                // results visible before any operation that reads them.
                if (reg == 0x45 && (next & 0xFFu) == 2u) pe_events_ |= 8u;
                if (reg == 0x47 || reg == 0x48) {
                    pe_io_[0x0E / 2] = static_cast<uint16_t>(next);
                    if (reg == 0x48) pe_events_ |= 4u;
                }
                if (reg >= 0xE0 && reg <= 0xE7)
                    tev_[next >> 23][reg - 0xE0] = next;
                bp_[reg] = next;
                bp_mask_ = 0xFFFFFFu;
            }
            break;
        }
        default:
            return fail("GX operation is outside the boot decoder");
        }
        if (command_size_ == size) finish_command(size);
        return true;
    }

    bool submit(std::span<uint8_t> mem1) {
        const auto address = fifo_write_ & kAddressMask;
        if (fifo_base_ > fifo_end_ || address < fifo_base_ || address > fifo_end_ ||
            fifo_end_ > mem1.size() || mem1.size() - fifo_end_ < kBurst) {
            stop_ = {decoded_, 0, 0, "GX FIFO range is outside MEM1", std::nullopt, 0};
            return false;
        }
        std::copy(gather_.begin(), gather_.end(), mem1.begin() + address);
        fifo_write_ = address == fifo_end_ ? fifo_base_ | kWrapped : (address + kBurst) | (fifo_write_ & kWrapped);
        gathered_ = 0;
        if (!(cp_io_[1] & kFifoLink)) return true;

        const auto next = fifo_write_ & kAddressMask;
        cp_io_[0x34 / 2] = cp_io_[0x38 / 2] = static_cast<uint16_t>(next);
        cp_io_[0x36 / 2] = cp_io_[0x3A / 2] = static_cast<uint16_t>(next >> 16);
        for (const auto byte : gather_)
            if (!consume_byte(byte, mem1)) return false;
        return true;
    }

    static bool cp_register(uint32_t offset) {
        return (offset & 1u) == 0 && (offset <= 6 || (offset >= 0x20 && offset <= 0x3E));
    }

public:
    const Stop* stop() const { return stop_.reason ? &stop_ : nullptr; }
    const std::optional<EfbCopy>& framebuffer_copy() const { return copy_; }
    const std::optional<Draw>& draw() const { return draw_; }
    uint32_t cp_state(uint8_t reg) const { return cp_[reg]; }
    uint32_t bp_state(uint8_t reg) const { return bp_[reg]; }
    uint32_t tev_component(unsigned reg, unsigned component, bool konst) const {
        constexpr std::array word{0u, 1u, 1u, 0u};
        constexpr std::array shift{0u, 12u, 0u, 12u};
        return (tev_[konst][reg * 2 + word[component]] >> shift[component]) & 0x7FFu;
    }
    uint32_t xf_state(unsigned reg) const { return xf_[reg]; }
    std::span<const uint8_t> palette(unsigned index, unsigned bytes) const {
        const auto start = (index & 0x3FFu) << 9;
        if (start > tlut_.size() || bytes > tlut_.size() - start) return {};
        return std::span{tlut_}.subspan(start, bytes);
    }
    uint16_t pe_interrupts() const { return static_cast<uint16_t>((pe_events_ >> 2) & pe_io_[0x0A / 2]); }
    bool is_pipe(uint32_t address) const { return (address & ~31u) == 0xCC008000u; }

    std::optional<uint32_t> read(uint32_t address, unsigned size) const {
        const auto cp = address - kCpBase;
        const auto pe = address - kPeBase;
        if (size == 2 && cp_register(cp)) return cp == 0 ? 0xCu : cp_io_[cp / 2];
        if (size == 2 && pe < pe_io_.size() * 2 && !(pe & 1u))
            return pe_io_[pe / 2] | (pe == 0x0A ? pe_events_ : 0u);
        if (size == 4) {
            switch (address) {
            case kPiBase: return fifo_base_;
            case kPiEnd: return fifo_end_;
            case kPiWrite: return fifo_write_;
            default: break;
            }
        }
        return std::nullopt;
    }

    void set_copy_backend(void* context, CopyBackend backend) {
        copy_context_ = context;
        copy_backend_ = backend;
    }

    void set_draw_backend(void* context, DrawBackend backend) {
        draw_context_ = context;
        draw_backend_ = backend;
    }

    void reset_gather() { gathered_ = 0; }

    bool write(uint32_t address, unsigned size, uint32_t value, std::span<uint8_t> mem1) {
        if (stop()) return false;
        const auto cp = address - kCpBase;
        const auto pe = address - kPeBase;
        if (size == 2 && cp != 0 && cp_register(cp)) {
            if (cp >= 0x20) value &= (cp & 2u) ? 0x03FFu : 0xFFE0u;
            cp_io_[cp / 2] = static_cast<uint16_t>(value);
            return true;
        }
        if (size == 2 && pe < pe_io_.size() * 2 && !(pe & 1u) && pe != 0x0E) {
            if (pe == 0x0A) pe_events_ &= static_cast<uint16_t>(~(value & 0xCu));
            pe_io_[pe / 2] = static_cast<uint16_t>(pe == 0x0A ? value & 3u : value);
            return true;
        }
        if (size == 4) {
            switch (address) {
            case kPiBase: fifo_base_ = value & kAddressMask; return true;
            case kPiEnd: fifo_end_ = value & kAddressMask; return true;
            case kPiWrite: fifo_write_ = value & (kAddressMask | kWrapped); return true;
            case kPiReset:
                if (value & 1u) {
                    command_size_ = 0;
                    draw_bytes_ = 0;
                }
                return true;
            default: break;
            }
        }
        if (!is_pipe(address) || (size != 1 && size != 2 && size != 4)) return false;
        for (unsigned i = size; i > 0; --i) {
            gather_[gathered_++] = static_cast<uint8_t>(value >> (8 * (i - 1)));
            if (gathered_ == kBurst && !submit(mem1)) return false;
        }
        return true;
    }
};

} // namespace qilin
