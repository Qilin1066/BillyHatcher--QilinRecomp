// The shape matcher (sdk_match.hpp). Runtime code: no std::format.
#include "sdk_match.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <unordered_map>

#include "builds.hpp"
#include "dol.hpp"

namespace qilin::sdk {

namespace {

#define SDK_SOURCE(id, sha256)
#define SDK_SHAPE(name, pinned, words, hash, before, before_distance, after, after_distance) \
    {name, pinned, words, hash, before, before_distance, after, after_distance},
#define SDK_RECIPE(name, function, reference, delta)
#define SDK_BOUNDARY(pinned, function)
constexpr Shape kShapes[] = {
#include "sdk_fingerprints.inc"
};
#undef SDK_SHAPE
#undef SDK_RECIPE
#define SDK_SHAPE(name, pinned, words, hash, before, before_distance, after, after_distance)
#define SDK_RECIPE(name, function, reference, delta) {name, function, reference, delta},
constexpr Recipe kRecipes[] = {
#include "sdk_fingerprints.inc"
};
#undef SDK_RECIPE
#undef SDK_BOUNDARY
#define SDK_RECIPE(name, function, reference, delta)
#define SDK_BOUNDARY(pinned, function) {pinned, function},
constexpr Boundary kBoundaries[] = {
#include "sdk_fingerprints.inc"
};
#undef SDK_BOUNDARY
#define SDK_BOUNDARY(pinned, function)
#undef SDK_SOURCE
#undef SDK_SHAPE
#undef SDK_RECIPE
#define SDK_SOURCE(id, sha256) constexpr std::string_view kSourceId = id, kSourceSha256 = sha256;
#define SDK_SHAPE(name, pinned, words, hash, before, before_distance, after, after_distance)
#define SDK_RECIPE(name, function, reference, delta)
#include "sdk_fingerprints.inc"
#undef SDK_SOURCE
#undef SDK_SHAPE
#undef SDK_RECIPE
#undef SDK_BOUNDARY

uint64_t power(uint32_t n) {
    uint64_t r = 1, b = kHashBase;
    for (; n; n >>= 1, b *= b)
        if (n & 1) r *= b;
    return r;
}

// The text sections as masked words, with the hash of every prefix: any run's hash in O(1).
class Text {
public:
    explicit Text(const Dol& dol) {
        for (const DolSection& s : dol.sections) {
            if (!s.text) continue;
            Section t{s.address, {0}};
            const uint32_t n = s.size / 4;
            t.prefix.reserve(n + 1);
            for (uint32_t i = 0; i < n; ++i) t.prefix.push_back(t.prefix.back() * kHashBase + mask_word(dol.u32(s.address + 4 * i)));
            sections_.push_back(std::move(t));
        }
    }
    bool empty() const { return sections_.empty(); }
    // The hash of the n words at `address`, if they are all in one text section.
    bool at(uint32_t address, uint32_t n, uint64_t& hash) const {
        for (const Section& s : sections_) {
            const uint64_t words = s.prefix.size() - 1;
            if (address < s.address || (address - s.address) % 4 || (address - s.address) / 4 + uint64_t{n} > words) continue;
            const size_t i = (address - s.address) / 4;
            hash = s.prefix[i + n] - s.prefix[i] * power(n);
            return true;
        }
        return false;
    }
    // For each wanted hash of runs of n words: how many runs have it (up to 2) and the first one's address.
    void find(uint32_t n, std::unordered_map<uint64_t, std::pair<unsigned, uint32_t>>& wanted) const {
        // A filter on the hash's low 16 bits first: most runs are no shape's.
        std::array<uint64_t, 1024> filter{};
        for (const auto& [h, hit] : wanted) filter[(h & 0xFFFF) >> 6] |= uint64_t{1} << (h & 63);
        const uint64_t p = power(n);
        for (const Section& s : sections_) {
            const size_t words = s.prefix.size() - 1;
            for (size_t i = 0; i + n <= words; ++i) {
                const uint64_t h = s.prefix[i + n] - s.prefix[i] * p;
                if (!(filter[(h & 0xFFFF) >> 6] >> (h & 63) & 1)) continue;
                const auto it = wanted.find(h);
                if (it == wanted.end()) continue;
                if (it->second.first < 2) ++it->second.first;
                if (it->second.first == 1) it->second.second = s.address + static_cast<uint32_t>(4 * i);
            }
        }
    }

private:
    struct Section {
        uint32_t address;
        std::vector<uint64_t> prefix;
    };
    std::vector<Section> sections_;
};

std::string hex(uint32_t v) {
    char s[16];
    std::snprintf(s, sizeof s, "%08X", static_cast<unsigned>(v));
    return s;
}

}  // namespace

const Fingerprints& fingerprints() {
    static const Fingerprints f{kSourceId, kSourceSha256, kShapes, kRecipes, kBoundaries};
    return f;
}

uint32_t mask_word(uint32_t w) {
    const uint32_t op = w >> 26, ra = (w >> 16) & 31;
    if (op == 18) return w & 0xFC000003u;  // b, bl: its target
    if (op == 12 || op == 13 || op == 14 || op == 15 || op == 24 || op == 25) return op == 14 && ra == 0 ? w : w & 0xFFFF0000u;
    if (op >= 32 && op <= 55) return ra == 1 ? w : w & 0xFFFF0000u;
    if (op == 56 || op == 57 || op == 60 || op == 61) return ra == 1 ? w : w & 0xFFFFF000u;
    return w;
}

uint64_t hash_words(std::span<const uint32_t> masked) {
    uint64_t h = 0;
    for (const uint32_t w : masked) h = h * kHashBase + w;
    return h;
}

std::vector<std::pair<uint32_t, uint32_t>> references(const Dol& dol, uint32_t start, uint32_t end, uint32_t r13, uint32_t r2) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    uint32_t value[32] = {};
    bool known[32] = {};
    const auto s16 = [](uint32_t imm) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(imm))); };
    for (uint32_t a = start; a < end && dol.mapped(a, 4); a += 4) {
        const uint32_t w = dol.u32(a), op = w >> 26, d = w >> 21 & 31, ra = w >> 16 & 31, imm = w & 0xFFFFu;
        auto base = [&](uint32_t r, uint32_t& v) {
            if (r == 13 && !known[13]) return v = r13, true;
            if (r == 2 && !known[2]) return v = r2, true;
            if (known[r]) return v = value[r], true;
            return false;
        };
        uint32_t b = 0;
        if (op == 15) {  // addis: lis when rA is 0
            if (ra == 0) value[d] = imm << 16, known[d] = true;
            else if (base(ra, b)) value[d] = b + (imm << 16), known[d] = true;
            else known[d] = false;
            continue;
        }
        if (op == 14) {  // addi (li when rA is 0)
            if (ra != 0 && base(ra, b)) {
                value[d] = b + s16(imm), known[d] = true;
                out.emplace_back(a, value[d]);
            } else {
                known[d] = false;
            }
            continue;
        }
        if (op == 24) {  // ori rA, rS, imm (the destination is rA)
            if (known[d]) {
                value[ra] = value[d] | imm, known[ra] = true;
                out.emplace_back(a, value[ra]);
            } else {
                known[ra] = false;
            }
            continue;
        }
        if (op >= 32 && op <= 55) {  // D-form loads and stores (lmw/stmw included)
            if (base(ra, b)) out.emplace_back(a, b + s16(imm));
            const bool store = op == 36 || op == 37 || op == 38 || op == 39 || op == 44 || op == 45 || op == 47 ||
                               (op >= 52 && op <= 55);
            if (!store && op < 48) known[d] = false;  // an integer load writes rD (lmw: from rD up)
            if (op == 46)
                for (uint32_t r = d; r < 32; ++r) known[r] = false;
            continue;
        }
        if (op == 18 && (w & 1u)) {  // bl: the callee may change the volatile registers
            for (uint32_t r = 0; r <= 12; ++r) known[r] = false;
            continue;
        }
        if (op == 31 || op == 21 || op == 20 || op == 23 || op == 28 || op == 29 || op == 7 || op == 8 || op == 12 ||
            op == 13) {
            // Most of these write rD (X-form) or rA (rlwinm, andi., mulli, addic ...): forget both.
            known[d] = false;
            known[ra] = false;
        }
    }
    return out;
}

std::vector<unsigned> count_shapes(const Dol& dol, std::span<const std::pair<uint32_t, uint64_t>> shapes) {
    const Text text(dol);
    std::map<uint32_t, std::unordered_map<uint64_t, std::pair<unsigned, uint32_t>>> by_length;
    for (const auto& [words, hash] : shapes) by_length[words][hash];
    for (auto& [n, wanted] : by_length) text.find(n, wanted);
    std::vector<unsigned> counts;
    for (const auto& [words, hash] : shapes) counts.push_back(by_length[words][hash].first);
    return counts;
}

uint32_t Result::operator[](std::string_view name) const {
    for (const auto& [n, a] : found)
        if (n == name) return a;
    return 0;
}

Result match(const Dol& dol, const Fingerprints& data) {
    Result r;
    const Text text(dol);
    if (text.empty()) {
        r.problem = "main.dol has no code";
        return r;
    }
    std::map<std::string_view, uint32_t> found;
    // Unique shapes, by their length.
    std::map<uint32_t, std::unordered_map<uint64_t, std::pair<unsigned, uint32_t>>> by_length;
    for (const Shape& s : data.shapes)
        if (s.words >= kMinSearchWords) by_length[s.words][s.hash];
    for (auto& [n, wanted] : by_length) text.find(n, wanted);
    for (const Shape& s : data.shapes) {
        if (s.words < kMinSearchWords) continue;
        const auto& hit = by_length[s.words][s.hash];
        if (hit.first == 1) found[s.name] = hit.second;
    }
    // Next to found ones, until nothing more is found.
    for (bool more = true; more;) {
        more = false;
        for (const Shape& s : data.shapes) {
            if (found.contains(s.name)) continue;
            uint32_t at = 0;
            uint64_t h = 0;
            if (const auto b = found.find(s.before);
                !s.before.empty() && b != found.end() && text.at(b->second + s.before_distance, s.words, h) && h == s.hash)
                at = b->second + s.before_distance;
            else if (const auto a = found.find(s.after);
                     !s.after.empty() && a != found.end() && text.at(a->second - s.after_distance, s.words, h) && h == s.hash)
                at = a->second - s.after_distance;
            if (at) {
                found[s.name] = at;
                more = true;
            }
        }
    }
    // Data, from the witnesses' code, in the recipes' order (the small-data bases first).
    for (const Recipe& v : data.recipes) {
        const auto f = found.find(v.function);
        if (f == found.end()) continue;
        const Shape* shape = nullptr;
        for (const Shape& s : data.shapes)
            if (s.name == v.function) shape = &s;
        if (!shape) continue;
        const auto sda = found.find("_SDA_BASE_"), sda2 = found.find("_SDA2_BASE_");
        const auto refs = references(dol, f->second, f->second + 4 * shape->words, sda == found.end() ? 0 : sda->second,
                                     sda2 == found.end() ? 0 : sda2->second);
        if (v.reference < refs.size()) found[v.name] = refs[v.reference].second + static_cast<uint32_t>(v.delta);
    }
    for (const auto& [name, address] : found)
        if (!is_anchor(name)) r.found.emplace_back(name, address);
    for (const Shape& s : data.shapes)
        if (const auto f = found.find(s.name); f != found.end()) r.anchors.emplace_back(s.pinned, f->second);
    std::sort(r.anchors.begin(), r.anchors.end());
    return r;
}

std::vector<std::pair<std::string_view, uint32_t>> pal_settings(const Dol& dol, uint32_t sound_mode, uint32_t from, uint32_t to) {
    constexpr uint32_t kBlr = 0x4E800020u, kMostWords = 64;
    struct Accessor {
        std::vector<uint32_t> calls;
        bool one_byte = true, stores = false;
        uint32_t offset = 0;  // of the bytes read and written, off anything but the stack pointer
        uint32_t end = 0;     // 0: no end found
    };
    const auto read = [&](uint32_t start) {
        Accessor f;
        for (uint32_t a = start; a < start + 4 * kMostWords && dol.mapped(a, 4); a += 4) {
            const uint32_t w = dol.u32(a), op = w >> 26;
            if (w == kBlr) {
                f.end = a + 4;
                break;
            }
            if (op == 18 && (w & 3u) == 1) {  // bl
                uint32_t distance = w & 0x03FFFFFCu;
                if (distance & 0x02000000u) distance |= 0xFC000000u;
                f.calls.push_back(a + distance);
            }
            if ((op == 34 || op == 38) && (w >> 16 & 31) != 1) {  // lbz, stb
                const uint32_t offset = w & 0xFFFFu;
                if (f.offset && f.offset != offset) f.one_byte = false;
                f.offset = offset;
                f.stores = f.stores || op == 38;
            }
        }
        return f;
    };
    std::vector<std::pair<std::string_view, uint32_t>> found;
    if (!sound_mode || !from || from >= to || to - from > 0x1000) return found;
    // (interrupts off, on again where the SRAM is locked already, and the unlock; a setter has two of those)
    const Accessor sound = read(sound_mode);
    if (!sound.end || sound.calls.size() != 3) return found;
    std::map<std::string_view, std::vector<uint32_t>> all;
    for (uint32_t a = from; a < to;) {
        const Accessor f = read(a);
        if (!f.end) break;
        const bool same = f.calls.size() == (f.stores ? 4u : 3u) && std::equal(sound.calls.begin(), sound.calls.end(), f.calls.begin()) &&
                          f.calls.back() == sound.calls.back();
        if (same && f.one_byte) {
            if (f.offset == 0x12 && !f.stores) all["OSGetLanguage"].push_back(a);
            if (f.offset == 0x11) all[f.stores ? "OSSetEuRgb60Mode" : "OSGetEuRgb60Mode"].push_back(a);
        }
        a = f.end;
    }
    for (const auto& [name, at] : all)
        if (at.size() == 1) found.emplace_back(name, at[0]);
    return found;
}

std::string check_pinned(const Dol& dol, const Fingerprints& data) {
    std::string problems;
    if (dol.sha256 != data.source_sha256)
        return "this main.dol isn't " + std::string(data.source_id) + "'s (SHA-256 " + dol.sha256 + ", the shapes' " +
               std::string(data.source_sha256) + ")\n";
    const Result r = match(dol, data);
    if (!r.problem.empty()) return r.problem + "\n";
    for (const Shape& s : data.shapes) {
        const uint32_t got = is_anchor(s.name) ? [&] {
            for (const auto& [from, to] : r.anchors)
                if (from == s.pinned) return to;
            return 0u;
        }()
                                               : r[s.name];
        if (got != s.pinned)
            problems += std::string(s.name) + ": " + (got ? "found at " + hex(got) : std::string("not found")) + ", " +
                        std::string(data.source_id) + " has it at " + hex(s.pinned) + "\n";
    }
    // Every place of the table, data included, where the table has it.
    for (const Place& p : pinned_build().places) {
        const uint32_t got = r[p.name];
        if (got != p.address)
            problems += std::string(p.name) + ": " + (got ? "found at " + hex(got) : std::string("not found")) + ", " +
                        std::string(data.source_id) + "'s table has " + hex(p.address) + "\n";
    }
    return problems;
}

}  // namespace qilin::sdk
