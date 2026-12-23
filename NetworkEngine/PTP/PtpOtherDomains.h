/// @file PtpOtherDomains.h
/// @brief Which other PTP domain has a master when ours has none (#321).

#pragma once

#include "PtpMessages.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// Another domain with Announces while ours has no master, or only this Mac.
struct OtherDomain {
    uint8_t domain{0};
    ClockIdentity grandmaster;
    std::size_t moreDomains{0};  // how many further domains have Announces too
};

/// Remembers the Announces on domains other than ours, so that a wrong domain
/// setting does not look the same as a network without PTP. It only watches:
/// nothing here changes the domain, the master or the clock.
///
/// A domain counts once two Announces on it have named the same grandmaster,
/// the second while the first is recent, so one stray packet gives no hint.
/// Recent means 10 s, or three of the sender's Announce intervals if that is
/// longer: a master may announce only every 16 s. That grandmaster is the
/// domain's for as long as Announces naming it are recent, so two senders that
/// name different ones do not make the hint alternate. Another one counts only
/// after that, once it has been named twice itself.
///
/// Until one counts, two that were named once are kept: the first, while its
/// Announce is recent, and the latest other one, which takes the first one's
/// place after that. The first lets masters that take turns count. The second
/// lets a real master count after one forged Announce that stays recent for
/// 48 s. Other grandmasters that keep coming between a master's Announces can
/// still keep it from counting.
///
/// With several domains, the hint is the one heard for the longest without a
/// break (the lowest number if equal), and how many more there are. Domains
/// that appear later cannot displace it while it is heard.
///
/// A hint is logged when its domain or grandmaster is not the one logged last,
/// or when our domain has had a master since. The lines of update() are at
/// least kLogEveryNs apart, also after begin(): Announces are not
/// authenticated, so forged ones could otherwise flood the log. A change within
/// that time is logged after it, if it still holds. When no other domain counts
/// any more, that is logged too, with the same limit, so that aes67ctl status
/// can drop the hint (#602). While our domain has a master nothing is logged,
/// so an end that comes then is logged after that master has gone. Only with
/// peerDelay is it logged that our domain has a master again
/// (ownMasterToLog()), because no path delay line follows there to drop the
/// hint (#623). That line doesn't wait for kLogEveryNs, but it comes at most
/// once per hint.
///
/// One entry for each domain number, and nothing is allocated for a packet.
/// Not thread-safe: the TimeReceiver's thread owns it.
class OtherDomains {
public:
    static constexpr uint64_t kRecentNs = 10000000000ULL;
    static constexpr uint64_t kLogEveryNs = 60000000000ULL;

    /// @param afterNs How long our domain must have had no master before there is a hint
    explicit OtherDomains(uint64_t afterNs) : afterNs_(afterNs) {}

    /// The sockets were opened at nowNs, perhaps on another network: forget
    /// all but when the last line was logged, and wait afterNs again.
    /// @param self This Mac's clock. As the grandmaster of our domain it can be
    /// named on another one too, by a device that passes its time on there:
    /// that is no other master (#602).
    void begin(uint64_t nowNs, const ClockIdentity& self = ClockIdentity{}) {
        self_ = self;
        entries_.fill(Entry{});
        hint_.reset();
        logged_.reset();
        lastMasterNs_ = nowNs;
    }

    /// An Announce on another domain that would do for a master on ours (BestMaster::usable).
    void heard(uint8_t domain, const ClockIdentity& grandmaster, int8_t logInterval, uint64_t nowNs) {
        if (grandmaster == self_) return;
        Entry& entry = entries_[domain];
        const uint64_t recentNs =
            std::max(kRecentNs, static_cast<uint64_t>(std::ldexp(kIntervals * 1e9, logInterval)));
        if (recent(entry.counted, nowNs)) {
            if (entry.counted.grandmaster == grandmaster) {
                entry.counted.lastNs = nowNs;
                entry.counted.recentNs = recentNs;
            }
            return;
        }
        for (const Heard& once : {entry.first, entry.other}) {
            if (recent(once, nowNs) && once.grandmaster == grandmaster) {
                entry = Entry{};
                entry.counted = Heard{grandmaster, once.sinceNs, nowNs, recentNs};
                return;
            }
        }
        if (!recent(entry.first, nowNs)) {
            entry.first = entry.other;  // now the one named longest ago, if it is still recent
            entry.other = Heard{};
        }
        (recent(entry.first, nowNs) ? entry.other : entry.first) = Heard{grandmaster, nowNs, nowNs, recentNs};
    }

    /// Call regularly. @param hasMaster Whether our domain has a master now, other than this Mac.
    /// @return true if the hint is to be logged, or its end if hint() is empty.
    bool update(uint64_t nowNs, bool hasMaster) {
        hint_.reset();
        if (hasMaster) {
            lastMasterNs_ = nowNs;
            logged_.reset();
            return false;
        }
        if (nowNs < lastMasterNs_ + afterNs_) return false;
        hint_ = choose(nowNs);
        const bool same = hint_ ? logged_ && logged_->domain == hint_->domain && logged_->grandmaster == hint_->grandmaster
                                : !endToLog_;
        if (same || (lastLogNs_ && nowNs < *lastLogNs_ + kLogEveryNs)) return false;
        logged_ = hint_;
        endToLog_ = hint_.has_value();
        lastLogNs_ = nowNs;
        return true;
    }

    /// Call after update() while our domain has a master other than this Mac.
    /// @return true if that is to be logged: once, and only if the last line still names another domain.
    bool ownMasterToLog() {
        const bool isDue = endToLog_;
        endToLog_ = false;
        return isDue;
    }

    /// As of the last update(); empty while our domain has a master, for
    /// afterNs after it had one, and while no other domain counts.
    const std::optional<OtherDomain>& hint() const { return hint_; }

private:
    static constexpr double kIntervals = 3.0;  // as many as BestMaster waits for an Announce

    /// A grandmaster named on a domain
    struct Heard {
        ClockIdentity grandmaster;
        uint64_t sinceNs{0};   // the first Announce naming it, without a break
        uint64_t lastNs{0};    // and the latest
        uint64_t recentNs{0};  // how long that one stays recent; 0: none
    };
    struct Entry {
        Heard counted;  // named twice
        Heard first;    // named once: the first, and the latest other one
        Heard other;
    };

    static bool recent(const Heard& heard, uint64_t nowNs) {
        return heard.recentNs != 0 && nowNs <= heard.lastNs + heard.recentNs;
    }

    std::optional<OtherDomain> choose(uint64_t nowNs) const {
        std::optional<std::size_t> longest;
        std::size_t count = 0;
        for (std::size_t domain = 0; domain < entries_.size(); ++domain) {
            const Heard& heard = entries_[domain].counted;
            if (!recent(heard, nowNs)) continue;
            ++count;
            if (!longest || heard.sinceNs < entries_[*longest].counted.sinceNs) longest = domain;
        }
        if (!longest) return std::nullopt;
        return OtherDomain{static_cast<uint8_t>(*longest), entries_[*longest].counted.grandmaster, count - 1};
    }

    uint64_t afterNs_;
    ClockIdentity self_{};
    std::array<Entry, 256> entries_{};  // by domain number
    uint64_t lastMasterNs_{0};          // when our domain last had a master, or begin()
    std::optional<OtherDomain> hint_;
    std::optional<OtherDomain> logged_;  // the last one logged since our domain last had a master
    bool endToLog_{false};               // the last line named a domain, however long ago
    std::optional<uint64_t> lastLogNs_;
};

/// The log line, without its "PTP: ". aes67ctl status reads it.
/// @param other The hint, or empty for its end.
/// @param isGrandmaster Whether this Mac is the grandmaster on ownDomain.
inline std::string describe(const std::optional<OtherDomain>& other, uint8_t ownDomain, bool isGrandmaster = false) {
    std::string text = "no master on domain " + std::to_string(ownDomain) + (isGrandmaster ? " but this Mac" : "") + "; ";
    if (!other) return text + "no more Announces on other domains";
    text += "Announces on domain " + std::to_string(other->domain) + " from grandmaster " + other->grandmaster.toString();
    if (other->moreDomains > 0) {
        text += ", and on " + std::to_string(other->moreDomains) + (other->moreDomains == 1 ? " more domain" : " more domains");
    }
    return text;
}

/// The log line for OtherDomains::ownMasterToLog(), without its "PTP: ". aes67ctl status reads it.
inline std::string describeOwnMaster(uint8_t ownDomain) {
    return "domain " + std::to_string(ownDomain) + " has a master";
}

} // namespace Ptp
} // namespace AES67
