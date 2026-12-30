// The builds' descriptions (builds.hpp) without a disc: the pinned table's places as the runtime
// had them before they were named, the releases found by shape, regions, languages and the
// memory card's shared files. With GEZE8P's main.dol as an argument, also verify_build against
// its code and the shape matcher (sdk_match.hpp): every place found again where the table has it.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "builds.hpp"
#include "dol.hpp"
#include "sdk_match.hpp"

namespace {
int g_failed = 0;
void check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}
}  // namespace

int main(int argc, char** argv) {
    using namespace qilin;
    const Build& pinned = pinned_build();
    check(pinned.disc_id == "GEZE8P" && pinned.revision == 0 && pinned.checked(), "the pinned build is GEZE8P revision 0, by its SHA-256");
    check(build_for(pinned.sha256) == &pinned && !build_for("00"), "chosen by main.dol's SHA-256 alone");
    const KnownBuild* identify = known_build(pinned.sha256);  // (dol.cpp's list, which identify reads)
    check(identify && identify->disc_id == pinned.disc_id && identify->revision == pinned.revision && identify->title == pinned.title,
          "the same build as identify's (dol.cpp)");

    // A few of the places the runtime used to hold as constants (the rest are the same table).
    struct Known {
        const char* name;
        uint32_t address;
    };
    constexpr Known kKnown[] = {
        {"__start", 0x80003154u},          {"main", 0x8000EED8u},          {"OSInit", 0x801D2154u},
        {"OSGetTime", 0x801D98B8u},        {"OSLink", 0x801D664Cu},        {"GXLoadPosMtxImm", 0x801F7A6Cu},
        {"_SDA_BASE_", 0x802CB900u},       {"_SDA2_BASE_", 0x802CE2E0u},   {"_stack_addr", 0x802DD370u},
        {"Scb", 0x80286E40u},              {"DefaultThread", 0x802872B0u}, {"game_SetPerspective", 0x8020CD80u},
        {"game_Cameras", 0x802C4B40u},     {"game_RenderMode", 0x802C61BCu}, {"game_PlayerPosition", 0x80279800u},
        {"game_ScreenSpaceMatrix", 0x80217248u},
    };
    bool known = true;
    for (const Known& k : kKnown) known &= pinned.address(k.name) == k.address;
    check(known, "GEZE8P's places where the runtime had them");
    check(pinned.address("no such place") == 0 && pinned.place("no such place") == nullptr, "a place it hasn't: none");

    std::set<std::string_view> names;
    bool unique = true, witnessed = true;
    for (const Place& p : pinned.places) {
        unique &= names.insert(p.name).second && p.address != 0;
        if (!p.witness.empty()) witnessed &= pinned.place(p.witness) != nullptr && pinned.place(p.witness)->code;
    }
    check(unique, "every place named once, with an address");
    check(witnessed, "every data place's witness is a function of the table");
    bool routines = true;
    for (const MemoryRoutine& r : pinned.memory_routines) routines &= pinned.place(r.place) != nullptr && r.size > 0;
    check(!pinned.memory_routines.empty() && routines, "the memory routines named by place");

    // The other releases: known by disc ID, found by shape (no places, no SHA-256).
    const Build* pal = region_for("GEZP8P", 0);
    const Build* jp = region_for("GEZJ8P", 0);
    check(region_for("GEZE8P", 0) == &pinned && pal && jp && !region_for("GEZE8P", 1) && !region_for("GMSE01", 0),
          "the three releases by disc ID, and no other");
    check(pal && !pal->checked() && pal->places.empty() && pal->video == Video::Pal && !pal->japanese, "Europe: PAL, found by shape");
    check(jp && !jp->checked() && jp->places.empty() && jp->video == Video::Ntsc && jp->japanese, "Japan: NTSC, a Japanese console");
    const auto usa_revision = candidate_for("GEZE8P", 1);
    const auto pal_revision = candidate_for("GEZP8P", 2);
    const auto jp_revision = candidate_for("GEZJ8P", 3);
    check(usa_revision && usa_revision->revision == 1 && !usa_revision->checked() && usa_revision->movie_sha256.empty() &&
              usa_revision->places.empty() && usa_revision->memory_routines.empty(),
          "a new USA revision must rediscover addresses and lift its own movie module");
    check(pal_revision && pal_revision->revision == 2 && pal_revision->video == Video::Pal, "a new European revision keeps PAL settings");
    check(jp_revision && jp_revision->revision == 3 && jp_revision->japanese, "a new Japanese revision keeps Japanese settings");
    check(!candidate_for("GEZP01", 1), "another publisher's disc ID is rejected");
    check(pinned.video == Video::Ntsc && !pinned.japanese, "USA: NTSC");
    check(pinned.offers_language(0) && !pinned.offers_language(1) && pinned.default_language == 0, "USA: English alone");
    check(pal && pal->offers_language(0) && pal->offers_language(1) && pal->offers_language(4) && !pal->offers_language(5),
          "Europe: English, German, French, Spanish, Italian");

    // One save for every release (card.cpp): another region's file of the same game, from the same maker.
    const auto shares = [&](const char* code) { return pinned.shares_card_file(reinterpret_cast<const uint8_t*>(code), "8P"); };
    check(shares("GEZE8P") && shares("GEZP8P") && shares("GEZJ8P"), "a card file of any region of the game is shared");
    check(!shares("GEZX8P") && !shares("GEZP01") && !shares("GMSE01"), "nor another game's, or another maker's");

    // PAL's own settings in SRAM, in a program written here: the sound mode's getter, two functions that
    // aren't settings of PAL's, then the three that are, each like the SDK's in its calls and its byte.
    {
        constexpr uint32_t kText = 0x80004000u, kOff = kText, kOn = kText + 8, kUnlock = kText + 16, kBlr = 0x4E800020u;
        std::vector<uint32_t> code{kBlr, kBlr, kBlr, kBlr, kBlr, kBlr};
        const auto here = [&] { return kText + 4 * static_cast<uint32_t>(code.size()); };
        const auto bl = [&](uint32_t to) { code.push_back(0x48000001u | ((to - here()) & 0x03FFFFFCu)); };
        const auto accessor = [&](uint32_t offset, bool sets, uint32_t unlock) {
            const uint32_t at = here();
            bl(kOff), bl(kOn);
            code.push_back(0x881F0000u | offset);  // lbz r0, offset(r31)
            if (sets) bl(unlock), code.push_back(0x981F0000u | offset);  // stb r0, offset(r31)
            bl(unlock);
            code.push_back(kBlr);
            return at;
        };
        const uint32_t sound = accessor(0x13, false, kUnlock);
        accessor(0x13, true, kUnlock);
        accessor(0x12, false, kOn);  // (gives nothing back: no setting's)
        const uint32_t language = accessor(0x12, false, kUnlock), get60 = accessor(0x11, false, kUnlock), set60 = accessor(0x11, true, kUnlock);
        const uint32_t wireless = here();
        const uint32_t second = accessor(0x12, false, kUnlock);
        std::vector<uint8_t> file(0x100 + 4 * code.size());
        const auto put = [&](size_t at, uint32_t v) {
            for (int i = 0; i < 4; ++i) file[at + size_t(i)] = static_cast<uint8_t>(v >> (24 - 8 * i));
        };
        put(0x00, 0x100), put(0x48, kText), put(0x90, static_cast<uint32_t>(4 * code.size())), put(0xE0, kText);
        for (size_t i = 0; i < code.size(); ++i) put(0x100 + 4 * i, code[i]);
        const auto dol = Dol::parse(file);
        if (!dol) std::printf("%s\n", dol.error().c_str());
        const auto at = [&](uint32_t to, std::string_view name) {
            if (dol)
                for (const auto& [n, a] : sdk::pal_settings(*dol, sound, sound, to))
                    if (n == name) return a;
            return 0u;
        };
        check(at(wireless, "OSGetLanguage") == language && at(wireless, "OSGetEuRgb60Mode") == get60 && at(wireless, "OSSetEuRgb60Mode") == set60,
              "PAL's language and 60 Hz settings found by what they do");
        check(second && at(here(), "OSGetLanguage") == 0 && at(here(), "OSGetEuRgb60Mode") == get60, "one that could be two functions is left out");
    }

    if (argc >= 2) {  // GEZE8P's main.dol
        const auto dol = Dol::load(argv[1]);
        check(dol && build_for(*dol) == &pinned, "the disc's main.dol is GEZE8P's");
        if (dol && build_for(*dol) == &pinned) {
            const std::string problems = sdk::check_pinned(*dol);
            if (!problems.empty()) std::printf("%s", problems.c_str());
            check(problems.empty(), "the shapes find every place of the table where it has it");
            FoundBuild found = find_by_shape(*pal, *dol);  // (its own main.dol, as if it were Europe's)
            if (!found.ok()) std::printf("%s\n", describe_missing(found).c_str());
            bool same = found.ok() && found.places.size() == pinned.places.size();
            for (const Place& p : found.places) same &= pinned.address(p.name) == p.address;
            check(same, "found by shape as another release, every place is the table's");
            const std::string verify = verify_build(found.build, *dol, [&](uint32_t a) {
                for (const Place& p : pinned.places)
                    if (p.code && p.address == a) return true;
                return false;
            });
            if (!verify.empty()) std::printf("%s", verify.c_str());
            check(verify.empty(), "and verify_build agrees with its code");
            // Its progressive scan functions made to touch another byte of SRAM: PAL's, as the real SDK writes them.
            const auto touching = [&](uint32_t offset) {
                std::ifstream in(argv[1], std::ios::binary);
                std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), {}};
                const uint32_t get = pinned.address("OSGetProgressiveMode"), to = pinned.address("OSGetWirelessID");
                const DolSection* text = dol->text_section_at(get);
                for (uint32_t a = get; a < to; a += 4) {
                    const uint32_t w = dol->u32(a), op = w >> 26;
                    if ((op == 34 || op == 38) && (w & 0xFFFFu) == 0x13) file[text->offset + (a - text->address) + 3] = static_cast<uint8_t>(offset);
                }
                const auto changed = Dol::parse(file);
                return changed ? find_by_shape(*pal, *changed) : FoundBuild{};
            };
            const FoundBuild sixty = touching(0x11), language = touching(0x12);
            const auto place = [](const FoundBuild& f, std::string_view name) {
                for (const Place& p : f.places)
                    if (p.name == name) return p.address;
                return 0u;
            };
            check(place(sixty, "OSGetEuRgb60Mode") == pinned.address("OSGetProgressiveMode") &&
                      place(sixty, "OSSetEuRgb60Mode") == pinned.address("OSSetProgressiveMode") && !place(sixty, "OSGetLanguage"),
                  "PAL's 60 Hz settings found in the SDK's own code");
            check(place(language, "OSGetLanguage") == pinned.address("OSGetProgressiveMode") && !place(language, "OSGetEuRgb60Mode"),
                  "and its language");
        }
    }
    std::printf(g_failed ? "%d failed\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
