// Oversized executable files must be rejected before an unbounded read allocates their contents.
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <new>
#include <vector>
#include "dol.hpp"

namespace { bool limited = false; }
void* operator new(std::size_t size) {
    if (limited && size > (1u << 20)) throw std::bad_alloc();
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc != 2) return 2;
    const auto root = fs::absolute(argv[1]).lexically_normal();
    if (root.parent_path() != fs::current_path() || !root.filename().string().starts_with("dol-load-")) return 2;
    std::error_code ec; fs::remove_all(root,ec); fs::create_directories(root);
    struct Cleanup { fs::path root; ~Cleanup() { std::error_code e; fs::remove_all(root,e); } } cleanup{root};
    std::vector<uint8_t> bytes(0x104);
    const auto put = [&](size_t at, uint32_t word) { for (unsigned i = 0; i < 4; ++i) bytes[at+i] = uint8_t(word >> (24-8*i)); };
    put(0,0x100); put(0x48,qilin::kMem1Base+0x1000); put(0x90,4); put(0xe0,qilin::kMem1Base+0x1000); put(0x100,0x4e800020);
    { std::ofstream file(root/"valid.dol",std::ios::binary); file.write(reinterpret_cast<const char*>(bytes.data()),bytes.size()); }
    const auto valid = qilin::Dol::load(root/"valid.dol");
    if (!valid || valid->u32(valid->entry) != 0x4e800020) return 1;
    { std::ofstream file(root/"large.dol",std::ios::binary); file.seekp(qilin::kMem1Size+0x100); file.put(0); }
    bool failed = false;
    limited = true;
    try { if (qilin::Dol::load(root/"large.dol")) failed = true; }
    catch (const std::bad_alloc&) { failed = true; }
    limited = false;
    if (failed) std::fprintf(stderr,"oversized DOL was allocated or accepted before checking its size\n");

    // An entry outside aligned text must be rejected before allocating BSS.
    put(0xd8, qilin::kMem1Base + 0x2000);
    put(0xdc, 8u << 20);
    for (const uint32_t entry : {qilin::kMem1Base + 0x1001, qilin::kMem1Base + 0x2000}) {
        put(0xe0, entry);
        {
            std::ofstream file(root / "bad-entry.dol", std::ios::binary);
            file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
        limited = true;
        try {
            const auto invalid = qilin::Dol::load(root / "bad-entry.dol");
            if (invalid || !invalid.error().contains("entry point")) failed = true;
        } catch (const std::bad_alloc&) {
            std::fprintf(stderr, "invalid DOL entry allocated the guest image\n");
            failed = true;
        }
        limited = false;
    }

    // Valid entry points still load code and zero the declared BSS.
    put(0xe0, qilin::kMem1Base + 0x1000);
    put(0xdc, 4);
    const auto with_bss = qilin::Dol::parse(bytes);
    if (!with_bss || with_bss->u32(with_bss->entry) != 0x4e800020 ||
        with_bss->u32(qilin::kMem1Base + 0x2000) != 0) failed = true;
    return failed ? 1 : 0;
}
