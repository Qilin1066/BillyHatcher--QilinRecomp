// qilin: Billy Hatcher and the Giant Egg (GameCube) static recompiler.
//
//   qilin info    <main.dol> [--json out.json]   SHA-256, supported build, entry point, sections, BSS
//   qilin insns   <main.dol> [-o out.txt]        every word of the text sections, decoded
//                                                (for the binutils cross-check)
//   qilin disasm  <words.bin> [--base addr] [-o out.txt]
//                                                a file of big-endian words, decoded (encoding sweep)
//   qilin profile <main.dol>                     instruction profile of the text sections
//   qilin cfg     <main.dol> [--json out.json]   function discovery + control flow, summary
//   qilin coverage <main.dol> [--list]           word accounting of the text: code / padding / unknown
//   qilin suspects <main.dol>                    functions with problems, for review
//   qilin polls   <main.dol>                     poll loops (idle.hpp): function, back edge, loop head
//   qilin lift    <main.dol> -o <dir> [--plan plan.tsv | --plans <dir>] [--files n] [--game ID]
//                                                the game's code as C++ (--out is -o); --plans
//                                                takes <dir>/<disc id>/plan.tsv for main.dol's
//                                                build, or one moved from GEZE8P's by the shapes
//                                                (builds.hpp); --game names the release when no
//                                                --movie-disc gives its disc
//   qilin sdk     <main.dol> [--game ID] [-o out.txt]
//                                                every place of the build, found by its shape
//                                                (sdk_match.hpp); for GEZE8P, checked against its table
//   qilin fingerprints <GEZE8P main.dol> --plan data/GEZE8P/plan.tsv -o recomp/src/sdk_fingerprints.inc
//                                                the shapes, from the pinned build's code and table
//   qilin identify <disc image> --json [--build <title>]
//                                                what the image is, for the downloads' launcher: one
//                                                JSON object on stdout (identify.hpp); exit 0 the
//                                                supported build, 3 another, 2 unreadable
//
// Arguments are UTF-8 (on Windows read from the wide command line,
// command_line.hpp), and paths are made from them as UTF-8 (path.hpp), so a
// folder with an accented or other non-ASCII name works.
// Listings are one line per word: address, word, text ("8000310c 4e800020 bclr 20,lt,0").
// Exit status is non-zero on any error; nothing fails silently.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "builds.hpp"
#include "cfg.hpp"
#include "command_line.hpp"
#include "decoder.hpp"
#include "dol.hpp"
#include "sdk_match.hpp"
#include "rel.hpp"
#include "qilin/disc/disc.hpp"
#include "sha256.hpp"
#include "identify.hpp"
#include "lift.hpp"
#include "path.hpp"

#ifndef QILIN_VERSION
#define QILIN_VERSION "unknown"
#endif

using namespace qilin;

namespace {

struct Failure {
    std::string message;
};

int usage(std::FILE* to = stderr) {
    std::print(to,
               "qilin " QILIN_VERSION "\n"
               "usage:\n"
               "  qilin info    <main.dol> [--json out.json]\n"
               "  qilin insns   <main.dol> [-o out.txt]\n"
               "  qilin disasm  <words.bin> [--base addr] [-o out.txt]\n"
               "  qilin profile <main.dol>\n"
               "  qilin cfg     <main.dol> [--json out.json]\n"
               "  qilin coverage <main.dol> [--list]\n"
               "  qilin suspects <main.dol>\n"
               "  qilin polls   <main.dol>\n"
               "  qilin lift    <main.dol> -o <dir> [--plan plan.tsv | --plans <dir>] [--files n] [--leaf-single] [--no-ps-vectors] [--no-pipe-runs] [--full-sync] [--movie-disc <image>] [--game ID]\n"
               "  qilin sdk     <main.dol> [--game ID] [-o out.txt]\n"
               "  qilin fingerprints <GEZE8P main.dol> --plan plan.tsv -o sdk_fingerprints.inc\n"
               "  qilin identify <disc image> --json [--build <title>]\n"
               "  qilin --version\n");
    return to == stderr ? 2 : 0;
}

struct Args {
    std::string command, input;
    std::optional<std::string> out, json, plan, plans, movie_disc, game;
    uint32_t base = 0, files = 0;
    bool list = false, leaf_single = false, full_sync = false, no_ps_vectors = false, no_pipe_runs = false;
};

uint32_t parse_u32(std::string_view s) {
    int radix = 10;
    if (s.starts_with("0x") || s.starts_with("0X")) {
        s.remove_prefix(2);
        radix = 16;
    }
    uint32_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, radix);
    if (ec != std::errc{} || end != s.data() + s.size()) throw Failure{std::format("not a number: {}", s)};
    return v;
}

// A listing or JSON written over the main.dol it was made from would destroy the input: refused.
void refuse_overwriting_input(const Args& a) {
    if (a.command == "lift") return;  // (-o is a folder)
    for (const auto* out : {&a.out, &a.json}) {
        std::error_code ec;
        if (*out && std::filesystem::equivalent(native_path(a.input), native_path(**out), ec))
            throw Failure{std::format("{} would be written over its own input, {}: name another file", **out, a.input)};
    }
}

Args parse_args(std::span<char*> argv) {
    Args a;
    a.command = argv[1];
    for (size_t i = 2; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argv.size()) throw Failure{std::format("{} needs a value", arg)};
            return argv[++i];
        };
        if (arg == "-o" || arg == "--out") a.out = value();
        else if (arg == "--json") a.json = value();
        else if (arg == "--base") a.base = parse_u32(value());
        else if (arg == "--plan") a.plan = value();
        else if (arg == "--plans") a.plans = value();
        else if (arg == "--game") a.game = value();
        else if (arg == "--movie-disc" && a.command == "lift") a.movie_disc = value();
        else if (arg == "--files") a.files = parse_u32(value());
        else if (arg == "--list") a.list = true;
        else if (arg == "--leaf-single") a.leaf_single = true;
        else if (arg == "--full-sync") a.full_sync = true;
        else if (arg == "--no-ps-vectors") a.no_ps_vectors = true;
        else if (arg == "--no-pipe-runs") a.no_pipe_runs = true;
        else if (arg.starts_with("-")) throw Failure{std::format("unknown option {}", arg)};
        else if (a.input.empty()) a.input = arg;
        else throw Failure{std::format("unexpected argument {}", arg)};
    }
    if (a.input.empty()) throw Failure{"missing input file"};
    refuse_overwriting_input(a);
    return a;
}

Dol load_dol(const std::string& path) {
    auto dol = Dol::load(native_path(path));
    if (!dol) throw Failure{std::format("{}: {}", path, dol.error())};
    return std::move(*dol);
}

// stdout, or the -o file.
class Output {
public:
    explicit Output(const std::optional<std::string>& path) {
        if (!path) return;
#if defined(_WIN32)
        file_ = _wfopen(native_path(*path).c_str(), L"w");
#else
        file_ = std::fopen(path->c_str(), "w");
#endif
        if (!file_) throw Failure{std::format("cannot write {}", *path)};
    }
    ~Output() {
        if (file_) std::fclose(file_);
    }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    std::FILE* get() const { return file_ ? file_ : stdout; }

    void finish() {
        std::FILE* out = get();
        const bool ok = std::ferror(out) == 0;
        const int result = file_ ? std::fclose(out) : std::fflush(out);
        file_ = nullptr;
        if (result != 0 || !ok) throw Failure{"cannot finish writing the listing"};
    }

private:
    std::FILE* file_ = nullptr;
};

void write_text_file(const std::filesystem::path& path, std::string_view text) {
    std::ofstream f(path, std::ios::binary);
    f << text;
    f.close();
    if (!f) throw Failure{std::format("cannot write {}", utf8_path(path))};
}

void list_words(std::FILE* out, std::span<const uint8_t> bytes, uint32_t base) {
    for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
        const uint32_t pc = base + static_cast<uint32_t>(i);
        const ppc::Insn in = ppc::decode(read_be32(bytes.data() + i));
        std::println(out, "{:08x} {:08x} {}", pc, in.word, ppc::disasm(in, pc));
    }
}

int cmd_info(const Args& a) {
    const Dol dol = load_dol(a.input);
    const std::string json = to_json(dol);
    if (a.json) {
        write_text_file(native_path(*a.json), json);
    } else {
        std::print("{}", json);
    }
    return 0;
}

int cmd_insns(const Args& a) {
    const Dol dol = load_dol(a.input);
    Output out(a.out);
    for (const DolSection& s : dol.sections)
        if (s.text) list_words(out.get(), dol.image().subspan(s.address - dol.base(), s.size), s.address);
    out.finish();
    return 0;
}

int cmd_disasm(const Args& a) {
    if (a.base % 4 != 0) throw Failure{"the disassembly base must be a multiple of 4"};
    const auto input = native_path(a.input);
    std::ifstream f(input, std::ios::binary);
    if (!f) throw Failure{std::format("cannot open {}", a.input)};
    std::error_code ec;
    const auto measured = std::filesystem::file_size(input, ec);
    const bool known_size = !ec;
    constexpr uint64_t address_space = uint64_t{1} << 32;
    if (known_size && measured % 4) throw Failure{std::format("{}: size is not a multiple of 4", a.input)};
    if (known_size && measured > address_space - a.base)
        throw Failure{std::format("{}: input extends beyond the 32-bit address space", a.input)};
    if (a.out && std::filesystem::equivalent(input, native_path(*a.out), ec))
        throw Failure{"the disassembly input and listing must be different files"};

    Output out(a.out);
    std::array<uint8_t, 16 * 1024> bytes;
    uint64_t address = a.base;
    do {
        f.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (f.bad() || (f.fail() && !f.eof())) throw Failure{std::format("cannot read {}", a.input)};
        const auto count = static_cast<size_t>(f.gcount());
        if (count % 4) throw Failure{std::format("{}: size is not a multiple of 4", a.input)};
        if (count > address_space - address)
            throw Failure{std::format("{}: input extends beyond the 32-bit address space", a.input)};
        if (count) list_words(out.get(), std::span(bytes).first(count), static_cast<uint32_t>(address));
        address += count;
    } while (!f.eof());
    if (known_size && address - a.base != measured)
        throw Failure{std::format("{} changed during disassembly", a.input)};
    out.finish();
    return 0;
}

int cmd_profile(const Args& a) {
    const Dol dol = load_dol(a.input);
    std::map<ppc::Op, uint64_t> counts;
    uint64_t words = 0;
    for (const DolSection& s : dol.sections) {
        if (!s.text) continue;
        for (uint32_t pc = s.address; pc < s.end(); pc += 4, ++words) ++counts[ppc::decode(dol.u32(pc)).op];
    }
    std::vector<std::pair<ppc::Op, uint64_t>> sorted(counts.begin(), counts.end());
    const auto label = [](ppc::Op op) -> std::string_view {
        return op == ppc::Op::invalid ? "(not an instruction)" : ppc::spec(op).name;
    };
    std::ranges::sort(sorted, [&](const auto& x, const auto& y) {
        if (x.second != y.second) return x.second > y.second;
        return label(x.first) < label(y.first);
    });
    std::println("{} words in text sections, {} distinct instructions", words,
                 sorted.size() - (counts.contains(ppc::Op::invalid) ? 1 : 0));
    uint64_t paired = 0, privileged = 0, floating = 0;
    for (const auto& [op, n] : sorted) {
        const ppc::Spec& s = ppc::spec(op);
        if (s.flags & ppc::kPaired) paired += n;
        if (s.flags & ppc::kPrivileged) privileged += n;
        if (s.flags & ppc::kFloat) floating += n;
        std::println("{:>10} {:6.3f}%  {}", n, 100.0 * double(n) / double(words), label(op));
    }
    std::println("floating point {}, paired single {}, privileged {}", floating, paired, privileged);
    return 0;
}

int cmd_cfg(const Args& a) {
    const Dol dol = load_dol(a.input);
    Cfg cfg(dol);
    cfg.run();
    std::print("{}", cfg.summary());
    for (const Suspect& s : cfg.unread_switches()) std::println("function {:08X}: {}", s.start, s.why);
    for (const uint32_t at : cfg.table_calls()) std::println("the bctr at {:08X} calls through a table of functions", at);
    if (a.json) {
        write_text_file(native_path(*a.json), cfg.to_json());
    }
    return 0;
}

int cmd_coverage(const Args& a) {
    const Dol dol = load_dol(a.input);
    Cfg cfg(dol);
    cfg.run();
    uint64_t unknown = 0;
    for (const Coverage& c : cfg.coverage()) {
        const uint64_t words = c.code + c.padding + c.dead + c.data + c.unknown;
        std::println("{} {:08X}-{:08X}: {} words: code {} ({}), padding {}, dead {}, data {}, unknown {} ({}) in {} spans", c.section,
                     c.lo, c.hi, words, c.code, percent(c.code, words, 3), c.padding, c.dead, c.data, c.unknown,
                     percent(c.unknown, words, 3), c.unknown_spans.size());
        if (a.list) {
            for (const auto& [lo, hi] : c.unknown_spans) std::println("  {:08X}-{:08X} ({} words)", lo, hi, (hi - lo) / 4);
            for (const auto& [lo, hi] : c.dead_spans) std::println("  dead {:08X}-{:08X} ({} words)", lo, hi, (hi - lo) / 4);
            for (const auto& [lo, hi] : c.data_spans) std::println("  data {:08X}-{:08X} ({} words)", lo, hi, (hi - lo) / 4);
        }
        unknown += c.unknown;
    }
    return unknown ? 3 : 0;
}

int cmd_suspects(const Args& a) {
    const Dol dol = load_dol(a.input);
    Cfg cfg(dol);
    cfg.run();
    for (const Suspect& s : cfg.suspects()) std::println("{:08X} {}", s.start, s.why);
    std::string rejected;
    for (uint32_t r : cfg.rejected()) rejected += std::format(" {:08X}", r);
    std::println("{} suspects; rejected starts: {}{}", cfg.suspects().size(), cfg.rejected().size(), rejected);
    return 0;
}

// The loops whose back edge the lifter gives to hooks->idle (idle.hpp), one
// per line: the function, the branch back and the loop's head.
int cmd_polls(const Args& a) {
    const Dol dol = load_dol(a.input);
    Cfg cfg(dol);
    cfg.run();
    size_t loops = 0, functions = 0;
    for (const auto& [start, f] : cfg.functions()) {
        const LiftInput in = lift_input(cfg, f);
        if (!lift(in).ok) continue;  // a stub has no loops to give away
        bool any = false;
        for (const auto& [pc, i] : in.insns) {
            if ((i.op != ppc::Op::b && i.op != ppc::Op::bc) || i.lk()) continue;
            const uint32_t target = i.branch_target(pc);
            if (target > pc || target < start || !poll_loop(in.insns, target, pc, in.pure_call)) continue;
            std::println("{:08X} {:08X} {:08X}", start, pc, target);
            ++loops;
            any = true;
        }
        functions += any;
    }
    std::println("{} poll loops in {} functions", loops, functions);
    return 0;
}

// Every function, lifted to C++ if it's all in the current slice, else a stub
// that traps with the reason. Writes functions.hpp, lifted_NNN.cpp, table.cpp
// and unlifted.txt into the -o directory.
// The library plan (data/<build>/plan.tsv): address ranges, each lifted,
// replaced (native code at the library's API), dropped (never runs) or wrapped
// (a range of one function: the address is the runtime's, as for replace, and
// the lifted original stays, under another name, for the native wrapper to call).
struct PlanRange {
    uint32_t start, end;
    std::string plan, library;
};
std::vector<PlanRange> load_plan(const std::string& path) {
    std::ifstream f(native_path(path), std::ios::binary);
    if (!f) throw Failure{std::format("cannot read {}", path)};
    std::vector<PlanRange> out;
    std::string line;
    for (unsigned n = 1; std::getline(f, line); ++n) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find('\0') != std::string::npos)
            throw Failure{std::format("{}:{}: embedded NUL in plan", path, n)};
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> col;
        for (size_t i = 0;;) {
            const size_t t = line.find('\t', i);
            col.push_back(line.substr(i, t == std::string::npos ? t : t - i));
            if (t == std::string::npos) break;
            i = t + 1;
        }
        if (col.size() != 4 || (col[2] != "lift" && col[2] != "replace" && col[2] != "drop" && col[2] != "wrap"))
            throw Failure{std::format("{}:{}: expected start, end, lift|replace|drop|wrap, library", path, n)};
        const auto address = [&](const std::string& text) {
            try {
                return parse_u32("0x" + text);
            } catch (const Failure&) {
                throw Failure{std::format("{}:{}: {} isn't an address (8 hex digits, no 0x)", path, n, text)};
            }
        };
        PlanRange r{address(col[0]), address(col[1]), col[2], col[3]};
        if (r.end <= r.start) throw Failure{std::format("{}:{}: empty range", path, n)};
        for (const PlanRange& o : out) {  // disjoint, or one inside the other
            if (r.start == o.start && r.end == o.end && (r.plan != o.plan || r.library != o.library))
                throw Failure{std::format("{}:{}: {:08X}-{:08X} has conflicting plan rows", path, n, r.start, r.end)};
            if (r.start < o.end && o.start < r.end && !(r.start >= o.start && r.end <= o.end) && !(o.start >= r.start && o.end <= r.end))
                throw Failure{std::format("{}:{}: {:08X}-{:08X} overlaps {:08X}-{:08X} without nesting", path, n, r.start, r.end, o.start, o.end)};
        }
        out.push_back(std::move(r));
    }
    if (!f.eof() || f.bad()) throw Failure{std::format("cannot read the complete plan {}", path)};
    return out;
}

// A C++ string literal holding s.
std::string cpp_string(std::string_view s) {
    std::string q = "\"";
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') q += '\\', q += static_cast<char>(ch);
        else if (ch < 0x20 || ch >= 0x7F) q += std::format("\\{:03o}", ch);
        else q += static_cast<char>(ch);
    }
    return q + "\"";
}

// The disc's ID and revision (its header), for --movie-disc; "" with no disc.
struct DiscId {
    std::string id;
    unsigned revision = 0;
};
DiscId disc_id_of(const std::string& path) {
    const auto disc = qilin::disc::Disc::open(native_path(path));
    if (!disc) throw Failure{disc.error()};
    return {disc->header().game_id, disc->header().revision};
}

// The movie module, from the disc of the build lifted: the pinned build's must be the module
// it was checked with (its SHA-256 and prolog); a build found by shape takes its own disc's,
// linked at the same placement (the runtime moves it to where the game links it, rel_module.cpp).
RelImage load_movie_rel(const Build& build, const std::string& path) {
    const auto disc = qilin::disc::Disc::open(native_path(path));
    if (!disc) throw Failure{disc.error()};
    const auto& header = disc->header();
    if (header.game_id != build.disc_id || header.revision != build.revision || header.disc_number != 0)
        throw Failure{std::format("the movie module: {} is {} revision {}, not {} revision {}", path, header.game_id, header.revision,
                                  build.disc_id, build.revision)};
    const auto* entry = disc->find(movie_rel::path);
    if (!entry || entry->directory || entry->size > kMem1Size)
        throw Failure{"movie_module.rel is missing or has an invalid size"};
    std::vector<uint8_t> bytes(entry->size);
    if (const auto read = disc->read_file(*entry, 0, bytes); !read) throw Failure{read.error()};
    if (!build.movie_sha256.empty() && sha256_hex(bytes) != build.movie_sha256)
        throw Failure{std::format("movie_module.rel differs from {}'s module", build.disc_id)};
    auto linked = RelImage::link(bytes, movie_rel::address, movie_rel::bss);
    if (!linked) throw Failure{"movie_module.rel: " + linked.error()};
    if (build.checked() && linked->entries[0] != movie_rel::prolog) throw Failure{"unexpected movie module prolog address"};
    return std::move(*linked);
}

const char* native_helper(const Dol& dol, const Build* build, const Function& f) {
    // Only use a fast path when the lifted routine has the verified SDK instructions, at the
    // place the build's description gives (builds.cpp); none for a main.dol no build describes.
    if (!build) return nullptr;
    for (const MemoryRoutine& routine : build->memory_routines) {
        if (f.start == build->address(routine.place) && f.end - f.start == routine.size &&
            sha256_hex(dol.image().subspan(f.start - dol.base(), routine.size)) == routine.digest)
            return routine.helper;
    }
    return nullptr;
}

// The same for the movie module's code, by its bytes as linked.
const char* movie_helper(const RelImage& movie, const Build* build, const Function& f) {
    if (!build) return nullptr;
    for (const DolSection& section : movie.sections) {
        if (!section.text || f.start < section.address || f.end > section.address + section.size) continue;
        const auto bytes = std::span{movie.file}.subspan(section.offset + (f.start - section.address), f.end - f.start);
        for (const MemoryRoutine& routine : build->movie_routines)
            if (bytes.size() == routine.size && sha256_hex(bytes) == routine.digest) return routine.helper;
    }
    return nullptr;
}

// The pinned build's plan moved to a build found by shape: each boundary inside the code lies as
// far from where its function was found as it did in the pinned build (sdk_match.hpp's
// boundaries); one outside the text (MEM1's bounds) stays. A boundary whose function wasn't found
// stops the lift, naming it.
std::vector<PlanRange> move_plan(const std::vector<PlanRange>& pinned, const FoundBuild& found) {
    const sdk::Fingerprints& data = sdk::fingerprints();
    std::vector<std::string> lost;
    const auto move = [&](uint32_t b) -> uint32_t {
        for (const sdk::Boundary& at : data.boundaries) {
            if (at.pinned != b) continue;
            if (const uint32_t to = found.anchor(at.function)) return to + (b - at.function);
            lost.push_back(std::format("{:08X} (by the function at {:08X} in {})", b, at.function, data.source_id));
            return b;
        }
        return b;  // outside the code: MEM1's bounds
    };
    std::vector<PlanRange> out;
    for (const PlanRange& r : pinned) out.push_back({move(r.start), move(r.end), r.plan, r.library});
    if (!lost.empty()) {
        std::string text = std::format("{} of {}'s plan boundaries weren't found in {} by their functions' shape:", lost.size(),
                                       data.source_id, found.build.disc_id);
        for (const std::string& l : lost) text += " " + l;
        throw Failure{text};
    }
    return out;
}

// The description main.dol is: the pinned one by its SHA-256, else the release `disc_id` names,
// its places found by shape (stopping with what isn't). Kept in `storage` for a found one.
const Build* describe(const Dol& dol, const std::string& input, const std::optional<DiscId>& disc, FoundBuild& storage) {
    if (const Build* pinned = build_for(dol)) {
        if (!disc || (disc->id == pinned->disc_id && disc->revision == pinned->revision)) return pinned;
        if (disc->id != pinned->disc_id)
            throw Failure{std::format("{} is {}'s main.dol, but its disc says {} revision {}", input, pinned->disc_id, disc->id, disc->revision)};
    }
    if (!disc)
        throw Failure{std::format("{} isn't {}'s main.dol (SHA-256 {}): name its release with --game <disc ID>, or give its disc "
                                  "with --movie-disc, to find its places by shape",
                                  input, pinned_build().disc_id, dol.sha256)};
    const auto region = candidate_for(disc->id, disc->revision);
    if (!region || region->checked()) {
        std::string known;
        for (const Build& b : builds()) known += std::format("{}{} revision {}", known.empty() ? "" : ", ", b.disc_id, b.revision);
        throw Failure{std::format("{} is {} revision {}, with a main.dol this port doesn't know (SHA-256 {}); it knows {}", input,
                                  disc->id, disc->revision, dol.sha256, known)};
    }
    storage = find_by_shape(*region, dol);
    if (!storage.ok())
        throw Failure{std::format("{} ({} revision {}, {}): {}. Its code differs there from {}'s: the shapes "
                                  "(recomp/src/sdk_fingerprints.inc, `qilin fingerprints`) need that build's own",
                                  input, region->disc_id, region->revision, region->title, describe_missing(storage), pinned_build().disc_id)};
    return &storage.build;
}

constexpr std::string_view kLiftedBanner = "// Generated by qilin lift: do not edit, do not commit.\n";

void remove_old_chunks(const std::filesystem::path& dir, size_t files) {
    std::vector<std::filesystem::path> obsolete;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = utf8_path(entry.path().filename());
        if (!name.starts_with("lifted_") || !name.ends_with(".cpp")) continue;
        const auto number = std::string_view(name).substr(7, name.size() - 11);
        size_t index = 0;
        const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), index);
        if (ec != std::errc{} || end != number.data() + number.size() ||
            index < files || name != std::format("lifted_{:03}.cpp", index)) continue;
        if (entry.symlink_status().type() != std::filesystem::file_type::regular) continue;
        std::ifstream old(entry.path(), std::ios::binary);
        std::array<char, kLiftedBanner.size()> header;
        old.read(header.data(), static_cast<std::streamsize>(header.size()));
        const bool generated = old && std::string_view(header.data(), header.size()) == kLiftedBanner;
        old.close();
        if (generated) obsolete.push_back(entry.path());
    }
    for (const auto& path : obsolete) std::filesystem::remove(path);
}

int cmd_lift(const Args& a) {
    if (!a.out) throw Failure{"lift needs -o <directory>"};
    if (a.plan && a.plans) throw Failure{"lift takes --plan or --plans, not both"};
    Dol dol = load_dol(a.input);
    // The build's description (builds.hpp): its fast paths, its movie module, and with --plans
    // its plan. One found by shape is checked against its own code first, before anything is written.
    std::optional<DiscId> disc;
    if (a.movie_disc) disc = disc_id_of(*a.movie_disc);
    if (a.game) {
        if (disc && disc->id != *a.game) throw Failure{std::format("--game {}: the disc is {}", *a.game, disc->id)};
        if (!disc) disc = DiscId{*a.game, 0};
    }
    FoundBuild found;
    const Build* build = nullptr;
    if (a.plans || a.movie_disc || a.game || build_for(dol)) build = describe(dol, a.input, disc, found);
    std::optional<RelImage> movie;
    if (a.movie_disc) {
        movie = load_movie_rel(*build, *a.movie_disc);
        if (auto added = dol.add_analysis_sections(movie->sections, movie->file); !added)
            throw Failure{added.error()};
    }
    Cfg cfg(dol);
    cfg.run(movie ? std::span<const uint32_t>{movie->entries} : std::span<const uint32_t>{});
    // In the player's build.log: what a report of a game that stops needs.
    for (const Suspect& s : cfg.unread_switches()) std::println(stderr, "qilin: function {:08X}: {}", s.start, s.why);
    for (const uint32_t at : cfg.table_calls()) std::println(stderr, "qilin: the bctr at {:08X} calls through a table of functions", at);
    if (build && !build->checked()) {
        const std::string problems = verify_build(*build, dol, [&](uint32_t at) { return cfg.functions().contains(at); });
        if (!problems.empty())
            throw Failure{std::format("{} is {} {}, {}; its places found by shape disagree with its code:\n{}", a.input, build->title,
                                      build->disc_id, build->source, problems)};
        std::println(stderr, "qilin: {} ({}), {}: its places were found by shape and agree with its code", build->title,
                     build->disc_id, build->source);
    }
    std::vector<PlanRange> plan;
    bool planned = a.plan.has_value();
    std::string moved_plan;  // a plan moved by the shapes, written beside the lifted code
    if (a.plan) plan = load_plan(*a.plan);
    if (a.plans) {
        planned = true;
        const std::filesystem::path plans = native_path(*a.plans);
        const std::filesystem::path own = plans / std::string(build->disc_id) / "plan.tsv";
        std::error_code ec;
        if (build->checked() || (region_for(build->disc_id, build->revision) && std::filesystem::exists(own, ec))) {
            plan = load_plan(utf8_path(own));
        } else {
            plan = move_plan(load_plan(utf8_path(plans / std::string(pinned_build().disc_id) / "plan.tsv")), found);
            moved_plan = std::format("# Moved by qilin lift from {}'s plan to {} revision {} by the shapes (sdk_match.hpp).\n"
                                     "# start\tend\tplan\tlibrary\n", pinned_build().disc_id, build->disc_id, build->revision);
            for (const PlanRange& r : plan) moved_plan += std::format("{:08X}\t{:08X}\t{}\t{}\n", r.start, r.end, r.plan, r.library);
        }
    }
    auto plan_of = [&](uint32_t start) -> const PlanRange* {
        if (!planned) return nullptr;
        const PlanRange* best = nullptr;  // the narrowest range holding the function decides
        for (const PlanRange& r : plan)
            if (start >= r.start && start < r.end && (!best || r.end - r.start < best->end - best->start)) best = &r;
        if (!best) throw Failure{std::format("function {:08X} is in no range of the plan", start)};
        return best;
    };
    const std::filesystem::path dir = native_path(*a.out);
    if (std::error_code ec; !std::filesystem::create_directories(dir, ec) && ec)
        throw Failure{std::format("cannot make the folder {}: {}", *a.out, ec.message())};
    // A file whose text is unchanged is left alone, so a build after an update
    // recompiles only what the update changed.
    auto write = [&](const std::string& name, const std::string& text) {
        {
            std::ifstream old(dir / name, std::ios::binary);
            if (old && std::string(std::istreambuf_iterator<char>(old), {}) == text) return;
        }
        write_text_file(dir / name, text);
    };

    if (movie) {
        std::string metadata = "#pragma once\n#include <cstdint>\n\nnamespace qilin::gen {\n"
            "struct MovieSection { uint32_t address, size; const char* sha256; };\n"
            "inline constexpr MovieSection kMovieText[] = {\n";
        for (const auto& section : movie->sections) {
            if (!section.text) continue;
            const auto bytes = std::span{movie->file}.subspan(section.offset, section.size);
            metadata += std::format("    {{0x{:08X}u, 0x{:X}u, \"{}\"}},\n",
                                    section.address, section.size, sha256_hex(bytes));
        }
        metadata += "};\n} // namespace qilin::gen\n";
        write("movie_rel.hpp", metadata);
    }

    const size_t total = cfg.functions().size();
    const size_t kChunk = a.files ? (total + a.files - 1) / a.files : 400;
    std::string header =
        "// Generated by qilin lift from local game code: do not edit, do not commit.\n"
        "#pragma once\n#include \"qilin/rt/system.hpp\"\n\nnamespace qilin::gen {\n";
    std::string table =
        "// Generated by qilin lift: every function, by address.\n#include \"functions.hpp\"\n\n"
        "namespace qilin::gen {\n";
    table += std::format("extern const char kDolSha256[] = \"{}\";\n", dol.sha256);
    table += "extern const FunctionEntry kFunctions[] = {\n";
    header += "using ::qilin::rt::FunctionEntry;\nusing ::qilin::rt::ReplacedEntry;\n"
              "extern const FunctionEntry kFunctions[];\nextern const unsigned kFunctionCount;\n"
              "// Functions the plan replaces or drops: each is a thunk into the runtime's registry.\n"
              "extern const ReplacedEntry kReplaced[];\nextern const unsigned kReplacedCount;\n"
              "// Functions the plan wraps: the lifted originals (fn_<address>_wrapped), for rt::wrapped.\n"
              "extern const FunctionEntry kWrapped[];\nextern const unsigned kWrappedCount;\n\n";
    std::string replaced_table =
        "// Generated by qilin lift: the functions the plan replaces or drops.\n#include \"functions.hpp\"\n\n"
        "namespace qilin::gen {\nextern const ReplacedEntry kReplaced[] = {\n";
    std::string wrapped_table = "extern const FunctionEntry kWrapped[] = {\n";
    std::string chunk, unlifted;
    bool chunk_has_native = false;
    std::map<std::string, size_t> reasons;
    size_t lifted = 0, stubs = 0, lifted_insns = 0, n = 0, files = 0, thunks = 0, dropped = 0, thunk_insns = 0, wrapped = 0;
    // What each lifted function, with everything it calls, may touch of the Cpu: a call's
    // write-backs and reads are cut down to that (lift.hpp, RegSet). Code the plan doesn't lift
    // has no summary, which makes it, and whatever can reach it, "everything".
    std::map<uint32_t, CallSummary> summaries;
    if (!a.full_sync)
        for (const auto& [start, f] : cfg.functions())
            if (const PlanRange* r = plan_of(start); !r || r->plan == "lift") summaries[start] = summarize(lift_input(cfg, f));
    const std::map<uint32_t, RegSet> effects = close_over_calls(summaries);
    const auto callee_regs = [&effects](uint32_t callee) {
        const auto it = effects.find(callee);
        return it == effects.end() ? nullptr : &it->second;
    };
    // A wrapped function is entered by calls only: a branch or a fall into it from another
    // function would reach the wrapper with that function's frame still up.
    for (const auto& [start, f] : cfg.functions()) {
        const PlanRange* r = plan_of(start);
        if (!r || r->plan != "wrap") continue;
        if (r->start != start) throw Failure{std::format("the plan's wrap range {:08X}-{:08X} must start at its function ({:08X} is inside it)", r->start, r->end, start)};
        for (const auto& [other, g] : cfg.functions())
            if (other != start && (g.tails.contains(start) || g.falls_into == start))
                throw Failure{std::format("can't wrap {:08X}: {:08X} {} it, so it isn't only called", start, other, g.falls_into == start ? "falls into" : "branches to")};
    }
    // A lifted function that changes the rounding direction: every file asks for the strict
    // floating-point environment (lift.hpp, changes_rounding). Replaced and dropped code isn't
    // lifted. And whether anything that runs writes GQR0 (LiftInput::gqr0_float): the lifted
    // functions. Replaced and dropped code never runs as guest code, and the runtime's natives
    // never write a GQR (Billy Hatcher's one other mtspr GQR0 is in MetroTRK's register restore,
    // dropped with the rest of the debugger stub: counting it kept every psq on the slow path).
    bool strict_fp = false, gqr0_float = true, xer_sticky_zero = true;
    for (const auto& [start, f] : cfg.functions()) {
        const PlanRange* r = plan_of(start);
        const bool lifted_here = !r || r->plan == "lift" || r->plan == "wrap";
        for (uint32_t at : f.insns) {
            const ppc::Insn in = cfg.insn(at);
            if (lifted_here && changes_rounding(in)) strict_fp = true;
            if (lifted_here && in.op == ppc::Op::mtspr && in.spr() == 912) gqr0_float = false;
            // XER[SO] and XER[OV] are set only by the overflow-enable forms and mtxer (LiftInput::xer_sticky_zero).
            if (lifted_here && (((ppc::spec(in.op).flags & ppc::kOe) && in.oe()) || (in.op == ppc::Op::mtspr && in.spr() == 1)))
                xer_sticky_zero = false;
        }
    }
    // The small data bases (LiftInput::small_data_fixed): __init_registers' values, which the
    // runtime sets before any lifted code runs and gives every new thread, where no lifted
    // function writes r2 or r13. The lifted main checks them once, as it starts.
    uint32_t r2_value = build ? build->address("_SDA2_BASE_") : 0, r13_value = build ? build->address("_SDA_BASE_") : 0;
    bool small_data_fixed = !a.full_sync && r2_value && r13_value;
    for (const auto& [start, f] : cfg.functions()) {
        const PlanRange* r = plan_of(start);
        if (!small_data_fixed || (r && r->plan != "lift" && r->plan != "wrap")) continue;
        const auto it = summaries.find(start);
        const uint32_t writes = it != summaries.end() ? it->second.assigned : summarize(lift_input(cfg, f)).assigned;
        if (writes & (1u << 2 | 1u << 13)) {
            std::println(stderr, "qilin: {:08X} writes r2 or r13: the small data bases stay registers", start);
            small_data_fixed = false;
        }
    }
    if (a.full_sync) xer_sticky_zero = false;  // (everything as it was, to measure against)
    const uint32_t main_at = build ? build->address("main") : 0;
    if (strict_fp) std::println(stderr, "qilin: the program changes FPSCR[RN]: the lifted files ask for the strict floating-point environment");
    auto flush = [&] {
        if (chunk.empty() && !a.files) return;
        write(std::format("lifted_{:03}.cpp", files++),
              std::string(kLiftedBanner) + (strict_fp ? strict_fp_preamble() : std::string()) + "#include \"functions.hpp\"\n" +
                  (chunk_has_native ? "#include \"qilin/rt/native_math.hpp\"\n#include \"qilin/rt/native_memory.hpp\"\n" : "") +
                  "\nnamespace qilin::gen {\nusing namespace ::qilin::rt;\n\n" + chunk + "}  // namespace qilin::gen\n");
        chunk.clear();
        chunk_has_native = false;
    };
    std::function<int(uint32_t)> rel_ha;
    if (movie)
        rel_ha = [&relocations = movie->ha_relocations](uint32_t pc) {
            const auto it = relocations.find(pc);
            return it == relocations.end() ? -1 : int{it->second};
        };
    const auto in_module = [&](uint32_t address) {
        if (!movie) return false;
        for (const auto& section : movie->sections)
            if (section.text && address - section.address < section.size) return true;
        return false;
    };
    for (const auto& [start, f] : cfg.functions()) {
        header += std::format("void {}(::qilin::rt::Cpu& c);\n", fn_name(start));
        table += std::format("    {{0x{:08X}u, {}}},\n", start, fn_name(start));
        if (const PlanRange* r = plan_of(start); r && r->plan == "wrap") {
            // The address is the runtime's; the original is lifted beside the thunk, under its other name.
            LiftInput input = lift_input(cfg, f);
            input.callee_regs = callee_regs;
            input.name = fn_name(start) + "_wrapped";
            input.gqr0_float = gqr0_float;
            input.xer_sticky_zero = xer_sticky_zero;
            input.small_data_fixed = small_data_fixed, input.r2_value = r2_value, input.r13_value = r13_value;
            input.rel_ha = rel_ha;
            input.relocatable = in_module(start);
            const Lifted l = lift(input);
            if (!l.ok) throw Failure{std::format("can't wrap {:08X}: {} at {:08X}", start, l.why, l.why_at)};
            header += std::format("void {}(::qilin::rt::Cpu& c);\n", input.name);
            chunk += std::format("void {}(Cpu& c) {{ c.hooks->replaced(c, 0x{:08X}u); }}\n\n", fn_name(start), start) + l.code + "\n";
            replaced_table += std::format("    {{0x{:08X}u, {}, false}},\n", start, cpp_string(r->library));
            wrapped_table += std::format("    {{0x{:08X}u, {}}},\n", start, input.name);
            ++thunks;
            ++wrapped;
            lifted_insns += f.insns.size();
            if (++n % kChunk == 0) flush();
            continue;
        }
        if (const PlanRange* r = plan_of(start); r && r->plan != "lift") {
            chunk += std::format("void {}(Cpu& c) {{ c.hooks->replaced(c, 0x{:08X}u); }}\n\n", fn_name(start), start);
            replaced_table += std::format("    {{0x{:08X}u, {}, {}}},\n", start, cpp_string(r->library), r->plan == "drop");
            ++thunks;
            dropped += r->plan == "drop";
            thunk_insns += f.insns.size();
            if (++n % kChunk == 0) flush();
            continue;
        }
        LiftInput input = lift_input(cfg, f);
        input.single_leaf_only = a.leaf_single;  // (single mode as it was, to measure against)
        input.paired_vectors = !a.no_ps_vectors;  // (paired singles as two floats each, to measure against)
        input.pipe_runs = !a.no_pipe_runs;       // (each store to the pipe by itself, to measure against)
        input.callee_regs = callee_regs;         // (--full-sync: nothing known, everything goes back and forth)
        input.gqr0_float = gqr0_float;
        input.xer_sticky_zero = xer_sticky_zero;
        input.small_data_fixed = small_data_fixed, input.r2_value = r2_value, input.r13_value = r13_value;
        input.rel_ha = rel_ha;
        input.relocatable = in_module(start);
        const char* native = a.full_sync ? nullptr : input.relocatable ? movie_helper(*movie, build, f) : native_helper(dol, build, f);
        if (native) {
            std::string helper = native;  // ("<{}>": it calls the lifted original too)
            if (const size_t at = helper.find("{}"); at != std::string::npos) helper.replace(at, 2, fn_name(f.start));
            input.native_entry = std::format("    if ({}(c)) return;\n", helper);
        }
        if (small_data_fixed && start == main_at)  // (the lift's small data bases: the runtime's, once, as the game starts)
            input.native_entry += std::format("    if (c.r[2] != 0x{:08X}u || c.r[13] != 0x{:08X}u) [[unlikely]] c.hooks->trap(c, 0x{:08X}u, \"r2 or r13 isn't the small data base the program was lifted with\");\n",
                                              r2_value, r13_value, start);
        const Lifted l = lift(input);
        if (l.ok) {
            chunk += l.code + "\n";
            chunk_has_native |= native != nullptr;
            ++lifted;
            lifted_insns += f.insns.size();
        } else {
            chunk += std::format("void {}(Cpu& c) {{ c.hooks->trap(c, 0x{:08X}u, \"not lifted: {} at {:08X}\"); }}\n\n",
                                 fn_name(start), start, l.why, l.why_at);
            unlifted += std::format("{:08X} {} at {:08X}\n", start, l.why, l.why_at);
            ++reasons[l.why];
            ++stubs;
        }
        if (++n % kChunk == 0) flush();
    }
    if (!chunk.empty()) flush();  // (not when the last chunk came out full: that would be a file too many)
    while (a.files && files < a.files) flush();
    if (a.files && files != a.files) throw Failure{std::format("{} functions don't fit {} files", n, a.files)};
    header += "}  // namespace qilin::gen\n";
    replaced_table += std::format("{}}};\nextern const unsigned kReplacedCount = {};\n", thunks ? "" : "    {0u, nullptr, false},\n", thunks);
    replaced_table += wrapped_table + std::format("{}}};\nextern const unsigned kWrappedCount = {};\n}}  // namespace qilin::gen\n",
                                                  wrapped ? "" : "    {0u, nullptr},\n", wrapped);
    write("replaced.cpp", replaced_table);
    table += std::format("}};\nextern const unsigned kFunctionCount = {};\n}}  // namespace qilin::gen\n", n);
    write("functions.hpp", header);
    write("table.cpp", table);
    write("unlifted.txt", unlifted);
    if (!moved_plan.empty()) write("plan.tsv", moved_plan);
    remove_old_chunks(dir, files);

    size_t insns = 0;
    for (const auto& [start, f] : cfg.functions()) insns += f.insns.size();
    if (planned) {
        std::println("{} functions: {} lifted, {} replaced{} and {} dropped (thunks into the runtime), {} stubs; "
                     "{} of the {} instructions outside replaced and dropped code lifted ({}); {} files",
                     n, lifted, thunks - dropped - wrapped, wrapped ? std::format(", {} wrapped", wrapped) : "", dropped, stubs, lifted_insns, insns - thunk_insns,
                     percent(lifted_insns, insns - thunk_insns, 1), files + 3);
    } else {
        std::println("{} functions: {} lifted ({}), {} stubs; {} of {} instructions lifted ({}); {} files",
                     n, lifted, percent(lifted, n, 1), stubs, lifted_insns, insns, percent(lifted_insns, insns, 1), files + 3);
    }
    std::vector<std::pair<size_t, std::string>> by;
    for (const auto& [why, k] : reasons) by.emplace_back(k, why);
    std::ranges::sort(by, std::greater{});
    for (size_t k = 0; k < by.size() && k < 15; ++k) std::println("  {:6} {}", by[k].first, by[k].second);
    return 0;
}

// Every place of main.dol's build, found by its shape (sdk_match.hpp), as rows of a place table;
// the pinned build's are checked against its table. Exit 1 if anything isn't found or differs.
int cmd_sdk(const Args& a) {
    const Dol dol = load_dol(a.input);
    Output out(a.out);
    if (const Build* pinned = build_for(dol)) {
        const sdk::Result r = sdk::match(dol);
        for (const Place& p : pinned->places) std::println(out.get(), "{{\"{}\", 0x{:08X}u}},", p.name, r[p.name]);
        out.finish();
        const std::string problems = sdk::check_pinned(dol);
        std::println(stderr, "{} revision {} (pinned): {}", pinned->disc_id, pinned->revision,
                     problems.empty() ? std::format("all {} places and {} shapes found where its table has them", pinned->places.size(),
                                                    sdk::fingerprints().shapes.size())
                                      : "the shapes disagree with its table:\n" + problems);
        return problems.empty() ? 0 : 1;
    }
    if (!a.game) throw Failure{std::format("{} isn't {}'s main.dol: name its release with --game <disc ID>", a.input, pinned_build().disc_id)};
    const Build* region = region_for(*a.game, 0);
    if (!region || region->checked()) throw Failure{std::format("--game {}: no release of this game this port knows", *a.game)};
    const FoundBuild found = find_by_shape(*region, dol);
    std::println(out.get(), "// {} revision {}, main.dol SHA-256 {}: found by shape", region->disc_id, region->revision, dol.sha256);
    for (const Place& p : found.places) std::println(out.get(), "{{\"{}\", 0x{:08X}u, {}}},", p.name, p.address, p.code);
    out.finish();
    std::println(stderr, "{} of {} places found{}", found.places.size(), pinned_build().places.size(),
                 found.ok() ? std::string() : "; " + describe_missing(found));
    return found.ok() ? 0 : 1;
}

// sdk_fingerprints.inc: the pinned build's shapes (sdk_match.hpp), from its own main.dol, its
// table (builds.cpp) and its plan's boundaries. Each is checked to find the table again.
int cmd_fingerprints(const Args& a) {
    if (!a.plan || !a.out) throw Failure{"fingerprints needs --plan <the pinned build's plan.tsv> and -o <file>"};
    const Dol dol = load_dol(a.input);
    const Build& pinned = pinned_build();
    if (build_for(dol) != &pinned) throw Failure{std::format("{} isn't {}'s main.dol", a.input, pinned.disc_id)};
    Cfg cfg(dol);
    cfg.run();
    const auto& fns = cfg.functions();
    std::vector<uint32_t> starts;
    for (const auto& [start, f] : fns)
        if (f.end > start) starts.push_back(start);
    const auto words_of = [&](uint32_t start) { return (fns.at(start).end - start) / 4; };
    const auto hash_of = [&](uint32_t start) {
        std::vector<uint32_t> masked;
        for (uint32_t at = start; at < fns.at(start).end; at += 4) masked.push_back(sdk::mask_word(dol.u32(at)));
        return sdk::hash_words(masked);
    };
    // Every function's shape, and how often it is found in the text.
    std::vector<std::pair<uint32_t, uint64_t>> shapes;
    for (const uint32_t start : starts) shapes.emplace_back(words_of(start), hash_of(start));
    const std::vector<unsigned> counts = sdk::count_shapes(dol, shapes);
    std::map<uint32_t, size_t> index;
    for (size_t i = 0; i < starts.size(); ++i) index[starts[i]] = i;
    const auto unique = [&](uint32_t start) {
        const size_t i = index.at(start);
        return counts[i] == 1 && shapes[i].first >= sdk::kMinSearchWords;
    };

    // The rows: the code places, and the functions the plan's boundaries lie in or at.
    std::deque<std::string> names;  // (the anchors' names)
    std::map<uint32_t, std::string_view> row;  // function -> its shape's name
    for (const Place& p : pinned.places) {
        if (!p.code) continue;
        if (!fns.contains(p.address)) throw Failure{std::format("{} ({:08X}) is no function the lifter finds", p.name, p.address)};
        row[p.address] = p.name;
    }
    const auto anchor = [&](uint32_t start) {
        if (!row.contains(start)) row[start] = names.emplace_back(std::format("@{:08X}", start));
    };
    std::vector<sdk::Boundary> boundaries;
    std::map<uint32_t, bool> seen;
    for (const PlanRange& r : load_plan(*a.plan))
        for (const uint32_t b : {r.start, r.end}) {
            // (A text section's start stays where it is; its end moves with its last function.)
            const bool in_code = std::ranges::any_of(dol.sections, [b](const DolSection& sec) {
                return sec.text && b > sec.address && b <= sec.end();
            });
            if (seen[b] || !in_code) continue;
            seen[b] = true;
            // The function starting there, else the one it lies in or ends, else the next one.
            const auto next = std::lower_bound(starts.begin(), starts.end(), b);
            uint32_t f = 0;
            if (next != starts.end() && *next == b) f = b;
            else if (next != starts.begin() && fns.at(*std::prev(next)).end >= b) f = *std::prev(next);
            else if (next != starts.end()) f = *next;
            else throw Failure{std::format("the plan's boundary {:08X} is past every function", b)};
            anchor(f);
            boundaries.push_back({b, f});
        }
    // A row whose shape isn't unique is found from the nearest unique ones before and after.
    struct Out {
        uint32_t start;
        std::string_view before, after;
        uint32_t before_distance = 0, after_distance = 0;
    };
    std::vector<Out> rows;
    for (const auto& [start, name] : std::map<uint32_t, std::string_view>(row)) {
        Out o{start, {}, {}};
        if (!unique(start)) {
            const size_t i = index.at(start);
            for (size_t k = i; k-- > 0 && i - k <= 64;)
                if (unique(starts[k])) {
                    anchor(starts[k]);
                    o.before = row.at(starts[k]), o.before_distance = start - starts[k];
                    break;
                }
            for (size_t k = i + 1; k < starts.size() && k - i <= 64; ++k)
                if (unique(starts[k])) {
                    anchor(starts[k]);
                    o.after = row.at(starts[k]), o.after_distance = starts[k] - start;
                    break;
                }
            if (o.before.empty() && o.after.empty())
                throw Failure{std::format("{} ({:08X}): its shape isn't unique and no function near it has a unique one", name, start)};
        }
        rows.push_back(o);
    }
    for (const auto& [start, name] : row)  // (the neighbours just added)
        if (std::ranges::find(rows, start, &Out::start) == rows.end()) rows.push_back({start, {}, {}});
    std::ranges::sort(rows, {}, &Out::start);

    // The data places, from their witnesses' code: the small-data bases' (__init_registers) first.
    struct DataOut {
        std::string_view name, function;
        uint32_t reference;
        int32_t delta;
    };
    std::vector<DataOut> recipes;
    const uint32_t r13 = pinned.address("_SDA_BASE_"), r2 = pinned.address("_SDA2_BASE_");
    for (const int pass : {0, 1})
        for (const Place& p : pinned.places) {
            if (p.code || (p.witness == "__init_registers") != (pass == 0)) continue;
            if (p.witness.empty()) throw Failure{std::format("{}: a datum with no witness can't be found by shape", p.name)};
            const uint32_t w = pinned.address(p.witness);
            const auto refs = sdk::references(dol, w, fns.at(w).end, r13, r2);
            std::optional<size_t> best;
            for (size_t k = 0; k < refs.size(); ++k) {
                const int64_t d = int64_t{p.address} - int64_t{refs[k].second};
                if (d > -256 && d < 256 && (!best || std::abs(d) < std::abs(int64_t{p.address} - int64_t{refs[*best].second}))) best = k;
                if (d == 0) break;
            }
            if (!best) throw Failure{std::format("{} ({:08X}): {}'s code refers to nothing within 256 bytes of it", p.name, p.address, p.witness)};
            recipes.push_back({p.name, p.witness, static_cast<uint32_t>(*best),
                               static_cast<int32_t>(int64_t{p.address} - int64_t{refs[*best].second})});
        }

    std::string text = std::format(
        "// Generated by `qilin fingerprints` from {}'s main.dol (SHA-256 {}), its table (builds.cpp) and\n"
        "// its plan: do not edit (docs/design.md, \"Builds and regions\"). The shapes of its functions\n"
        "// (sdk_match.hpp): SDK_SHAPE(name, address, words, hash of the masked words, a unique one before it\n"
        "// and how far, after it and how far); its data, from a witness's code: SDK_RECIPE(name, witness,\n"
        "// which reference, place - reference); its plan's boundaries in the code: SDK_BOUNDARY(address,\n"
        "// the function it is placed by).\n",
        pinned.disc_id, dol.sha256);
    text += std::format("SDK_SOURCE(\"{}\", \"{}\")\n", pinned.disc_id, dol.sha256);
    std::vector<sdk::Shape> shape_rows;
    for (const Out& o : rows) {
        const std::string_view name = row.at(o.start);
        shape_rows.push_back({name, o.start, words_of(o.start), hash_of(o.start), o.before, o.before_distance, o.after, o.after_distance});
        text += std::format("SDK_SHAPE(\"{}\", 0x{:08X}u, {}u, 0x{:016X}ull, \"{}\", 0x{:X}u, \"{}\", 0x{:X}u)\n", name, o.start,
                            words_of(o.start), hash_of(o.start), o.before, o.before_distance, o.after, o.after_distance);
    }
    std::vector<sdk::Recipe> recipe_rows;
    for (const DataOut& d : recipes) {
        recipe_rows.push_back({d.name, d.function, d.reference, d.delta});
        text += std::format("SDK_RECIPE(\"{}\", \"{}\", {}u, {})\n", d.name, d.function, d.reference, d.delta);
    }
    for (const sdk::Boundary& b : boundaries) text += std::format("SDK_BOUNDARY(0x{:08X}u, 0x{:08X}u)\n", b.pinned, b.function);
    // They must find the pinned build's table again.
    const sdk::Fingerprints data{pinned.disc_id, dol.sha256, shape_rows, recipe_rows, boundaries};
    if (const std::string problems = sdk::check_pinned(dol, data); !problems.empty())
        throw Failure{"the shapes don't find the table again:\n" + problems};
    write_text_file(native_path(*a.out), text);
    std::println(stderr, "{} shapes ({} places, {} anchors), {} data recipes, {} plan boundaries: all found again in {}", shape_rows.size(),
                 std::ranges::count_if(shape_rows, [](const sdk::Shape& sh) { return !sdk::is_anchor(sh.name); }),
                 std::ranges::count_if(shape_rows, [](const sdk::Shape& sh) { return sdk::is_anchor(sh.name); }), recipe_rows.size(),
                 boundaries.size(), pinned.disc_id);
    return 0;
}

// The launcher's contract (identify.hpp): JSON whatever happens, and only
// exit codes 0, 3 and 2.
int cmd_identify(int argc, char** argv) {
    std::optional<std::string> path, build;
    bool json = false;
    std::string problem;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--json") json = true;
        else if (a == "--build" && i + 1 < argc) build = argv[++i];
        else if (a == "--build") problem = "identify: --build needs the title of a build.";
        else if (!a.starts_with("-") && !path) path = std::string(a);
        else problem = std::format("identify: unexpected argument {}.", a);
    }
    if (!path) problem = "identify takes one disc image.";
    if (!json) problem = "identify needs --json.";
    Identity id;
    if (!problem.empty()) {
        id.message = problem;
    } else {
        try {
            id = identify(native_path(*path), build.value_or(""));
        } catch (const std::exception& e) {
            id = Identity{};
            id.message = std::format("The recompiler failed: {}.", e.what());
        }
    }
    std::print("{}", to_json(id));
    std::fflush(stdout);
    return id.code;
}

}  // namespace

int main(int raw_argc, char** raw_argv) {
    // UTF-8 arguments on every system (Windows: from the wide command line).
    int argc = raw_argc;
    char** argv = raw_argv;
    std::optional<CommandLine> command_line;
    try {
        command_line.emplace(raw_argc, raw_argv);
        argc = command_line->count();
        argv = command_line->values();
    } catch (const std::exception& e) {
        std::println(stderr, "qilin: {}", e.what());
        return 1;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "identify") return cmd_identify(argc, argv);
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) return usage(stdout);
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::println("qilin " QILIN_VERSION);
        return 0;
    }
    if (argc < 3) return usage();
    try {
        const Args a = parse_args(std::span(argv, static_cast<size_t>(argc)));
        if (a.command == "info") return cmd_info(a);
        if (a.command == "insns") return cmd_insns(a);
        if (a.command == "disasm") return cmd_disasm(a);
        if (a.command == "profile") return cmd_profile(a);
        if (a.command == "cfg") return cmd_cfg(a);
        if (a.command == "coverage") return cmd_coverage(a);
        if (a.command == "suspects") return cmd_suspects(a);
        if (a.command == "polls") return cmd_polls(a);
        if (a.command == "lift") return cmd_lift(a);
        if (a.command == "sdk") return cmd_sdk(a);
        if (a.command == "fingerprints") return cmd_fingerprints(a);
        return usage();
    } catch (const Failure& f) {
        std::println(stderr, "qilin: {}", f.message);
        return 1;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin: internal error: {}", e.what());
        return 1;
    }
}
