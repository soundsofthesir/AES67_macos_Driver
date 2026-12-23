/// @file KeepAlive.h
/// @brief aes67ctl keepalive: keeps the device's IO running while a send
/// stream is configured.
///
/// With no client running IO, Core Audio lowers the driver's process to
/// background priority and its transmit thread loses real-time scheduling,
/// so send streams skip packets (#201). An output-only IOProc that writes
/// silence keeps IO running. A LaunchDaemon runs this at boot.

#pragma once

#include <functional>
#include <optional>
#include <string>

namespace AES67 {
namespace Ctl {

/// Keeps a problem that is looked for every few seconds from being logged each
/// time, as nothing shortens the keepalive's log (#515).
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

/// Runs until killed. Every few seconds asks `wantsIO` (nullopt: the
/// streams file can't be read, keep the current state) and starts or stops
/// IO to match, and follows the device across coreaudiod restarts.
int keepAlive(const std::function<std::optional<bool>()>& wantsIO);

}  // namespace Ctl
}  // namespace AES67
