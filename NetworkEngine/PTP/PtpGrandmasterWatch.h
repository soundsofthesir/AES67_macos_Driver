/// @file PtpGrandmasterWatch.h
/// @brief Log lines about a new grandmaster, and about those refused (#150).

#pragma once

#include "PtpBestMaster.h"
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// Tells the operator when the driver goes from one grandmaster to another,
/// when it ignores one that is not in expectedGrandmasters, and when it drops
/// one's Announces because they were not sent to the PTP group (#604). It only
/// watches: BestMaster decides which master to follow.
///
/// Announces are not authenticated, so forged ones could flood the log. Lines
/// about changes are at least kChangeLogEveryNs apart. A change within that
/// time is logged after it, with how many there were. Lines about ignored
/// grandmasters are at least kIgnoredLogEveryNs apart, and each that keeps
/// announcing is logged once, up to kMaxIgnored of them at a time. The same
/// goes for dropped Announces, counted apart and by the sender's address.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class GrandmasterWatch {
public:
    static constexpr uint64_t kChangeLogEveryNs = 10000000000ULL;
    static constexpr uint64_t kIgnoredLogEveryNs = 60000000000ULL;  // over the longest Announce timeout, 48 s
    static constexpr std::size_t kMaxIgnored = 16;  // as many as BestMaster tracks: more are not logged

    /// The receiver now follows `master`. The first one after forget() is no change.
    /// @param previousStillAnnounced Whether the one followed before is still
    /// announced: then it was displaced, and did not go away.
    /// @return true if this is another grandmaster than the last.
    bool following(const Candidate& master, bool previousStillAnnounced) {
        const ClockIdentity& now = master.announce.grandmasterIdentity;
        if (followed_ == now) return false;
        const auto previous = followed_;
        followed_ = now;
        if (!previous) return false;
        ++unloggedChanges_;
        latestChange_ = "grandmaster changed from " + previous->toString() + ", which is " +
                        (previousStillAnnounced ? "still" : "no longer") + " announced, to " + now.toString() +
                        " via " + master.sender.clock.toString() + quality(master.announce);
        return true;
    }
    /// The grandmaster followed last
    const std::optional<ClockIdentity>& followed() const { return followed_; }
    /// The next one is no change: the receiver starts, or this Mac is the grandmaster
    void forget() { followed_.reset(); }

    /// The line to log now about changes, without its "PTP: ", if one is due. Call regularly.
    std::optional<std::string> changeToLog(uint64_t nowNs) {
        if (unloggedChanges_ == 0 || (changeLogNs_ && nowNs < *changeLogNs_ + kChangeLogEveryNs)) return std::nullopt;
        std::string line = latestChange_;
        if (unloggedChanges_ > 1) line += ", the latest of " + std::to_string(unloggedChanges_) + " changes";
        unloggedChanges_ = 0;
        changeLogNs_ = nowNs;
        return line;
    }

    /// An Announce was ignored because of its grandmaster.
    /// @return the line to log now, without its "PTP: ", if any.
    std::optional<std::string> ignored(const AnnounceBody& announce, const std::string& address, uint64_t nowNs) {
        const ClockIdentity& grandmaster = announce.grandmasterIdentity;
        const auto text = [&] {
            return "grandmaster " + grandmaster.toString() + " announced from " + address + quality(announce) +
                   ": not in expectedGrandmasters";
        };
        if (!ignoredNow(nowNs)) {
            shown_ = Shown{grandmaster, text(), nowNs};
        } else if (shown_->grandmaster == grandmaster) {
            shown_->heardNs = nowNs;
        }
        if (!ignored_.isDue(grandmaster, nowNs)) return std::nullopt;
        return "ignoring " + text();
    }

    /// A grandmaster that is ignored now: the line about it, without its
    /// "PTP: ignoring ". With several it is the one heard first, for as long as
    /// it keeps announcing, so that the text doesn't alternate.
    std::optional<std::string> ignoredNow(uint64_t nowNs) const {
        if (!shown_ || nowNs >= shown_->heardNs + kIgnoredLogEveryNs) return std::nullopt;
        return shown_->text;
    }

    /// An Announce was dropped because of where it was sent: to this Mac's own address, for example.
    /// @return the line to log now, without its "PTP: ", if any.
    std::optional<std::string> dropped(const AnnounceBody& announce, const std::string& address,
                                       const std::string& destination, const std::string& group, uint64_t nowNs) {
        if (!dropped_.isDue(address, nowNs)) return std::nullopt;
        return "dropping Announces from " + address + ", grandmaster " + announce.grandmasterIdentity.toString() +
               ": sent to " + destination + " and not to the PTP group " + group;
    }

private:
    /// Picks the senders to log, each once while it keeps on
    template <typename Key>
    class OnceEach {
    public:
        bool isDue(const Key& key, uint64_t nowNs) {
            const auto logged = heardNs_.find(key);
            if (logged != heardNs_.end() && nowNs < logged->second + kIgnoredLogEveryNs) {
                logged->second = nowNs;
                return false;
            }
            if (logNs_ && nowNs < *logNs_ + kIgnoredLogEveryNs) return false;
            for (auto it = heardNs_.begin(); it != heardNs_.end();) {
                it = nowNs < it->second + kIgnoredLogEveryNs ? std::next(it) : heardNs_.erase(it);
            }
            if (heardNs_.size() >= kMaxIgnored) return false;
            heardNs_[key] = nowNs;
            logNs_ = nowNs;
            return true;
        }

    private:
        std::map<Key, uint64_t> heardNs_;  // those logged, and when each was last heard
        std::optional<uint64_t> logNs_;
    };

    static std::string quality(const AnnounceBody& announce) {
        return " (priority1 " + std::to_string(announce.grandmasterPriority1) + ", clockClass " +
               std::to_string(announce.grandmasterClockClass) + ")";
    }

    struct Shown {
        ClockIdentity grandmaster;
        std::string text;
        uint64_t heardNs{0};  // when it was last heard
    };

    std::optional<ClockIdentity> followed_;
    std::optional<Shown> shown_;  // for ignoredNow()
    std::string latestChange_;
    uint64_t unloggedChanges_{0};
    std::optional<uint64_t> changeLogNs_;
    OnceEach<ClockIdentity> ignored_;
    OnceEach<std::string> dropped_;  // by address
};

} // namespace Ptp
} // namespace AES67
