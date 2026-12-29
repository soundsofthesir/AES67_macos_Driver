/// @file PtpTimeCheck.h
/// @brief Whether the last packets confirm the servo's time, and how far off it can be.

#pragma once

#include "PtpServo.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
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
/// the servo's test. The least queued one of the last windowSeconds should give
/// the servo's own path delay. If it is limitNs or more off, or there is none,
/// the time isn't confirmed.
///
/// With peer delay no Delay_Req goes out. Then the link's delay must be measured,
/// and the least queued Sync must lie within limitNs of the line. That is weaker,
/// because the line comes from the Syncs too.
///
/// The time is confirmed only while the servo is Locked. A doubt counts at once.
/// It is over when the packets have fitted for returnSeconds, and at least
/// kFewestToReturn of them, so what people read doesn't change back and forth.
///
/// Packets from before a new timeline or a jump of the line say nothing about
/// the time after it, so the check forgets them.
///
/// It can't see a path that is slower in one direction, a master whose own time
/// drifts away smoothly, or answers that are all wrong by the same amount. Nor
/// does it see a change before the first packets that show it.
///
/// Memory is bounded: of the packets of each kSlotNs it keeps the least queued
/// one. Not thread-safe: the TimeReceiver's thread owns it.
class TimeCheck {
public:
    struct Config {
        double windowSeconds{32.0};
        double limitNs{75000.0};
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
        if (now.generation != generation_ || hasJumped(nowNs, now.time)) forget();
        generation_ = now.generation;
        line_ = now.time;
        syncs_.dropOlderThan(kLongestWindowSeconds, nowNs);
        delays_.dropOlderThan(kLongestWindowSeconds, nowNs);
        if (now.state != Servo::State::Locked || !now.time || !fits(nowNs, now)) {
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

        /// How far the least queued one of the last `seconds` is from `line`
        std::optional<double> leastQueued(const Servo::Estimate& line, double seconds, uint64_t nowNs) const {
            std::optional<double> best;
            for (auto packet = kept_.rbegin(); packet != kept_.rend(); ++packet) {
                if (secondsBetween(packet->hostNs, nowNs) > seconds) break;
                const auto off = static_cast<double>(static_cast<int64_t>(packet->masterNs - line.masterAt(packet->hostNs)));
                if (!best || (kHighest ? off > *best : off < *best)) best = off;
            }
            return best;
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

    double windowSeconds(const Following& now) const {
        if (now.usesPeerDelay) return config_.windowSeconds;
        const double wanted = kDelayReqsInWindow * std::ldexp(1.0, now.logDelayReqInterval);
        return std::clamp(wanted, config_.windowSeconds, std::max(config_.windowSeconds, kLongestWindowSeconds));
    }

    bool fits(uint64_t nowNs, const Following& now) const {
        if (now.usesPeerDelay) {
            const auto sync = syncs_.leastQueued(*now.time, windowSeconds(now), nowNs);
            return now.isLinkMeasured && sync && std::fabs(*sync) < config_.limitNs;
        }
        const auto delay = delays_.leastQueued(*now.time, windowSeconds(now), nowNs);
        return now.pathDelayNs > 0.0 && delay && std::fabs(*delay - now.pathDelayNs) < config_.limitNs;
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
