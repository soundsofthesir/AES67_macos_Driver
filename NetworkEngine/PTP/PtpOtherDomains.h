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

/// Another domain with Announces while ours has no master.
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
/// longer: a master may announce only every 16 s. A domain keeps the first
/// grandmaster named on it for as long as Announces naming that one are
/// recent. One that is replaced is therefore shown for up to 48 s more, but
/// two senders that name different ones do not make the hint alternate.
///
/// With several domains, the hint is the one heard for the longest without a
/// break (the lowest number if equal), and how many more there are. Domains
/// that appear later cannot displace it while it is heard.
///
/// A hint is logged when its domain or grandmaster is not the one logged last,
/// or when our domain has had a master since. Lines are at least kLogEveryNs
/// apart, also after begin(): Announces are not authenticated, so forged ones
/// could otherwise flood the log. A change within that time is logged after
/// it, if it still holds.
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
    /// all but when the last line was logged, and wait afterNs again
    void begin(uint64_t nowNs) {
        entries_ = {};
        hint_.reset();
        logged_.reset();
        lastMasterNs_ = nowNs;
    }

    /// An Announce on another domain that would do for a master on ours (BestMaster::usable).
    void heard(uint8_t domain, const ClockIdentity& grandmaster, int8_t logInterval, uint64_t nowNs) {
        Entry& entry = entries_[domain];
        if (entry.announces == 0 || !recent(entry, nowNs)) {
            entry = Entry{};
            entry.grandmaster = grandmaster;
            entry.sinceNs = nowNs;
        } else if (entry.grandmaster != grandmaster) {
            return;
        }
        entry.lastNs = nowNs;
        entry.recentNs = std::max(kRecentNs, static_cast<uint64_t>(std::ldexp(kIntervals * 1e9, logInterval)));
        if (entry.announces < kAnnounces) ++entry.announces;
    }

    /// Call regularly. @param hasMaster Whether our domain has a master now.
    /// @return true if the hint is to be logged.
    bool update(uint64_t nowNs, bool hasMaster) {
        hint_.reset();
        if (hasMaster) {
            lastMasterNs_ = nowNs;
            logged_.reset();
            return false;
        }
        if (nowNs < lastMasterNs_ + afterNs_) return false;
        hint_ = choose(nowNs);
        if (!hint_) return false;
        const bool same = logged_ && logged_->domain == hint_->domain && logged_->grandmaster == hint_->grandmaster;
        if (same || (lastLogNs_ && nowNs < *lastLogNs_ + kLogEveryNs)) return false;
        logged_ = hint_;
        lastLogNs_ = nowNs;
        return true;
    }

    /// As of the last update(); empty while our domain has a master, for
    /// afterNs after it had one, and while no other domain counts.
    const std::optional<OtherDomain>& hint() const { return hint_; }

private:
    static constexpr int kAnnounces = 2;       // as many as qualify a master on our domain
    static constexpr double kIntervals = 3.0;  // as many as BestMaster waits for an Announce

    struct Entry {
        ClockIdentity grandmaster;
        int announces{0};      // naming it, counted up to kAnnounces
        uint64_t sinceNs{0};   // the first of them without a break
        uint64_t lastNs{0};    // and the latest
        uint64_t recentNs{0};  // how long that one stays recent
    };

    static bool recent(const Entry& entry, uint64_t nowNs) { return nowNs <= entry.lastNs + entry.recentNs; }

    std::optional<OtherDomain> choose(uint64_t nowNs) const {
        std::optional<std::size_t> longest;
        std::size_t count = 0;
        for (std::size_t domain = 0; domain < entries_.size(); ++domain) {
            const Entry& entry = entries_[domain];
            if (entry.announces < kAnnounces || !recent(entry, nowNs)) continue;
            ++count;
            if (!longest || entry.sinceNs < entries_[*longest].sinceNs) longest = domain;
        }
        if (!longest) return std::nullopt;
        return OtherDomain{static_cast<uint8_t>(*longest), entries_[*longest].grandmaster, count - 1};
    }

    uint64_t afterNs_;
    std::array<Entry, 256> entries_{};  // by domain number
    uint64_t lastMasterNs_{0};          // when our domain last had a master, or begin()
    std::optional<OtherDomain> hint_;
    std::optional<OtherDomain> logged_;  // the last one logged since our domain last had a master
    std::optional<uint64_t> lastLogNs_;
};

/// The log line, without its "PTP: ". aes67ctl status reads it.
inline std::string describe(const OtherDomain& other, uint8_t ownDomain) {
    std::string text = "no master on domain " + std::to_string(ownDomain) + "; Announces on domain " +
                       std::to_string(other.domain) + " from grandmaster " + other.grandmaster.toString();
    if (other.moreDomains > 0) {
        text += ", and on " + std::to_string(other.moreDomains) + (other.moreDomains == 1 ? " more domain" : " more domains");
    }
    return text;
}

} // namespace Ptp
} // namespace AES67
