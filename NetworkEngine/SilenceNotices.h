/// @file SilenceNotices.h
/// @brief Decides when the reason for a silent stream goes to the log (#577).

#pragma once

#include <chrono>
#include <optional>
#include <string>

namespace AES67 {

/// Logs why a stream isn't running once for each reason, however often it is
/// tried again. Not thread-safe.
class ReasonLog {
public:
    /// Call regularly while the stream isn't running. True when `reason`
    /// should be logged now.
    bool isNews(const std::string& reason) {
        if (reason == logged_) return false;
        logged_ = reason;
        return true;
    }

    /// The stream runs: if it fails again, that is logged again. Don't call
    /// this for a stream that only waits for IO.
    void runs() { logged_.clear(); }

private:
    std::string logged_;
};

/// Notices a receive stream that has never had a packet. It is due once at
/// most, so a sender that is off can't fill the log. After the first packet,
/// GroupRejoin logs a silence. Not thread-safe, and not for the receive thread.
class FirstPacketWatch {
public:
    using Time = std::chrono::steady_clock::time_point;  // goes on while the Mac sleeps
    static constexpr std::chrono::seconds kWait{10};     // as long as GroupRejoin waits
    static constexpr std::chrono::seconds kLongestGap{5};

    /// Call about once a second. `hadPackets` is whether any packet ever came,
    /// also one the stream couldn't use. True when the notice is due: the
    /// stream has run for kWait without one. It runs only while an app uses
    /// the device. The wait starts again after a time in which it didn't run,
    /// and after a gap between two calls, as when the Mac slept: the network
    /// needs a moment to come back.
    bool isDue(bool isRunning, bool hadPackets, Time now) {
        isDone_ = isDone_ || hadPackets;
        if (isDone_) return false;
        if (!isRunning) {
            since_.reset();
            return false;
        }
        if (!since_ || now - lookedAt_ > kLongestGap) since_ = now;
        lookedAt_ = now;
        isDone_ = now - *since_ >= kWait;
        return isDone_;
    }

private:
    std::optional<Time> since_;  // running and without a packet
    Time lookedAt_{};            // the last call while it ran
    bool isDone_{false};
};

} // namespace AES67
