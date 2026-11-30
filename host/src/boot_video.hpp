#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace qilin {

// Video timing and framebuffer register state for the boot probe. Scanout
// and progression of the beam require the video runtime.
class BootVideo {
    static constexpr uint32_t kControl = 0x02u;
    static constexpr uint32_t kBeamVertical = 0x2Cu;
    static constexpr uint32_t kBeamHorizontal = 0x2Eu;
    static constexpr uint32_t kFirstInterrupt = 0x30u;
    static constexpr uint32_t kLastInterrupt = 0x3Cu;
    static constexpr uint32_t kClock = 0x6Cu;
    static constexpr uint32_t kDtvStatus = 0x6Eu;
    static constexpr uint32_t kFramebufferWidth = 0x70u;
    static constexpr uint16_t kReset = 2u;
    static constexpr uint16_t kInterruptEnabledAndPending = 0x9000u;

    std::array<uint16_t, kFramebufferWidth / 2 + 1> registers_ = [] {
        std::array<uint16_t, kFramebufferWidth / 2 + 1> regs{};
        const auto word = [&](uint32_t offset, uint32_t value) {
            regs[offset / 2] = static_cast<uint16_t>(value >> 16);
            regs[offset / 2 + 1] = static_cast<uint16_t>(value);
        };
        // Retail NTSC timing and an enabled display with no active lines.
        regs[0] = 6;
        regs[kControl / 2] = 1;
        word(0x04, (71u << 24) | (105u << 16) | 429u);
        word(0x08, (373u << 17) | (162u << 7) | 64u);
        word(0x0C, (5u << 16) | 502u);
        word(0x10, (4u << 16) | 503u);
        word(0x14, (520u << 21) | (12u << 16) | (520u << 5) | 12u);
        word(0x18, (519u << 21) | (13u << 16) | (519u << 5) | 13u);
        word(0x30, (0x1107u << 16) | 430u);
        word(0x34, (0x1001u << 16) | 1u);
        regs[0x48 / 2] = 0x2828u;
        regs[kClock / 2] = 1;
        return regs;
    }();

    static bool available(uint32_t offset) {
        return offset <= kFramebufferWidth && (offset & 1u) == 0 &&
               offset != kBeamVertical && offset != kBeamHorizontal;
    }

public:
    std::optional<uint32_t> read(uint32_t offset, unsigned size) const {
        if (size == 2 && available(offset)) return registers_[offset / 2];
        if (size == 4 && (offset & 3u) == 0 && available(offset) && available(offset + 2))
            return (uint32_t{registers_[offset / 2]} << 16) | registers_[offset / 2 + 1];
        return std::nullopt;
    }

    bool interrupt_pending() const {
        for (auto offset = kFirstInterrupt; offset <= kLastInterrupt; offset += 4)
            if ((registers_[offset / 2] & kInterruptEnabledAndPending) == kInterruptEnabledAndPending) return true;
        return false;
    }

    bool write(uint32_t offset, unsigned size, uint32_t value) {
        if (size != 2 || !available(offset) || offset == kDtvStatus) return false;
        auto word = static_cast<uint16_t>(value);
        if (offset == kControl) {
            word &= 0x03FFu & ~kReset;
            if (value & kReset) {
                for (auto irq = kFirstInterrupt; irq <= kLastInterrupt; irq += 4) {
                    registers_[irq / 2] = 0;
                    registers_[irq / 2 + 1] = 0;
                }
            }
        } else if (offset == kClock) {
            word &= 1u;
        } else if (offset >= 0x1Cu && offset <= 0x28u && (offset & 3u) == 0 && (word & 0xE000u)) {
            word &= ~0x1000u; // Clear framebuffer page-offset mode.
        }
        registers_[offset / 2] = word;
        return true;
    }
};

} // namespace qilin
