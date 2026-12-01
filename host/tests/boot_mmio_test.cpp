#include "boot_mmio.hpp"

#include <array>
#include <cstdio>
#include <vector>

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

    constexpr uint32_t depth_xy = 0xC85222E0u;
    check(!mmio.read(depth_xy, 4), "EFB depth needs a renderer");
    mmio.set_efb_depth_reader(nullptr, [](void*, uint32_t x, uint32_t y) { return (y << 12) | x; });
    check(mmio.read(depth_xy, 4) == 0x1220B8u, "EFB depth address decodes x and y");
    check(!mmio.read(depth_xy + 1, 4) && !mmio.read(depth_xy, 2) &&
          !mmio.read(depth_xy - 0x400000u, 4) && !mmio.write(depth_xy, 4, 0u),
          "EFB depth readback accepts only aligned depth words");

    check(mmio.read(pi_cause, 4) == 0x10000u, "PI starts with reset released");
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
    check(mmio.write(0xCC004020u, 2, 0u) && mmio.read(0xCC004020u, 2) == 0u &&
              mmio.write(0xCC004010u, 2, 0xFFu) && mmio.read(0xCC004010u, 2) == 0xFFu &&
              !mmio.write(0xCC004010u, 2, 0u), "MI accepts the unprotected configuration reached at startup");

    check(mmio.read(dsp_control, 2) == 0x804u, "DSP starts halted in ROM");
    check(mmio.write(dsp_control, 2, 0x9FCu) && mmio.read(dsp_control, 2) == 0x954u,
          "DSP retains interrupt enables and acknowledges flags");
    check(!mmio.write(dsp_control, 2, 0x801u) && !mmio.write(dsp_control, 2, 4u) &&
              mmio.read(dsp_control, 2) == 0x954u, "DSP rejects reset while running and an early bootstrap selection");
    check(mmio.write(dsp_control, 2, 0x805u) && mmio.read(dsp_control, 2) == 0x804u,
          "the DSP reset bit clears on completion");
    constexpr uint32_t aram_info = 0xCC005012u, aram_mode = 0xCC005016u;
    constexpr uint32_t aram_main = 0xCC005020u, aram_address = 0xCC005024u, aram_count = 0xCC005028u;
    check(mmio.write(aram_info, 2, 67u) && mmio.read(aram_info, 2) == 67u &&
              mmio.read(aram_mode, 2) == 1u, "ARAM configuration reports ready");
    std::array<uint8_t, 128> aram_mem1{};
    for (std::size_t i = 0; i < 64; ++i) aram_mem1[i] = static_cast<uint8_t>(i + 1);
    check(mmio.write(dsp_control, 2, 0x844u) && mmio.write(aram_main, 4, 0u) &&
              mmio.write(aram_address, 4, 0x00FFFFE0u) && mmio.write(aram_count, 4, 64u, aram_mem1) &&
              mmio.read(aram_main, 4) == 64u && mmio.read(aram_address, 4) == 0x01000020u &&
              mmio.read(aram_count, 4) == 0u && mmio.read(pi_cause, 4) == 0x10040u,
          "ARAM write wraps the installed memory, updates registers, and signals completion");
    check(mmio.write(dsp_control, 2, 0x864u) && mmio.read(pi_cause, 4) == 0x10000u,
          "acknowledging ARAM completion drops the DSP interrupt");
    check(mmio.write(aram_main + 2, 2, 128u) && !mmio.write(aram_count, 4, 0x80000040u, aram_mem1) &&
              mmio.read(aram_main, 4) == 128u && mmio.read(aram_count, 4) == 0u,
          "a failed ARAM transfer preserves its address and count registers");
    check(mmio.write(aram_main, 4, 64u) && mmio.write(aram_address, 4, 0x00FFFFE0u) &&
              mmio.write(aram_count, 2, 0x8000u) && mmio.write(aram_count + 2, 2, 64u, aram_mem1) &&
              std::equal(aram_mem1.begin(), aram_mem1.begin() + 64, aram_mem1.begin() + 64),
          "ARAM read returns the same bytes through the split count registers");
    check(mmio.write(dsp_control, 2, 0x824u), "clear ARAM completion before startup handshake");

    std::vector<uint8_t> dsp_boot_mem1(0x01000020u);
    for (unsigned upload = 0; upload < 2; ++upload) {
        check(mmio.write(aram_main, 4, 0x01000000u) && mmio.write(aram_address, 4, 0u) &&
                  mmio.write(aram_count, 4, 32u, dsp_boot_mem1), "DSP bootstrap transfers fit in MEM1");
    }
    constexpr uint32_t dsp_mail = 0xCC005004u;
    check(mmio.write(dsp_control, 2, 0x24u) && mmio.read(dsp_mail, 2) == 0u &&
              mmio.write(dsp_control, 2, 0u) && mmio.read(dsp_mail, 2) == 0x8054u &&
              mmio.read(dsp_mail + 2, 2) == 0x4348u && mmio.read(dsp_mail, 2) == 0u,
          "DSP bootstrap responds once after leaving halt and mailbox reads consume it");
    check(mmio.write(dsp_control, 2, 0u) && mmio.read(dsp_mail, 2) == 0u,
          "repeated DSP control writes do not deliver another bootstrap response");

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
    constexpr uint32_t western_font_command = 0x07F3C000u;
    check(mmio.write(exi0 + 0x10, 4, western_font_command) && !mmio.write(exi0 + 0xC, 4, 0x35u),
          "a missing Western font leaves the EXI command unhandled");
    constexpr std::array<uint8_t, 6> font_bytes{'Y', 'a', 'y', '0', 0x3C, 0x7E};
    mmio.set_western_font(font_bytes);
    check(mmio.write(exi0 + 0xC, 4, 0x35u) && mmio.write(exi0 + 0xC, 4, 0x31u) &&
              mmio.read(exi0 + 0x10, 4) == 0x59617930u,
          "the IPL font command supports big-endian immediate reads");
    mem1.fill(0xA5u);
    check(mmio.write(exi0 + 4, 4, 64u) && mmio.write(exi0 + 8, 4, 32u) &&
              mmio.write(exi0 + 0xC, 4, 3u, mem1) &&
              mem1[63] == 0xA5u && mem1[64] == 0x3C && mem1[65] == 0x7E && mem1[66] == 0 &&
              mem1[95] == 0 && mem1[96] == 0xA5u,
          "IPL font DMA continues at the previous cursor and zero-fills the unused ROM bytes");
    check(mmio.write(exi0, 4, 0u) && mmio.write(exi0, 4, 0x100u) &&
              mmio.write(exi0 + 0x10, 4, 0x07FFFFC0u) && mmio.write(exi0 + 0xC, 4, 0x35u) &&
              !mmio.write(exi0 + 0xC, 4, 3u, mem1) && mmio.write(exi0 + 0xC, 4, 1u) &&
              !mmio.write(exi0 + 0xC, 4, 1u),
          "a transfer cannot cross the Western font window or advance its cursor on failure");

    constexpr uint32_t pe_control = 0xCC00100Au, pe_token = 0xCC00100Eu, gx_pipe = 0xCC008000u;
    qilin::BootMmio pe;
    check(pe.write(0xCC003010u, 4, 32u) && pe.write(0xCC000002u, 2, 0x11u) &&
              pe.write(pi_mask, 4, 0x600u) && pe.write(pe_control, 2, 2u),
          "enable only draw completion at the Pixel Engine");
    auto bp_burst = [&](uint32_t word) {
        if (!pe.write(gx_pipe, 4, word, mem1)) return false;
        for (unsigned i = 1; i < 8; ++i)
            if (!pe.write(gx_pipe, 4, 0, mem1)) return false;
        return true;
    };
    check(bp_burst(0x61470012u) && pe.read(pe_token, 2) == 0x1200u && !pe.pending_os_interrupts(),
          "an ordinary GX token updates its ID without an interrupt");
    check(bp_burst(0x61480034u) && pe.read(pe_token, 2) == 0x3400u &&
              pe.read(pe_control, 2) == 6u && !pe.pending_os_interrupts(),
          "a masked PE token interrupt latches pending status");
    check(bp_burst(0x61450000u) && !pe.pending_os_interrupts(), "an invalid draw-completion value raises no interrupt");
    // The low byte of the BP value is the fifth FIFO byte.
    check(pe.write(gx_pipe, 4, 0x61450000u, mem1) && pe.write(gx_pipe, 4, 0x02000000u, mem1),
          "queue GX draw completion value 2");
    for (unsigned i = 2; i < 8; ++i) check(pe.write(gx_pipe, 4, 0, mem1), "flush draw completion");
    check(pe.read(pe_control, 2) == 14u && pe.pending_os_interrupts() == 0x1000u,
          "GX draw completion raises SDK IRQ 19");
    check(pe.write(pe_control, 2, 0xBu) && pe.pending_os_interrupts() == 0x2000u &&
              pe.write(pe_control, 2, 7u) && !pe.pending_os_interrupts(),
          "PE acknowledges token and finish separately and maps token to SDK IRQ 18");

    constexpr uint32_t di_config = 0xCC006024u;
    check(mmio.read(di_config, 4) == 1u && !mmio.read(di_config, 2) && !mmio.write(di_config, 4, 0u),
          "DI configuration is a read-only retail boot word");

    constexpr uint32_t vi_clock = 0xCC00206Cu;
    check(mmio.read(vi_clock, 2) == 1u, "VI starts with the NTSC 54 MHz clock selected");
    check(mmio.write(vi_clock, 2, 0xFFFEu) && mmio.read(vi_clock, 2) == 0u &&
              mmio.read(vi_clock, 4) == 0u && !mmio.write(vi_clock, 4, 1u), "VI clock keeps its select bit on halfword writes");

    constexpr uint32_t vi = 0xCC002000u;
    check(mmio.read(vi, 4) == 0x00060001u && mmio.read(vi + 0x2C, 4) == 0x00010001u &&
              !mmio.write(vi + 0x2C, 2, 1u), "VI starts in NTSC with a read-only beam position");
    check(mmio.write(vi + 0x1C, 2, 0x9123u) && mmio.write(vi + 0x1E, 2, 0x4567u) &&
              mmio.read(vi + 0x1C, 4) == 0x81234567u, "VI framebuffer readback reflects page-offset reset");
    check(!mmio.scanout_address() && mmio.write(vi, 2, 0x0F06u) &&
              mmio.scanout_address() == 0x234567u &&
              mmio.write(vi + 0x1C, 2, 0x1302u) && mmio.write(vi + 0x1E, 2, 0x1000u) &&
              mmio.scanout_address() == 0x420000u,
          "VI reports visible top-field addresses in byte and 32-byte units");
    check(mmio.write(vi + 0x30, 2, 0x9107u) && mmio.read(pi_cause, 4) == 0x10100u &&
              mmio.write(vi + 2, 2, 3u) && mmio.read(vi + 2, 2) == 1u &&
              mmio.read(vi + 0x30, 4) == 0u && mmio.read(pi_cause, 4) == 0x10000u,
          "VI reset clears the interrupt state and its PI line");
    qilin::BootMmio timed_vi;
    check(timed_vi.write(vi + 0x06, 2, 4u) && timed_vi.write(vi + 0x30, 2, 2u) &&
              timed_vi.write(vi + 0x32, 2, 5u) && timed_vi.write(pi_mask, 4, 0x100u),
          "configure a display compare at line 2, horizontal sample 5");
    timed_vi.tick(100u);
    timed_vi.tick(117u);
    check(timed_vi.read(vi + 0x2C, 4) == 0x00020004u && timed_vi.read(vi + 0x30, 2) == 2u,
          "the beam approaches the comparator without raising it early");
    timed_vi.tick(118u);
    check(timed_vi.read(vi + 0x2C, 4) == 0x00020005u && timed_vi.read(vi + 0x30, 2) == 0x8002u &&
              timed_vi.pending_os_interrupts() == 0,
          "crossing a masked VI comparator latches status without asserting PI");
    check(timed_vi.write(vi + 0x30, 2, 0x9002u) && timed_vi.pending_os_interrupts() == 0x80u &&
              timed_vi.write(vi + 0x30, 2, 0x1002u) && timed_vi.pending_os_interrupts() == 0,
          "enabling and acknowledging a VI comparator updates guest IRQ 24");
    timed_vi.tick(118u + 6300u);
    check(timed_vi.read(vi + 0x2C, 4) == 0x00020005u && timed_vi.pending_os_interrupts() == 0x80u,
          "jumping a complete frame preserves beam phase and reasserts the comparator");
    check(timed_vi.write(vi + 2, 2, 2u), "disable and reset VI");
    timed_vi.tick(12800u);
    check(timed_vi.read(vi + 0x2C, 4) == 0x00010001u && timed_vi.pending_os_interrupts() == 0,
          "a disabled VI leaves the beam parked and its compare interrupts cleared");
    check(mmio.write(ai_control + 4, 4, 0xFFFF1234u) && mmio.read(ai_control + 4, 4) == 0x1234u &&
              mmio.write(ai_control + 8, 4, 42u) && mmio.read(ai_control + 8, 4) == 42u &&
              mmio.write(ai_control + 0x0C, 4, 123u) && mmio.write(ai_control, 4, 0x62u) &&
              mmio.read(ai_control + 8, 4) == 0u && mmio.read(ai_control + 0x0C, 4) == 123u,
          "AI retains stereo volume and the comparator and resets the idle sample counter");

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
    check(mmio.write(pi_mask, 4, 0x8u), "enable the SI interrupt in PI");
    check(mmio.write(si_control, 4, 0x40010305u) && mmio.read(si_control, 4) == 0xE0010304u &&
              mmio.read(si_status, 4) == 0x00000800u && mmio.read(pi_cause, 4) == 0x10008u &&
              mmio.read(si_buffer, 4) == 0x12349ABCu && mmio.pending_os_interrupts() == 0x800u,
          "SI port 2 completes with no response, leaves the buffer intact, and asserts SDK IRQ 20");
    check(mmio.write(si_control, 4, 0xC0000000u) && mmio.read(si_control, 4) == 0x60000000u &&
              mmio.read(pi_cause, 4) == 0x10000u && mmio.read(si_status, 4) == 0x800u,
          "acknowledging SI completion leaves the no-response status latched");
    check(mmio.pending_os_interrupts() == 0, "acknowledging SI completion withdraws SDK IRQ 20");
    check(mmio.write(si_control, 4, 0x00010301u) && mmio.read(si_control, 4) == 0xA0010300u &&
              mmio.read(si_status, 4) == 0x08000800u && mmio.read(pi_cause, 4) == 0x10000u,
          "SI completion stays pending while masked and tracks the two ports separately");
    check(mmio.write(si_status, 4, 0x800u) && mmio.read(si_status, 4) == 0x08000000u &&
              !mmio.write(si_control, 2, 0u), "SI status acknowledges only the requested errors");

    constexpr uint32_t di = 0xCC006000u;
    check(mmio.read(0xCC003024u, 4) == 0u && !mmio.write(0xCC003024u, 4, 1u),
          "PI exposes a read-only cold-boot reset code");
    std::array<uint8_t, 128> disc_data;
    for (std::size_t i = 0; i < disc_data.size(); ++i) disc_data[i] = static_cast<uint8_t>(i + 3);
    std::array<uint8_t, 128> disc_mem1{};
    check(mmio.read(di + 4, 4) == 1u, "without a disc the drive cover reads open");
    mmio.set_disc_reader(&disc_data, [](const void* context, uint64_t offset, std::span<uint8_t> out) {
        const auto& bytes = *static_cast<const std::array<uint8_t, 128>*>(context);
        if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        return true;
    });
    check(mmio.read(di + 4, 4) == 0u && mmio.write(di, 4, 0x2Au), "a mounted disc closes the cover");
    const auto disc_dma = [&](uint32_t command, uint32_t word_offset, uint32_t disc_length, uint32_t address) {
        return mmio.write(di + 8, 4, command) && mmio.write(di + 0x0C, 4, word_offset) &&
               mmio.write(di + 0x10, 4, disc_length) && mmio.write(di + 0x14, 4, address) &&
               mmio.write(di + 0x18, 4, 32u) && mmio.write(di + 0x1C, 4, 3u, disc_mem1);
    };
    check(disc_dma(0x12000000u, 0u, 32u, 0x80000020u) &&
              disc_mem1[35] == 2 && disc_mem1[36] == 0x20u && disc_mem1[43] == 0u &&
              mmio.read(di + 0x14, 4) == 64u && mmio.read(di + 0x18, 4) == 0u &&
              mmio.read(di + 0x1C, 4) == 2u && mmio.read(pi_cause, 4) == 0x10004u,
          "DI inquiry writes its reply, ends DMA, and asserts PI when enabled");
    check(mmio.write(di, 4, 0x3Au) && mmio.read(pi_cause, 4) == 0x10000u,
          "acknowledging the DI completion drops its interrupt");
    check(disc_dma(0xA8000040u, 99u, 0, 0u) &&
              std::equal(disc_mem1.begin(), disc_mem1.begin() + 32, disc_data.begin()),
          "read-disc-ID always copies the first 32 bytes");
    check(disc_dma(0xA8000000u, 16u, 32u, 64u) &&
              std::equal(disc_mem1.begin() + 64, disc_mem1.begin() + 96, disc_data.begin() + 64),
          "sector DMA converts the source word offset to bytes");
    check(mmio.write(di, 4, 0x3Au) && !disc_dma(0xA8000000u, 16u, 32u, 128u) &&
              mmio.read(di, 4) == 0x2Au && disc_mem1[127] == 0u,
          "a DMA destination outside MEM1 stops without reporting completion");
    check(disc_dma(0xA8000000u, 32u, 32u, 96u) && mmio.read(di, 4) == 0x2Eu &&
              mmio.read(di + 0x18, 4) == 32u && disc_mem1[96] == 0u,
          "an out-of-range disc read sets the drive error and leaves DMA pending length intact");
    check(mmio.write(di, 4, 0x2Eu) && mmio.write(di + 8, 4, 0xE0000000u) &&
              mmio.write(di + 0x1C, 4, 1u) && mmio.read(di + 0x20, 4) == 0x031100u &&
              mmio.write(di + 0x1C, 4, 1u) && mmio.read(di + 0x20, 4) == 0u, "request error returns and clears the read error");

    qilin::BootMmio rom_mmio;
    std::array<uint8_t, 4> dsp_image{1, 2, 3, 4};
    const qilin::dsp::Program synthetic{qilin::dsp::ector_hash(dsp_image.data(), dsp_image.size()), 4u,
        [](qilin::dsp::Core& core) {
            core.dsp_mail = (uint32_t{core.iram[core.pc]} << 16) | 0xABCDu | 0x80000000u;
            core.halted = true;
        }, "synthetic"};
    rom_mmio.set_dsp_programs({&synthetic, 1}, nullptr);
    check(rom_mmio.write(dsp_control, 2, 0x800u) && rom_mmio.read(dsp_mail, 2) == 0x8071u &&
              rom_mmio.read(dsp_mail + 2, 2) == 0xFEEDu && rom_mmio.read(dsp_mail, 2) == 0u,
          "releasing halt publishes the DSP ROM greeting");
    const auto send_rom_mail = [&](uint32_t mail) {
        return rom_mmio.write(dsp_mail - 4, 2, mail >> 16, dsp_image) &&
               rom_mmio.write(dsp_mail - 2, 2, mail & 0xFFFFu, dsp_image);
    };
    check(send_rom_mail(0x80F3A001u) && send_rom_mail(0x80000000u) &&
              send_rom_mail(0x80F3A002u) && send_rom_mail(4u) &&
              send_rom_mail(0x80F3D001u) && send_rom_mail(1u) && !rom_mmio.boot_dsp_task() &&
              rom_mmio.read(dsp_mail, 2) == 0x8304u && rom_mmio.read(dsp_mail + 2, 2) == 0xABCDu,
          "the ROM launches the matching DSP program with big-endian IRAM and the requested entry");

    qilin::BootMmio audio;
    std::array<uint8_t, 128> audio_mem1{};
    audio_mem1[32] = 0x12;
    audio_mem1[96] = 0x56;
    struct CapturedAudio {
        unsigned buffers = 0;
        std::size_t bytes = 0;
        uint32_t rate = 0;
        uint8_t first = 0;
    } captured;
    audio.set_audio_sink(&captured, [](void* context, std::span<const uint8_t> samples, uint32_t rate) {
        auto& result = *static_cast<CapturedAudio*>(context);
        ++result.buffers;
        result.bytes = samples.size();
        result.rate = rate;
        result.first = samples[0];
    });
    constexpr uint32_t audio_source = 0xCC005030u, audio_control = 0xCC005036u, audio_left = 0xCC00503Au;
    audio.tick(1000u);
    check(audio.write(pi_mask, 4, 0x40u) && audio.write(dsp_control, 2, 0x814u) &&
              audio.write(audio_source + 2, 2, 32u) && audio.write(audio_control, 2, 0x8002u, audio_mem1) &&
              audio.read(audio_left, 2) == 1u && audio.pending_os_interrupts() == (0x80000000u >> 5),
          "audio DMA starts a valid two-block transfer and asks the guest for the next buffer");
    check(captured.buffers == 1 && captured.bytes == 64 && captured.rate == 32'000 && captured.first == 0x12,
          "audio sink receives the programmed source, block length and rate");
    check(audio.write(dsp_control, 2, 0x81Cu) && audio.pending_os_interrupts() == 0u,
          "the guest can acknowledge the first audio DMA interrupt");
    audio.tick(21'249u);
    check(audio.read(audio_left, 2) == 0u && audio.pending_os_interrupts() == 0u,
          "audio DMA does not complete before both blocks have elapsed");
    check(captured.buffers == 1 && audio.write(audio_source + 2, 2, 96u) &&
          audio.write(audio_control, 2, 0x8001u, audio_mem1), "latch the next audio source without replaying the live buffer");
    audio.tick(21'250u);
    check(audio.read(audio_left, 2) == 0u && audio.pending_os_interrupts() == (0x80000000u >> 5) &&
              captured.buffers == 2 && captured.bytes == 32 && captured.first == 0x56 &&
              !audio.write(audio_control, 2, 0x8000u, audio_mem1),
          "DMA completion reloads the buffer and raises an interrupt at the configured sample rate");
    qilin::BootMmio controller;
    std::optional<qilin::BootPad> pad{
        qilin::BootPad{.buttons = 0x1108, .stick_x = 135, .stick_y = 95,
                       .c_x = 192, .c_y = 64, .trigger_l = 64, .trigger_r = 128}};
    controller.set_controller_reader(&pad, [](void* context, unsigned port) -> std::optional<qilin::BootPad> {
        return port == 0 ? *static_cast<std::optional<qilin::BootPad>*>(context) : std::nullopt;
    });
    const auto command = [&](uint32_t word, unsigned length) {
        return controller.write(si_buffer, 4, word) && controller.write(si_control, 4, 0x00010001u | (length << 8));
    };
    check(command(0, 3) && controller.read(si_buffer, 4) == 0x09000000u &&
          controller.read(si_control, 4) == 0x80010300u, "SI status identifies a standard controller");
    check(command(0x41000000u, 10) && controller.read(si_buffer, 4) == 0x00008080u &&
          controller.read(si_buffer + 4, 4) == 0x80800000u, "SI origin returns centered sticks");
    check(command(0x40000000u, 8) && controller.read(si_buffer, 4) == 0x1188875Fu &&
          controller.read(si_buffer + 4, 4) == 0xC0404080u, "SI direct reports buttons, sticks and full triggers");

    constexpr uint32_t si_out0 = 0xCC006400u, si_hi0 = si_out0 + 4, si_lo0 = si_out0 + 8;
    check(controller.write(si_out0, 4, 0x00400100u) && controller.write(si_status, 4, 0x80000000u) &&
          controller.write(pi_mask, 4, 8u) && controller.write(si_control, 4, 0x88000000u) &&
          controller.write(si_poll, 4, 0x01EC0180u), "configure SI buffered controller polling and response IRQ");
    controller.tick(10);
    check(controller.read(si_status, 4) == 0x20000000u && controller.pending_os_interrupts() == 0x800u &&
          controller.read(si_hi0, 4) == 0x1188875Fu && controller.read(si_lo0, 4) == 0xC4408000u &&
          controller.pending_os_interrupts() == 0, "SI polling latches packed mode-one data until the guest reads it");
    pad.reset();
    controller.tick(1'000'000);
    check(controller.read(si_status, 4) == 0x08000000u && controller.read(si_hi0, 4) == 0xC0000000u,
          "SI polling replaces stale input when a controller disconnects");

    return failures != 0;
}
