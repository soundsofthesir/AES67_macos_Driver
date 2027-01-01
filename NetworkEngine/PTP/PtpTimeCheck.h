/// @file PtpTimeCheck.h
/// @brief Whether the last packets confirm the servo's time, and how far off it can be.

#pragma once

#include "PtpServo.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>

namespace AES67 {
namespace Ptp {

/// Judges the servo's time beside the servo. It only watches: the servo, and
/// whether the device's clock follows it, don't depend on anything here.
///
/// The servo is Locked while enough Syncs lie near its line, but it drew that
/// line through the same Syncs. One below the line looks like a Sync that had to
/// wait, so the line can stay too high for a minute after the master's time went
/// back or the path got longer. Delay_Reqs go the other way and aren't part of
/// the servo's test.
///
/// So the check takes the least queued packet of each direction, and how much
/// earlier or later it is than the servo's time says. Half the sum of the two is
/// how far that time is off: what a wrong path delay adds to one it takes from the
/// other. Half their difference is the part of the path delay that doesn't fit. It
/// counts for disagreementShare, because a servo whose line is wrong soon has a
/// wrong path delay too, and the two can hide each other in the sum. If both
/// together make limitNs or more, or no Delay_Req was answered, the time isn't
/// confirmed. One direction alone needs 1.6 times limitNs for that.
///
/// After a step back, a Sync from before it keeps fitting the line for syncSeconds,
/// so only the Delay_Reqs show the step at first, and one has to be 1.6 times
/// limitNs early. So the check also asks what came since the last Sync within
/// limitNs of the line: with fewestLateSyncs or more, all later than that, and a
/// Delay_Req that is earlyDelayReqNs or more too early, the time isn't confirmed.
/// Queueing makes many Syncs late, but it never makes a Delay_Req early.
///
/// The windows are short, because a line that turns leaves older packets off it.
/// Where few packets are on time, a short one may hold none. So a window reaches
/// further back, up to longestSeconds, until its three least queued packets lie
/// within limitNs of each other.
///
/// Queueing never makes a packet early, so a few Syncs above the line are broken
/// timestamps, and the check leaves them out as the servo does. Many of them are
/// a step up. They are counted by kSlotNs, of which each keeps its earliest Sync,
/// so at more than 8 Syncs a second fewer broken ones are taken for a step.
///
/// With peer delay no Delay_Req goes out. Then the link's delay must be measured,
/// and the least queued Sync of longestSeconds must lie within limitNs of the
/// line. That is weaker, because the line comes from the Syncs too.
///
/// The time is confirmed only while the servo is Locked. A doubt counts at once.
/// It is over when the packets have fitted for returnSeconds, and at least
/// kFewestToReturn of them, so what people read doesn't change back and forth.
///
/// Packets from before a new timeline say nothing about the time after it, so the
/// check forgets them. It does so too when the line jumps and they don't fit it
/// any more, as after a step. If they still fit, the servo has only drawn its
/// line better, and that is no reason for a doubt.
///
/// It can't see a path that is slower in one direction, a master whose own time
/// drifts away smoothly, or answers that are all wrong by the same amount. Nor
/// does it see a change before the first packets that show it. With few Delay_Reqs
/// that takes longer, and after a step the old ones can fit a line that is turning.
///
/// Memory is bounded: of the packets of each kSlotNs it keeps the least queued
/// one. Not thread-safe: the TimeReceiver's thread owns it.
class TimeCheck {
public:
    struct Config {
        double limitNs{75000.0};
        double disagreementShare{0.25};
        double delayReqSeconds{16.0};
        double syncSeconds{8.0};
        size_t fewestSyncs{14};  // a master that sends few gets a longer window than syncSeconds
        double longestSeconds{32.0};
        // Syncs further than this above the line are broken timestamps, unless
        // there are more than two and more than this share of the window
        double earlyNs{50000.0};
        double earlyShare{0.1};
        size_t fewestLateSyncs{3};
        double earlyDelayReqNs{50000.0};
        double returnSeconds{8.0};
        double boundSeconds{16.0};  // for largestErrorNs()
    };

    /// The servo now, and how the path delay is measured
    struct Following {
        Servo::State state{Servo::State::Acquiring};
        uint32_t generation{0};
        std::optional<Servo::Estimate> time;  // the servo's own, so without a peer link's delay
        double pathDelayNs{0.0};              // the part of `time` that is the path delay
        bool usesPeerDelay{false};
        bool isLinkMeasured{false};           // only with usesPeerDelay
        int8_t logDelayReqInterval{0};        // how often the master wants a Delay_Req
    };

    static constexpr uint64_t kSlotNs = 125000000;
    /// A master that wants few Delay_Reqs gets a longer window: this many of them, up to kLongestWindowSeconds
    static constexpr double kDelayReqsInWindow = 16.0;
    static constexpr double kLongestWindowSeconds = 128.0;
    static constexpr uint64_t kFewestToReturn = 3;
    /// What the timestamps themselves can be off, in largestErrorNs()
    static constexpr double kTimestampNoiseNs = 15000.0;

    TimeCheck() : TimeCheck(Config{}) {}
    explicit TimeCheck(Config config) : config_(config) {}

    /// A Sync that the servo got, with the same values
    void onSync(uint64_t hostReceiveNs, uint64_t masterSendNs, double correctionNs) {
        syncs_.add({hostReceiveNs, masterSendNs + static_cast<uint64_t>(std::llround(correctionNs))});
    }
    /// A Delay_Req that was answered, also if the servo refused the answer: after
    /// a step down every answer looks too low, and that is what shows the step
    void onDelay(uint64_t hostSendNs, uint64_t masterReceiveNs, double correctionNs) {
        delays_.add({hostSendNs, masterReceiveNs - static_cast<uint64_t>(std::llround(correctionNs))});
    }

    /// The packets so far say nothing about the time from now on
    void forget() {
        syncs_.clear();
        delays_.clear();
        doubt();
    }

    /// Call often, and after the packets that came: a doubt counts from this call on.
    void update(uint64_t nowNs, const Following& now) {
        if (now.generation != generation_ || (hasJumped(nowNs, now.time) && !fits(nowNs, now))) forget();
        generation_ = now.generation;
        line_ = now.time;
        syncs_.dropOlderThan(kLongestWindowSeconds, nowNs);
        delays_.dropOlderThan(kLongestWindowSeconds, nowNs);
        if (now.state != Servo::State::Locked || !fits(nowNs, now)) {
            doubt();
            return;
        }
        const uint64_t packets = now.usesPeerDelay ? syncs_.added() : delays_.added();
        if (!fitsSinceNs_) {
            fitsSinceNs_ = nowNs;
            packetsBeforeFit_ = packets;
        }
        if (secondsBetween(*fitsSinceNs_, nowNs) >= config_.returnSeconds &&
            packets - packetsBeforeFit_ >= kFewestToReturn) {
            isConfirmed_ = true;
        }
        largestErrorNs_ = isConfirmed_ ? largestError(nowNs, now) : std::nullopt;
    }

    bool isConfirmed() const { return isConfirmed_; }

    /// How far off the time can be, whatever the delay is in each direction: it
    /// lies between what the least queued Sync and the least queued Delay_Req of
    /// the last boundSeconds allow. Only while the time is confirmed, and not
    /// with peer delay, which sends no Delay_Req. Packets with a wrong timestamp
    /// can make it too small.
    std::optional<double> largestErrorNs() const { return largestErrorNs_; }

private:
    struct Packet {
        uint64_t hostNs;
        uint64_t masterNs;
        /// The master's time less the host's. Queueing makes it smaller for a Sync, larger for a Delay_Req
        int64_t difference() const { return static_cast<int64_t>(masterNs - hostNs); }
    };

    /// The least queued packet of each kSlotNs. Two clocks 100 ppm apart move by
    /// 12 us in a slot, so which one of a slot that is doesn't need the line.
    template <bool kHighest>
    class Packets {
    public:
        void add(const Packet& packet) {
            ++added_;
            if (!kept_.empty() && kept_.back().hostNs / kSlotNs == packet.hostNs / kSlotNs) {
                // Not by their difference: it overflows if a timestamp is far enough off
                const int64_t kept = kept_.back().difference();
                if (kHighest ? packet.difference() > kept : packet.difference() < kept) kept_.back() = packet;
                return;
            }
            kept_.push_back(packet);
            if (kept_.size() > kMost) kept_.pop_front();
        }
        void clear() { kept_.clear(); }
        void dropOlderThan(double seconds, uint64_t nowNs) {
            while (!kept_.empty() && secondsBetween(kept_.front().hostNs, nowNs) > seconds) kept_.pop_front();
        }
        /// How many have come, including those not kept
        uint64_t added() const { return added_; }

        /// Where to look for the least queued one, and which not to take
        struct Search {
            double seconds;
            double longestSeconds;  // go on for this long until there are `fewest` and three lie within `nearNs`
            size_t fewest;
            double nearNs;
            double earlyNs;     // one this much too early for the line isn't taken
            double earlyShare;  // unless more than two, and more than this share, are
        };
        /// How far that one is from `line`
        std::optional<double> leastQueued(const Servo::Estimate& line, const Search& search, uint64_t nowNs) const {
            // Queueing puts a Sync below the line and a Delay_Req above it. Here it is always above
            constexpr double kSign = kHighest ? -1.0 : 1.0;
            constexpr double kNone = std::numeric_limits<double>::infinity();
            std::array<double, 3> least{kNone, kNone, kNone};  // in order
            double earliest = kNone;
            size_t count = 0;
            size_t early = 0;
            for (auto packet = kept_.rbegin(); packet != kept_.rend(); ++packet) {
                const double age = secondsBetween(packet->hostNs, nowNs);
                const bool isEnough = count >= search.fewest && least[2] - least[0] <= search.nearNs;
                if (age > search.longestSeconds || (age > search.seconds && isEnough)) break;
                const double off = kSign * offFrom(line, *packet);
                ++count;
                earliest = std::min(earliest, off);
                if (off < -search.earlyNs) {
                    ++early;
                } else if (off < least[2]) {
                    least[2] = off;
                    std::sort(least.begin(), least.end());
                }
            }
            if (count == 0) return std::nullopt;
            const bool areMany = early > 2 && static_cast<double>(early) > search.earlyShare * static_cast<double>(count);
            return kSign * (areMany || least[0] == kNone ? earliest : least[0]);
        }
        /// How far the least queued one of the last `seconds` is from `line`
        std::optional<double> leastQueued(const Servo::Estimate& line, double seconds, uint64_t nowNs) const {
            std::optional<double> best;
            for (auto packet = kept_.rbegin(); packet != kept_.rend(); ++packet) {
                if (secondsBetween(packet->hostNs, nowNs) > seconds) break;
                const double off = offFrom(line, *packet);
                if (!best || (kHighest ? off > *best : off < *best)) best = off;
            }
            return best;
        }
        const std::deque<Packet>& kept() const { return kept_; }
        static double offFrom(const Servo::Estimate& line, const Packet& packet) {
            return static_cast<double>(static_cast<int64_t>(packet.masterNs - line.masterAt(packet.hostNs)));
        }

    private:
        // More than kLongestWindowSeconds holds. Only host times that jump could pass it
        static constexpr std::size_t kMost = 1100;
        std::deque<Packet> kept_;
        uint64_t added_{0};
    };

    /// Below zero if `toNs` is before `fromNs`: a kernel stamp can be a little later than the time read here
    static double secondsBetween(uint64_t fromNs, uint64_t toNs) {
        return static_cast<double>(static_cast<int64_t>(toNs - fromNs)) / 1e9;
    }

    void doubt() {
        fitsSinceNs_.reset();
        isConfirmed_ = false;
        largestErrorNs_.reset();
    }

    /// The servo has moved its line by the limit or more, as after a step that it followed
    bool hasJumped(uint64_t nowNs, const std::optional<Servo::Estimate>& line) const {
        if (!line || !line_) return false;
        const auto moved = static_cast<int64_t>(line->masterAt(nowNs) - line_->masterAt(nowNs));
        return std::fabs(static_cast<double>(moved)) >= config_.limitNs;
    }

    double delayReqSeconds(const Following& now) const {
        const double wanted = kDelayReqsInWindow * std::ldexp(1.0, now.logDelayReqInterval);
        return std::clamp(wanted, config_.delayReqSeconds, std::max(config_.delayReqSeconds, kLongestWindowSeconds));
    }

    /// Since the last Sync on the line, only late ones came, and a Delay_Req that is too early
    bool looksSteppedBack(const Following& now) const {
        const auto& syncs = syncs_.kept();
        const auto lastOnLine = std::find_if(syncs.rbegin(), syncs.rend(), [&](const Packet& sync) {
            return syncs_.offFrom(*now.time, sync) + now.pathDelayNs > -config_.limitNs;
        });
        if (static_cast<size_t>(lastOnLine - syncs.rbegin()) < config_.fewestLateSyncs) return false;
        const auto& delays = delays_.kept();
        for (auto delay = delays.rbegin(); delay != delays.rend(); ++delay) {
            if (lastOnLine != syncs.rend() && secondsBetween(lastOnLine->hostNs, delay->hostNs) <= 0.0) return false;
            if (delays_.offFrom(*now.time, *delay) - now.pathDelayNs <= -config_.earlyDelayReqNs) return true;
        }
        return false;
    }

    bool fits(uint64_t nowNs, const Following& now) const {
        if (!now.time) return false;
        if (now.usesPeerDelay) {
            const auto sync = syncs_.leastQueued(*now.time, config_.longestSeconds, nowNs);
            return now.isLinkMeasured && sync && std::fabs(*sync) < config_.limitNs;
        }
        if (now.pathDelayNs <= 0.0 || looksSteppedBack(now)) return false;
        // The servo's time is its line plus the path delay, so a Sync on the line
        // is the path delay below the time. A Delay_Req on time is as far above it
        const double windowNow = delayReqSeconds(now);
        constexpr double kAny = std::numeric_limits<double>::infinity();
        const auto delay = delays_.leastQueued(
            *now.time, {windowNow, std::max(windowNow, config_.longestSeconds), 0, config_.limitNs, kAny, 1.0}, nowNs);
        const auto sync = syncs_.leastQueued(*now.time,
                                             {config_.syncSeconds, config_.longestSeconds, config_.fewestSyncs,
                                              config_.limitNs, config_.earlyNs - now.pathDelayNs, config_.earlyShare},
                                             nowNs);
        if (!delay || !sync) return false;
        const double delayOffNs = *delay - now.pathDelayNs;
        const double syncOffNs = *sync + now.pathDelayNs;
        const double timeOffNs = std::fabs(delayOffNs + syncOffNs) / 2.0;
        const double disagreementNs = std::fabs(delayOffNs - syncOffNs) / 2.0;
        return timeOffNs + config_.disagreementShare * disagreementNs < config_.limitNs;
    }

    std::optional<double> largestError(uint64_t nowNs, const Following& now) const {
        // No packet arrives before it was sent. So the time can't be further
        // behind than the least queued Delay_Req lies above it, or further ahead
        // than the least queued Sync lies below it
        const auto delay = delays_.leastQueued(*now.time, config_.boundSeconds, nowNs);
        const auto sync = syncs_.leastQueued(*now.time, config_.boundSeconds, nowNs);
        if (!delay || !sync) return std::nullopt;
        return std::max(std::fabs(*delay), std::fabs(*sync)) + kTimestampNoiseNs;
    }

    Config config_;
    Packets<true> syncs_;
    Packets<false> delays_;
    uint32_t generation_{0};
    std::optional<Servo::Estimate> line_;  // at the last update
    std::optional<uint64_t> fitsSinceNs_;
    uint64_t packetsBeforeFit_{0};
    bool isConfirmed_{false};
    std::optional<double> largestErrorNs_;
};

} // namespace Ptp
} // namespace AES67
