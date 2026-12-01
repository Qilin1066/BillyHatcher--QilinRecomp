// billyhatcher_dsp_dma_test: the DSP's DMA between main memory (big-endian) and its data memory
// (dsp_core.cpp's Core::dma, which turns four words round at a time) against a word-by-word
// reference, both ways, for every length up to 70 words and at odd places. No game data.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "dsp_core.hpp"

namespace {

std::vector<uint8_t> g_main(0x10000);

void fail(const char* what, unsigned words, unsigned at) {
    std::fprintf(stderr, "billyhatcher_dsp_dma_test: %s (%u words at %04X)\n", what, words, at);
    std::exit(1);
}

}  // namespace

int main() {
    auto core = std::make_unique<qilin::dsp::Core>();
    qilin::dsp::Core& c = *core;
    c.memory = [](void*, uint32_t address, uint32_t bytes) { return address + bytes <= g_main.size() ? g_main.data() + address : nullptr; };
    c.fatal = [](void*, const char* m) {
        std::fprintf(stderr, "billyhatcher_dsp_dma_test: %s\n", m);
        std::exit(1);
    };
    uint32_t seed = 12345;
    const auto next = [&] { return seed = seed * 1664525u + 1013904223u; };
    for (unsigned words = 0; words <= 70; ++words) {
        for (unsigned at : {0x000u, 0x001u, 0x3A7u, 0x1000u - 70u}) {
            const uint32_t address = 0x100 + 2 * (next() & 0x3FF);
            const auto start = [&](unsigned control) {
                c.ifx[0xC9] = static_cast<uint16_t>(control);
                c.ifx[0xCD] = static_cast<uint16_t>(at);
                c.ifx[0xCE] = static_cast<uint16_t>(address >> 16), c.ifx[0xCF] = static_cast<uint16_t>(address);
                c.ifx[0xCB] = static_cast<uint16_t>(words * 2);
                c.dma();
            };
            // In: main memory to data memory; the words either side stay as they were.
            for (auto& b : g_main) b = static_cast<uint8_t>(next() >> 24);
            for (auto& w : c.dram) w = static_cast<uint16_t>(next() >> 16);
            std::vector<uint16_t> before(c.dram, c.dram + 0x1000);
            start(0);
            for (unsigned i = 0; i < 0x1000; ++i) {
                const bool inside = i >= at && i < at + words;
                const unsigned b = address + 2 * (i - at);
                const uint16_t want = inside ? static_cast<uint16_t>((g_main[b] << 8) | g_main[b + 1]) : before[i];
                if (c.dram[i] != want) fail("a DMA into data memory went wrong", words, at);
            }
            // Out: data memory to main memory.
            for (auto& w : c.dram) w = static_cast<uint16_t>(next() >> 16);
            const std::vector<uint8_t> main_before = g_main;
            start(1);
            for (unsigned b = 0; b < g_main.size(); ++b) {
                const bool inside = b >= address && b < address + 2 * words;
                const uint16_t w = inside ? c.dram[at + (b - address) / 2] : 0;
                const uint8_t want = inside ? static_cast<uint8_t>((b - address) % 2 ? w : w >> 8) : main_before[b];
                if (g_main[b] != want) fail("a DMA out of data memory went wrong", words, at);
            }
        }
    }
    std::printf("billyhatcher_dsp_dma_test: passed\n");
    return 0;
}
