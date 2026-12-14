#include "qilin/rt/file.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
#if defined(_WIN32)
    ec.clear();
    // A replacement fails for a moment with ACCESS_DENIED or SHARING_VIOLATION while the file it
    // replaces is held: by a virus scanner or the search indexer reading the save just written, a
    // sync client, or another program's rename to the same name. Tried again for up to a second, as
    // cache_file's, not for a folder or a read-only file in its place, which no wait undoes. (One such
    // moment failed the save.)
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        const DWORD error = GetLastError();
        const DWORD attributes = GetFileAttributesW(to.c_str());
        if (tries == 100 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
            (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)))) {
            ec.assign(static_cast<int>(error), std::system_category());
            return;
        }
        Sleep(10);
    }
#else
    std::filesystem::rename(from, to, ec);
    if (ec) return;
    // The new name is an entry in the folder: on the disk once the folder is.
    const std::filesystem::path folder = to.has_parent_path() ? to.parent_path() : std::filesystem::path(".");
    const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)sync_descriptor(fd);
        close(fd);
    }
#endif
}

std::filesystem::path open_frame_dump(const std::filesystem::path& root, std::error_code& ec) {
    namespace fs = std::filesystem;
    fs::create_directories(root, ec);
    if (ec) return {};
    const auto open_index = [&](const fs::path& folder) {
        std::FILE* index = open_file(folder / "frames.csv", "wbx");
        if (!index) {
            ec = std::error_code(errno ? errno : EIO, std::generic_category());
            return false;
        }
        const bool header = std::fputs("file,vi_retrace\n", index) >= 0 && std::fflush(index) == 0;
        const bool closed = std::fclose(index) == 0;
        if (!header || !closed) ec = std::make_error_code(std::errc::io_error);
        return header && closed;
    };
    // An empty root keeps the traditional layout. Reserve its index exclusively, since
    // two runs can observe the directory before either has produced its first file.
    if (fs::is_empty(root, ec)) {
        if (open_index(root)) return root;
        if (ec != std::errc::file_exists) return {};
    } else if (ec) {
        return {};
    }
    for (uint64_t run = 2; run != 0; ++run) {
        const auto folder = root / ("run-" + std::to_string(run));
        if (fs::create_directory(folder, ec)) return open_index(folder) ? folder : fs::path{};
        if (ec && ec != std::errc::file_exists) return {};
    }
    ec = std::make_error_code(std::errc::file_exists);
    return {};
}

std::filesystem::path environment_path(const char* name) {
#if defined(_WIN32)
    const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
    if (const wchar_t* value = _wgetenv(wide_name.c_str())) return std::filesystem::path(value);
#else
    if (const char* value = std::getenv(name)) return std::filesystem::path(value);
#endif
    return {};
}

bool write_ppm(const std::filesystem::path& path, std::span<const uint8_t> rgba,
               uint32_t source_width, uint32_t source_height, uint32_t width, uint32_t height) {
    if (!width || !height || width > source_width || height > source_height) return false;
    if (source_width > rgba.size() / 4 / source_height || rgba.size() != size_t{source_width} * source_height * 4)
        return false;

    std::string image = "P6\n" + std::to_string(width) + ' ' + std::to_string(height) + "\n255\n";
    const size_t header = image.size();
    image.resize(header + size_t{width} * height * 3);
    char* target = image.data() + header;
    const uint32_t left = (source_width - width) / 2, top = (source_height - height) / 2;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = rgba.data() + (size_t{top + y} * source_width + left) * 4;
        for (uint32_t x = 0; x < width; ++x) {
            std::memcpy(target, row + size_t{x} * 4, 3);
            target += 3;
        }
    }
    return write_file_atomically(path, image);
}

bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes,
                           std::error_code* error) {
    const auto finish = [error](std::error_code ec) {
        if (error) *error = ec;
        return !ec;
    };
    if (!valid_file_path(path)) return finish(std::make_error_code(std::errc::invalid_argument));
    std::error_code ec;
    const auto destination = std::filesystem::absolute(path, ec);
    if (ec) return finish(ec);
    static std::atomic<unsigned> serial{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    std::filesystem::path tmp;
    std::FILE* out = nullptr;
    for (int attempt = 0; attempt < 32 && !out; ++attempt) {
        tmp = destination.parent_path() /
              (".qilin.tmp.write." + std::to_string(pid) + "." +
               std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        out = open_file(tmp, "wbx");
        if (!out && errno != EEXIST) break;
    }
    if (!out) return finish(std::error_code(errno ? errno : EIO, std::generic_category()));
    errno = 0;
    if ((!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), out) != bytes.size()) || !sync_file(out))
        ec = std::error_code(errno ? errno : EIO, std::generic_category());
    errno = 0;
    if (std::fclose(out) != 0 && !ec) ec = std::error_code(errno ? errno : EIO, std::generic_category());
    if (!ec) rename_file(tmp, destination, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
    }
    return finish(ec);
}

}  // namespace qilin::rt
