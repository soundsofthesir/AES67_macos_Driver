/// @file KeepAlive.h
/// @brief aes67ctl keepalive: keeps the device's IO running while a send
/// stream is configured.
///
/// With no client running IO, Core Audio lowers the driver's process to
/// background priority and its transmit thread loses real-time scheduling,
/// so send streams skip packets (#201). An output-only IOProc that writes
/// silence keeps IO running. A LaunchDaemon runs this at boot.

#pragma once

#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <string>

namespace AES67 {
namespace Ctl {

/// Keeps a problem that is looked for every few seconds from being logged each
/// time (#515).
class NewProblems {
public:
    /// True if `problem` isn't what it was the last time. "" is no problem:
    /// never news, but the same problem is news again after it.
    bool isNews(const std::string& problem) {
        if (problem == last_) return false;
        last_ = problem;
        return !problem.empty();
    }

private:
    std::string last_;
};

/// Writes each line of `text` to `terminal`, and to the unified log (subsystem
/// com.aes67driver, category keepalive), which macOS keeps small. The service
/// has only the log: a file it needs could be missing (#648).
void logKeepAlive(const std::string& text, std::ostream& terminal);

/// Runs until killed. Every few seconds asks `wantsIO` (nullopt: the
/// streams file can't be read, keep the current state) and starts or stops
/// IO to match, and follows the device across coreaudiod restarts.
int keepAlive(const std::function<std::optional<bool>()>& wantsIO);

/// What keepAlive() asks this Mac. Tests pass their own, so they need no Core
/// Audio (#642).
struct KeepAliveSteps {
    std::function<std::optional<uint32_t>()> findDevice;
    std::function<bool(uint32_t device)> startIO;
    std::function<void()> stopIO;  ///< of the last startIO() that worked
    std::function<bool(uint32_t device)> isRunning;
    std::function<void(const std::string& text, std::ostream& terminal)> log;
    /// Waits for the next round. False ends the loop, which only a test does
    std::function<bool()> wait;
};

/// The loop of keepAlive().
inline void keepAliveLoop(const std::function<std::optional<bool>()>& wantsIO, const KeepAliveSteps& steps) {
    std::optional<uint32_t> ioDevice;  // the one our IO was started on
    bool wanted = false;
    NewProblems startProblems;
    do {
        if (const auto answer = wantsIO()) wanted = *answer;
        const auto device = steps.findDevice();

        // Not wanted any more, the driver is gone, or coreaudiod restarted
        // (a new device ID, or the same one no longer running)
        if (ioDevice && (!wanted || !device || *device != *ioDevice || !steps.isRunning(*device))) {
            steps.stopIO();
            ioDevice.reset();
            steps.log("stopped", std::cout);
        }
        if (wanted && device && !ioDevice) {
            // Tried again each time round, and logged once until it works (#613)
            if (steps.startIO(*device)) ioDevice = device;
            const std::string problem = ioDevice ? "" : "couldn't start IO on the AES67 device";
            if (problem.empty()) steps.log("running IO on the AES67 device", std::cout);
            if (startProblems.isNews(problem)) steps.log(problem, std::cerr);
        }
    } while (steps.wait());
}

}  // namespace Ctl
}  // namespace AES67
