// The movie module (movie_module.rel): code the game loads from the disc and links
// itself, wherever its heap has room for the module and its BSS.
//
// Its code was lifted ahead of time at one placement (rel.hpp's movie_rel); the lifted
// code adds the distance from there wherever it forms an address in the module or its
// BSS (qilin::rt::g_rel_delta), and calls into the module as linked reach the lifted
// functions through the runtime's code alias. Both are set here, as OSLink (lifted,
// wrapped) returns: but first the module is linked again here, from the disc, at the
// game's placement, and its text must be byte for byte what the game linked. Anything
// else (another module, another build of this one) stops the game.
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "boot.hpp"
#include "build.hpp"
#include "qilin/disc/disc.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/system.hpp"
#include "rel.hpp"
#include "sha256.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

struct Movie {
    std::vector<uint8_t> file;  // movie_module.rel as on the disc
    uint32_t id = 0;
};

const Movie& movie() {
    static const Movie m = [] {
        Movie out;
        const auto& disc = game_disc();
        const auto* entry = disc.find(qilin::movie_rel::path);
        if (!entry || entry->directory) rt::fatal(nullptr, "the disc has no %s", std::string(qilin::movie_rel::path).c_str());
        out.file.resize(entry->size);
        if (const auto read = disc.read_file(*entry, 0, out.file); !read)
            rt::fatal(nullptr, "can't read %s from the disc: %s", std::string(qilin::movie_rel::path).c_str(), read.error().c_str());
        // The pinned build's module is the one it was lifted with; a build found by shape was
        // lifted from its own disc's (recomp/src/main.cpp's load_movie_rel), whatever it is.
        const std::string_view expected = build::current().movie_sha256;
        if (!expected.empty() && qilin::sha256_hex(out.file) != expected)
            rt::fatal(nullptr, "%s differs from the module the game was lifted with", std::string(qilin::movie_rel::path).c_str());
        out.id = qilin::read_be32(out.file.data());
        return out;
    }();
    return m;
}

uint32_t g_linked = 0;  // the movie module's address while it's linked, else 0

// OSLink(module, bss) -> BOOL
void OSLink(Cpu& c) {
    const uint32_t module = c.r[3], bss = c.r[4];
    rt::wrapped(build::at("OSLink"))(c);
    if (!c.r[3] || rt::peek32(module) != movie().id) return;
    const auto linked = qilin::RelImage::link(movie().file, module, bss);
    if (!linked) rt::fatal(&c, "the movie module linked at %08X, BSS %08X: %s", module, bss, linked.error().c_str());
    for (const auto& section : linked->sections) {
        if (!section.text || !section.size) continue;
        if (std::memcmp(rt::guest_ptr(section.address), linked->file.data() + section.offset, section.size) != 0)
            rt::fatal(&c, "the movie module's text at %08X isn't what linking it at %08X (BSS %08X) gives", section.address, module, bss);
    }
    rt::g_rel_delta[0] = module - qilin::movie_rel::address;
    rt::g_rel_delta[1] = bss - qilin::movie_rel::bss;
    rt::set_code_alias(module, static_cast<uint32_t>(movie().file.size()), qilin::movie_rel::address);
    g_linked = module;
    rt::log("movie module: linked at %08X, BSS at %08X (lifted for %08X, %08X)", module, bss, qilin::movie_rel::address,
            qilin::movie_rel::bss);
}

// OSUnlink(module) -> BOOL
void OSUnlink(Cpu& c) {
    const uint32_t module = c.r[3];
    rt::wrapped(build::at("OSUnlink"))(c);
    if (c.r[3] && module == g_linked) {
        rt::set_code_alias(0, 0, 0);
        g_linked = 0;
    }
}

const build::Native kWrappers[] = {
    {"OSLink", OSLink, "OSLink (the movie module's placement)"},
    {"OSUnlink", OSUnlink},
};

}  // namespace

std::span<const rt::Provided> rel_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kWrappers, at);
}

}  // namespace billy
