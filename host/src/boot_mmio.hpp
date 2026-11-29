#pragma once

#include <cstdint>
#include <optional>

namespace qilin {

// Register state for interrupt setup in the boot probe. The probe does not
// schedule device interrupts or start the DSP or audio stream.
class BootMmio {
    static constexpr uint32_t kPiCause = 0xCC003000u;
    static constexpr uint32_t kPiMask = 0xCC003004u;
    static constexpr uint32_t kMiMask = 0xCC00401Cu;
    static constexpr uint32_t kDspControl = 0xCC00500Au;
    static constexpr uint32_t kAiControl = 0xCC006C00u;

    static constexpr uint32_t kResetButtonReleased = 1u << 16;
    static constexpr uint32_t kVideoInterrupt = 1u << 8;
    // As in Mario Kart's DSP model, start halted with the ROM selected.
    static constexpr uint16_t kDspBootControl = (1u << 11) | (1u << 2);
    static constexpr uint16_t kDspInterruptEnables = 0x0150u;
    static constexpr uint16_t kDspInterruptFlags = 0x00A8u;
    static constexpr uint32_t kAiStreaming = 1u;
    static constexpr uint32_t kAiStreamRate = 1u << 1;
    static constexpr uint32_t kAiInterruptEnable = 1u << 2;
    static constexpr uint32_t kAiInterruptTimingValid = 1u << 4;
    static constexpr uint32_t kAiDmaRate = 1u << 6;
    static constexpr uint32_t kAiSettings = kAiStreamRate | kAiInterruptEnable | kAiInterruptTimingValid | kAiDmaRate;

    uint32_t pi_cause_ = kResetButtonReleased | kVideoInterrupt;
    uint32_t pi_mask_ = 0;
    uint16_t mi_mask_ = 0;
    uint16_t dsp_interrupt_enables_ = 0;
    uint32_t ai_control_ = kAiStreamRate | kAiDmaRate;

public:
    std::optional<uint32_t> read(uint32_t address, unsigned size) const {
        if (size == 2 && address == kMiMask) return mi_mask_;
        if (size == 2 && address == kDspControl) return kDspBootControl | dsp_interrupt_enables_;
        if (size == 4 && address == kAiControl) return ai_control_;
        const auto reg = address & ~3u;
        if (reg == kPiCause || reg == kPiMask) {
            const auto value = reg == kPiCause ? pi_cause_ : pi_mask_;
            if (size == 4 && address == reg) return value;
            if (size == 2 && (address & 1u) == 0) return (value >> ((address & 2u) ? 0 : 16)) & 0xFFFFu;
        }
        return std::nullopt;
    }

    bool write(uint32_t address, unsigned size, uint32_t value) {
        if (size == 2 && address == kMiMask) {
            mi_mask_ = static_cast<uint16_t>(value);
            return true;
        }
        if (size == 2 && address == kDspControl &&
            (value & ~(kDspInterruptEnables | kDspInterruptFlags)) == kDspBootControl) {
            // Interrupt flags acknowledge events. No DSP events are raised during the probe.
            dsp_interrupt_enables_ = static_cast<uint16_t>(value & kDspInterruptEnables);
            return true;
        }
        if (size == 4 && address == kAiControl && !(value & kAiStreaming)) {
            ai_control_ = value & kAiSettings;
            return true;
        }
        if (size == 4 && address == kPiMask) {
            pi_mask_ = value;
            return true;
        }
        if (size == 4 && address == kPiCause) {
            pi_cause_ &= ~(value & ~kResetButtonReleased);
            return true;
        }
        return false;
    }
};

} // namespace qilin
