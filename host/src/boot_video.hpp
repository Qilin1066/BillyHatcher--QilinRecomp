#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace qilin {

// Headless video beam, framebuffer registers and display interrupt comparators.
class BootVideo {
    static constexpr uint32_t kControl = 0x02u;
    static constexpr uint32_t kFramebufferTop = 0x1Cu;
    static constexpr uint32_t kBeamVertical = 0x2Cu;
    static constexpr uint32_t kBeamHorizontal = 0x2Eu;
    static constexpr uint32_t kFirstInterrupt = 0x30u;
    static constexpr uint32_t kLastInterrupt = 0x3Cu;
    static constexpr uint32_t kClock = 0x6Cu;
    static constexpr uint32_t kDtvStatus = 0x6Eu;
    static constexpr uint32_t kFramebufferWidth = 0x70u;
    static constexpr uint16_t kEnabled = 1u, kReset = 2u;
    static constexpr uint16_t kInterruptPending = 0x8000u;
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

    std::optional<uint64_t> last_tick_;
    uint32_t phase_ = 0; // Half time-base ticks, to represent the 54 MHz mode exactly.

    uint32_t samples_per_half_line() const { return registers_[0x06 / 2] & 0x3FFu; }
    uint32_t ticks_per_sample() const { return registers_[kClock / 2] & 1u ? 3u : 6u; }

    uint32_t half_lines_per_frame() const {
        const auto vertical = registers_[0];
        const auto common = 3u * (vertical & 0xFu) + 2u * ((vertical >> 4) & 0x3FFu);
        return 2u * common + (registers_[0x0C / 2] & 0x3FFu) + (registers_[0x0E / 2] & 0x3FFu) +
               (registers_[0x10 / 2] & 0x3FFu) + (registers_[0x12 / 2] & 0x3FFu);
    }

    static bool available(uint32_t offset) {
        return offset <= kFramebufferWidth && (offset & 1u) == 0;
    }

    uint16_t read_halfword(uint32_t offset) const {
        if (offset != kBeamVertical && offset != kBeamHorizontal) return registers_[offset / 2];
        const auto samples_per_line = samples_per_half_line() * 2u;
        if (!samples_per_line) return 1u;
        const auto sample = phase_ / ticks_per_sample();
        return static_cast<uint16_t>(1u + (offset == kBeamVertical ? sample / samples_per_line : sample % samples_per_line));
    }

public:
    uint32_t line_ticks() const { return samples_per_half_line() * ticks_per_sample(); }

    std::optional<uint32_t> scanout_address() const {
        if (!(registers_[kControl / 2] & kEnabled) || !(registers_[0] & 0x3FF0u)) return std::nullopt;
        const auto high = registers_[kFramebufferTop / 2];
        const auto address = (uint32_t{high & 0xFFu} << 16) | registers_[kFramebufferTop / 2 + 1];
        return address << ((high & 0x1000u) ? 5u : 0u);
    }

    void advance(uint64_t now) {
        const auto before = last_tick_.value_or(now);
        last_tick_ = now;
        if (now <= before || !(registers_[kControl / 2] & kEnabled)) return;
        const auto sample_ticks = ticks_per_sample();
        const auto half_line = samples_per_half_line();
        const auto frame = sample_ticks * half_line * half_lines_per_frame();
        if (!frame) return;

        const auto elapsed = now - before;
        const auto step = static_cast<uint32_t>(elapsed <= frame / 2u ? elapsed * 2u : 2u * (elapsed % frame) % frame);
        if (phase_ >= frame) phase_ %= frame;
        for (auto irq = kFirstInterrupt; irq <= kLastInterrupt; irq += 4) {
            auto& high = registers_[irq / 2];
            const auto vertical = high & 0x7FFu;
            const auto horizontal = registers_[irq / 2 + 1] & 0x7FFu;
            if ((high & kInterruptPending) || !vertical || !horizontal || horizontal > 2u * half_line) continue;
            const auto target = sample_ticks * ((vertical - 1u) * 2u * half_line + horizontal - 1u);
            if (target >= frame) continue;
            const auto distance = target > phase_ ? target - phase_ : frame - phase_ + target;
            if (elapsed >= (distance + 1u) / 2u) high |= kInterruptPending;
        }
        phase_ += step;
        if (phase_ >= frame) phase_ -= frame;
    }

    std::optional<uint32_t> read(uint32_t offset, unsigned size) const {
        if (size == 2 && available(offset)) return read_halfword(offset);
        if (size == 4 && (offset & 3u) == 0 && offset < kFramebufferWidth)
            return (uint32_t{read_halfword(offset)} << 16) | read_halfword(offset + 2);
        return std::nullopt;
    }

    bool interrupt_pending() const {
        for (auto offset = kFirstInterrupt; offset <= kLastInterrupt; offset += 4)
            if ((registers_[offset / 2] & kInterruptEnabledAndPending) == kInterruptEnabledAndPending) return true;
        return false;
    }

    bool write(uint32_t offset, unsigned size, uint32_t value) {
        if (size != 2 || !available(offset) || offset == kDtvStatus ||
            offset == kBeamVertical || offset == kBeamHorizontal) return false;
        auto word = static_cast<uint16_t>(value);
        if (offset == kControl) {
            word &= 0x03FFu & ~kReset;
            if (value & kReset) {
                phase_ = 0;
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
