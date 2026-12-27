// What a fault on memory was, from what the processor said of it (POSIX's signals): the pages the runtime makes
// read-only (the texture cache's watch) are opened by a store refused there, and by nothing else. A jump into them, a
// misaligned atomic or a failed memory chip is a crash: taken for such a store, it was made again without end.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#if !defined(_WIN32)
#include <csignal>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif

namespace qilin::rt {

enum class FaultAccess { unknown, write, other };

// x86's page fault error code: bit 1 a write, bit 4 an instruction's fetch.
constexpr FaultAccess x86_fault(uint64_t error) { return (error & 0x12u) == 0x02u ? FaultAccess::write : FaultAccess::other; }
// ARM64's exception syndrome (ESR): a data abort (class 0x24, 0x25), its bit 6 a write; but for the cache's
// maintenance (bit 8), which is told as one, and an address not aligned as the instruction needs (status 0x21).
constexpr FaultAccess arm64_fault(uint64_t esr) {
    const uint64_t kind = esr >> 26 & 0x3Fu;
    const bool data = kind == 0x24u || kind == 0x25u;
    return data && (esr & 0x40u) && !(esr & 0x100u) && (esr & 0x3Fu) != 0x21u ? FaultAccess::write : FaultAccess::other;
}
// 32-bit ARM's fault status as Linux gives it: bit 11 a write, bit 31 an instruction's fetch.
constexpr FaultAccess arm32_fault(uint64_t status) { return (status & 0x80000800u) == 0x800u ? FaultAccess::write : FaultAccess::other; }

#if !defined(_WIN32)
inline FaultAccess fault_access(const void* context) {
    if (!context) return FaultAccess::unknown;
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__linux__) && defined(__x86_64__)
    return x86_fault(static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_ERR]));
#elif defined(__linux__) && defined(__aarch64__)
    // Among the records after the registers (each a magic number and its size, then its data; a zero ends them).
    const auto* const records = reinterpret_cast<const unsigned char*>(uc->uc_mcontext.__reserved);
    for (size_t at = 0; at + 16 <= sizeof uc->uc_mcontext.__reserved;) {
        uint32_t head[2];
        std::memcpy(head, records + at, sizeof head);
        if (head[0] == 0x45535201u) {
            uint64_t esr;
            std::memcpy(&esr, records + at + 8, sizeof esr);
            return arm64_fault(esr);
        }
        if (head[0] == 0 || head[1] < 8) break;
        at += head[1];
    }
    return FaultAccess::unknown;
#elif defined(__linux__) && defined(__arm__)
    return arm32_fault(uc->uc_mcontext.error_code);
#elif defined(__APPLE__) && defined(__x86_64__)
    return x86_fault(uc->uc_mcontext->__es.__err);
#elif defined(__APPLE__) && defined(__aarch64__)
    return arm64_fault(uc->uc_mcontext->__es.__esr);
#else
    (void)uc;
    return FaultAccess::unknown;
#endif
}
// Whether the signal is a store refused by a page that is there but not to be written to. (Where the processor's word
// can't be read, as on a system this doesn't know, the page alone decides.)
inline bool write_refused(int sig, const siginfo_t* info, const void* context) {
    if (!info) return false;
#if defined(__APPLE__)
    // (A bus error or a segmentation fault, by the system's version. The system says BUS_ADRALN for every bus error, a
    // refused store too: only the processor's word tells a misaligned address.)
    if (sig != SIGBUS && sig != SIGSEGV) return false;
    return fault_access(context) != FaultAccess::other;
#else
    if (sig != SIGSEGV || info->si_code != SEGV_ACCERR) return false;
    return fault_access(context) != FaultAccess::other;
#endif
}
#endif

}  // namespace qilin::rt
