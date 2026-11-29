#include "boot_mmio.hpp"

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
    check(!mmio.read(0xCC006800u, 4) && !mmio.write(0xCC006800u, 4, 0u), "unknown devices stay unhandled");
    return failures != 0;
}
