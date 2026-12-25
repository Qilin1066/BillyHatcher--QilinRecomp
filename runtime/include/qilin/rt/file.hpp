// Flush a complete write to the backing file before replacing the previous copy.
#pragma once
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {
// std::fopen on a path: through its UTF-16 name on Windows, where a narrow
// name is read in the ANSI code page (a folder named in Japanese, say).
inline FILE* open_file(const std::filesystem::path& path, const char* mode) {
#if defined(_WIN32)
    const std::wstring wide_mode(mode, mode + std::char_traits<char>::length(mode));
    return _wfopen(path.c_str(), wide_mode.c_str());
#else
    // Not kept across an exec: the reset (restart.cpp) starts the game again in this process, and
    // each file open then (the log, a save) stayed open, unseen, in the new copy, one more a reset.
    std::FILE* file = std::fopen(path.c_str(), mode);
    if (file) (void)fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
    return file;
#endif
}
// Whether `path`, which could just now not be opened or read, may be readable in a moment: another program has it for
// itself, a cloud program hasn't it here now, or this program has too many files open. False for one that waiting
// doesn't help: no right to read it, a damaged disk, a dead link.
bool held_for_now(const std::filesystem::path& path);
inline bool seek_file(FILE* file, int64_t offset, int whence) {
#if defined(_WIN32)
    return _fseeki64(file, offset, whence) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), whence) == 0;
#endif
}
inline int64_t tell_file(FILE* file) {
#if defined(_WIN32)
    return _ftelli64(file);
#else
    return static_cast<int64_t>(ftello(file));
#endif
}
// open_file, waited for while another program holds the file (Windows: a virus scanner, a sync client, a
// backup reading it), for `limit` at most: a save was taken for one that isn't there. A file that isn't
// there, or may not be opened, is answered at once.
FILE* open_file_waiting(const std::filesystem::path& path, const char* mode,
                        std::chrono::milliseconds limit = std::chrono::milliseconds{1000});
// `from` renamed over `to`, the rename itself on the disk before it returns (MoveFileEx's write
// through on Windows, the folder synced elsewhere): a file synced and swapped in this way is the
// new one after a power cut that follows, not the one it replaced. ec as std::filesystem::rename's.
void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec);
// Read a complete file, changing bytes only on success.
bool read_file(const std::filesystem::path& path, std::string& bytes);
// Read an environment variable as a native filesystem path.
std::filesystem::path environment_path(const char* name);
// Write a centered crop of a complete RGBA readback as PPM.
bool write_ppm(const std::filesystem::path& path, std::span<const uint8_t> rgba,
               uint32_t source_width, uint32_t source_height, uint32_t width, uint32_t height);
// Store a complete file through an exclusive sibling temporary, preserving an old copy on failure.
bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes, std::error_code* error = nullptr);
#if !defined(_WIN32)
// fsync, but on macOS and iOS F_FULLFSYNC first: their fsync only hands the data to the drive, whose
// own cache can still lose it at a power cut (Apple's fsync(2)); F_FULLFSYNC has the drive write it
// out. A file system that doesn't take it (some network or FAT ones) gets the fsync.
inline bool sync_descriptor(int fd) {
// A signal arriving meanwhile (EINTR: on NFS or FUSE a sync can wait long enough) is tried again,
// not taken for a failed save (as cache_file's).
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    int full;
    do full = fcntl(fd, F_FULLFSYNC); while (full == -1 && errno == EINTR);
    if (full == 0) return true;
#endif
    int result;
    do result = fsync(fd); while (result == -1 && errno == EINTR);
    return result == 0;
}
#endif
inline bool sync_file(FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return sync_descriptor(fileno(file));
#endif
}
}  // namespace qilin::rt
