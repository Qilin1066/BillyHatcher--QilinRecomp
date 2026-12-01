#pragma once

#include "boot_disc.hpp"
#include "boot_dsp.hpp"
#include "boot_gx.hpp"
#include "boot_video.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>

namespace qilin {

struct BootPad {
    uint16_t buttons = 0;
    uint8_t stick_x = 128, stick_y = 128, c_x = 128, c_y = 128;
    uint8_t trigger_l = 0, trigger_r = 0;
};

// Register state for interrupt setup in the boot probe. The probe does not
// schedule asynchronous device interrupts. Optional sinks consume guest PCM and EFB depth.
class BootMmio {
    using EfbDepthReader = uint32_t (*)(void*, uint32_t x, uint32_t y);
    void* efb_context_ = nullptr;
    EfbDepthReader efb_depth_ = nullptr;
    static constexpr uint32_t kViBase = 0xCC002000u;
    static constexpr uint32_t kPiCause = 0xCC003000u;
    static constexpr uint32_t kPiMask = 0xCC003004u;
    static constexpr uint32_t kPiResetCode = 0xCC003024u;
    static constexpr uint32_t kMiProtection = 0xCC004010u;
    static constexpr uint32_t kMiProtectionStatus = 0xCC004020u;
    static constexpr uint16_t kMiAllRegionsReadWrite = 0x00FFu;
    static constexpr uint32_t kMiMask = 0xCC00401Cu;
    static constexpr uint32_t kDspBase = 0xCC005000u;
    static constexpr uint32_t kDspInterrupt = 1u << 6;
    static constexpr uint32_t kDiBase = 0xCC006000u;
    static constexpr uint32_t kDiInterrupt = 1u << 2;
    static constexpr uint32_t kSiBase = 0xCC006400u;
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
    static constexpr uint32_t kSiReadInterrupt = 1u << 28;
    static constexpr uint32_t kSiReadyPort0 = 1u << 29;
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
    static constexpr uint32_t kAiVolume = 0xCC006C04u;
    static constexpr uint32_t kAiSampleCounter = 0xCC006C08u;
    static constexpr uint32_t kAiInterruptTiming = 0xCC006C0Cu;
    static constexpr uint32_t kAiCounterReset = 1u << 5;

    static constexpr uint32_t kResetButtonReleased = 1u << 16;
    static constexpr uint32_t kVideoInterrupt = 1u << 8;
    static constexpr uint32_t kPeTokenInterrupt = 1u << 9;
    static constexpr uint32_t kPeFinishInterrupt = 1u << 10;
    static constexpr uint32_t kAiStreaming = 1u;
    static constexpr uint32_t kAiStreamRate = 1u << 1;
    static constexpr uint32_t kAiInterruptEnable = 1u << 2;
    static constexpr uint32_t kAiInterruptTimingValid = 1u << 4;
    static constexpr uint32_t kAiDmaRate = 1u << 6;
    static constexpr uint32_t kAiSettings = kAiStreamRate | kAiInterruptEnable | kAiInterruptTimingValid | kAiDmaRate;

    BootVideo video_;
    BootGx gx_;
    uint32_t pi_cause_ = kResetButtonReleased;
    uint32_t pi_mask_ = 0;
    uint16_t mi_mask_ = 0;
    uint16_t mi_protection_ = 0;
    BootDsp dsp_;
    BootDisc disc_;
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
    std::optional<uint32_t> ipl_cursor_;
    std::span<const uint8_t> western_font_;
    static constexpr uint32_t kWesternFontBase = 0x1FCF00u;
    uint32_t si_poll_ = 492u << 16;
    uint32_t si_control_ = 0;
    uint32_t si_status_ = 0;
    std::array<uint32_t, 32> si_buffer_{};
    struct SiPort {
        uint32_t output = 0, high = 0, low = 0;
        unsigned mode = 3;
    };
    std::array<SiPort, 4> si_ports_{};
    uint64_t si_next_poll_ = 0;
    using ControllerReader = std::optional<BootPad> (*)(void*, unsigned port);
    void* controller_context_ = nullptr;
    ControllerReader controller_reader_ = nullptr;
    uint32_t ai_control_ = kAiStreamRate | kAiDmaRate;
    uint32_t ai_volume_ = 0;
    uint32_t ai_sample_counter_ = 0;
    uint32_t ai_interrupt_timing_ = 0;

    bool is_si_buffer(uint32_t offset, unsigned size) const {
        return offset < si_buffer_.size() * sizeof(uint32_t) &&
               ((size == 4 && (offset & 3u) == 0) || (size == 2 && (offset & 1u) == 0));
    }

    void update_si_interrupt() {
        if (si_status_ & 0x20202020u) si_control_ |= kSiReadInterrupt;
        else si_control_ &= ~kSiReadInterrupt;
        const bool transfer = (si_control_ & (kSiTransferComplete | kSiTransferInterruptEnable)) ==
                              (kSiTransferComplete | kSiTransferInterruptEnable);
        const bool response = (si_control_ & (kSiReadInterrupt | kSiReadInterruptEnable)) ==
                              (kSiReadInterrupt | kSiReadInterruptEnable);
        pi_cause_ = (pi_cause_ & ~kSiInterrupt) | ((transfer || response) ? kSiInterrupt : 0u);
    }

    static std::array<uint32_t, 2> controller_words(const BootPad& pad, unsigned mode) {
        const auto high = ((uint32_t{pad.buttons & 0x3FFFu} | 0x80u) << 16) |
                          (uint32_t{pad.stick_x} << 8) | pad.stick_y;
        const auto c_pair = (uint32_t{pad.c_x} << 24) | (uint32_t{pad.c_y} << 16);
        const auto c_nibbles = (uint32_t(pad.c_x >> 4) << 28) | (uint32_t(pad.c_y >> 4) << 24);
        switch (mode) {
        case 1: return {high, c_nibbles | (uint32_t{pad.trigger_l} << 16) | (uint32_t{pad.trigger_r} << 8)};
        case 2: return {high, c_nibbles | (uint32_t(pad.trigger_l >> 4) << 20) | (uint32_t(pad.trigger_r >> 4) << 16)};
        case 3: return {high, c_pair | (uint32_t{pad.trigger_l} << 8) | pad.trigger_r};
        case 4: return {high, c_pair};
        default: return {high, c_pair | (uint32_t(pad.trigger_l >> 4) << 12) | (uint32_t(pad.trigger_r >> 4) << 8)};
        }
    }

    void poll_controllers(uint64_t now) {
        if (!controller_reader_ || !(si_poll_ & 0xF0u) || now < si_next_poll_) return;
        const auto line_ticks = video_.line_ticks();
        if (!line_ticks) return;
        si_next_poll_ = now + uint64_t{line_ticks} * std::max(7u, (si_poll_ >> 16) & 1023u);
        for (unsigned port = 0; port < si_ports_.size(); ++port) {
            if (!(si_poll_ & (0x80u >> port))) continue;
            const auto ready = kSiReadyPort0 >> (port * 8);
            auto& channel = si_ports_[port];
            if (const auto pad = controller_reader_(controller_context_, port)) {
                const auto words = controller_words(*pad, channel.mode);
                channel.high = words[0];
                channel.low = words[1];
                si_status_ |= ready;
            } else {
                channel.high = 0xC0000000u;
                channel.low = 0;
                si_status_ = (si_status_ & ~ready) | (kSiNoResponsePort0 >> (port * 8));
            }
        }
        update_si_interrupt();
    }

    bool transfer_controller(unsigned port, unsigned input_length) {
        if (!controller_reader_) return false;
        const auto pad = controller_reader_(controller_context_, port);
        if (!pad) return false;
        std::array<uint32_t, 3> reply{};
        unsigned size = 0;
        switch (si_buffer_[0] >> 24) {
        case 0xFF: si_ports_[port].mode = 3; [[fallthrough]];
        case 0x00: reply[0] = 0x09000000u; size = 3; break;
        case 0x40: {
            const auto words = controller_words(*pad, si_ports_[port].mode);
            reply[0] = words[0];
            reply[1] = words[1];
            size = 8;
            break;
        }
        case 0x41: case 0x42: reply = {0x00008080u, 0x80800000u, 0}; size = 10; break;
        default: return false;
        }
        for (unsigned i = 0; i < std::min(size, input_length); ++i) {
            const auto shift = 24u - (i % 4) * 8u;
            const auto mask = 255u << shift;
            si_buffer_[i / 4] = (si_buffer_[i / 4] & ~mask) | (reply[i / 4] & mask);
        }
        return true;
    }

    void write_si_control(uint32_t value) {
        constexpr auto settings = kSiChannel | kSiTransferLengths | kSiReadInterruptEnable | kSiTransferInterruptEnable;
        si_control_ = (si_control_ & (kSiCommunicationError | (kSiTransferComplete & ~value))) | (value & settings);
        if (value & kSiTransferStart) {
            const auto port = (value & kSiChannel) >> 1;
            const auto input_length = (((value >> 8) - 1u) & 127u) + 1u;
            si_control_ = (si_control_ & ~kSiCommunicationError) | kSiTransferComplete;
            if (!transfer_controller(port, input_length)) {
                si_status_ |= kSiNoResponsePort0 >> (port * 8u);
                si_control_ |= kSiCommunicationError;
            }
        }
        update_si_interrupt();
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
        if (channel == 0 && ((status ^ value) & kExiChipSelect)) ipl_cursor_.reset();
        status = (value & writable) | (status & flags & ~value);
        update_exi_interrupt();
    }

    bool transfer_ipl(ExiChannel& exi, uint32_t value, std::span<uint8_t> mem1) {
        const auto direction = value & kExiDirection;
        const bool dma = value & kExiDma;
        const auto immediate_length = ((value >> 4) & 3u) + 1u;
        if (!ipl_cursor_) {
            if (dma || direction != kExiWrite || immediate_length != 4u || (exi.data & kExiIplWriteFlag)) return false;
            const auto address = exi.data >> 6;
            const bool settings = address - kExiIplSettingsBase < kSram.size();
            const bool font = !western_font_.empty() && address - kWesternFontBase < kWesternFontCapacity;
            if (!settings && !font) return false;
            ipl_cursor_ = address;
            return true;
        }

        if (direction != 0) return false;
        const auto address = *ipl_cursor_;
        const bool font = address < kExiIplSettingsBase;
        const auto bytes = font ? western_font_ : std::span<const uint8_t>{kSram};
        const auto offset = address - (font ? kWesternFontBase : kExiIplSettingsBase);
        const auto capacity = font ? kWesternFontCapacity : kSram.size();
        const auto length = dma ? exi.dma_length : immediate_length;
        if (!length || offset > capacity || length > capacity - offset) return false;
        const auto data_length = offset < bytes.size() ? std::min<std::size_t>(length, bytes.size() - offset) : 0u;

        if (dma) {
            if ((length % kExiDmaAlignment) || (exi.dma_address % kExiDmaAlignment) ||
                exi.dma_address > mem1.size() || length > mem1.size() - exi.dma_address) return false;
            auto* out = mem1.data() + exi.dma_address;
            if (data_length) std::copy_n(bytes.begin() + offset, data_length, out);
            std::fill_n(out + data_length, length - data_length, uint8_t{0});
        } else {
            exi.data = 0;
            for (unsigned i = 0; i < data_length; ++i)
                exi.data |= uint32_t{bytes[offset + i]} << (24u - 8u * i);
        }
        *ipl_cursor_ += length;
        return true;
    }

    bool write_exi_control(unsigned channel, uint32_t value, std::span<uint8_t> mem1) {
        auto& exi = exi_[channel];
        if (value & kExiTransferStart) {
            const auto selected = exi.status & kExiChipSelect;
            const auto direction = value & kExiDirection;
            if (channel == 0 && selected == kExiIplSelect) {
                if (!transfer_ipl(exi, value, mem1)) return false;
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
    void set_dsp_programs(std::span<const dsp::Program> programs, void (*fatal)(void*, const char*)) {
        dsp_.set_programs(programs, fatal);
    }
    void set_audio_sink(void* context, BootDsp::AudioSink sink) { dsp_.set_audio_sink(context, sink); }
    BootGx& gx() { return gx_; }
    void set_controller_reader(void* context, ControllerReader reader) {
        controller_context_ = context;
        controller_reader_ = reader;
    }
    void set_efb_depth_reader(void* context, EfbDepthReader reader) {
        efb_context_ = context;
        efb_depth_ = reader;
    }

    static constexpr uint32_t kWesternFontCapacity = 0x200000u - kWesternFontBase;
    void set_western_font(std::span<const uint8_t> font) { western_font_ = font; }

    void tick(uint64_t now) {
        video_.advance(now);
        poll_controllers(now);
        pi_cause_ = (pi_cause_ & ~kVideoInterrupt) | (video_.interrupt_pending() ? kVideoInterrupt : 0u);
        dsp_.advance_audio(now, (ai_control_ & kAiDmaRate) ? 32'000u : 48'000u);
        pi_cause_ = (pi_cause_ & ~kDspInterrupt) | (dsp_.interrupt_pending() ? kDspInterrupt : 0u);
    }

    uint32_t pending_os_interrupts() const {
        const auto active = pi_cause_ & pi_mask_;
        uint32_t pending = 0;
        if (active & kDspInterrupt) {
            // DSP control status bits map to OS interrupts 5 (audio), 6 (ARAM), 7 (DSP).
            const auto dsp_pending = dsp_.pending_interrupts();
            if (dsp_pending & (1u << 3)) pending |= 0x80000000u >> 5;
            if (dsp_pending & (1u << 5)) pending |= 0x80000000u >> 6;
            if (dsp_pending & (1u << 7)) pending |= 0x80000000u >> 7;
        }
        if (active & kPeTokenInterrupt) pending |= 0x80000000u >> 18;
        if (active & kPeFinishInterrupt) pending |= 0x80000000u >> 19;
        if (active & kSiInterrupt) pending |= 0x80000000u >> 20;
        if (active & kDiInterrupt) pending |= 0x80000000u >> 21;
        if (active & kVideoInterrupt) pending |= 0x80000000u >> 24;
        return pending;
    }

    std::optional<uint32_t> scanout_address() const { return video_.scanout_address(); }
    void request_dsp_stop() { dsp_.request_stop(); }
    const BootDsp::Task* boot_dsp_task() const { return dsp_.boot_task(); }
    void set_disc_reader(const void* disc, BootDisc::Reader read) { disc_.set_reader(disc, read); }

    std::optional<uint32_t> read(uint32_t address, unsigned size) {
        const auto efb_offset = address - 0xC8400000u;
        if (efb_offset < 0x00400000u) {
            if (!efb_depth_ || size != 4 || (efb_offset & 3u)) return std::nullopt;
            return efb_depth_(efb_context_, (efb_offset >> 2) & 0x3FFu, efb_offset >> 12);
        }
        if (size == 4 && address == kPiResetCode) return 0u; // Cold boot.
        if (address - kViBase < 0x100u) return video_.read(address - kViBase, size);
        if (size == 2 && address == kMiMask) return mi_mask_;
        if (size == 2 && address == kMiProtection) return mi_protection_;
        if (size == 2 && address == kMiProtectionStatus) return 0u;
        if (address - kDspBase < 0x100u) {
            const auto value = dsp_.read(address - kDspBase, size);
            if (address - kDspBase == 0x06u && value)
                pi_cause_ = (pi_cause_ & ~kDspInterrupt) | (dsp_.interrupt_pending() ? kDspInterrupt : 0u);
            return value;
        }
        if (size == 4 && address == kAiControl) return ai_control_;
        if (size == 4 && address == kAiVolume) return ai_volume_;
        if (size == 4 && address == kAiSampleCounter) return ai_sample_counter_;
        if (size == 4 && address == kAiInterruptTiming) return ai_interrupt_timing_;
        if (size == 4 && address - kDiBase < 0x28u) return disc_.read(address - kDiBase);
        const auto si_channel_offset = address - kSiBase;
        if (size == 4 && si_channel_offset < 0x30u && !(si_channel_offset & 3u)) {
            const auto port = si_channel_offset / 12;
            const auto reg = si_channel_offset % 12;
            if (reg == 0) return si_ports_[port].output;
            si_status_ &= ~(kSiReadyPort0 >> (port * 8));
            update_si_interrupt();
            return reg == 4 ? si_ports_[port].high : si_ports_[port].low;
        }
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
        return gx_.read(address, size);
    }

    bool write(uint32_t address, unsigned size, uint32_t value, std::span<uint8_t> mem1 = {}) {
        if (address - kViBase < 0x100u) {
            if (!video_.write(address - kViBase, size, value)) return false;
            // Only control and display-interrupt writes can alter the VI line.
            const auto offset = address - kViBase;
            if (offset == 2 || (offset >= 0x30 && offset <= 0x3C && (offset & 3) == 0))
                pi_cause_ = (pi_cause_ & ~kVideoInterrupt) | (video_.interrupt_pending() ? kVideoInterrupt : 0u);
            return true;
        }
        if (size == 2 && address == kMiProtectionStatus) return value == 0;
        if (size == 2 && address == kMiProtection && value == kMiAllRegionsReadWrite) {
            mi_protection_ = kMiAllRegionsReadWrite;
            return true;
        }
        if (size == 2 && address == kMiMask) {
            mi_mask_ = static_cast<uint16_t>(value);
            return true;
        }
        if (address - kDspBase < 0x100u) {
            if (!dsp_.write(address - kDspBase, size, value, mem1)) return false;
            pi_cause_ = (pi_cause_ & ~kDspInterrupt) | (dsp_.interrupt_pending() ? kDspInterrupt : 0u);
            return true;
        }
        if (size == 4 && address - kDiBase < 0x28u) {
            if (!disc_.write(address - kDiBase, value, mem1)) return false;
            pi_cause_ = (pi_cause_ & ~kDiInterrupt) | (disc_.interrupt_pending() ? kDiInterrupt : 0u);
            return true;
        }
        const auto si_channel_offset = address - kSiBase;
        if (size == 4 && si_channel_offset < 0x30u && si_channel_offset % 12 == 0) {
            si_ports_[si_channel_offset / 12].output = value;
            return true;
        }
        if (size == 4 && address == kSiPoll) {
            si_poll_ = value & kSiPollFields;
            si_next_poll_ = 0;
            return true;
        }
        if (size == 4 && address == kSiControl) {
            write_si_control(value);
            return true;
        }
        if (size == 4 && address == kSiStatus) {
            // The four low bits of each status byte are write-one-to-clear errors.
            si_status_ &= ~(value & 0x0F0F0F0Fu);
            if (value & 0x80000000u) {
                for (auto& port : si_ports_)
                    if (((port.output >> 16) & 255u) == 0x40u) port.mode = (port.output >> 8) & 7u;
            }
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
            if (value & kAiCounterReset) ai_sample_counter_ = 0;
            return true;
        }
        if (size == 4 && address == kAiVolume) {
            ai_volume_ = value & 0xFFFFu;
            return true;
        }
        if (size == 4 && address == kAiSampleCounter) {
            ai_sample_counter_ = value;
            return true;
        }
        if (size == 4 && address == kAiInterruptTiming) {
            ai_interrupt_timing_ = value;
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
        if (!gx_.write(address, size, value, mem1)) return false;
        pi_cause_ = (pi_cause_ & ~(kPeTokenInterrupt | kPeFinishInterrupt)) | (uint32_t{gx_.pe_interrupts()} << 9);
        return true;
    }
};

} // namespace qilin
