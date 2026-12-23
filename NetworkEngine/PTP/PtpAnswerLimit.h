/// @file PtpAnswerLimit.h
/// @brief Limits on how many delay requests we answer (#349, #553).

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>

namespace AES67 {
namespace Ptp {

/// Allows Burst answers at once, for requests that waited while our thread was
/// held up, and then PerSecond a second, evenly spread.
template <uint64_t PerSecond, uint64_t Burst>
class AnswerLimit {
public:
    static constexpr uint64_t kPerSecond = PerSecond;
    static constexpr uint64_t kBurst = Burst;
    static constexpr uint64_t kIntervalNs = 1000000000ULL / kPerSecond;

    bool allow(uint64_t nowNs) {
        const uint64_t usedUntilNs = std::max(usedUpNs_, nowNs) + kIntervalNs;
        if (usedUntilNs - nowNs > kBurst * kIntervalNs) return false;
        usedUpNs_ = usedUntilNs;
        return true;
    }

    /// Whether the whole burst is free, as in a new one.
    bool unused(uint64_t nowNs) const { return usedUpNs_ <= nowNs; }

private:
    uint64_t usedUpNs_{0};  // each answer moves this on by kIntervalNs; once it is past, kBurst are free again
};

/// Limits how many Delay_Req we answer as the grandmaster: each address has a
/// share, and all together have a limit. A request over its address's share
/// uses up nothing of the common limit.
///
/// It goes by when the requests came, so that those that waited while our
/// thread was held up are not taken for a flood. That time is never ahead of
/// now, more than kMaxWaitNs behind it, or before an earlier request's. A wrong
/// receive time can so neither block the limit nor let more through.
///
/// 2000 a second is 2000 devices that ask once a second, which our multicast
/// answers tell them to, or 250 that ask 8 times. The share is over the
/// fastest rate PTP profiles use, 128 a second.
class DelayAnswerLimit {
public:
    using Share = AnswerLimit<160, 16>;
    using Total = AnswerLimit<2000, 500>;
    // A share is unused again 100 ms after its last answer. In 100 ms at most
    // 700 answers go out, so clearing the unused ones always makes room
    static constexpr std::size_t kMaxShares = 1024;
    static constexpr uint64_t kMaxWaitNs = 1000000000ULL;
    static constexpr uint64_t kLogEveryNs = 60000000000ULL;

    /// Requests left unanswered, by the limit they were over
    struct Dropped {
        uint64_t overShare{0};
        uint64_t overTotal{0};
    };

    /// @param address The IPv4 address the request came from.
    /// @param receivedNs When it came, and @param nowNs the time now.
    bool allow(uint32_t address, uint64_t receivedNs, uint64_t nowNs) {
        const uint64_t earliestNs = nowNs > kMaxWaitNs ? nowNs - kMaxWaitNs : 0;
        latestNs_ = std::max(latestNs_, std::clamp(receivedNs, earliestNs, nowNs));
        const uint64_t cameNs = latestNs_;
        const auto found = shares_.find(address);
        Share share = found != shares_.end() ? found->second : Share{};
        if (!share.allow(cameNs)) {
            ++dropped_.overShare;
            return false;
        }
        if (!total_.allow(cameNs)) {
            ++dropped_.overTotal;
            return false;
        }
        if (found == shares_.end() && shares_.size() >= kMaxShares) {
            for (auto it = shares_.begin(); it != shares_.end();) {
                it = it->second.unused(cameNs) ? shares_.erase(it) : std::next(it);
            }
        }
        shares_[address] = share;
        return true;
    }

    /// The requests dropped since this last gave any, if a log line about them
    /// is due: the first at once, then one every kLogEveryNs. Call regularly.
    std::optional<Dropped> droppedToLog(uint64_t nowNs) {
        if (dropped_.overShare + dropped_.overTotal == 0 || (loggedNs_ && nowNs < *loggedNs_ + kLogEveryNs)) {
            return std::nullopt;
        }
        const Dropped dropped = dropped_;
        dropped_ = Dropped{};
        loggedNs_ = nowNs;
        return dropped;
    }

    /// How many addresses have a share now (at most kMaxShares).
    std::size_t shares() const { return shares_.size(); }

private:
    std::map<uint32_t, Share> shares_;  // of the addresses answered lately
    Total total_;
    uint64_t latestNs_{0};  // the time the last request counted at
    Dropped dropped_;       // since the last log line
    std::optional<uint64_t> loggedNs_;
};

} // namespace Ptp
} // namespace AES67
