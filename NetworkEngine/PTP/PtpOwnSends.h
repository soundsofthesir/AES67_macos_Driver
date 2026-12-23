/// @file PtpOwnSends.h
/// @brief What this Mac sends as the PTP grandmaster: which Syncs have a good
/// time, and when failed sends are worth a log line (#602).

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// Decides whether a Sync gets its Follow_Up. The Follow_Up carries the time
/// read just before sendto(). If our thread was held up between that reading
/// and the Sync leaving, the time is too early by the hold-up. A follower drops
/// a two-step Sync that has no Follow_Up, and waits for the next one.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class SyncSendTime {
public:
    /// A usual sendto() takes some tens of microseconds, and a thread that is
    /// held up loses milliseconds. The limit is between the two.
    static constexpr uint64_t kLongestNs = 500000;
    /// So many Syncs in a row go without, at most. Where every sendto() is
    /// slow, half of the Syncs still count, 0.25 s apart. That is less than
    /// three Sync intervals, after which a receiver may give up on a master.
    static constexpr int kMostSkipped = 1;

    /// @param beforeNs Host time just before the Sync's sendto(), and
    /// @param afterNs just after it.
    /// @return true if the Follow_Up is to be sent.
    bool isGoodEnough(uint64_t beforeNs, uint64_t afterNs) {
        if (afterNs - beforeNs > kLongestNs && skipped_ < kMostSkipped) {
            ++skipped_;
            return false;
        }
        skipped_ = 0;
        return true;
    }

private:
    int skipped_{0};
};

/// Says when to log that our sends to the PTP group fail, and that they work
/// again. A failure counts once it has lasted for kLastsNs, so a single lost
/// packet gives no line. It is over when a send works and none has failed for
/// kQuietNs. The Announces are counted apart: they are few, and the Syncs
/// between them say nothing about them. Failures are logged at least
/// kLogEveryNs apart: one that starts sooner is logged when that time is over,
/// if it still goes on. The end is logged at once, but only for a failure that
/// was.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class SendFailures {
public:
    static constexpr uint64_t kLastsNs = 2000000000ULL;
    static constexpr uint64_t kQuietNs = 1000000000ULL;
    static constexpr uint64_t kLogEveryNs = 60000000000ULL;

    enum class Change { Fails, WorksAgain };
    enum class Kind { Announce, Other };

    /// This Mac becomes the grandmaster: forget all but when the last failure was logged.
    void begin() {
        sinceNs_.reset();
        isAnnounceFailing_ = false;
        isLogged_ = false;
    }

    /// Call after each send. @param isSent Whether it worked.
    /// @return what to log now, if anything.
    std::optional<Change> sent(Kind kind, bool isSent, uint64_t nowNs) {
        if (kind == Kind::Announce) isAnnounceFailing_ = !isSent;
        if (!isSent) {
            if (!sinceNs_) sinceNs_ = nowNs;
            latestNs_ = nowNs;
            const bool isTooSoon = loggedNs_ && nowNs < *loggedNs_ + kLogEveryNs;
            if (isLogged_ || isTooSoon || nowNs < *sinceNs_ + kLastsNs) return std::nullopt;
            isLogged_ = true;
            loggedNs_ = nowNs;
            return Change::Fails;
        }
        if (!sinceNs_ || isAnnounceFailing_ || nowNs < latestNs_ + kQuietNs) return std::nullopt;
        sinceNs_.reset();
        if (!isLogged_) return std::nullopt;
        isLogged_ = false;
        return Change::WorksAgain;
    }

private:
    std::optional<uint64_t> sinceNs_;   // the first failed send of this failure
    uint64_t latestNs_{0};              // and the latest one
    bool isAnnounceFailing_{false};     // the last Announce was not sent
    bool isLogged_{false};              // this failure
    std::optional<uint64_t> loggedNs_;  // when a failure was last logged
};

/// The log line, without its "PTP: ". aes67ctl status reads it.
/// @param reason Why the latest send failed. Not used for WorksAgain.
inline std::string describe(SendFailures::Change change, const std::string& interfaceName, const std::string& reason) {
    if (change == SendFailures::Change::WorksAgain) {
        return "sending as the grandmaster works again on '" + interfaceName + "'";
    }
    return "sending as the grandmaster fails on '" + interfaceName + "' (" + reason + "), still trying";
}

} // namespace Ptp
} // namespace AES67
