#include "boot_mmio.hpp"

#include <array>
#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* description) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", description);
    ++failures;
}
}

int main() {
    qilin::BootMmio mmio;
    constexpr uint32_t pi_cause = 0xCC003000u;
    constexpr uint32_t pi_mask = 0xCC003004u;
    constexpr uint32_t mi_mask = 0xCC00401Cu;
    constexpr uint32_t dsp_control = 0xCC00500Au;
    constexpr uint32_t ai_control = 0xCC006C00u;

    check(mmio.read(pi_cause, 4) == 0x10100u, "PI starts with VI pending and reset released");
    check(mmio.write(pi_cause, 4, 0x10100u) && mmio.read(pi_cause, 4) == 0x10000u,
          "PI cause acknowledge clears VI and preserves reset-button state");
    check(mmio.read(pi_mask, 4) == 0u, "PI starts masked");
    check(mmio.write(pi_mask, 4, 0xABCD00F0u), "PI mask accepts a word write");
    check(mmio.read(pi_mask, 4) == 0xABCD00F0u && mmio.read(pi_mask, 2) == 0xABCDu &&
              mmio.read(pi_mask + 2, 2) == 0xF0u, "PI word and big-endian halfword reads agree");
    check(!mmio.write(pi_mask, 2, 0u) && !mmio.read(pi_mask + 1, 2), "PI rejects invalid widths and alignment");

    check(mmio.read(mi_mask, 2) == 0u, "MI mask starts clear");
    check(mmio.write(mi_mask, 2, 0x13u) && mmio.read(mi_mask, 2) == 0x13u, "MI mask keeps halfword writes");
    check(!mmio.read(mi_mask, 4) && !mmio.write(mi_mask, 4, 0u), "MI mask requires a halfword");

    check(mmio.read(dsp_control, 2) == 0x804u, "DSP starts halted in ROM");
    check(mmio.write(dsp_control, 2, 0x9FCu) && mmio.read(dsp_control, 2) == 0x954u,
          "DSP retains interrupt enables and acknowledges flags");
    check(!mmio.write(dsp_control, 2, 0x800u) && !mmio.write(dsp_control, 2, 0x805u) &&
              mmio.read(dsp_control, 2) == 0x954u, "DSP start and reset writes leave the probe state untouched");

    check(mmio.read(ai_control, 4) == 0x42u, "AI starts stopped with its default rates");
    check(mmio.write(ai_control, 4, 0x7Eu) && mmio.read(ai_control, 4) == 0x56u,
          "AI retains settings while interrupt acknowledge and sample reset read clear");
    check(!mmio.write(ai_control, 4, 1u) && mmio.read(ai_control, 4) == 0x56u, "AI rejects streaming");
    constexpr uint32_t exi0 = 0xCC006800u, exi1 = 0xCC006814u, exi2 = 0xCC006828u;
    check(mmio.read(exi0, 4) == 0x800u && mmio.read(exi1, 4) == 0x880u && mmio.read(exi2, 4) == 0u,
          "EXI starts with empty slots and separate channel status");
    check(mmio.write(exi0, 4, 0x400u) && mmio.read(pi_cause, 4) == 0x10010u,
          "EXI raises PI for an enabled pending external event");
    check(mmio.write(exi0, 4, 0x3FFFu) && mmio.read(exi0, 4) == 0x27F5u &&
              mmio.read(pi_cause, 4) == 0x10000u, "EXI acknowledges flags and preserves only channel 0 settings");
    check(mmio.write(exi1, 4, 0x3FFFu) && mmio.read(exi1, 4) == 0x7F5u &&
              mmio.write(exi2, 4, 0x3FFFu) && mmio.read(exi2, 4) == 0x3F5u,
          "EXI limits settings to those available on each channel");
    check(!mmio.read(exi1, 2) && !mmio.write(exi1, 2, 0u) && !mmio.read(exi0 + 1, 4),
          "EXI channel status requires aligned word transfers");
    check(mmio.read(exi0 + 0xC, 4) == 0u && mmio.read(exi1 + 0xC, 4) == 0u &&
              mmio.read(exi2 + 0xC, 4) == 0u, "all EXI transfers start idle");
    check(mmio.write(exi1 + 0xC, 4, 0xFEu) && mmio.read(exi1 + 0xC, 4) == 0x3Eu &&
              mmio.read(exi0 + 0xC, 4) == 0u, "EXI keeps idle settings per channel and masks reserved bits");
    check(mmio.write(exi0, 4, 0x204u) && mmio.write(exi0 + 0x10, 4, 0xDEADBEEFu) &&
              mmio.write(exi0 + 0xC, 4, 0x35u) && mmio.read(exi0 + 0x10, 4) == 0xDEADBEEFu,
          "an immediate write to the empty expansion slot keeps the data latch");
    check(mmio.read(exi0 + 0xC, 4) == 0x34u && mmio.read(exi0, 4) == 0x20Cu &&
              mmio.read(pi_cause, 4) == 0x10010u, "empty-slot completion clears start and raises the enabled interrupt");
    check(mmio.write(exi0, 4, 0x20Cu) && mmio.read(pi_cause, 4) == 0x10000u &&
              mmio.write(exi0 + 0xC, 4, 0x31u) && mmio.read(exi0 + 0x10, 4) == 0u, "empty-slot reads return zero");
    check(!mmio.write(exi0 + 0xC, 4, 3u) && mmio.read(exi0 + 0xC, 4) == 0x30u,
          "empty-slot DMA stays unhandled and leaves the channel idle");
    check(mmio.write(exi0, 4, 0x100u) && !mmio.write(exi0 + 0xC, 4, 1u),
          "the IPL device rejects an immediate read without a command");
    std::array<uint8_t, 128> mem1;
    mem1.fill(0xA5u);
    check(mmio.write(exi0 + 0x10, 4, 0xA0000100u) && !mmio.write(exi0 + 0xC, 4, 0x35u) &&
              mmio.write(exi0 + 0x10, 4, 0x20000100u) && mmio.write(exi0 + 0xC, 4, 0x35u),
          "the IPL accepts the SRAM read command and rejects writes");
    check(mmio.write(exi0 + 8, 4, 64u) && mmio.write(exi0 + 4, 4, 96u) &&
              !mmio.write(exi0 + 0xC, 4, 3u, mem1) && mem1[96] == 0xA5u,
          "an out-of-range SRAM transfer leaves MEM1 untouched");
    check(mmio.write(exi0 + 4, 4, 32u) && mmio.read(exi0 + 4, 4) == 32u &&
              mmio.write(exi0 + 0xC, 4, 3u, mem1) && mmio.read(exi0 + 0xC, 4) == 2u &&
              mem1[31] == 0xA5u && mem1[32] == 0 && mem1[33] == 4 && mem1[34] == 0xFFu &&
              mem1[35] == 0xF8u && mem1[51] == 4 && mem1[95] == 0 && mem1[96] == 0xA5u,
          "SRAM DMA copies the settings and checksums and completes within the requested MEM1 range");
    check(mmio.write(exi0, 4, 0u) && mmio.write(exi0, 4, 0x100u) &&
              !mmio.write(exi0 + 0xC, 4, 3u, mem1), "reselecting the IPL clears the previous command");
    constexpr uint32_t di_config = 0xCC006024u;
    check(mmio.read(di_config, 4) == 1u && !mmio.read(di_config, 2) && !mmio.write(di_config, 4, 0u),
          "DI configuration is a read-only retail boot word");

    constexpr uint32_t vi_clock = 0xCC00206Cu;
    check(mmio.read(vi_clock, 2) == 1u, "VI starts with the NTSC 54 MHz clock selected");
    check(mmio.write(vi_clock, 2, 0xFFFEu) && mmio.read(vi_clock, 2) == 0u &&
              !mmio.read(vi_clock, 4) && !mmio.write(vi_clock, 4, 1u), "VI clock keeps its select bit on halfword writes");

    constexpr uint32_t si_poll = 0xCC006430u, si_control = 0xCC006434u, si_status = 0xCC006438u;
    constexpr uint32_t si_buffer = 0xCC006480u;
    check(mmio.read(si_poll, 4) == 0x01EC0000u && mmio.write(si_poll, 4, 0xFDEC0200u) &&
              mmio.read(si_poll, 4) == 0x01EC0200u, "SI poll keeps its timing and masks reserved bits");
    check(mmio.write(si_buffer, 4, 0x12345678u) && mmio.write(si_buffer + 2, 2, 0x9ABCu) &&
              mmio.read(si_buffer, 4) == 0x12349ABCu && mmio.read(si_buffer, 2) == 0x1234u &&
              mmio.read(si_buffer + 2, 2) == 0x9ABCu, "SI buffer shares big-endian word and halfword accesses");
    check(mmio.write(si_buffer + 126, 2, 0x4321u) && mmio.read(si_buffer + 124, 4) == 0x4321u &&
              !mmio.read(si_buffer + 128, 2) && !mmio.write(si_buffer + 126, 4, 0u) &&
              !mmio.write(si_buffer + 1, 2, 0u), "SI buffer enforces its alignment and bounds");
    check(mmio.write(si_control, 4, 0x40010305u) && mmio.read(si_control, 4) == 0xE0010304u &&
              mmio.read(si_status, 4) == 0x00000800u && mmio.read(pi_cause, 4) == 0x10008u &&
              mmio.read(si_buffer, 4) == 0x12349ABCu,
          "SI port 2 completes with no response, leaves the buffer intact, and asserts PI");
    check(mmio.write(si_control, 4, 0xC0000000u) && mmio.read(si_control, 4) == 0x60000000u &&
              mmio.read(pi_cause, 4) == 0x10000u && mmio.read(si_status, 4) == 0x800u,
          "acknowledging SI completion leaves the no-response status latched");
    check(mmio.write(si_control, 4, 0x00010301u) && mmio.read(si_control, 4) == 0xA0010300u &&
              mmio.read(si_status, 4) == 0x08000800u && mmio.read(pi_cause, 4) == 0x10000u,
          "SI completion stays pending while masked and tracks the two ports separately");
    check(mmio.write(si_status, 4, 0x800u) && mmio.read(si_status, 4) == 0x08000000u &&
              !mmio.write(si_control, 2, 0u), "SI status acknowledges only the requested errors");
    return failures != 0;
}
