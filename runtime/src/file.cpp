#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/system.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>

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

FILE* open_file_waiting(const std::filesystem::path& path, const char* mode, std::chrono::milliseconds limit) {
    FILE* file = open_file(path, mode);
#if defined(_WIN32)
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!file && (_doserrno == ERROR_SHARING_VIOLATION || _doserrno == ERROR_LOCK_VIOLATION) &&
           std::chrono::steady_clock::now() < until) {
        Sleep(10);
        file = open_file(path, mode);
    }
#else
    (void)limit;
#endif
    return file;
}

bool held_for_now(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto passes = [](DWORD error) {
        switch (error) {
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_TOO_MANY_OPEN_FILES:
        case 362:  // ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING (by number: not in every SDK's winerror.h)
        case 388:  // ERROR_CLOUD_FILE_NETWORK_UNAVAILABLE
        case 389:  // ERROR_CLOUD_FILE_UNSUCCESSFUL
        case 393:  // ERROR_CLOUD_FILE_REQUEST_ABORTED
        case 398:  // ERROR_CLOUD_FILE_REQUEST_CANCELED
        case 426:  // ERROR_CLOUD_FILE_REQUEST_TIMEOUT
            return true;
        default: return false;
        }
    };
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return passes(GetLastError());
    char byte = 0;
    DWORD got = 0;
    const bool now = ReadFile(file, &byte, 1, &got, nullptr) || passes(GetLastError());  // (readable again: let go since)
    CloseHandle(file);
    return now;
#else
    const auto passes = [](int error) {
        return error == EINTR || error == EAGAIN || error == EBUSY || error == EMFILE || error == ENFILE || error == ENOMEM;
    };
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (file < 0) return passes(errno);
    char byte = 0;
    const bool now = ::read(file, &byte, 1) >= 0 || passes(errno);
    ::close(file);
    return now;
#endif
}

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
#if defined(_WIN32)
    ec.clear();
    // A replacement fails for a moment with ACCESS_DENIED or SHARING_VIOLATION while the file it
    // replaces is held: by a virus scanner or the search indexer reading the save just written, a
    // sync client, or another program's rename to the same name. Tried again for up to a second, as
    // cache_file's, not for a folder in its place, which no wait undoes. (One such moment failed the save.)
    // A read-only file in the way (settings copied from a disc, an archive or another PC keep the
    // attribute) is replaced as elsewhere, where a rename doesn't ask the file it replaces: it was
    // refused for good, and every later save of the settings failed. Its attribute is put back if the
    // replacement still fails.
    DWORD cleared = 0;
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        const DWORD error = GetLastError();
        const DWORD attributes = GetFileAttributesW(to.c_str());
        if (!cleared && error == ERROR_ACCESS_DENIED && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) &&
            !(attributes & FILE_ATTRIBUTE_DIRECTORY) && SetFileAttributesW(to.c_str(), attributes & ~DWORD{FILE_ATTRIBUTE_READONLY})) {
            cleared = attributes;
            continue;
        }
        if (tries == 100 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
            (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)))) {
            if (cleared) (void)SetFileAttributesW(to.c_str(), cleared);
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

std::filesystem::path environment_path(const char* name) {
#if defined(_WIN32)
    const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
    if (const wchar_t* value = _wgetenv(wide_name.c_str())) return std::filesystem::path(value);
#else
    if (const char* value = std::getenv(name)) return std::filesystem::path(value);
#endif
    return {};
}

void option_ignored(const char* name, const char* text, const char* expected) {
    qilin::rt::log("%s: \"%s\" isn't %s: left at its default", name, text, expected);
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

bool read_file(const std::filesystem::path& path, std::string& bytes) {
    // A deleter of our own: decltype(&std::fclose) drops glibc's attributes (GCC's -Wignored-attributes).
    struct Close {
        void operator()(std::FILE* file) const { std::fclose(file); }
    };
    std::unique_ptr<std::FILE, Close> in(open_file(path, "rb"));
#if defined(_WIN32)
    // Held by another program just now (a sync client, a backup, a virus scanner): waited for up to half a second. The
    // settings, read once at the start, were left out for the whole run.
    for (int tries = 0; !in && tries < 50 && (_doserrno == ERROR_SHARING_VIOLATION || _doserrno == ERROR_LOCK_VIOLATION); ++tries) {
        Sleep(10);
        in.reset(open_file(path, "rb"));
    }
#endif
    if (!in) return false;
    std::string text;
    char buffer[4096];
    std::size_t count = 0;
    do {
        count = std::fread(buffer, 1, sizeof buffer, in.get());
        text.append(buffer, count);
    } while (count == sizeof buffer);
    if (std::ferror(in.get()) || !std::feof(in.get())) return false;
    if (std::fclose(in.release()) != 0) return false;
    bytes.swap(text);
    return true;
}

bool write_file_atomically(const std::filesystem::path& path, std::string_view bytes,
                           std::error_code* error) {
    const auto finish = [error](std::error_code ec) {
        if (error) *error = ec;
        return !ec;
    };
    if (path.empty()) return finish(std::make_error_code(std::errc::invalid_argument));
    static std::atomic<unsigned> serial{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    std::filesystem::path tmp;
    std::FILE* out = nullptr;
    for (int attempt = 0; attempt < 32 && !out; ++attempt) {
        tmp = path;
        tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
        out = open_file(tmp, "wbx");
        if (!out && errno != EEXIST) break;
    }
    std::error_code ec;
    if (!out) return finish(std::error_code(errno ? errno : EIO, std::generic_category()));
    errno = 0;
    if ((!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), out) != bytes.size()) || !sync_file(out))
        ec = std::error_code(errno ? errno : EIO, std::generic_category());
    errno = 0;
    if (std::fclose(out) != 0 && !ec) ec = std::error_code(errno ? errno : EIO, std::generic_category());
#if !defined(_WIN32)
    // The file keeps the permissions it had: the copy swapped in is made with the defaults (the
    // umask's), so a settings file a player had made private (0600) was readable by all again
    // after the next save. (On Windows the copy has the folder's, which a file there has anyway.)
    if (!ec) {
        std::error_code status_error;
        const auto status = std::filesystem::status(path, status_error);
        if (!status_error && std::filesystem::is_regular_file(status))
            std::filesystem::permissions(tmp, status.permissions(), std::filesystem::perm_options::replace, status_error);
    }
#endif
    if (!ec) rename_file(tmp, path, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
    }
    return finish(ec);
}

}  // namespace qilin::rt
