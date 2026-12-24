/// @file TestExitWithCoreAudio.cpp
/// @brief The driver's process ends soon after launchd's SIGTERM, but not in the middle of a save (#667).
///
/// The process that Core Audio runs the driver in outlives SIGTERM while audio
/// IO runs, because libxpc has taken the signal over. This binary runs itself
/// again as such a process: it ignores SIGTERM and makes the plug-in.

#include "../NetworkEngine/StreamConfig.h"
#include "TestPorts.h"
#include "TestReport.h"
#include <CoreAudio/AudioServerPlugIn.h>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// The plug-in's factory (Driver/PlugInMain.cpp)
extern "C" void* Create(CFAllocatorRef allocator, CFUUIDRef requestedType);

extern char** environ;

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr auto kSaveTime = 200ms;
constexpr auto kLimit = 10s;       // for a busy machine; it takes a few ms
constexpr auto kDriverRuns = 30s;  // without the signal
constexpr int kReport = 3;  // the driver process's descriptor for its messages

/// The driver's process. `saving`: "no", "short" for a save that takes
/// kSaveTime, or "stuck" for one that never ends.
int runDriver(const std::string& saving) {
    signal(SIGTERM, SIG_IGN);
    if (!Create(kCFAllocatorDefault, kAudioServerPlugInTypeUUID)) return 2;
    if (saving != "no") AES67::configWriteMutex().lock();
    (void)!write(kReport, "r", 1);
    if (saving == "short") {
        std::this_thread::sleep_for(kSaveTime);
        (void)!write(kReport, "s", 1);
        AES67::configWriteMutex().unlock();
    }
    std::this_thread::sleep_for(kDriverRuns);
    return 3;
}

/// Sends SIGTERM to a driver process, and checks that it ends by itself.
/// @return what it reported: "r" when it ran, then "s" if a save was done.
std::string terminateDriver(const std::string& self, const std::string& saving) {
    using AES67::TestReport::problem;
    int ends[2];
    if (pipe(ends) != 0) {
        problem("no pipe");
        return "";
    }
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addclose(&files, ends[0]);
    posix_spawn_file_actions_adddup2(&files, ends[1], kReport);
    const std::string mode = "driver";
    char* const arguments[] = {const_cast<char*>(self.c_str()), const_cast<char*>(mode.c_str()),
                               const_cast<char*>(saving.c_str()), nullptr};
    pid_t pid = -1;
    const int error = posix_spawn(&pid, self.c_str(), &files, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&files);
    close(ends[1]);
    std::string report;
    char byte = 0;
    if (error != 0 || read(ends[0], &byte, 1) != 1) {
        problem("the driver process didn't start, save: " + saving);
    } else {
        report += byte;
    }

    if (error == 0) {
        kill(pid, SIGTERM);
        const auto start = Clock::now();
        int status = 0;
        pid_t ended = 0;
        while ((ended = waitpid(pid, &status, WNOHANG)) == 0 && Clock::now() - start < kLimit) {
            std::this_thread::sleep_for(5ms);
        }
        if (ended != pid) {
            problem("the driver process still runs long after SIGTERM, save: " + saving);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            problem("the driver process ended with status " + std::to_string(status) + ", save: " + saving);
        }
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
        std::cout << "save: " << saving << ", gone after " << took.count() << " ms" << std::endl;
    }
    while (read(ends[0], &byte, 1) == 1) report += byte;
    close(ends[0]);
    return report;
}

/// The other tests hold configWriteMutex() themselves. This one checks that a
/// real save takes it, so that the driver's end waits for one.
void testSaveTakesTheMutex() {
    using AES67::TestReport::problem;
    const std::string directory = AES67::TestSupport::laneTempPath("aes67_exit_", "test");
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    bool written = false;
    AES67::configWriteMutex().lock();
    std::thread save([&] {
        written = AES67::StreamConfigManager::writeFileAtomically(directory + "/streams.json", "{}");
    });
    std::this_thread::sleep_for(kSaveTime);
    if (!std::filesystem::is_empty(directory)) problem("a save doesn't wait for configWriteMutex()");
    AES67::configWriteMutex().unlock();
    save.join();
    if (!written || !std::filesystem::exists(directory + "/streams.json")) problem("the save failed");
    std::filesystem::remove_all(directory);
}

} // namespace

int main(int argc, char** argv) {
    // Neither may pick up this Mac's own settings, or send anything
    setenv("AES67_CONFIG_PATH", "/nonexistent/aes67-streams.json", 1);
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1);
    if (argc == 3 && std::string(argv[1]) == "driver") return runDriver(argv[2]);

    // ThreadSanitizer sleeps for 1 s in _exit(), in which a save could still end
    const char* const given = std::getenv("TSAN_OPTIONS");
    setenv("TSAN_OPTIONS", (std::string(given ? given : "") + ":atexit_sleep_ms=0").c_str(), 1);

    testSaveTakesTheMutex();
    terminateDriver(argv[0], "no");
    if (terminateDriver(argv[0], "short") != "rs") {
        AES67::TestReport::problem("the driver process ended in the middle of a save");
    }
    terminateDriver(argv[0], "stuck");
    return AES67::TestReport::finish();
}
