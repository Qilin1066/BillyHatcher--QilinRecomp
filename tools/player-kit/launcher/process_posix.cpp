// Running programs on Linux and macOS (process.hpp): fork and exec, output to
// files, each build tool the leader of its own process group so it and
// anything it starts end together.
#include "process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

extern char** environ;

namespace qilin::launcher {

std::string system_message(unsigned long code) { return std::strerror(static_cast<int>(code)); }

namespace {

// Quoted for a POSIX shell: as it is when it's plain, else in single quotes.
std::string shell_quote(std::string_view s) {
    if (!s.empty() && s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./=:+,@%") == std::string_view::npos)
        return std::string(s);
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

// The build tools still running (each its own process group).
std::mutex g_mutex;
std::set<int> g_tools;
// Counts stop_build_tools() calls: a tool forked while one ran (before it was in g_tools) is
// stopped as soon as it is added, as Windows' generation check does.
std::atomic<unsigned> g_stops{0};
#if !defined(__linux__)
std::mutex g_fork_mutex;  // pipe + its flags + fork, one worker at a time (start())
#endif

// A launcher started with SIGCHLD ignored (a parent's setting survives exec) has its children
// reaped by the system as they end: every waitpid() then failed with ECHILD and each tool's
// exit read as 255, so every build "failed". Put back to the default once, before the first child.
void default_child_signal() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction now {};
        if (sigaction(SIGCHLD, nullptr, &now) == 0 && now.sa_handler == SIG_IGN) {
            struct sigaction reset {};
            reset.sa_handler = SIG_DFL;
            sigemptyset(&reset.sa_mask);
            sigaction(SIGCHLD, &reset, nullptr);
        }
    });
}

// The highest descriptor a child may have inherited, found before fork (getrlimit after it is
// not async-signal-safe), capped so the loop in the child stays short.
int highest_descriptor() {
    struct rlimit limit {};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur > 65536) return 65536;
    return static_cast<int>(limit.rlim_cur);
}

// In the child, before exec: every descriptor from 3 up closes on exec. One the launcher (or a
// library of its: SDL, the GPU driver, a file dialog) opened without close-on-exec reached every
// compiler and the game, holding sockets, device nodes and files open for as long as they ran.
void close_inherited(int highest) {
#if defined(__linux__) && defined(SYS_close_range)
    // CLOSE_RANGE_CLOEXEC (Linux 5.11): one call. Older kernels refuse it; the loop does it then.
    if (syscall(SYS_close_range, 3u, ~0u, 1u << 2) == 0) return;
#endif
    for (int fd = 3; fd < highest; ++fd) {
        const int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && !(flags & FD_CLOEXEC)) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

// Waits for `pid` to end without reaping it (a zombie's id can't be reused), takes it off the
// build tools' list, then reaps it. Reaped first, as before, a stop_build_tools() in between
// sent SIGKILL to whatever process group had been given the freed id. 0: still running (only
// when not `block`).
pid_t wait_child(pid_t pid, int& status, bool block) {
    pid_t reaped;
#if defined(__linux__)
    siginfo_t info{};
    int r;
    do r = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT | (block ? 0 : WNOHANG));
    while (r < 0 && errno == EINTR);
    if (r == 0 && info.si_pid == 0) return 0;
    {
        const std::lock_guard lock(g_mutex);
        g_tools.erase(pid);
    }
    do reaped = waitpid(pid, &status, (r == 0 || block) ? 0 : WNOHANG);
    while (reaped < 0 && errno == EINTR);
#else
    // (macOS's waitid() is unreliable with WNOHANG: reaped, then taken off the list.)
    do reaped = waitpid(pid, &status, block ? 0 : WNOHANG);
    while (reaped < 0 && errno == EINTR);
    if (reaped == 0) return 0;
    const std::lock_guard lock(g_mutex);
    g_tools.erase(pid);
#endif
    return reaped;
}

}  // namespace

std::string describe_command(const Command& command) {
    std::string text = shell_quote(command.exe.filename().string());
    for (const std::string& a : command.args) text += " " + shell_quote(a);
    return text;
}

std::string describe_exit(unsigned long code) {
    if (code > 128 && code < 128 + 65) {
        const int sig = static_cast<int>(code - 128);
        const char* name = strsignal(sig);
        return "signal " + std::to_string(sig) + (name ? std::string(" (") + name + ")" : std::string());
    }
    return "exit code " + std::to_string(code);
}

std::expected<Process, std::string> Process::start(const Command& command) {
    if (command.exe.empty()) return std::unexpected("no program was specified");
    if (auto valid = detail::validate_command(command); !valid) return std::unexpected(valid.error());
    // Everything the child needs is made before the fork: after it, in a
    // program with threads, only async-signal-safe calls are allowed.
    const std::string exe = command.exe.string();
    std::vector<std::string> args_text;
    args_text.push_back(exe);
    for (const std::string& a : command.args) args_text.push_back(a);
    std::vector<char*> argv;
    for (std::string& a : args_text) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<std::string> env_text;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view entry(*e);
        bool replaced = false;
        for (const auto& [name, value] : command.environment)
            if (entry.size() > name.size() && entry.starts_with(name) && entry[name.size()] == '=') replaced = true;
        if (!replaced) env_text.emplace_back(entry);
    }
    // A variable given twice takes its last value, as on Windows (whose block keeps one entry a
    // name): both were passed here, and the C library's getenv() found the first.
    for (size_t i = 0; i < command.environment.size(); ++i) {
        const std::string& name = command.environment[i].first;
        bool later = false;
        for (size_t k = i + 1; k < command.environment.size(); ++k)
            if (command.environment[k].first == name) later = true;
        if (!later) env_text.push_back(name + "=" + command.environment[i].second);
    }
    std::vector<char*> envp;
    for (std::string& e : env_text) envp.push_back(e.data());
    envp.push_back(nullptr);

    // A program that can't be started leaves its logs as they were (the last run's errors are
    // what the player needs then), as on Windows, which empties them only once it has started.
    {
        std::filesystem::path program = command.exe;
        if (program.is_relative() && !command.cwd.empty()) program = command.cwd / program;
        if (access(program.c_str(), X_OK) != 0) {
            const int e = errno;
            return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(e));
        }
    }
    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (command.append ? O_APPEND : O_TRUNC);
    // Standard input is /dev/null, never the launcher's own (as on Windows).
    const int in = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (in < 0) return std::unexpected(std::string("can't open /dev/null: ") + std::strerror(errno));
    const int out = command.out.empty() ? open("/dev/null", O_WRONLY | O_CLOEXEC) : open(command.out.c_str(), flags, 0644);
    if (out < 0) {
        const int e = errno;
        close(in);
        return std::unexpected("can't write " + (command.out.empty() ? std::string("/dev/null") : command.out.string()) + ": " + std::strerror(e));
    }
    int err = out;
    if (!command.err.empty() && command.err != command.out) {
        err = open(command.err.c_str(), flags, 0644);
        if (err < 0) {
            const int e = errno;
            close(out);
            close(in);
            return std::unexpected("can't write " + command.err.string() + ": " + std::strerror(e));
        }
    }
    const std::string cwd = command.cwd.string();
    default_child_signal();
    const int highest = highest_descriptor();
    // The child starts with no signal blocked and SIGPIPE and SIGCHLD at their defaults: a blocked
    // set and ignored signals survive exec. The forking thread may have signals blocked (SDL's
    // threads block the terminal's), so a stop's SIGTERM never reached the compiler; a launcher
    // started from a program that ignores SIGPIPE passed that on, so a tool writing into a closed
    // pipe went on instead of ending.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    // A pipe that closes on exec: the child writes errno into it if exec fails.
    // It must be close-on-exec from the start: the build's workers start
    // compilers at once, and one forked between another's pipe() and its
    // fcntl() would keep that pipe's write end for its whole compile, so the
    // other's read below would wait for it. Linux makes it so in one call;
    // macOS has no pipe2, so pipe, flags and fork happen under one lock.
    int report[2];
#if defined(__linux__)
    std::unique_lock<std::mutex> fork_lock;
    if (pipe2(report, O_CLOEXEC) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
#else
    std::unique_lock fork_lock(g_fork_mutex);
    if (pipe(report) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
    fcntl(report[0], F_SETFD, FD_CLOEXEC);
    fcntl(report[1], F_SETFD, FD_CLOEXEC);
#endif

    const pid_t parent = getpid();
    const unsigned stops = g_stops.load();
    const pid_t pid = fork();
    if (pid == 0) {
        if (command.build_tool) {
            setpgid(0, 0);
#if defined(__linux__)
            prctl(PR_SET_PDEATHSIG, SIGKILL);  // ends with the launcher
            if (getppid() != parent) _exit(127);
#endif
        }
        if (command.low_priority) setpriority(PRIO_PROCESS, 0, 10);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        pthread_sigmask(SIG_SETMASK, &no_signals, nullptr);
        close_inherited(highest);
        dup2(in, 0);
        dup2(out, 1);
        dup2(err, 2);
        // dup2 onto itself (a launcher started with 0, 1 or 2 closed, so open() gave it out)
        // keeps close-on-exec: the program would start without it.
        for (int fd = 0; fd <= 2; ++fd) fcntl(fd, F_SETFD, 0);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
            const int e = errno;
            (void)!write(report[1], &e, sizeof e);
            _exit(127);
        }
        execve(exe.c_str(), argv.data(), envp.data());
        const int e = errno;
        (void)!write(report[1], &e, sizeof e);
        _exit(127);
    }
    (void)parent;
    const int fork_errno = errno;
    if (fork_lock.owns_lock()) fork_lock.unlock();
    close(report[1]);
    close(in);
    close(out);
    if (err != out) close(err);
    if (pid < 0) {
        close(report[0]);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(fork_errno));
    }
    if (command.build_tool) {
        setpgid(pid, pid);  // as the child does: whichever runs first
        const std::lock_guard lock(g_mutex);
        g_tools.insert(pid);
        if (g_stops.load() != stops) kill(-pid, SIGKILL);  // stopped while it was being started
    }
    int child_errno = 0;
    ssize_t got;
    do got = read(report[0], &child_errno, sizeof child_errno);
    while (got < 0 && errno == EINTR);
    close(report[0]);
    Process p(pid);
    if (got == static_cast<ssize_t>(sizeof child_errno)) {
        p.wait();
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(child_errno));
    }
    return p;
}

Process::Process(Process&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)), done_(std::exchange(other.done_, false)), code_(std::exchange(other.code_, 0)) {}

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        // The child this held is let go as the destructor lets it go. Overwritten, as before, it
        // was forgotten without being reaped (a zombie until the launcher ended), and a build tool
        // went on running with nothing left to wait for it or stop it.
        release();
        pid_ = std::exchange(other.pid_, -1);
        done_ = std::exchange(other.done_, false);
        code_ = std::exchange(other.code_, 0);
    }
    return *this;
}

Process::~Process() { release(); }

namespace {

unsigned long exit_code(int status) {
    if (WIFEXITED(status)) return static_cast<unsigned long>(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return 128ul + static_cast<unsigned long>(WTERMSIG(status));
    return 255;
}

}  // namespace

// A build tool still running ends with its handle, as on Windows, where closing its job object
// ends it. Anything else (the game, after a relaunch; a program the system opens a file with)
// is left to run, and reaped by a thread of its own when it ends instead of staying a zombie.
void Process::release() {
    const pid_t pid = std::exchange(pid_, -1);
    if (pid < 0 || done_) return;
    bool tool = false;
    {
        const std::lock_guard lock(g_mutex);
        tool = g_tools.contains(pid);
    }
    if (tool) {
        kill(-pid, SIGKILL);
        int status = 0;
        (void)wait_child(pid, status, true);
        return;
    }
    std::thread([pid] {
        int status = 0;
        pid_t r;
        do r = waitpid(pid, &status, 0);
        while (r < 0 && errno == EINTR);
    }).detach();
}

bool Process::running() {
    if (pid_ < 0 || done_) return false;
    int status = 0;
    const pid_t r = wait_child(pid_, status, false);  // a signal isn't its end (as wait() has it)
    if (r == 0) return true;
    done_ = true;
    code_ = r == pid_ ? exit_code(status) : 255;
    return false;
}

unsigned long Process::wait() {
    if (pid_ < 0) return 255;
    if (!done_) {
        int status = 0;
        const pid_t r = wait_child(pid_, status, true);
        done_ = true;
        code_ = r == pid_ ? exit_code(status) : 255;
    }
    return code_;
}

void Process::terminate() {
    if (pid_ < 0 || done_) return;
    bool tool = false;
    {
        const std::lock_guard lock(g_mutex);
        tool = g_tools.contains(pid_);
    }
    kill(tool ? -pid_ : pid_, SIGKILL);
}

std::expected<unsigned long, std::string> run(const Command& command) {
    auto p = Process::start(command);
    if (!p) return std::unexpected(p.error());
    return p->wait();
}

void stop_build_tools() {
    const std::lock_guard lock(g_mutex);
    ++g_stops;
    for (const int pid : g_tools) kill(-pid, SIGKILL);
}

}  // namespace qilin::launcher
