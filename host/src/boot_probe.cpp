// Start the lifted entry point and report the first missing hardware operation.
#include "command_line.hpp"
#include "dol.hpp"
#include "functions.hpp"
#include "path.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <print>
#include <thread>

namespace {
void check_deadline(qilin::rt::Cpu& cpu) {
    if (qilin::rt::g_poll_due.load(std::memory_order_relaxed))
        qilin::rt::fatal(&cpu, "boot probe reached its time limit");
}

int boot(const char* input) {
    using namespace qilin;
    const auto dol = Dol::load(native_path(input));
    if (!dol) {
        std::println(stderr, "{}", dol.error());
        return 1;
    }
    const auto* build = known_build(dol->sha256);
    if (!build) {
        std::println(stderr, "This probe requires the verified USA revision 0 main.dol.");
        return 1;
    }
    const rt::Program program{
        {gen::kFunctions, gen::kFunctionCount},
        {gen::kReplaced, gen::kReplacedCount},
        {gen::kWrapped, gen::kWrappedCount}};
    rt::init(program);
    std::memcpy(rt::guest_ptr(dol->base()), dol->image().data(), dol->image().size());
    auto cpu = rt::new_cpu();
    // Initial architectural settings for a GameCube boot that enters at the DOL.
    cpu.msr = 0x00002032u;
    cpu.hid0 = 0x0011C464u;
    cpu.hid2 = 0xE0000000u;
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
        std::println(stderr, "usage: billyhatcher_boot_probe <main.dol>");
        return 2;
    } catch (const std::exception& e) {
        std::println(stderr, "{}", e.what());
        return 1;
    }
}
