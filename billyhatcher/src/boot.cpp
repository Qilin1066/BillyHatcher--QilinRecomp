// Booting the game: main.dol into MEM1, the boot information the console's
// boot ROM and the disc's apploader leave in low memory, then what __start
// does, natively (the plan replaces the start-up code).
#include "qilin/rt/report.hpp"
#include "boot.hpp"

#include <optional>
#include <string>
#include <vector>

#include "build.hpp"
#include "dol.hpp"
#include "qilin/disc/disc.hpp"
#include "qilin/path.hpp"
#include "os.hpp"
#include "threads.hpp"
#include "qilin/rt/system.hpp"

namespace qilin::gen {
extern const char kDolSha256[];
}

namespace billy {
namespace rt = qilin::rt;

namespace {

uint32_t be32(std::span<const uint8_t> d, size_t at) {
    return uint32_t{d[at]} << 24 | uint32_t{d[at + 1]} << 16 | uint32_t{d[at + 2]} << 8 | d[at + 3];
}

constexpr uint32_t kMemSize = 0x01800000u, kMemEnd = 0x80000000u + kMemSize;

// Low memory as a retail GameCube's boot ROM (the IPL) and the disc's
// apploader leave it, an NTSC or a PAL console's as the build is for.
//  - The apploader's part is from its own code (the disc's apploader, the routine
//    at 81200778): the debug monitor's size and address and the simulated
//    memory size from BI2's first words; the file table at the top of memory,
//    32-byte aligned, with BI2's 0x2000 bytes straight below it; the boot
//    magic, arena and file-table words (the routine at 81200728). Arena high
//    is the file table's address, so BI2 lies inside the arena: OSInit and
//    __start read what they need from it before anything is allocated.
//  - The IPL's part (memory size, console type, clocks, video mode, ARAM
//    size) is the hardware's, as Dolphin documents it (facts only).
void write_boot_info(std::span<const uint8_t> header, std::span<const uint8_t> bi2, std::span<const uint8_t> fst) {
    std::memcpy(rt::guest_ptr(0x80000000u), header.data(), 0x20);  // the disc ID, to its magic (C2339F3D at +0x1C)
    rt::poke32(0x80000028u, kMemSize);     // physical memory
    rt::poke32(0x8000002Cu, 0x00000003u);  // console type: retail, HW2 (OSGetConsoleType, 801D1FC8, returns it)
    // Video mode: NTSC 0, PAL 1 (the IPL's; a PAL game switches to EuRGB60 itself, by its settings).
    rt::poke32(0x800000CCu, build::current().video == qilin::Video::Pal ? 1u : 0u);
    rt::poke32(0x800000D0u, 0x01000000u);  // ARAM: 16 MB
    rt::poke32(0x800000F8u, 162000000u);   // bus clock
    rt::poke32(0x800000FCu, 486000000u);   // CPU clock

    const uint32_t fst_max = be32(header, 0x42C);  // the disc header's FSTMaxLength
    if (fst.size() > fst_max || fst_max > 0x00400000u)
        rt::fatal(nullptr, "the disc's file table (%zu bytes) doesn't fit its header's limit (%u)", fst.size(), fst_max);
    rt::poke32(0x800000E8u, be32(bi2, 0));                     // debug monitor size (0)
    rt::poke32(0x800000ECu, (kMemEnd - be32(bi2, 0)) & ~31u);  // debug monitor address
    const uint32_t simulated = be32(bi2, 4) ? be32(bi2, 4) : kMemSize;
    if (simulated != kMemSize)
        rt::fatal(nullptr, "BI2 asks for %08X bytes of simulated memory: only a retail console's %08X is modelled", simulated, kMemSize);
    rt::poke32(0x800000F0u, simulated);
    const uint32_t fst_at = (kMemEnd - fst_max) & ~31u, bi2_at = fst_at - 0x2000u;
    std::memcpy(rt::guest_ptr(fst_at), fst.data(), fst.size());
    std::memcpy(rt::guest_ptr(bi2_at), bi2.data(), 0x2000);
    rt::poke32(0x800000F4u, bi2_at);
    rt::poke32(0x80000020u, 0x0D15EA5Eu);  // booted from a disc by the apploader
    rt::poke32(0x80000024u, 1);
    rt::poke32(0x80000030u, 0);        // arena low: none, so OSInit uses the linker's
    rt::poke32(0x80000034u, fst_at);   // arena high
    rt::poke32(0x80000038u, fst_at);   // the file table
    rt::poke32(0x8000003Cu, fst_max);
    rt::poke32(0x800030D8u, 0);  // system time's offset from the time base (64 bits)
    rt::poke32(0x800030DCu, 0);
    rt::poke16(0x800030E4u, 0);  // controller 4's buttons at boot (__check_pad3): none held
}

std::optional<qilin::disc::Disc> g_disc;

}  // namespace

const qilin::disc::Disc& game_disc() {
    if (!g_disc) rt::fatal(nullptr, "the disc is read before it's opened");
    return *g_disc;
}

namespace {
// A release found by shape (builds.hpp): its description, kept while it runs.
qilin::FoundBuild g_found;
}  // namespace

void load_game(const std::filesystem::path& path) {
    // (An archive that can't be read in place is unpacked once, and kept: said as it goes.)
    qilin::disc::OpenOptions options;
    options.progress = [said = -1](uint64_t bytes, uint64_t all) mutable {
        const int percent = all ? static_cast<int>(bytes * 100 / all) : 0;
        if (percent / 10 != said) said = percent / 10, rt::log("the disc image is unpacked from its archive: %d%%", percent);
    };
    auto disc = qilin::disc::Disc::open(path, options);
    if (!disc) rt::fatal(nullptr, "%s", disc.error().c_str());
    g_disc.emplace(std::move(*disc));
    const qilin::disc::Header& header = g_disc->header();
    const auto region = qilin::candidate_for(header.game_id, header.revision);
    if (!region)
        rt::fatal(nullptr, "%s is %s revision %u. Billy Hatcher and the Giant Egg uses disc IDs GEZE8P, GEZP8P and GEZJ8P. "
                  "Start the port with the disc it was built from.",
                  qilin::utf8_path(path).c_str(), header.game_id.c_str(), header.revision);
    const auto file = g_disc->dol();
    if (!file) rt::fatal(nullptr, "%s", file.error().c_str());
    auto dol = qilin::Dol::parse(*file);
    if (!dol) rt::fatal(nullptr, "%s: main.dol: %s", qilin::utf8_path(path).c_str(), dol.error().c_str());
    // main.dol chooses the description: the pinned build by its SHA-256, else the disc's release
    // with its places found by shape (and checked against its own code), never the disc ID alone.
    const qilin::Build* chosen = qilin::build_for(*dol);
    if (chosen && chosen->disc_id != header.game_id)
        rt::fatal(nullptr, "%s: the disc header says %s revision %u, but main.dol belongs to %s revision %u",
                  qilin::utf8_path(path).c_str(), header.game_id.c_str(), header.revision,
                  std::string(chosen->disc_id).c_str(), chosen->revision);
    if (chosen && chosen->revision != header.revision) chosen = nullptr;
    if (!chosen && region->checked())
        rt::fatal(nullptr, "%s: main.dol isn't the supported build (%s, %s revision %u): SHA-256 %s. "
                  "The disc says it is that game, so the image was changed (a patch, mod or translation) or badly dumped: "
                  "use an unmodified image (Dolphin's Verify, in the game's Properties, checks one)",
                  qilin::utf8_path(path).c_str(), std::string(region->title).c_str(), std::string(region->disc_id).c_str(),
                  region->revision, dol->sha256.c_str());
    if (!chosen) {
        g_found = qilin::find_by_shape(*region, *dol);
        if (!g_found.ok())
            rt::fatal(nullptr, "%s: %s (%s) is %s, and %s", qilin::utf8_path(path).c_str(), std::string(region->title).c_str(),
                      std::string(region->disc_id).c_str(), std::string(region->source).c_str(), qilin::describe_missing(g_found).c_str());
        const std::string problems =
            qilin::verify_build(g_found.build, *dol, [](uint32_t a) { return a != 0 && rt::function_containing(a) == a; });
        if (!problems.empty())
            rt::fatal(nullptr, "%s: %s (%s) is %s, and its places disagree with its code or with the code lifted:\n%s",
                      qilin::utf8_path(path).c_str(), std::string(region->title).c_str(), std::string(region->disc_id).c_str(),
                      std::string(region->source).c_str(), problems.c_str());
        rt::log("%s (%s, main.dol SHA-256 %s) is %s: its places agree with its code; anything else it gets wrong stops with a message",
                std::string(region->title).c_str(), std::string(region->disc_id).c_str(), dol->sha256.c_str(),
                std::string(region->source).c_str());
        chosen = &g_found.build;
    }
    if (dol->sha256 != qilin::gen::kDolSha256)
        rt::fatal(nullptr, "%s: main.dol (SHA-256 %s) differs from the one used to build this executable. Rebuild with this disc.",
                  qilin::utf8_path(path).c_str(), dol->sha256.c_str());
    qilin::set_running_build(*chosen);
    // The image covers every section and the BSS; bytes outside the sections are zero.
    std::memcpy(rt::guest_ptr(dol->base()), dol->image().data(), dol->image().size());
    write_boot_info(g_disc->boot_bin(), g_disc->bi2_bin(), g_disc->fst());
}

[[noreturn]] void start_game() {
    rt::Cpu c = rt::new_cpu();
    rt::set_thread_cpu(&c);  // for a crash report's call stack
    mark_guest_thread();     // (its readings of the clock are the game's: os.hpp)
    rt::set_thread_role("a guest thread (the game's first: main, then DefaultThread)");
    // __init_registers: the stack and the two small-data bases.
    c.r[1] = build::at("_stack_addr");
    c.r[2] = build::at("_SDA2_BASE_");
    c.r[13] = build::at("_SDA_BASE_");
    // __init_hardware (FP on, paired singles on, FPRs and caches cleared) has
    // nothing left to do: the Cpu starts zeroed, with both on.
    // The outermost frame: a back chain and LR of -1 end the stack.
    c.r[1] -= 8;
    rt::poke32(c.r[1], 0xFFFFFFFFu);
    rt::poke32(c.r[1] + 4, 0xFFFFFFFFu);
    // __init_data: copy each ROM section to its address (none moves in a DOL),
    // zero each BSS range.
    for (uint32_t e = build::at("_rom_copy_info"); rt::peek32(e + 8) != 0; e += 12) {
        const uint32_t rom = rt::peek32(e), to = rt::peek32(e + 4), size = rt::peek32(e + 8);
        if (rom != to) std::memmove(rt::guest_ptr(to), rt::guest_ptr(rom), size);
    }
    for (uint32_t e = build::at("_bss_init_info"); rt::peek32(e + 4) != 0; e += 8)
        std::memset(rt::guest_ptr(rt::peek32(e)), 0, rt::peek32(e + 4));
    // The threads, as OSInit's __OSThreadInit makes them: after the BSS is cleared, where the default
    // thread and the scheduler's queues are. (Made before it, the clear wiped the default thread's base
    // priority, exit value, stack bounds and detached flag from the guest's copy.)
    init_threads(c);
    rt::poke32(0x80000044u, 0);  // the debugger's exception mask
    // BI2's debug flag is 0 on a retail disc (no MetroTRK) and it gives no
    // arguments: checked, since the rest of __start is skipped on that account.
    const uint32_t bi2 = rt::peek32(0x800000F4u);
    if (rt::peek32(bi2 + 0x0C) != 0 || rt::peek32(bi2 + 8) != 0)
        rt::fatal(&c, "BI2 asks for a debugger (%u) or passes arguments (at %u): not a retail disc", rt::peek32(bi2 + 0x0C),
                  rt::peek32(bi2 + 8));
    rt::call(c, build::at("DBInit"));
    rt::call(c, build::at("OSInit"));
    // __check_pad3 resets the console when controller 4 holds a button
    // combination at boot (0x800030E4): none is held.
    rt::call(c, build::at("__init_user"));  // static constructors
    c.r[3] = 0;                 // argc
    c.r[4] = 0;                 // argv
    rt::call(c, build::at("main"));
    rt::call(c, build::at("exit"));  // exit(main's result)
    rt::fatal(&c, "exit returned");
}

}  // namespace billy
