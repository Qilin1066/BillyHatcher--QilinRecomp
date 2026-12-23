// The relocatable module lifted at one placement and run at another (rel.hpp,
// lift.cpp, runtime/src/system.cpp), over a synthetic REL: a text section whose
// lis/addi pairs are relocated into its data, its BSS and the DOL, a call
// inside it and one into the DOL, a data section with a pointer into the text
// and a high half of its own. Checked: the addis instructions RelImage::link
// records; that the lifted code adds qilin::rt::g_rel_delta there and nowhere
// else, and that this gives what linking at the other placement gives; and that
// calls into the moved module reach its lifted functions (rt::set_code_alias). A second
// module's switch, whose jump table holds the linked addresses, takes the distance off.
// No game files.
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <print>
#include <string>
#include <vector>

#include "cfg.hpp"
#include "decoder.hpp"
#include "dol.hpp"
#include "lift.hpp"
#include "qilin/rt/cpu.hpp"
#include "qilin/rt/system.hpp"
#include "rel.hpp"

using namespace qilin;
namespace rt = qilin::rt;

namespace {

int failures = 0;
#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

void put_be32(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 24);
    d[o + 1] = static_cast<uint8_t>(v >> 16);
    d[o + 2] = static_cast<uint8_t>(v >> 8);
    d[o + 3] = static_cast<uint8_t>(v);
}
uint32_t sext16(uint32_t v) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu))); }

// A DOL with one function at its entry (blr), the module's callee there.
constexpr uint32_t kDolEntry = 0x80003100u, kDolData = 0x80005678u;
std::vector<uint8_t> dol_bytes() {
    std::vector<uint8_t> bytes(0x200, 0);
    put_be32(bytes, 0x00, 0x100);  // text0: file offset, address, size
    put_be32(bytes, 0x48, kDolEntry);
    put_be32(bytes, 0x90, 0x100);
    put_be32(bytes, 0xD8, 0x80006000u);  // BSS
    put_be32(bytes, 0xDC, 0x1000);
    put_be32(bytes, 0xE0, kDolEntry);
    for (size_t i = 0x100; i < 0x200; i += 4) put_be32(bytes, i, 0x4E800020u);  // blr
    return bytes;
}

// The module (id 7): section 1 text (file 0x80, 0x40 bytes), 2 data (0xC0, 0x20), 3 BSS (0x40).
constexpr uint32_t kText = 0x80, kData = 0xC0, kBssSize = 0x40;
std::vector<uint8_t> rel_bytes() {
    std::vector<uint8_t> b(0x178, 0);
    put_be32(b, 0x00, 7);         // id
    put_be32(b, 0x0C, 4);         // sections
    put_be32(b, 0x10, 0x4C);      // the section table
    put_be32(b, 0x1C, 3);         // version
    put_be32(b, 0x20, kBssSize);
    put_be32(b, 0x28, 0xE0);      // the import table: two entries
    put_be32(b, 0x2C, 16);
    b[0x30] = 1, b[0x31] = 1;     // prolog at text+0, epilog at text+0x30
    b[0x33] = 3;                  // the BSS section
    put_be32(b, 0x38, 0x30);
    put_be32(b, 0x40, 32);        // alignment, BSS alignment
    put_be32(b, 0x44, 32);
    put_be32(b, 0x4C + 8, kText | 1), put_be32(b, 0x4C + 12, 0x40);
    put_be32(b, 0x4C + 16, kData), put_be32(b, 0x4C + 20, 0x20);
    put_be32(b, 0x4C + 28, kBssSize);
    const uint32_t text[16] = {
        0x3C600000u, 0x38630000u,  // +00 lis r3 / addi r3: data+4
        0x3C800000u, 0x38840000u,  // +08 lis r4 / addi r4: BSS+0x10
        0x3CA00000u, 0x38A50000u,  // +10 lis r5 / addi r5: the DOL's data
        0x80C30000u, 0x90C40000u,  // +18 lwz r6,0(r3); stw r6,0(r4)
        0x48000001u, 0x48000001u,  // +20 bl text+0x30; bl the DOL's entry
        0x4E800020u, 0x60000000u,  // +28 blr; nop
        0x3CE00000u, 0x38E70000u,  // +30 lis r7 / addi r7: BSS+0x3C
        0x4E800020u, 0x60000000u,  // +38 blr; nop
    };
    for (uint32_t i = 0; i < 16; ++i) put_be32(b, kText + 4 * i, text[i]);
    put_be32(b, kData + 4, 0x12345678u);
    put_be32(b, 0xE0, 7), put_be32(b, 0xE4, 0xF0);    // this module's relocations
    put_be32(b, 0xE8, 0), put_be32(b, 0xEC, 0x150);   // the DOL's
    size_t at = 0xF0;
    const auto record = [&](uint16_t delta, uint8_t type, uint8_t section, uint32_t addend = 0) {
        put_be32(b, at, (uint32_t{delta} << 16) | (uint32_t{type} << 8) | section);
        put_be32(b, at + 4, addend);
        at += 8;
    };
    constexpr uint8_t addr32 = 1, lo = 4, ha = 6, rel24 = 10, section = 202, end = 203;
    record(0, section, 1);
    record(0x02, ha, 2, 4), record(4, lo, 2, 4);
    record(4, ha, 3, 0x10), record(4, lo, 3, 0x10);
    record(0x12, rel24, 1, 0x30);
    record(0x12, ha, 3, 0x3C), record(4, lo, 3, 0x3C);
    record(0, section, 2);
    record(0, addr32, 1, 0x30);   // a pointer to text+0x30
    record(0x1C, ha, 3, 0);       // a high half in the data: not an instruction
    record(0, end, 0);
    at = 0x150;
    record(0, section, 1);
    record(0x12, ha, 0, kDolData), record(4, lo, 0, kDolData);
    record(0x0E, rel24, 0, kDolEntry);
    record(0, end, 0);
    return b;
}

// Lifted for one placement (the low halves of the data's and the BSS's addresses
// past 0x8000, so the high halves carry), run at another.
constexpr uint32_t kLifted = 0x80107F80u, kLiftedBss = 0x80208000u;
constexpr uint32_t kActual = 0x80312340u, kActualBss = 0x80423460u;
constexpr uint32_t kDelta[2] = {kActual - kLifted, kActualBss - kLiftedBss};

void fn_first(rt::Cpu& c) { c.r[3] = 1; }
void fn_second(rt::Cpu& c) { c.r[3] = 2; }

// A second module (id 8, no BSS): a switch over r3 whose jump table is in the module's data,
// so it holds the addresses the module is linked at. Text at file 0x80 (0x40 bytes), the
// table at 0xC0: cases 0, 1 and 2 at text+0x20, +0x28 and +0x38, the default at +0x30.
std::vector<uint8_t> switch_rel_bytes() {
    std::vector<uint8_t> b(0x118, 0);
    put_be32(b, 0x00, 8);
    put_be32(b, 0x0C, 3);
    put_be32(b, 0x10, 0x4C);
    put_be32(b, 0x1C, 3);
    put_be32(b, 0x28, 0xD0);  // one import: this module
    put_be32(b, 0x2C, 8);
    b[0x30] = 1;              // prolog at text+0
    put_be32(b, 0x40, 32);
    put_be32(b, 0x44, 32);
    put_be32(b, 0x4C + 8, kText | 1), put_be32(b, 0x4C + 12, 0x40);
    put_be32(b, 0x4C + 16, kData), put_be32(b, 0x4C + 20, 0x10);
    const uint32_t text[16] = {
        0x28030002u, 0x4181002Cu,  // +00 cmplwi r3,2; bgt the default
        0x3C800000u, 0x5460103Au,  // +08 lis r4 (the table); slwi r0,r3,2
        0x38840000u, 0x7C04002Eu,  // +10 addi r4; lwzx r0,r4,r0
        0x7C0903A6u, 0x4E800420u,  // +18 mtctr r0; bctr
        0x38600000u, 0x4E800020u,  // +20 li r3,0; blr
        0x38600001u, 0x4E800020u,  // +28 li r3,1; blr
        0x3860FFFFu, 0x4E800020u,  // +30 li r3,-1; blr (the default)
        0x38600002u, 0x4E800020u,  // +38 li r3,2; blr
    };
    for (uint32_t i = 0; i < 16; ++i) put_be32(b, kText + 4 * i, text[i]);
    put_be32(b, 0xD0, 8), put_be32(b, 0xD4, 0xD8);
    size_t at = 0xD8;
    const auto record = [&](uint16_t delta, uint8_t type, uint8_t section, uint32_t addend = 0) {
        put_be32(b, at, (uint32_t{delta} << 16) | (uint32_t{type} << 8) | section);
        put_be32(b, at + 4, addend);
        at += 8;
    };
    record(0, 202, 1);
    record(0x0A, 6, 2, 0), record(8, 4, 2, 0);  // the table's address: lis at +08, addi at +10
    record(0, 202, 2);
    record(0, 1, 1, 0x20), record(4, 1, 1, 0x28), record(4, 1, 1, 0x38);
    record(0, 203, 0);
    return b;
}

// What RelImage::link refuses, one fault at a time in the first module: each with its reason
// (the lifter stops on it rather than lift a module it can't place).
void test_rejections() {
    struct Case {
        const char* what;
        std::function<void(std::vector<uint8_t>&, uint32_t&, uint32_t&)> spoil;
        const char* says;
    };
    // The first module's relocation records (rel_bytes): 0xF0 its own stream, 0x150 the DOL's.
    const auto type_at = [](std::vector<uint8_t>& b, size_t record, uint8_t type) { b[record + 2] = type; };
    const Case cases[] = {
        {"a file shorter than its header", [](auto& b, auto&, auto&) { b.resize(0x40); }, "header or file size"},
        {"version 2", [](auto& b, auto&, auto&) { put_be32(b, 0x1C, 2); }, "unsupported REL version"},
        {"a misaligned section table", [](auto& b, auto&, auto&) { put_be32(b, 0x10, 0x4E); }, "section or import table is outside"},
        {"an import table past the end", [](auto& b, auto&, auto&) { put_be32(b, 0x2C, 0x200); }, "section or import table is outside"},
        {"a placement off the module's alignment", [](auto&, auto& at, auto&) { at += 4; }, "misaligned or outside MEM1"},
        {"a BSS outside MEM1", [](auto&, auto&, auto& bss) { bss = 0x81800000u; }, "misaligned or outside MEM1"},
        {"a BSS over the file", [](auto&, auto& at, auto& bss) { bss = at + 0x20; }, "BSS overlaps the loaded file"},
        {"text not a whole number of words", [](auto& b, auto&, auto&) { put_be32(b, 0x4C + 12, 0x42); }, "invalid file bounds or alignment"},
        {"two sections in the same bytes", [](auto& b, auto&, auto&) { put_be32(b, 0x4C + 16, kText + 0x10); }, "sections overlap"},
        {"a BSS section of another size", [](auto& b, auto&, auto&) { put_be32(b, 0x20, 0x80); }, "unsupported REL BSS layout"},
        {"an epilog past its section", [](auto& b, auto&, auto&) { put_be32(b, 0x38, 0x40); }, "entry point is outside"},
        {"one module's relocations twice", [](auto& b, auto&, auto&) { put_be32(b, 0xE8, 7); }, "missing or repeated"},
        {"a relocation before its section", [&](auto& b, auto&, auto&) { type_at(b, 0xF0, 1); }, "precedes its section"},
        {"a section chosen without file data", [](auto& b, auto&, auto&) { b[0xF3] = 3; }, "without file data"},
        {"a patch past its section", [](auto& b, auto&, auto&) { b[0xF8] = 0x01; }, "outside or misaligned in its section"},
        {"a target past its section", [](auto& b, auto&, auto&) { put_be32(b, 0xFC, 0x100); }, "target is outside its section"},
        {"an unknown relocation type", [&](auto& b, auto&, auto&) { type_at(b, 0x138, 99); }, "unsupported REL relocation type 99 (relocation record at file offset 0x138)"},
        {"REL24 on an instruction that isn't a branch", [](auto& b, auto&, auto&) { put_be32(b, kText + 0x24, 0x60000000u); },
         "does not target a relative branch"},
        {"a stream without its end", [&](auto& b, auto&, auto&) { type_at(b, 0x170, 201); }, "missing its end marker (module 0, from file offset 0x150)"},
    };
    for (const Case& c : cases) {
        std::vector<uint8_t> b = rel_bytes();
        uint32_t at = kLifted, bss = kLiftedBss;
        c.spoil(b, at, bss);
        const auto linked = RelImage::link(b, at, bss);
        const bool refused = !linked && linked.error().find(c.says) != std::string::npos;
        if (!refused) std::println(stderr, "{}: {}", c.what, linked ? "linked" : linked.error());
        CHECK(refused);
    }
}

// The switch module lifted at one placement and linked at another: the switch takes the
// module's distance off the table's address before matching its cases.
void test_jump_table() {
    constexpr uint32_t lifted_at = 0x80600000u, actual_at = 0x80734560u, delta = actual_at - lifted_at;
    const std::vector<uint8_t> rel = switch_rel_bytes();
    const auto lifted = RelImage::link(rel, lifted_at, 0), actual = RelImage::link(rel, actual_at, 0);
    CHECK(lifted && actual);
    if (!lifted || !actual) return;
    const uint32_t text = lifted_at + kText;
    std::map<uint32_t, uint8_t> want;
    want[text + 0x08] = 0;
    CHECK(lifted->ha_relocations == want);
    for (const uint32_t c : {0x20u, 0x28u, 0x38u}) {
        const uint32_t i = c == 0x20u ? 0 : c == 0x28u ? 1 : 2;
        CHECK(read_be32(lifted->file.data() + kData + 4 * i) == text + c);
        CHECK(read_be32(actual->file.data() + kData + 4 * i) - delta == text + c);  // what the switch matches
    }
    auto dol = Dol::parse(dol_bytes());
    CHECK(dol && dol->add_analysis_sections(lifted->sections, lifted->file).has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    const uint32_t entry[] = {lifted->entries[0]};
    cfg.run(entry);
    CHECK(cfg.functions().contains(text));
    if (!cfg.functions().contains(text)) return;
    LiftInput in = lift_input(cfg, cfg.functions().at(text));
    in.rel_ha = [&](uint32_t pc) { return pc == text + 0x08 ? 0 : -1; };
    const Lifted plain = lift(in);
    in.relocatable = true;
    const Lifted moved = lift(in);
    // (By the target's word from the lowest target, with CTR's low two bits clear.)
    const std::string cases = std::format(" case 0u: goto L_{:08X}; case 2u: goto L_{:08X}; case 6u: goto L_{:08X};", text + 0x20, text + 0x28, text + 0x38);
    CHECK(moved.ok && moved.code.contains(std::format("switch ((((ctr - ::qilin::rt::g_rel_delta[0]) & ~3u) - 0x{:08X}u) >> 2) {{", text + 0x20) + cases));
    CHECK(plain.ok && plain.code.contains(std::format("switch (((ctr & ~3u) - 0x{:08X}u) >> 2) {{", text + 0x20) + cases));  // (not marked relocatable: the table as lifted)
    CHECK(moved.code.contains(std::format(" = 0u + {}u + ::qilin::rt::g_rel_delta[0];", (lifted_at + kData + 0x8000u) & 0xFFFF0000u)));
    if (failures) std::println(stderr, "{}", moved.code);
}

}  // namespace

int main() {
    const std::vector<uint8_t> rel = rel_bytes();
    const auto lifted = RelImage::link(rel, kLifted, kLiftedBss);
    const auto actual = RelImage::link(rel, kActual, kActualBss);
    CHECK(lifted && actual);
    if (!lifted || !actual) {
        std::println(stderr, "the synthetic module doesn't link: {}", lifted ? actual.error() : lifted.error());
        return 1;
    }
    const uint32_t text = kLifted + kText;

    // ---- the addis instructions recorded: those reaching into the module (0) and its BSS (1)
    std::map<uint32_t, uint8_t> want;
    want[text] = 0, want[text + 0x08] = 1, want[text + 0x30] = 1;
    CHECK(lifted->ha_relocations == want);
    CHECK(lifted->bss_section == 3 && lifted->entries[0] == text && lifted->entries[1] == text + 0x30);
    CHECK(read_be32(lifted->file.data() + kText) == 0x3C608011u);      // lis r3,0x8011 (data+4 is 0x80108044)
    CHECK(read_be32(lifted->file.data() + kText + 4) == 0x38638044u);  // addi r3,r3,-0x7FBC
    CHECK(read_be32(lifted->file.data() + kText + 0x10) == 0x3CA08000u && read_be32(lifted->file.data() + kText + 0x14) == 0x38A55678u);

    // ---- what the lifted code forms, plus the deltas, is what the module linked elsewhere holds
    const auto formed = [](const RelImage& image, uint32_t offset, uint32_t add) {
        const uint32_t high = read_be32(image.file.data() + kText + offset) & 0xFFFFu, low = read_be32(image.file.data() + kText + offset + 4);
        return (high << 16) + add + sext16(low);
    };
    for (const uint32_t offset : {0x00u, 0x08u, 0x10u, 0x30u}) {
        const auto it = lifted->ha_relocations.find(text + offset);
        const uint32_t add = it == lifted->ha_relocations.end() ? 0 : kDelta[it->second];
        CHECK(formed(*lifted, offset, add) == formed(*actual, offset, 0));
    }
    CHECK(formed(*actual, 0x00, 0) == kActual + kData + 4 && formed(*actual, 0x08, 0) == kActualBss + 0x10 &&
          formed(*actual, 0x10, 0) == kDolData && formed(*actual, 0x30, 0) == kActualBss + 0x3C);
    CHECK(read_be32(actual->file.data() + kData) == kActual + kText + 0x30);  // the data's pointer, as the game links it

    // ---- the lifted code: the delta at each recorded addis and nowhere else
    auto dol = Dol::parse(dol_bytes());
    CHECK(dol.has_value());
    if (!dol) return 1;
    CHECK(dol->add_analysis_sections(lifted->sections, lifted->file).has_value());
    Cfg cfg(*dol);
    cfg.run(lifted->entries);
    const auto rel_ha = [&](uint32_t pc) {
        const auto it = lifted->ha_relocations.find(pc);
        return it == lifted->ha_relocations.end() ? -1 : int{it->second};
    };
    const auto lift_at = [&](uint32_t start, std::function<int(uint32_t)> ha) {
        LiftInput in = lift_input(cfg, cfg.functions().at(start));
        in.rel_ha = std::move(ha);
        return lift(in);
    };
    CHECK(cfg.functions().contains(text) && cfg.functions().contains(text + 0x30) && cfg.functions().contains(kDolEntry));
    if (!cfg.functions().contains(text) || !cfg.functions().contains(text + 0x30)) return 1;
    const Lifted first = lift_at(text, rel_ha), second = lift_at(text + 0x30, rel_ha);
    CHECK(first.ok && second.ok);
    const auto count = [](const std::string& s, const std::string& what) {
        size_t n = 0;
        for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1)) ++n;
        return n;
    };
    CHECK(first.code.contains(std::format(" = 0u + {}u + ::qilin::rt::g_rel_delta[0];", 0x80110000u)));
    CHECK(first.code.contains(std::format(" = 0u + {}u + ::qilin::rt::g_rel_delta[1];", 0x80210000u)));
    CHECK(count(first.code, "g_rel_delta") == 2 && count(second.code, "g_rel_delta[1]") == 1 && count(second.code, "g_rel_delta") == 1);
    CHECK(first.code.contains(std::format("fn_{:08X}(c);", text + 0x30)) && first.code.contains(std::format("fn_{:08X}(c);", kDolEntry)));
    const Lifted plain = lift_at(text, {});
    CHECK(plain.ok && !plain.code.contains("g_rel_delta"));  // a DOL's own code: no relocations, no deltas
    // A high-half relocation on anything but addis is a mistake the lifted code stops on.
    const Lifted wrong = lift_at(text, [&](uint32_t pc) { return pc == text + 4 ? 0 : rel_ha(pc); });
    CHECK(wrong.ok && wrong.code.contains("a REL high-half relocation on an instruction other than addis"));
    if (failures) std::println(stderr, "{}", first.code);

    // ---- calls into the module where the game linked it reach the functions lifted for the other placement
    const rt::FunctionEntry functions[] = {{kDolEntry, fn_first}, {text, fn_first}, {text + 0x30, fn_second}};
    rt::init({functions, {}});
    rt::Cpu c = rt::new_cpu();
    rt::g_rel_delta[0] = kDelta[0], rt::g_rel_delta[1] = kDelta[1];
    rt::set_code_alias(kActual, static_cast<uint32_t>(rel.size()), kLifted);
    const auto call = [&](uint32_t address) {
        c.r[3] = 0;
        rt::call(c, address);
        return c.r[3];
    };
    CHECK(call(kActual + kText) == 1 && call(kActual + kText + 0x30) == 2);
    CHECK(call(read_be32(actual->file.data() + kData)) == 2);  // through the module's own pointer, as linked
    CHECK(call(kActual + kText + 0x30) == 2);                  // again: from the call cache
    CHECK(call(text + 0x30) == 2 && call(kDolEntry) == 1);     // the lifted addresses, and the DOL, as ever
    // Unlinked and linked again elsewhere: the old placement's cached calls are gone.
    constexpr uint32_t kAgain = 0x80500000u;
    rt::set_code_alias(kAgain, static_cast<uint32_t>(rel.size()), kLifted);
    CHECK(call(kAgain + kText + 0x30) == 2 && call(kAgain + kText) == 1);
    rt::set_code_alias(0, 0, 0);
    CHECK(call(text) == 1);

    test_jump_table();
    test_rejections();

    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("all tests passed");
    return 0;
}
