/// @file SilenceNotices.h
/// @brief Decides when the reason for a silent stream goes to the log (#577).

#pragma once

#include <cstdint>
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
    static constexpr uint64_t kWaitNs = 10'000'000'000;  // as long as GroupRejoin waits

    /// Call about once a second. `packets` is every packet that came, also
    /// those the stream couldn't use. True when the notice is due: the stream
    /// has run for kWaitNs without one. It runs only while an app uses the
    /// device, and time while it doesn't run isn't counted.
    bool isDue(bool isRunning, uint64_t packets, uint64_t nowNs) {
        if (isDone_) return false;
        if (packets > 0) {
            isDone_ = true;
            return false;
        }
        if (!isRunning) {
            sinceNs_.reset();
            return false;
        }
        if (!sinceNs_) sinceNs_ = nowNs;
        isDone_ = nowNs - *sinceNs_ >= kWaitNs;
        return isDone_;
    }

private:
    std::optional<uint64_t> sinceNs_;  // running and without a packet
    bool isDone_{false};
};

} // namespace AES67
