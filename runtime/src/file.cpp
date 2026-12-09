#include "qilin/rt/file.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
#if defined(_WIN32)
    ec.clear();
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ec.assign(static_cast<int>(GetLastError()), std::system_category());
#else
    std::filesystem::rename(from, to, ec);
    if (ec) return;
    // The new name is an entry in the folder: on the disk once the folder is.
    const std::filesystem::path folder = to.has_parent_path() ? to.parent_path() : std::filesystem::path(".");
    const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#endif
}

}  // namespace qilin::rt
