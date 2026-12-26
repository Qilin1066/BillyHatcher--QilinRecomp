// The builds of the game this port knows: one description per main.dol,
// holding every value that belongs to one build rather than to the game
// (docs/design.md, "Builds and regions"). The lifter and the runtime take
// the game's addresses only from here, never from constants of their own.
//
//  - Pinned (checked): its main.dol's SHA-256 is recorded, and the port is
//    known to play it. GEZE8P rev 0, USA: its places are written out below.
//  - Found by shape: a release this port has never seen a main.dol of
//    (GEZP8P, Europe; GEZJ8P, Japan). No decompilation or map of them is
//    public, so their places are found in their own main.dol by the shape of
//    the pinned build's code (sdk_match.hpp), when it is lifted and again when
//    it starts. Whatever isn't found is named, and nothing is lifted or run.
//    Their console (PAL or NTSC), languages and card codes are written out.
//
// The description is chosen by main.dol (build_for) for a pinned build, and by
// the disc's ID (region_for) for one found by shape. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

class Dol;

// A place in the build: a function (its first instruction) or a datum, by its
// name in the decomp's symbols where it has one (notsofunny2k/BillyHatcherDecomp,
// config/GEZE8P/symbols.txt), else this port's (game_*: the game's own code,
// which the decomp names only by address).
struct Place {
    std::string_view name;
    uint32_t address;
    bool code;
    // Data: a function (another place) whose instructions refer to it, or to an
    // address within 256 bytes of it: verify_build checks it, and sdk_match
    // finds the datum in another build from that function's code. Empty: none.
    std::string_view witness = {};
    // Only in some regions' SDK or game (the progressive-scan question, NTSC's):
    // a build found by shape without it skips it (build::Native's one_region).
    bool optional = false;
};

// An SDK routine lifted with a native fast path (native_memory.hpp, native_math.hpp): found at
// its place in the build, and used only if its bytes are the ones recorded
// (otherwise it is lifted plainly).
struct MemoryRoutine {
    std::string_view place;
    uint32_t size;
    std::string_view digest;  // SHA-256 of its bytes
    const char* helper;       // the try_native_ function the lifter calls ({} in it: the lifted function's name)
};

// The console the build is for: what VI and the boot ROM report (vi.cpp, boot.cpp).
enum class Video { Ntsc, Pal };

// The OS's language codes (OSGetLanguage, SRAM +0x12): 0 English, 1 German,
// 2 French, 3 Spanish, 4 Italian, 5 Dutch. A Japanese console answers 0 and
// shows Japanese by its font (OSGetFontEncode: Shift JIS).
inline constexpr unsigned kLanguageCount = 6;

struct Build {
    std::string_view disc_id;  // "GEZE8P"
    unsigned revision;
    std::string_view title;
    std::string_view sha256;  // of main.dol; empty: found by shape
    std::string_view source;  // where the description comes from, for messages
    std::span<const Place> places;
    std::span<const MemoryRoutine> memory_routines;
    Video video;
    bool japanese;             // a Japanese console: Shift JIS font (the IPL's), VI's NTSC-J
    uint8_t languages;         // the languages the disc has, one bit each (1 << code)
    uint8_t default_language;  // when the settings' language is one it hasn't
    // The game codes (4 characters each, space-separated) whose memory-card
    // files are this game's: every region's, so a save carries over from one
    // release to another (card.cpp; docs/design.md).
    std::string_view card_game_codes;
    // movie_module.rel's SHA-256 on this disc (rel.hpp); empty: any, as lifted.
    std::string_view movie_sha256;
    // The module's routines with a native fast path: found by their bytes alone, as linked where
    // it is lifted (their place's name is only for the reader).
    std::span<const MemoryRoutine> movie_routines = {};

    bool checked() const { return !sha256.empty(); }
    bool offers_language(unsigned code) const { return code < 8 && (languages >> code & 1u) != 0; }
    const Place* place(std::string_view name) const;
    // The address of a place; 0 when the description has none.
    uint32_t address(std::string_view name) const;
    // Whether a card file with this game code (4 bytes) and maker code (2)
    // belongs to this game, in any region.
    bool shares_card_file(const uint8_t* game_and_maker, std::string_view own_maker) const;
};

// Every build described: the pinned one first, then the releases found by shape.
std::span<const Build> builds();
// The pinned description of main.dol, by its SHA-256 (lower-case hex); nullptr if none.
const Build* build_for(std::string_view sha256_hex);
const Build* build_for(const Dol& dol);
// The description of a release by its disc ID and revision (pinned or found by
// shape: then without places); nullptr for a release this port doesn't know.
const Build* region_for(std::string_view disc_id, unsigned revision);
// An unlisted revision can reuse the region settings, but must rediscover all code addresses.
std::optional<Build> candidate_for(std::string_view disc_id, unsigned revision);
// The pinned build: the one the shapes come from (GEZE8P), and the tests'.
const Build& pinned_build();

// A description found by shape, with the storage its places need (keep it
// alive while it is the running build).
struct FoundBuild {
    Build build{};
    std::vector<Place> places;
    std::vector<MemoryRoutine> memory_routines;
    std::vector<std::string_view> missing;  // places the shapes didn't find (optional ones left out)
    std::vector<uint32_t> anchor_from, anchor_to;  // the pinned build's functions found again (sdk_match's anchors)
    std::string problem;  // why nothing could be matched
    bool ok() const { return problem.empty() && missing.empty(); }
    // Where a function of the pinned build, by its address there, is in this one; 0 if not found.
    uint32_t anchor(uint32_t pinned_address) const;
};
// The places of `region` (a release found by shape) in `dol`, from the pinned
// build's shapes (sdk_match.hpp). Check ok() before using the description.
FoundBuild find_by_shape(const Build& region, const Dol& dol);
// What wasn't found, as a message ("" if all was).
std::string describe_missing(const FoundBuild& found);

// The build the runtime is running, once main.dol has chosen it (boot.cpp);
// nullptr before.
const Build* running_build();
void set_running_build(const Build& build);

// Checks the parts of a description that the build's own code can confirm:
//  - __init_registers' lis/ori pairs set r1, r2 and r13 to _stack_addr,
//    _SDA2_BASE_ and _SDA_BASE_;
//  - __start has a bl to each of DBInit, OSInit, __init_user, main and exit;
//  - every code place is a function's first instruction (is_function: the
//    lifter's function discovery, or the lifted program's table);
//  - every data place with a witness is referred to by the witness's code
//    (a lis/addi, lis/ori or lis/load-store pair, or an r13/r2-relative one),
//    or an address within 256 bytes of it is.
// Empty if all agree, else what doesn't, one line each.
std::string verify_build(const Build& build, const Dol& dol, const std::function<bool(uint32_t)>& is_function);

}  // namespace qilin
