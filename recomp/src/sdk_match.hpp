// The shape matcher: where each place of the pinned build (builds.cpp's
// GEZE8P) sits in another build's main.dol, found by the shape of its code, so
// a release this project has no map of (GEZP8P, GEZJ8P) gets its own
// addresses rather than the USA release's. Run by `qilin lift` and
// `qilin sdk`, and by the runtime as it loads such a build (boot.cpp).
//
// The shapes are sdk_fingerprints.inc, made by `qilin fingerprints` from the
// pinned build's own main.dol and table (not the Wii's: GameCube's SDK is
// another): for each function place, and each function the library plan's
// boundaries lie in (data/GEZE8P/plan.tsv: "anchors", named @<its GEZE8P
// address>), its length in words and a hash of its code with the relocated
// fields masked out; for one whose shape isn't unique in GEZE8P, its distance
// from the nearest functions whose shape is. A shape found exactly once in the
// main.dol is that function; one next to a found function is checked where the
// distance says. Each data place comes from its witness's code: the n-th
// address that code forms (references below), plus a distance.
//
// The pinned build must come out exactly as its table says (sdk_match_test,
// `qilin sdk`); any other is taken as found, and whatever isn't is named.
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin {
class Dol;
}

namespace qilin::sdk {

struct Shape {
    std::string_view name;  // a function place's, or "@XXXXXXXX": an anchor, by its address in the pinned build
    uint32_t pinned;        // its address in the pinned build
    uint32_t words;
    uint64_t hash;
    std::string_view before;  // a unique shape before it ("": none) and how far back
    uint32_t before_distance;
    std::string_view after;  // and after it
    uint32_t after_distance;
};
struct Recipe {
    std::string_view name;      // a data place
    std::string_view function;  // its witness
    uint32_t reference;         // which of the witness's references (from 0)
    int32_t delta;              // the place minus that reference
};
// A boundary of the pinned build's library plan (data/GEZE8P/plan.tsv) inside
// its code, and the function (a shape) it is placed by: in another build it
// lies as far from where that function is found.
struct Boundary {
    uint32_t pinned;    // the boundary's address in the pinned build
    uint32_t function;  // the shape's address there
};
struct Fingerprints {
    std::string_view source_id;      // the pinned build's disc ID
    std::string_view source_sha256;  // its main.dol's
    std::span<const Shape> shapes;
    std::span<const Recipe> recipes;
    std::span<const Boundary> boundaries;
};
// The generated ones (sdk_fingerprints.inc).
const Fingerprints& fingerprints();

// A word with its relocated fields masked out: branch targets, the immediates
// of lis/addi/ori and friends, the displacements of loads and stores (but off
// the stack pointer).
uint32_t mask_word(uint32_t word);
// The hash of a run of masked words.
uint64_t hash_words(std::span<const uint32_t> masked);
inline constexpr uint64_t kHashBase = 0x100000001B3ull;
// Shapes shorter than this are only looked for next to a found function.
inline constexpr uint32_t kMinSearchWords = 4;

// The addresses the code in [start, end) forms, in order, with the instruction
// that forms each: lis/addi and lis/ori chains, and loads and stores off them
// or off r13 and r2 (the small-data bases given). A register is known only from
// a lis or an addi/ori of a known one until something else writes it or a call
// returns; branches don't reset it (enough for a witness).
std::vector<std::pair<uint32_t, uint32_t>> references(const Dol& dol, uint32_t start, uint32_t end, uint32_t r13, uint32_t r2);

// How many runs of the text have each shape's words and hash: 0, 1, or 2 for more.
std::vector<unsigned> count_shapes(const Dol& dol, std::span<const std::pair<uint32_t, uint64_t>> shapes);

// The anchors' prefix ("@").
inline bool is_anchor(std::string_view name) { return !name.empty() && name[0] == '@'; }

struct Result {
    std::string problem;  // why nothing could be matched
    std::vector<std::pair<std::string_view, uint32_t>> found;  // every place found, by name
    std::vector<std::pair<uint32_t, uint32_t>> anchors;        // every shape found: pinned address -> found address
    uint32_t operator[](std::string_view name) const;
};
// Match `dol` with the shapes. Fails (problem) only for a main.dol with no text.
Result match(const Dol& dol, const Fingerprints& data = fingerprints());

// PAL's SDK has settings in SRAM that the pinned build's hasn't (OSRtc.c): OSGetLanguage, and
// OSGet/SetEuRgb60Mode where NTSC's has OSGet/SetProgressiveMode. No shape of theirs is in the
// fingerprints, so they are known by what they do: between `from` (a function of OSRtc.c) and `to`
// (a later one), the function that takes the SRAM and gives it back by the calls OSGetSoundMode (at
// `sound_mode`) makes, and reads or writes the one byte. Only those found, each once.
std::vector<std::pair<std::string_view, uint32_t>> pal_settings(const Dol& dol, uint32_t sound_mode, uint32_t from, uint32_t to);

// Everything the pinned build's own main.dol must give: its table and anchors
// exactly. Empty if it does, else what differs, one line each.
std::string check_pinned(const Dol& dol, const Fingerprints& data = fingerprints());

}  // namespace qilin::sdk
