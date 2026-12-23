/// @file PtpAnswerLimit.h
/// @brief Limits on how many delay requests we answer (#349, #553).

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>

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

    /// @param address The IPv4 address the request came from.
    bool allow(uint32_t address, uint64_t nowNs) {
        const auto found = shares_.find(address);
        Share share = found != shares_.end() ? found->second : Share{};
        if (!share.allow(nowNs) || !total_.allow(nowNs)) return false;
        if (found == shares_.end() && shares_.size() >= kMaxShares) {
            for (auto it = shares_.begin(); it != shares_.end();) {
                it = it->second.unused(nowNs) ? shares_.erase(it) : std::next(it);
            }
        }
        shares_[address] = share;
        return true;
    }

    /// How many addresses have a share now (at most kMaxShares).
    std::size_t shares() const { return shares_.size(); }

private:
    std::map<uint32_t, Share> shares_;  // of the addresses answered lately
    Total total_;
};

} // namespace Ptp
} // namespace AES67
