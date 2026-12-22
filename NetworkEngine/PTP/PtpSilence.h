/// @file PtpSilence.h
/// @brief When to join the PTP group again after PTP has gone quiet (#197).

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace AES67 {
namespace Ptp {

/// A switch with IGMP snooping stops forwarding the PTP group when it hears no
/// membership report for a few minutes, and a Mac whose interface is in a
/// bridge (Internet Sharing) does not answer the queries that ask for one.
/// Leaving the group and joining it again makes the kernel send a new report.
/// This class decides when, and when to log it. The TimeReceiver does it.
/// Receive streams use the same rule (RTP/GroupRejoin.h, #353).
///
/// A silence is afterNs with nothing heard, or three times the shortest
/// Announce or Sync interval heard lately if that is longer: a master may send
/// only every 16 s. The group is left at least everyNs after it was last
/// joined again, also from one silence to the next, so neither a network
/// without PTP nor a host that sends now and then can cause more.
///
/// A silence is logged once. The next one is logged only if the selected
/// master was heard in between. Other traffic is not enough: a host that sends
/// one packet every few seconds would otherwise get a line for every gap.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class SilenceWatch {
public:
    SilenceWatch(uint64_t afterNs, uint64_t everyNs) : afterNs_(afterNs), everyNs_(everyNs) {}

    /// The receiver starts afresh: forget everything
    void reset() { *this = SilenceWatch(afterNs_, everyNs_); }

    /// The sockets were opened, and so joined the group, at nowNs: the silence
    /// starts again, with afterNs. When they are opened again after a change of
    /// interface, the time of the last rejoin and whether the silence was
    /// logged are kept, so the group is still not left within everyNs. The
    /// interval is learned again: with a master that sends less often than
    /// every afterNs, each such change can cause one early rejoin and one line.
    void begin(uint64_t nowNs) {
        lastHeardNs_ = nowNs;
        shortestLogInterval_.reset();
    }

    /// Something came from the network.
    /// @param logInterval From an Announce or a Sync: log2 of the seconds to the sender's next one
    void heard(uint64_t nowNs, std::optional<int8_t> logInterval = std::nullopt) {
        lastHeardNs_ = nowNs;
        if (!logInterval || *logInterval == kUnspecified) return;
        const int8_t interval = std::min(*logInterval, kMaxLogInterval);
        shortestLogInterval_ = shortestLogInterval_ ? std::min(*shortestLogInterval_, interval) : interval;
    }

    /// An Announce or a Sync came from the selected master: the next silence is logged
    void masterHeard() { logged_ = false; }

    bool rejoinDue(uint64_t nowNs) const {
        return nowNs >= lastHeardNs_ + quietNs() && (!lastRejoinNs_ || nowNs >= *lastRejoinNs_ + everyNs_);
    }

    /// The group is being left at nowNs, to be joined again.
    /// @return true if this is to be logged.
    bool rejoining(uint64_t nowNs) {
        lastRejoinNs_ = nowNs;
        // If only a slow sender is left after a fast one went, its interval counts from here
        shortestLogInterval_.reset();
        const bool first = !logged_;
        logged_ = true;
        return first;
    }

    /// The group was joined again at nowNs, perhaps long after it was left
    void rejoined(uint64_t nowNs) { lastRejoinNs_ = nowNs; }

    uint64_t lastHeardNs() const { return lastHeardNs_; }

private:
    static constexpr int8_t kUnspecified = 0x7F;
    static constexpr int8_t kMaxLogInterval = 4;  // 16 s, the slowest Announces BestMaster takes
    static constexpr double kIntervals = 3.0;     // as many as BestMaster waits for an Announce

    uint64_t quietNs() const {
        if (!shortestLogInterval_) return afterNs_;
        return std::max(afterNs_, static_cast<uint64_t>(std::ldexp(kIntervals * 1e9, *shortestLogInterval_)));
    }

    uint64_t afterNs_;
    uint64_t everyNs_;
    uint64_t lastHeardNs_{0};
    std::optional<int8_t> shortestLogInterval_;  // of those heard since the last rejoin or begin()
    std::optional<uint64_t> lastRejoinNs_;
    bool logged_{false};
};

} // namespace Ptp
} // namespace AES67
