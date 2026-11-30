// Start the lifted entry point and report the first missing hardware operation.
#include "boot_mmio.hpp"
#include "command_line.hpp"
#include "dol.hpp"
#include "functions.hpp"
#include "path.hpp"
#include "qilin/disc/disc.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <print>
#include <span>
#include <thread>
#include <utility>

namespace {
qilin::BootMmio boot_mmio;

uint32_t read_boot_mmio(qilin::rt::Cpu& cpu, uint32_t address, unsigned size) {
    if (const auto value = boot_mmio.read(address, size)) return *value;
    qilin::rt::fatal(&cpu, "load of %u bytes from hardware register %08X: not handled", size, address);
}

void write_boot_mmio(qilin::rt::Cpu& cpu, uint32_t address, uint32_t value, unsigned size) {
    const std::span mem1{qilin::rt::guest_ptr(qilin::kMem1Base), qilin::kMem1Size};
    if (boot_mmio.write(address, size, value, mem1)) return;
    qilin::rt::fatal(&cpu, "store of %u bytes (%08X) to hardware register %08X: not handled", size, value, address);
}

void check_deadline(qilin::rt::Cpu& cpu) {
    if (qilin::rt::g_poll_due.load(std::memory_order_relaxed))
        qilin::rt::fatal(&cpu, "boot probe reached its time limit");
}

// Adapted from Mario Kart QilinRecomp's GameCube boot code. The disc reader
// supplies the original header, BI2 and FST at run time.
void write_disc_boot_info(const qilin::disc::Disc& disc, uint32_t image_end) {
    using namespace qilin;
    constexpr uint32_t mem_end = kMem1Base + kMem1Size;
    const auto header = disc.boot_bin();
    const auto bi2 = disc.bi2_bin();
    const auto fst = disc.fst();
    const auto fst_max = disc.header().fst_max_size;
    if (fst.empty() || fst.size() > fst_max || fst_max > 0x00400000u)
        rt::fatal(nullptr, "invalid size for the disc file table");
    const uint32_t fst_at = (mem_end - fst_max) & ~31u;
    const uint32_t bi2_at = fst_at - qilin::disc::kBi2Size;
    if (bi2_at < image_end)
        rt::fatal(nullptr, "the disc file table and BI2 overlap the loaded DOL");
    const uint32_t simulated = read_be32(bi2.data() + 4);
    if (read_be32(bi2.data()) || (simulated && simulated != kMem1Size))
        rt::fatal(nullptr, "this probe expects a retail GameCube without a debug monitor");

    std::memcpy(rt::guest_ptr(kMem1Base), header.data(), 0x20);
    std::memcpy(rt::guest_ptr(fst_at), fst.data(), fst.size());
    std::memcpy(rt::guest_ptr(bi2_at), bi2.data(), bi2.size());
    rt::poke32(0x80000020u, 0x0D15EA5Eu);
    rt::poke32(0x80000024u, 1);
    rt::poke32(0x80000028u, kMem1Size);
    rt::poke32(0x8000002Cu, 3); // Retail HW2.
    rt::poke32(0x80000034u, fst_at);
    rt::poke32(0x80000038u, fst_at);
    rt::poke32(0x8000003Cu, fst_max);
    rt::poke32(0x800000CCu, 0); // NTSC.
    rt::poke32(0x800000D0u, 0x01000000u); // ARAM size.
    rt::poke32(0x800000ECu, mem_end);
    rt::poke32(0x800000F0u, kMem1Size);
    rt::poke32(0x800000F4u, bi2_at);
    rt::poke32(0x800000F8u, 162000000u);
    rt::poke32(0x800000FCu, 486000000u);
}

int boot(const char* input) {
    using namespace qilin;
    const auto path = native_path(input);
    std::optional<disc::Disc> image;
    if (path.extension() != ".dol" && path.extension() != ".DOL") {
        auto opened = disc::Disc::open(path);
        if (!opened) {
            std::println(stderr, "{}", opened.error());
            return 1;
        }
        image.emplace(std::move(*opened));
    }
    const auto dol = image ? image->dol().and_then([](const auto& bytes) { return Dol::parse(bytes); }) : Dol::load(path);
    if (!dol) {
        std::println(stderr, "{}", dol.error());
        return 1;
    }
    const auto* build = known_build(dol->sha256);
    if (!build || (image && (image->header().game_id != build->disc_id ||
                            image->header().revision != build->revision || image->header().disc_number != 0))) {
        std::println(stderr, "This probe requires the verified USA revision 0 disc or its main.dol.");
        return 1;
    }
    const rt::Program program{
        {gen::kFunctions, gen::kFunctionCount},
        {gen::kReplaced, gen::kReplacedCount},
        {gen::kWrapped, gen::kWrappedCount}};
    rt::init(program);
    std::memcpy(rt::guest_ptr(dol->base()), dol->image().data(), dol->image().size());
    if (image) write_disc_boot_info(*image, dol->image_end());
    auto cpu = rt::new_cpu();
    // Initial architectural settings for a GameCube boot that enters at the DOL.
    cpu.msr = 0x00002032u;
    cpu.hid0 = 0x0011C464u;
    cpu.hid2 = 0xE0000000u;
    rt::set_mmio(read_boot_mmio, write_boot_mmio);
    rt::set_idle(check_deadline);
    rt::set_poll(check_deadline);
    std::println("{}: entering lifted code at {:08X}.", build->disc_id, dol->entry);
    std::fflush(stdout);
    std::jthread deadline([](std::stop_token stop) {
        std::condition_variable_any wake;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        wake.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
        if (!stop.stop_requested()) rt::g_poll_due.store(true, std::memory_order_relaxed);
    });
    rt::call(cpu, dol->entry);
    std::println("The lifted entry point returned.");
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        const qilin::CommandLine command(argc, argv);
        if (command.count() == 2) return boot(command.values()[1]);
        std::println(stderr, "usage: billyhatcher_boot_probe <disc image | main.dol>");
        return 2;
    } catch (const std::exception& e) {
        std::println(stderr, "{}", e.what());
        return 1;
    }
}
