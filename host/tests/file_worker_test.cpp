// The file thread (file_worker.hpp): jobs in order and off the caller's thread, the newest of a slot
// written in place of an older one waiting, notes handed back, wait() and the destructor draining
// the queue, a throwing job reported, and wait() from a job not waiting for itself.
#include "qilin/host/file_worker.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failed;
    }
}
}  // namespace

int main() {
    using qilin::host::FileWorker;
    using namespace std::chrono_literals;
    {  // order, off-thread, notes
        FileWorker worker;
        std::mutex lock;
        std::vector<int> ran;
        std::atomic<bool> elsewhere{true};
        const auto caller = std::this_thread::get_id();
        for (int i = 0; i < 5; ++i)
            worker.post([&, i]() -> std::string {
                if (std::this_thread::get_id() == caller) elsewhere = false;
                const std::lock_guard hold(lock);
                ran.push_back(i);
                return i == 3 ? "three" : "";
            });
        check(worker.wait(5s), "wait returns once the jobs have run");
        check(worker.idle(), "idle after wait");
        check(ran == std::vector<int>({0, 1, 2, 3, 4}), "jobs run in the order posted");
        check(elsewhere, "jobs run off the caller's thread");
        const auto notes = worker.take_notes();
        check(notes.size() == 1 && notes[0] == "three", "a job's note is handed back");
        check(worker.take_notes().empty(), "notes are taken once");
    }
    {  // a slot: the newest waiting replaces the older one; other jobs are kept
        FileWorker worker;
        std::atomic<bool> release{false};
        std::mutex lock;
        std::vector<std::string> written;
        worker.post([&]() -> std::string {
            while (!release) std::this_thread::sleep_for(1ms);
            return {};
        });
        const auto write = [&](std::string what) {
            return [&, what]() -> std::string {
                const std::lock_guard hold(lock);
                written.push_back(what);
                return {};
            };
        };
        worker.post(write("settings 1"), qilin::host::kSettingsFileSlot);
        worker.post(write("capture"));
        worker.post(write("settings 2"), qilin::host::kSettingsFileSlot);
        worker.post(write("settings 3"), qilin::host::kSettingsFileSlot);
        check(!worker.wait(20ms), "wait gives up at its limit while a job runs");
        release = true;
        check(worker.wait(5s), "wait after the release");
        check(written == std::vector<std::string>({"settings 3", "capture"}), "only the newest settings are written, once");
    }
    {  // a throwing job is reported, the next still runs
        FileWorker worker;
        std::atomic<bool> after{false};
        worker.post([]() -> std::string { throw std::runtime_error("disk gone"); });
        worker.post([&]() -> std::string {
            after = true;
            return {};
        });
        check(worker.wait(5s), "wait after a throwing job");
        check(after, "the job after a throwing one runs");
        const auto notes = worker.take_notes();
        check(notes.size() == 1 && notes[0].find("disk gone") != std::string::npos, "a throwing job's failure is said");
    }
    {  // wait() from a job returns at once instead of waiting for itself
        FileWorker worker;
        std::atomic<int> from_job{-1};
        worker.post([&]() -> std::string {
            from_job = worker.wait(5s) ? 1 : 0;
            return {};
        });
        check(worker.wait(5s), "the outer wait");
        check(from_job == 0, "wait from a job doesn't wait for itself");
    }
    {  // the destructor runs what is left
        std::atomic<int> count{0};
        {
            FileWorker worker;
            for (int i = 0; i < 20; ++i)
                worker.post([&]() -> std::string {
                    std::this_thread::sleep_for(1ms);
                    ++count;
                    return {};
                });
        }
        check(count == 20, "the destructor drains the queue");
    }
    {  // notes nobody takes are capped
        FileWorker worker;
        for (int i = 0; i < 40; ++i) worker.post([i]() -> std::string { return std::to_string(i); });
        check(worker.wait(5s), "wait for the notes");
        const auto notes = worker.take_notes();
        check(notes.size() == FileWorker::kNotesKept && notes.back() == "39", "the newest notes are kept, up to the cap");
    }
    check(&qilin::host::file_writes() == &qilin::host::file_writes(), "one program-wide worker");
    if (g_failed) return EXIT_FAILURE;
    std::puts("file worker: all passed");
    return EXIT_SUCCESS;
}
