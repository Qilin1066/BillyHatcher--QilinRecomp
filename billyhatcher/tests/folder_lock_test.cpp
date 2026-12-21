// The data folder's lock (host/include/qilin/host/paths.hpp): taken once, refused to a second
// taker while held (the second open of the lock file is what another copy of the game would
// make), given up for a restart and taken again.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>

#include "qilin/host/paths.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
}  // namespace

int main() {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "billy_folder_lock_test";
    dir += "-" + std::to_string(std::random_device{}());  // this run's own: runs at once can't share it
    std::filesystem::remove_all(dir);
    const std::string value = dir.string();
#if defined(_WIN32)
    _putenv_s("BILLY_SAVE_DIR", value.c_str());
#else
    setenv("BILLY_SAVE_DIR", value.c_str(), 1);
#endif
    check(qilin::host::user_folder() == dir, "the folder is BILLY_SAVE_DIR's");
    check(qilin::host::lock_user_folder(0), "the first taker gets the lock");
    check(std::filesystem::exists(dir / "billy.lock"), "the lock is billy.lock in the folder");
    check(!qilin::host::lock_user_folder(0), "a second taker is refused while it's held");
    check(!qilin::host::lock_user_folder(200), "and still refused after waiting");
    qilin::host::unlock_user_folder();
#if defined(_WIN32)
    check(!std::filesystem::exists(dir / "billy.lock"), "let go, billy.lock is gone (none left behind after a run)");
#endif
    check(qilin::host::lock_user_folder(0), "once let go (a restart), it can be taken again");
    qilin::host::unlock_user_folder();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
