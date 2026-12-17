// The build being run: every place in the game's code or data the runtime
// names comes from its description (recomp/src/builds.cpp), by the decomp's
// name, never from a constant here (docs/design.md, "Builds and regions").
// boot.cpp's load_game chooses it from main.dol before anything is provided
// or run (GEZE8P by its SHA-256; another release found by shape); the tests
// choose GEZE8P.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "builds.hpp"
#include "qilin/rt/system.hpp"

namespace billy::build {

// The running build; stops if main.dol hasn't chosen one yet.
inline const qilin::Build& current() {
    const qilin::Build* b = qilin::running_build();
    if (!b) qilin::rt::fatal(nullptr, "a place in the game was asked for before main.dol chose its build");
    return *b;
}

// The address of a place in the running build; stops if its description has none.
inline uint32_t at(std::string_view place) {
    const qilin::Build& b = current();
    const uint32_t a = b.address(place);
    if (!a) {
        const std::string name(place);
        qilin::rt::fatal(nullptr, "%s's description has no place %s", std::string(b.disc_id).c_str(), name.c_str());
    }
    return a;
}

// A native replacement, by the place it replaces.
struct Native {
    const char* place;            // the decomp's name (builds.cpp)
    qilin::rt::Replacement fn;
    const char* label = nullptr;  // for messages; nullptr: the place's name
    bool one_region = false;      // only in some regions' builds: skipped where the build hasn't it
};

// The natives at the running build's addresses (kept in `out`, which the span shows).
inline std::span<const qilin::rt::Provided> resolve(std::span<const Native> natives, std::vector<qilin::rt::Provided>& out) {
    const qilin::Build& b = current();
    out.clear();
    for (const Native& n : natives) {
        const uint32_t a = n.one_region ? b.address(n.place) : at(n.place);
        if (a) out.push_back({a, n.label ? n.label : n.place, n.fn});
    }
    return out;
}

}  // namespace billy::build
