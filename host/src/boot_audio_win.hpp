#pragma once

#include <windows.h>
#include <mmsystem.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace qilin {

class BootWindowsAudio {
    struct Packet {
        WAVEHDR header{};
        std::vector<uint8_t> pcm;
    };
    HWAVEOUT output_ = nullptr;
    std::array<Packet, 8> packets_;
    uint32_t rate_ = 0;
    MMRESULT last_error_ = MMSYSERR_NOERROR;
    uint64_t submitted_frames_ = 0;

    void close() {
        if (!output_) return;
        waveOutReset(output_);
        for (auto& packet : packets_) {
            if (packet.header.dwFlags & WHDR_PREPARED)
                waveOutUnprepareHeader(output_, &packet.header, sizeof(WAVEHDR));
            packet.header = {};
        }
        waveOutClose(output_);
        output_ = nullptr;
    }

public:
    BootWindowsAudio() = default;
    BootWindowsAudio(const BootWindowsAudio&) = delete;
    BootWindowsAudio& operator=(const BootWindowsAudio&) = delete;
    ~BootWindowsAudio() { close(); }

    void submit(std::span<const uint8_t> guest, uint32_t rate) {
        if (rate_ != rate) {
            close();
            rate_ = rate;
            const WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, rate, rate * 4, 4, 16, 0};
            last_error_ = waveOutOpen(&output_, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
            if (last_error_ != MMSYSERR_NOERROR) output_ = nullptr;
        }
        if (!output_) return;
        for (auto& packet : packets_) {
            if ((packet.header.dwFlags & WHDR_PREPARED) &&
                waveOutUnprepareHeader(output_, &packet.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) continue;
            packet.pcm.resize(guest.size());
            for (std::size_t i = 0; i + 3 < guest.size(); i += 4) {
                // The DMA queue holds big-endian right/left samples. WinMM
                // expects little-endian left/right signed PCM.
                packet.pcm[i] = guest[i + 3];
                packet.pcm[i + 1] = guest[i + 2];
                packet.pcm[i + 2] = guest[i + 1];
                packet.pcm[i + 3] = guest[i];
            }
            packet.header = {};
            packet.header.lpData = reinterpret_cast<char*>(packet.pcm.data());
            packet.header.dwBufferLength = static_cast<DWORD>(packet.pcm.size());
            last_error_ = waveOutPrepareHeader(output_, &packet.header, sizeof(WAVEHDR));
            if (last_error_ == MMSYSERR_NOERROR)
                last_error_ = waveOutWrite(output_, &packet.header, sizeof(WAVEHDR));
            if (last_error_ == MMSYSERR_NOERROR) submitted_frames_ += guest.size() / 4;
            return;
        }
    }

    uint64_t submitted_frames() const { return submitted_frames_; }
    MMRESULT last_error() const { return last_error_; }
};

} // namespace qilin
