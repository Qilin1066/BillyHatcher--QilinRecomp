#include "qilin/host/cache_file.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <chrono>
#include <iterator>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}

int main() {
    namespace fs = std::filesystem;
    namespace cache = qilin::host::cache_file;
    // Named by the process too: the clock alone (100 ns steps on Windows, one clock for every process)
    // gave two copies started together, as parallel CTest runs do, the same folder.
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const auto root = fs::temp_directory_path() / ("qilin-cache-file-" + std::to_string(pid) + "-" +
                                                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    if (!fs::create_directory(root, ec)) return 1;
    const auto path = root / fs::path(u8"cache-\u00e9-\u4fdd\u5b58.bin"), blocked = root / "blocked";
    check(cache::write(path, "old") && cache::write(path, "new") && read(path) == "new", "replace a cache completely");
    check(cache::append(path, "tail") && read(path) == "newtail", "append a whole key batch");
    auto bad_name = path.native();
    bad_name.push_back(fs::path::value_type{});
    bad_name += fs::path("ignored").native();
    const fs::path bad_path(bad_name);
    check(!cache::write(bad_path, "bad") && read(path) == "newtail",
          "a cache destination with an embedded NUL does not replace the file before it");
    check(cache::write(path, "newtail"), "restore the fixture before checking append");
    check(!cache::append(bad_path, "bad") && read(path) == "newtail",
          "a journal path with an embedded NUL does not append to the file before it");
    check(cache::write(path, "newtail"), "restore the fixture after checking invalid paths");
    check(fs::create_directory(blocked), "create blocked destination");
    check(!cache::write(blocked, "bad") && !cache::append(blocked, "bad") && fs::is_directory(blocked),
          "failed writes preserve their destination");
    check(!cache::write(root / "missing" / "cache", "bad") && read(path) == "newtail", "missing parent does not alter another cache");
    check(fs::remove(blocked), "remove blocked destination");
    check(cache::append(blocked, "retry") && read(blocked) == "retry", "failed destinations can be retried");
    fs::permissions(blocked, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    check(cache::write(blocked, "retry") && read(blocked) == "retry", "a read-only file is replaced");
    fs::permissions(blocked, fs::perms::owner_write, fs::perm_options::add, ec);
    {
        // The same bytes again aren't written again (the file keeps its time); others are, of the same length
        // too, and so is a file damaged since, whose seal is right.
        const fs::path sealed = root / "sealed.bin";
        const std::string pipelines(200000, 'p');
        std::string changed = pipelines;
        changed[150000] = 'q';
        const auto set_old = [&] {
            const auto old = fs::file_time_type::clock::now() - std::chrono::hours(5);
            fs::last_write_time(sealed, old);
            return fs::last_write_time(sealed);
        };
        const auto holds = [&](const std::string& bytes) { return cache::unsealed(read(sealed)) == std::string_view(bytes); };
        check(cache::write_sealed(sealed, pipelines) && holds(pipelines), "a sealed file is written");
        auto old = set_old();
        check(cache::write_sealed(sealed, pipelines) && fs::last_write_time(sealed) == old, "the same bytes aren't written again");
        check(cache::write_sealed(sealed, changed) && fs::last_write_time(sealed) != old && holds(changed), "others of that length are");
        std::fstream(sealed, std::ios::binary | std::ios::in | std::ios::out).seekp(100000).put('x');
        old = set_old();
        check(cache::write_sealed(sealed, changed) && fs::last_write_time(sealed) != old && holds(changed), "a damaged file is written again");
        fs::remove(sealed, ec);
    }
    const std::string first(10000, 'a'), second(10000, 'b');
    bool first_ok = false, second_ok = false;
    std::thread a([&] { first_ok = cache::write(path, first); });
    std::thread b([&] { second_ok = cache::write(path, second); });
    a.join(); b.join();
    const auto result = read(path);
    check(first_ok && second_ok && (result == first || result == second), "concurrent replacements use separate temporaries");
    {
        // The older versions' temporaries: gone with the next write once a day old and their program ended,
        // and nothing else. (4000000 and more: no program's number.)
#ifdef _WIN32
        const std::string own = std::to_string(_getpid());
#else
        const std::string own = std::to_string(getpid());
#endif
        const auto leave = [&](const std::string& name, int hours) {
            std::ofstream(root / name) << "left";
            fs::last_write_time(root / name, fs::file_time_type::clock::now() - std::chrono::hours(hours));
            return root / name;
        };
        const auto gone = leave("pipelines.bin.tmp.400000004.0", 25), gone_keys = leave("pipelines.keys.tmp.400000004.12", 25);
        const std::filesystem::path stay[] = {
            leave("pipelines.bin.tmp.400000004.1", 23), leave("pipelines.bin.tmp." + own + ".0", 25), leave("pipelines.bin", 999),
            leave("pipelines.keys", 999), leave("pipelines.bin.tmp.400000004", 25),
            leave("pipelines.bin.tmp.a.0", 25), leave("pipelines.bin.tmp.400000004.0.bin", 25), leave("save.gci.tmp.400000004.0", 25),
            leave("pipelines.bin.tmp.4000000040.0", 25)};
        check(cache::write(path, "beside") && !fs::exists(gone) && !fs::exists(gone_keys), "an older version's temporaries are removed");
        for (const auto& file : stay) check(fs::exists(file) && fs::remove(file), "a young one, a running program's and other files stay");
    }
    for (const auto& entry : fs::directory_iterator(root))
        check(entry.path().filename().native().find(fs::path(".tmp.").native()) == fs::path::string_type::npos, "no temporary files remain");
    // Those a program left by ending while it wrote: gone with the next write once old, and nothing else.
    const auto left = [&](const char* name, int hours) {
        std::ofstream(root / name) << "left";
        fs::last_write_time(root / name, fs::file_time_type::clock::now() - std::chrono::hours(hours));
    };
    left(".qilin.tmp.cache.123.0", 2), left(".qilin.tmp.cache.123.1", 0);
    const char* const others[] = {".qilin.tmp.cache.123", ".qilin.tmp.cache.123.1.bin", ".qilin.tmp.cache.a.1", "save.gci"};
    for (const char* name : others) left(name, 2);
    check(cache::write(path, "again"), "write beside what another program left");
    check(!fs::exists(root / ".qilin.tmp.cache.123.0"), "an old temporary is removed");
    check(fs::exists(root / ".qilin.tmp.cache.123.1"), "a young one, perhaps being written, stays");
    for (const char* name : others) check(fs::exists(root / name) && fs::remove(root / name), "a file of another name stays, however old");
    fs::remove(root / ".qilin.tmp.cache.123.1", ec);
    fs::remove(path, ec);
    fs::remove(blocked, ec);
    fs::remove(root, ec);
    return failures ? 1 : 0;
}
