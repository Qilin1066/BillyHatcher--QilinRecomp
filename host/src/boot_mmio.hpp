#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>

namespace qilin {

// Register state for interrupt setup in the boot probe. The probe does not
// schedule device interrupts or start the DSP or audio stream.
class BootMmio {
    static constexpr uint32_t kViClock = 0xCC00206Cu;
    static constexpr uint16_t kViClock54MHz = 1u;
    static constexpr uint32_t kPiCause = 0xCC003000u;
    static constexpr uint32_t kPiMask = 0xCC003004u;
    static constexpr uint32_t kMiMask = 0xCC00401Cu;
    static constexpr uint32_t kDspControl = 0xCC00500Au;
    static constexpr uint32_t kDiConfig = 0xCC006024u;
    static constexpr uint32_t kDiBootRomDescramblerDisabled = 1u;
    static constexpr uint32_t kSiPoll = 0xCC006430u;
    static constexpr uint32_t kSiControl = 0xCC006434u;
    static constexpr uint32_t kSiStatus = 0xCC006438u;
    static constexpr uint32_t kSiBuffer = 0xCC006480u;
    static constexpr uint32_t kSiPollFields = 0x03FFFFFFu;
    static constexpr uint32_t kSiInterrupt = 1u << 3;
    static constexpr uint32_t kSiTransferStart = 1u;
    static constexpr uint32_t kSiChannel = 3u << 1;
    static constexpr uint32_t kSiTransferLengths = (0x7Fu << 8) | (0x7Fu << 16);
    static constexpr uint32_t kSiReadInterruptEnable = 1u << 27;
    static constexpr uint32_t kSiCommunicationError = 1u << 29;
    static constexpr uint32_t kSiTransferInterruptEnable = 1u << 30;
    static constexpr uint32_t kSiTransferComplete = 1u << 31;
    static constexpr uint32_t kSiNoResponsePort0 = 1u << 27;
    static constexpr uint32_t kExiBase = 0xCC006800u;
    static constexpr uint32_t kExiChannelStride = 0x14u;
    static constexpr uint32_t kExiDmaAddressOffset = 0x04u;
    static constexpr uint32_t kExiDmaLengthOffset = 0x08u;
    static constexpr uint32_t kExiDmaAlignment = 32u;
    static constexpr uint32_t kExiIplWriteFlag = 1u << 31;
    static constexpr uint32_t kExiIplSettingsBase = 0x800004u; // Follows the four-byte RTC.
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

    uint16_t vi_clock_ = kViClock54MHz;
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
        uint32_t dma_address = 0;
        uint32_t dma_length = 0;
    };
    std::array<ExiChannel, 3> exi_{{{kExiExternalFlag}, {kExiExternalFlag | (1u << 7)}, {0}}};
    static constexpr auto kSram = [] {
        // Same settings as Mario Kart's NTSC default: English, stereo, interlaced.
        std::array<uint8_t, 64> data{};
        data[0x13] = 4;
        // Checksum and complemented checksum cover the four big-endian words at 0x0C.
        uint16_t sum = 0;
        uint16_t inverse = 0;
        for (std::size_t i = 0x0C; i < 0x14; i += 2) {
            const auto word = static_cast<uint16_t>((data[i] << 8) | data[i + 1]);
            sum = static_cast<uint16_t>(sum + word);
            inverse = static_cast<uint16_t>(inverse + static_cast<uint16_t>(~word));
        }
        data[0] = static_cast<uint8_t>(sum >> 8);
        data[1] = static_cast<uint8_t>(sum);
        data[2] = static_cast<uint8_t>(inverse >> 8);
        data[3] = static_cast<uint8_t>(inverse);
        return data;
    }();
    std::optional<uint32_t> sram_cursor_;
    uint32_t si_poll_ = 492u << 16;
    uint32_t si_control_ = 0;
    uint32_t si_status_ = 0;
    std::array<uint32_t, 32> si_buffer_{};
    uint32_t ai_control_ = kAiStreamRate | kAiDmaRate;

    bool is_si_buffer(uint32_t offset, unsigned size) const {
        return offset < si_buffer_.size() * sizeof(uint32_t) &&
               ((size == 4 && (offset & 3u) == 0) || (size == 2 && (offset & 1u) == 0));
    }

    void write_si_control(uint32_t value) {
        constexpr auto settings = kSiChannel | kSiTransferLengths | kSiReadInterruptEnable | kSiTransferInterruptEnable;
        si_control_ = (si_control_ & (kSiCommunicationError | (kSiTransferComplete & ~value))) | (value & settings);
        if (value & kSiTransferStart) {
            const auto port = (value & kSiChannel) >> 1;
            // The probe has no controllers. Complete immediately with no response.
            si_status_ |= kSiNoResponsePort0 >> (port * 8u);
            si_control_ |= kSiTransferComplete | kSiCommunicationError;
        }
        pi_cause_ &= ~kSiInterrupt;
        if ((si_control_ & (kSiTransferComplete | kSiTransferInterruptEnable)) ==
            (kSiTransferComplete | kSiTransferInterruptEnable)) pi_cause_ |= kSiInterrupt;
    }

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
        if (channel == 0 && ((status ^ value) & kExiChipSelect)) sram_cursor_.reset();
        status = (value & writable) | (status & flags & ~value);
        update_exi_interrupt();
    }

    bool transfer_ipl_sram(ExiChannel& exi, uint32_t value, std::span<uint8_t> mem1) {
        const auto direction = value & kExiDirection;
        if (!(value & kExiDma)) {
            const auto address = (exi.data & ~kExiIplWriteFlag) >> 6;
            if (sram_cursor_ || direction != kExiWrite || ((value & 0x30u) != 0x30u) ||
                (exi.data & kExiIplWriteFlag) || address - kExiIplSettingsBase >= kSram.size()) return false;
            sram_cursor_ = address - kExiIplSettingsBase;
            return true;
        }

        if (!sram_cursor_ || direction != 0) return false;
        const auto length = exi.dma_length;
        if (length == 0 || (length % kExiDmaAlignment) || (exi.dma_address % kExiDmaAlignment) ||
            length > kSram.size() - *sram_cursor_ || exi.dma_address > mem1.size() ||
            length > mem1.size() - exi.dma_address) return false;
        std::copy_n(kSram.begin() + *sram_cursor_, length, mem1.data() + exi.dma_address);
        *sram_cursor_ += length;
        return true;
    }

    bool write_exi_control(unsigned channel, uint32_t value, std::span<uint8_t> mem1) {
        auto& exi = exi_[channel];
        if (value & kExiTransferStart) {
            const auto selected = exi.status & kExiChipSelect;
            const auto direction = value & kExiDirection;
            if (channel == 0 && selected == kExiIplSelect) {
                if (!transfer_ipl_sram(exi, value, mem1)) return false;
            } else {
                if ((value & kExiDma) || !std::has_single_bit(selected) || direction > kExiWrite) return false;
                // Unpopulated slots return zero on an immediate read and discard writes.
                if (direction == 0) exi.data = 0;
            }
            exi.status |= kExiTransferComplete;
            update_exi_interrupt();
        }
        exi.control = value & kExiTransferSettings;
        return true;
    }

public:
    std::optional<uint32_t> read(uint32_t address, unsigned size) const {
        if (size == 2 && address == kViClock) return vi_clock_;
        if (size == 2 && address == kMiMask) return mi_mask_;
        if (size == 2 && address == kDspControl) return kDspBootControl | dsp_interrupt_enables_;
        if (size == 4 && address == kAiControl) return ai_control_;
        if (size == 4 && address == kDiConfig) return kDiBootRomDescramblerDisabled;
        if (size == 4 && address == kSiPoll) return si_poll_;
        if (size == 4 && address == kSiControl) return si_control_;
        if (size == 4 && address == kSiStatus) return si_status_;
        const auto si_offset = address - kSiBuffer;
        if (is_si_buffer(si_offset, size)) {
            const auto value = si_buffer_[si_offset / 4];
            return size == 4 ? value : (value >> ((si_offset & 2u) ? 0 : 16)) & 0xFFFFu;
        }
        if (is_exi_register(address, size)) {
            const auto offset = address - kExiBase;
            const auto& exi = exi_[offset / kExiChannelStride];
            switch (offset % kExiChannelStride) {
            case 0: return exi.status;
            case kExiDmaAddressOffset: return exi.dma_address;
            case kExiDmaLengthOffset: return exi.dma_length;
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

    bool write(uint32_t address, unsigned size, uint32_t value, std::span<uint8_t> mem1 = {}) {
        if (size == 2 && address == kViClock) {
            vi_clock_ = static_cast<uint16_t>(value & kViClock54MHz);
            return true;
        }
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
        if (size == 4 && address == kSiPoll) {
            si_poll_ = value & kSiPollFields;
            return true;
        }
        if (size == 4 && address == kSiControl) {
            write_si_control(value);
            return true;
        }
        if (size == 4 && address == kSiStatus) {
            // The four low bits of each status byte are write-one-to-clear errors.
            si_status_ &= ~(value & 0x0F0F0F0Fu);
            return true;
        }
        const auto si_offset = address - kSiBuffer;
        if (is_si_buffer(si_offset, size)) {
            auto& word = si_buffer_[si_offset / 4];
            if (size == 4) word = value;
            else {
                const auto shift = (si_offset & 2u) ? 0 : 16;
                word = (word & ~(0xFFFFu << shift)) | ((value & 0xFFFFu) << shift);
            }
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
            case kExiDmaAddressOffset: exi_[channel].dma_address = value; return true;
            case kExiDmaLengthOffset: exi_[channel].dma_length = value; return true;
            case kExiControlOffset: return write_exi_control(channel, value, mem1);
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
