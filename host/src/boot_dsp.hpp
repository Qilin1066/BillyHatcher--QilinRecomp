#pragma once

#include "dsp_core.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace qilin {

// The DSP interface used by OS audio initialization. DMA is synchronous on the
// probe's active guest thread. Audio DMA can send the completed buffers to a host sink.
class BootDsp {
public:
    using AudioSink = void (*)(void*, std::span<const uint8_t>, uint32_t rate);

    struct Task {
        uint32_t source = 0;
        uint16_t length = 0;
        uint16_t load_address = 0;
        uint16_t entry = 0;
        uint16_t data_length = 0;
    };

private:
    static constexpr uint16_t kReset = 1u;
    static constexpr uint16_t kAssertInterrupt = 1u << 1;
    static constexpr uint16_t kDspInterrupt = 1u << 7;
    static constexpr uint16_t kHalt = 1u << 2;
    static constexpr uint16_t kAudioInterrupt = 1u << 3;
    static constexpr uint16_t kAudioEnable = 1u << 15;
    static constexpr uint16_t kAudioBlockCount = 0x7FFFu;
    static constexpr uint64_t kGameCubeTimeBase = 40'500'000;
    static constexpr uint16_t kAramInterrupt = 1u << 5;
    static constexpr uint16_t kInterruptFlags = 0x00A8u;
    static constexpr uint16_t kInterruptEnables = 0x0150u;
    static constexpr uint16_t kRomSelected = 1u << 11;
    static constexpr uint32_t kAramBytes = 16u << 20;
    static constexpr uint32_t kDmaAddress = 0x03FFFFE0u;
    static constexpr uint32_t kFromAram = 1u << 31;
    static constexpr uint32_t kBootstrapAddress = 0x01000000u;
    static constexpr uint32_t kBootstrapBytes = 32;
    static constexpr uint32_t kBootstrapMail = 0x80544348u;
    static constexpr uint32_t kRomReadyMail = 0x8071FEEDu;

    uint16_t control_ = kHalt | kRomSelected;
    uint16_t aram_info_ = 0;
    uint16_t aram_mode_ = 0;
    uint16_t aram_refresh_ = 0;
    uint32_t main_address_ = 0;
    uint32_t aram_address_ = 0;
    uint32_t count_ = 0;
    uint32_t outgoing_mail_ = 0;
    uint16_t incoming_mail_high_ = 0;
    uint32_t rom_parameter_ = 0;
    Task rom_task_;
    bool rom_started_ = false;
    bool rom_task_ready_ = false;
    unsigned bootstrap_uploads_ = 0;
    uint32_t audio_source_ = 0;
    void* audio_context_ = nullptr;
    AudioSink audio_sink_ = nullptr;
    uint16_t audio_control_ = 0;
    uint16_t audio_blocks_ = 0;
    uint32_t audio_rate_ = 32'000;
    uint64_t audio_start_ = 0;
    uint64_t now_ = 0;
    bool bootstrap_selected_ = false;
    bool bootstrap_mail_sent_ = false;
    std::vector<uint8_t> aram_;
    std::span<uint8_t> mem1_;
    std::span<const dsp::Program> programs_;
    dsp::Core core_;

    uint8_t* dsp_memory(uint32_t address, uint32_t length) {
        const auto physical = address & 0x3FFFFFFFu;
        if (physical > mem1_.size() || length > mem1_.size() - physical)
            core_.die("DSP DMA outside MEM1 at %08X (%u bytes)", address, length);
        return mem1_.data() + physical;
    }

    bool start_task(uint16_t entry) {
        const auto* image = dsp_memory(rom_task_.source, rom_task_.length);
        const auto hash = dsp::ector_hash(image, rom_task_.length);
        for (const auto& program : programs_) {
            if (program.hash != hash || program.bytes != rom_task_.length ||
                rom_task_.load_address != 0 || rom_task_.data_length != 0 || entry >= program.bytes / 2u) continue;
            if (aram_.empty()) aram_.resize(kAramBytes);
            core_.aram = aram_.data();
            core_.boot(&program, entry);
            for (unsigned i = 0; i < program.bytes / 2; ++i)
                core_.iram[i] = static_cast<uint16_t>((uint16_t{image[i * 2]} << 8) | image[i * 2 + 1]);
            core_.cpu_mail = 0;
            core_.dsp_mail = 0;
            core_.halted = false;
            core_.run();
            return true;
        }
        return false;
    }

    uint64_t audio_duration() const {
        return (uint64_t{audio_blocks_} * 8u * kGameCubeTimeBase + audio_rate_ - 1u) / audio_rate_;
    }

    bool valid_audio_range(uint16_t blocks) const {
        return blocks && audio_source_ <= mem1_.size() &&
               uint32_t{blocks} * 32u <= mem1_.size() - audio_source_;
    }

    void submit_audio() const {
        if (audio_sink_)
            audio_sink_(audio_context_, mem1_.subspan(audio_source_, std::size_t{audio_blocks_} * 32u), audio_rate_);
    }

    bool write_audio_control(uint16_t value) {
        if ((value & kAudioEnable) && !valid_audio_range(value & kAudioBlockCount)) return false;
        if ((value & kAudioEnable) && !(audio_control_ & kAudioEnable)) {
            audio_blocks_ = value & kAudioBlockCount;
            audio_start_ = now_;
            submit_audio();
            control_ |= kAudioInterrupt;
        }
        audio_control_ = value;
        return true;
    }

    bool write_control(uint16_t value) {
        constexpr auto settings = kAssertInterrupt | kReset | kHalt | kInterruptFlags | kInterruptEnables | kRomSelected;
        if (value & ~settings) return false;
        const bool use_rom = (value & kRomSelected) != 0;
        const bool halted = (value & kHalt) != 0;
        const bool reset = (value & kReset) != 0;
        if (!use_rom && !bootstrap_selected_ && bootstrap_uploads_ < 2) return false;
        if (reset && !halted) return false;
        if ((value & kAssertInterrupt) && !core_.program) return false;

        control_ = static_cast<uint16_t>((value & (kRomSelected | kHalt | kInterruptEnables)) |
                                         (control_ & kInterruptFlags & ~value));
        if (reset) {
            core_.program = nullptr;
            core_.halted = true;
            core_.cpu_mail = 0;
            core_.dsp_mail = 0;
            bootstrap_uploads_ = 0;
            bootstrap_selected_ = false;
            bootstrap_mail_sent_ = false;
            outgoing_mail_ = 0;
            incoming_mail_high_ = 0;
            rom_parameter_ = 0;
            rom_task_ = {};
            rom_started_ = false;
            rom_task_ready_ = false;
            audio_control_ = 0;
        } else if (core_.program) {
            core_.halted = halted;
            if (value & kAssertInterrupt) core_.ext_int = true;
            core_.run();
        } else if (use_rom && !halted && !rom_started_) {
            outgoing_mail_ = kRomReadyMail;
            rom_started_ = true;
        } else if (!use_rom) {
            if (!halted && !bootstrap_mail_sent_) {
                outgoing_mail_ = kBootstrapMail;
                bootstrap_mail_sent_ = true;
            }
            bootstrap_selected_ = true;
        }
        return true;
    }

    bool write_mail(uint32_t value, std::span<uint8_t> mem1) {
        if (core_.program) {
            core_.cpu_mail = value | 0x80000000u;
            core_.run();
            return true;
        }
        if (!rom_started_ || (control_ & kHalt) || rom_task_ready_) return false;
        if (rom_parameter_ == 0) {
            switch (value) {
            case 0x80F3A001u: case 0x80F3A002u: case 0x80F3B002u: case 0x80F3C002u: case 0x80F3D001u:
                rom_parameter_ = value;
                return true;
            default:
                outgoing_mail_ = 0xFEEE0000u | (value & 0xFFFFu);
                return true;
            }
        }
        switch (rom_parameter_) {
        case 0x80F3A001u: rom_task_.source = value; break;
        case 0x80F3A002u: rom_task_.length = static_cast<uint16_t>(value); break;
        case 0x80F3B002u: rom_task_.data_length = static_cast<uint16_t>(value); break;
        case 0x80F3C002u: rom_task_.load_address = static_cast<uint16_t>(value); break;
        case 0x80F3D001u: {
            const auto physical = rom_task_.source & 0x3FFFFFFFu;
            if (rom_task_.length == 0 || (rom_task_.length & 1u) || physical > mem1.size() ||
                rom_task_.length > mem1.size() - physical) return false;
            rom_task_.entry = static_cast<uint16_t>(value);
            rom_task_ready_ = !start_task(rom_task_.entry);
            break;
        }
        }
        rom_parameter_ = 0;
        return true;
    }

    bool transfer_aram(uint32_t count, std::span<uint8_t> mem1) {
        const auto length = count & kDmaAddress;
        if (main_address_ > mem1.size() || length > mem1.size() - main_address_) return false;
        const bool from_aram = (count & kFromAram) != 0;
        if (length) {
            if (aram_.empty()) aram_.resize(kAramBytes);
            auto main = mem1.subspan(main_address_, length);
            auto offset = aram_address_ & (kAramBytes - 1u);
            while (!main.empty()) {
                const auto n = std::min(main.size(), aram_.size() - offset);
                auto* aram = aram_.data() + offset;
                if (from_aram) std::copy_n(aram, n, main.data());
                else std::copy_n(main.data(), n, aram);
                main = main.subspan(n);
                offset = 0;
            }
        }
        if (!from_aram && main_address_ == kBootstrapAddress && aram_address_ == 0 &&
            length == kBootstrapBytes && (control_ & kRomSelected) && (control_ & kHalt))
            bootstrap_uploads_ = std::min(bootstrap_uploads_ + 1, 2u);
        main_address_ = (main_address_ + length) & kDmaAddress;
        aram_address_ = (aram_address_ + length) & kDmaAddress;
        count_ = count & kFromAram;
        control_ |= kAramInterrupt;
        return true;
    }

public:
    BootDsp() {
        core_.user = this;
        core_.memory = [](void* user, uint32_t address, uint32_t length) {
            return static_cast<BootDsp*>(user)->dsp_memory(address, length);
        };
        core_.irq = [](void* user) { static_cast<BootDsp*>(user)->control_ |= kDspInterrupt; };
    }

    void set_programs(std::span<const dsp::Program> programs, void (*fatal)(void*, const char*)) {
        programs_ = programs;
        core_.fatal = fatal;
    }

    void set_audio_sink(void* context, AudioSink sink) {
        audio_context_ = context;
        audio_sink_ = sink;
    }

    void advance_audio(uint64_t now, uint32_t rate) {
        now_ = now;
        audio_rate_ = rate;
        if (!(audio_control_ & kAudioEnable)) return;
        const auto duration = audio_duration();
        if (now - audio_start_ < duration) return;
        audio_start_ += duration;
        audio_blocks_ = audio_control_ & kAudioBlockCount;
        if (!valid_audio_range(audio_blocks_)) core_.die("invalid audio DMA reload at %08X", audio_source_);
        submit_audio();
        const auto next_duration = audio_duration();
        audio_start_ = now - ((now - audio_start_) % next_duration);
        control_ |= kAudioInterrupt;
    }

    void request_stop() { core_.stop.store(true, std::memory_order_relaxed); }

    const Task* boot_task() const { return rom_task_ready_ ? &rom_task_ : nullptr; }

    bool interrupt_pending() const { return pending_interrupts() != 0; }

    uint16_t pending_interrupts() const {
        return static_cast<uint16_t>(control_ & (control_ >> 1) & kInterruptFlags);
    }

    std::optional<uint32_t> read(uint32_t offset, unsigned size) {
        if (size == 4) {
            switch (offset) {
            case 0x20: return main_address_;
            case 0x24: return aram_address_;
            case 0x28: return count_;
            default: return std::nullopt;
            }
        }
        if (size != 2) return std::nullopt;
        switch (offset) {
        case 0x00: return core_.cpu_mail.load() >> 16;
        case 0x04: return (core_.program ? core_.dsp_mail.load() : outgoing_mail_) >> 16;
        case 0x06: {
            if (core_.program) {
                const auto mail = core_.dsp_mail.fetch_and(0x7FFFFFFFu);
                core_.run();
                return mail & 0xFFFFu;
            }
            const auto data = static_cast<uint16_t>(outgoing_mail_);
            outgoing_mail_ = 0;
            return data;
        }
        case 0x0A:
            if (!core_.program) return control_;
            return (control_ & ~(kHalt | kAssertInterrupt)) |
                   (core_.halted ? kHalt : 0u) | (core_.ext_int ? kAssertInterrupt : 0u);
        case 0x12: return aram_info_;
        case 0x16: return aram_mode_ | 1u; // Ready.
        case 0x1A: return aram_refresh_;
        case 0x20: return main_address_ >> 16;
        case 0x22: return main_address_ & 0xFFFFu;
        case 0x24: return aram_address_ >> 16;
        case 0x26: return aram_address_ & 0xFFFFu;
        case 0x28: return count_ >> 16;
        case 0x2A: return count_ & 0xFFFFu;
        case 0x30: return audio_source_ >> 16;
        case 0x32: return audio_source_ & 0xFFFFu;
        case 0x36: return audio_control_;
        case 0x3A: {
            if (!(audio_control_ & kAudioEnable)) return 0u;
            const auto played = (now_ - audio_start_) * audio_rate_ / (8u * kGameCubeTimeBase);
            return played + 1 < audio_blocks_ ? static_cast<uint32_t>(audio_blocks_ - played - 1) : 0u;
        }
        default: return std::nullopt;
        }
    }

    bool write(uint32_t offset, unsigned size, uint32_t value, std::span<uint8_t> mem1) {
        if (!mem1.empty()) mem1_ = mem1;
        if (size == 4) {
            switch (offset) {
            case 0x20: main_address_ = value & kDmaAddress; return true;
            case 0x24: aram_address_ = value & kDmaAddress; return true;
            case 0x28: return transfer_aram(value, mem1);
            default: return false;
            }
        }
        if (size != 2) return false;
        const auto word = static_cast<uint16_t>(value);
        switch (offset) {
        case 0x00: incoming_mail_high_ = word; return true;
        case 0x02: return write_mail((uint32_t{incoming_mail_high_} << 16) | word, mem1);
        case 0x0A: return write_control(word);
        case 0x12: aram_info_ = word; return true;
        case 0x16: aram_mode_ = word; return true;
        case 0x1A: aram_refresh_ = word; return true;
        case 0x20: main_address_ = ((value << 16) | (main_address_ & 0xFFFFu)) & kDmaAddress; return true;
        case 0x22: main_address_ = ((main_address_ & 0xFFFF0000u) | word) & kDmaAddress; return true;
        case 0x24: aram_address_ = ((value << 16) | (aram_address_ & 0xFFFFu)) & kDmaAddress; return true;
        case 0x26: aram_address_ = ((aram_address_ & 0xFFFF0000u) | word) & kDmaAddress; return true;
        case 0x28: count_ = (value << 16) & (kFromAram | kDmaAddress); return true;
        case 0x2A: return transfer_aram((count_ & 0xFFFF0000u) | word, mem1);
        case 0x30: audio_source_ = (audio_source_ & 0xFFFFu) | (uint32_t{word & 0x1FFFu} << 16); return true;
        case 0x32: audio_source_ = (audio_source_ & 0xFFFF0000u) | (word & 0xFFE0u); return true;
        case 0x36: return write_audio_control(word);
        default: return false;
        }
    }
};

} // namespace qilin
