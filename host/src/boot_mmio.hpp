#pragma once

#include <array>
#include <bit>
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
    static constexpr uint32_t kDiConfig = 0xCC006024u;
    static constexpr uint32_t kDiBootRomDescramblerDisabled = 1u;
    static constexpr uint32_t kExiBase = 0xCC006800u;
    static constexpr uint32_t kExiChannelStride = 0x14u;
    static constexpr uint32_t kExiControlOffset = 0x0Cu;
    static constexpr uint32_t kExiDataOffset = 0x10u;
    static constexpr uint32_t kExiTransferStart = 1u;
    static constexpr uint32_t kExiDma = 1u << 1;
    static constexpr uint32_t kExiDirection = 3u << 2;
    static constexpr uint32_t kExiWrite = 1u << 2;
    static constexpr uint32_t kExiTransferComplete = 1u << 3;
    static constexpr uint32_t kExiIplSelect = 1u << 8;
    static constexpr uint32_t kExiTransferSettings = 0x3Eu;
    static constexpr uint32_t kExiInterrupt = 1u << 4;
    static constexpr uint32_t kExiInterruptEnables = 0x0005u;
    static constexpr uint32_t kExiInterruptFlags = 0x000Au;
    static constexpr uint32_t kExiClock = 0x0070u;
    static constexpr uint32_t kExiChipSelect = 0x0380u;
    static constexpr uint32_t kExiExternalEnable = 1u << 10;
    static constexpr uint32_t kExiExternalFlag = 1u << 11;
    static constexpr uint32_t kExiRomDisable = 1u << 13;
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
    // The probe starts with empty memory-card slots. Acknowledge the initial
    // external-device flags independently of the interrupt enables.
    struct ExiChannel {
        uint32_t status;
        uint32_t control = 0;
        uint32_t data = 0;
    };
    std::array<ExiChannel, 3> exi_{{{kExiExternalFlag}, {kExiExternalFlag | (1u << 7)}, {0}}};
    uint32_t ai_control_ = kAiStreamRate | kAiDmaRate;

    bool is_exi_register(uint32_t address, unsigned size) const {
        return size == 4 && address - kExiBase < exi_.size() * kExiChannelStride;
    }

    void update_exi_interrupt() {
        constexpr auto flags = kExiInterruptFlags | kExiExternalFlag;
        pi_cause_ &= ~kExiInterrupt;
        for (const auto& channel : exi_)
            if (channel.status & (channel.status << 1) & flags) pi_cause_ |= kExiInterrupt;
    }

    void write_exi_status(unsigned channel, uint32_t value) {
        const auto writable = kExiInterruptEnables | kExiClock | kExiChipSelect |
                              (channel < 2 ? kExiExternalEnable : 0u) | (channel == 0 ? kExiRomDisable : 0u);
        const auto flags = kExiInterruptFlags | kExiExternalFlag;
        auto& status = exi_[channel].status;
        status = (value & writable) | (status & flags & ~value);
        update_exi_interrupt();
    }

    bool write_exi_control(unsigned channel, uint32_t value) {
        auto& exi = exi_[channel];
        if (value & kExiTransferStart) {
            const auto selected = exi.status & kExiChipSelect;
            const auto direction = value & kExiDirection;
            if ((value & kExiDma) || !std::has_single_bit(selected) ||
                (channel == 0 && selected == kExiIplSelect) || direction > kExiWrite) return false;

            // Unpopulated slots return zero on an immediate read and discard writes.
            if (direction == 0) exi.data = 0;
            exi.status |= kExiTransferComplete;
            update_exi_interrupt();
        }
        exi.control = value & kExiTransferSettings;
        return true;
    }

public:
    std::optional<uint32_t> read(uint32_t address, unsigned size) const {
        if (size == 2 && address == kMiMask) return mi_mask_;
        if (size == 2 && address == kDspControl) return kDspBootControl | dsp_interrupt_enables_;
        if (size == 4 && address == kAiControl) return ai_control_;
        if (size == 4 && address == kDiConfig) return kDiBootRomDescramblerDisabled;
        if (is_exi_register(address, size)) {
            const auto offset = address - kExiBase;
            const auto& exi = exi_[offset / kExiChannelStride];
            switch (offset % kExiChannelStride) {
            case 0: return exi.status;
            case kExiControlOffset: return exi.control;
            case kExiDataOffset: return exi.data;
            default: return std::nullopt;
            }
        }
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
        if (is_exi_register(address, size)) {
            const auto offset = address - kExiBase;
            const auto channel = offset / kExiChannelStride;
            switch (offset % kExiChannelStride) {
            case 0: write_exi_status(channel, value); return true;
            case kExiControlOffset: return write_exi_control(channel, value);
            case kExiDataOffset: exi_[channel].data = value; return true;
            default: return false;
            }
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
