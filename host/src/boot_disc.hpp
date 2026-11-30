#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace qilin {

class BootDisc {
public:
    using Reader = bool (*)(const void*, uint64_t, std::span<uint8_t>);

private:
    static constexpr uint32_t kBreak = 1u;
    static constexpr uint32_t kStatusEnables = 0x2Au;
    static constexpr uint32_t kStatusFlags = 0x54u;
    static constexpr uint32_t kTransferError = 1u << 2;
    static constexpr uint32_t kTransferComplete = 1u << 4;
    static constexpr uint32_t kCoverOpen = 1u;
    static constexpr uint32_t kCoverEnable = 2u;
    static constexpr uint32_t kStart = 1u;
    static constexpr uint32_t kDma = 2u;
    static constexpr uint32_t kWrite = 4u;
    static constexpr uint32_t kNoMedium = 0x023A00u;
    static constexpr uint32_t kReadError = 0x031100u;
    static constexpr std::array<uint8_t, 32> kInquiry{
        0x00, 0x00, 0x00, 0x02, // Revision and device code.
        0x20, 0x06, 0x05, 0x26, // Compatible drive release date.
        0x41, 0x00, 0x00, 0x00, // Version.
    };

    const void* disc_ = nullptr;
    Reader reader_ = nullptr;
    uint32_t status_ = 0;
    uint32_t cover_ = 0;
    std::array<uint32_t, 3> command_{};
    uint32_t dma_address_ = 0;
    uint32_t dma_length_ = 0;
    uint32_t control_ = 0;
    uint32_t immediate_ = 0;
    uint32_t error_ = 0;

    bool execute(uint32_t mode, std::span<uint8_t> mem1) {
        const auto opcode = command_[0] >> 24;
        if (opcode == 0xE0u && mode == 0) {
            immediate_ = error_;
            error_ = 0;
        } else if ((opcode == 0x12u || opcode == 0xA8u) && mode == kDma) {
            const auto subcommand = command_[0] & 0xFFu;
            const bool inquiry = opcode == 0x12u;
            if (!inquiry && subcommand != 0 && subcommand != 0x40u) return false;
            const auto offset = subcommand == 0x40u ? 0u : uint64_t{command_[1]} * 4u;
            const auto length = std::min(dma_length_, (inquiry || subcommand == 0x40u) ? 32u : command_[2]);
            if (dma_address_ > mem1.size() || length > mem1.size() - dma_address_) return false;
            const auto dest = mem1.subspan(dma_address_, length);
            if (inquiry) std::copy_n(kInquiry.begin(), length, dest.begin());
            else if (!reader_ || !reader_(disc_, offset, dest)) {
                error_ = reader_ ? kReadError : kNoMedium;
                status_ |= kTransferError;
                control_ = mode;
                return true;
            }
            dma_address_ = (dma_address_ + length) & 0x03FFFFE0u;
            dma_length_ -= length;
            error_ = 0;
        } else {
            return false;
        }
        status_ |= kTransferComplete;
        control_ = mode;
        return true;
    }

public:
    void set_reader(const void* disc, Reader read) {
        disc_ = disc;
        reader_ = read;
    }

    bool interrupt_pending() const {
        return (status_ & (status_ << 1) & kStatusFlags) != 0;
    }

    std::optional<uint32_t> read(uint32_t offset) const {
        switch (offset) {
        case 0x00: return status_;
        case 0x04: return cover_ | (reader_ ? 0u : kCoverOpen);
        case 0x08: case 0x0C: case 0x10: return command_[(offset - 8u) / 4u];
        case 0x14: return dma_address_;
        case 0x18: return dma_length_;
        case 0x1C: return control_;
        case 0x20: return immediate_;
        case 0x24: return 1u; // Retail boot with the boot ROM descrambler disabled.
        default: return std::nullopt;
        }
    }

    bool write(uint32_t offset, uint32_t value, std::span<uint8_t> mem1) {
        switch (offset) {
        case 0x00:
            if (value & kBreak) return false;
            status_ = (value & kStatusEnables) | (status_ & kStatusFlags & ~value);
            return true;
        case 0x04:
            cover_ = value & kCoverEnable;
            return true;
        case 0x08: case 0x0C: case 0x10: command_[(offset - 8u) / 4u] = value; return true;
        case 0x14: dma_address_ = value & 0x03FFFFE0u; return true;
        case 0x18: dma_length_ = value & ~31u; return true;
        case 0x1C:
            if (value & kStart) return execute(value & (kDma | kWrite), mem1);
            control_ = value & (kDma | kWrite);
            return true;
        case 0x20: immediate_ = value; return true;
        default: return false;
        }
    }
};

} // namespace qilin
