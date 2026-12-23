/// @file PtpTimeToKeep.h
/// @brief Which time this Mac goes on with when it becomes the PTP grandmaster (#601).

#pragma once

#include "PtpOwnMaster.h"
#include "PtpServo.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// The time this Mac gives out, or gave out last, as the grandmaster.
struct OwnTime {
    Servo::Estimate line;
    uint64_t asleepNs{0};  // the Mac's sleep that `line` already has in it (hostTimeAsleepNanos())
    /// When it was last the grandmaster, in host time plus sleep. Empty once
    /// another master was heard after that
    std::optional<uint64_t> masterAtNs;

    /// Whether both give the same time. A sleep moves the line and asleepNs by
    /// the same amount, so it makes no difference.
    bool sameTimeAs(const OwnTime& other) const {
        return line.hostAnchorNs == other.line.hostAnchorNs && line.rate == other.line.rate &&
               line.masterAnchorNs - asleepNs == other.line.masterAnchorNs - other.asleepNs;
    }
};

/// Remembers a time to go on with, so that the network's time doesn't jump
/// when this Mac becomes the grandmaster:
/// - its own from the last time it was the grandmaster. OwnTimeFile brings it
///   over a restart of Core Audio;
/// - or the followed master's, once the servo has been Locked to it for
///   lockedForNs on one timeline. Holdover doesn't count, and losing the lock
///   or a new timeline starts the count again. So a master that comes for a
///   short time, or a time that has just jumped, doesn't replace a time that
///   was good before. Its rate goes on too, unless it is more than
///   kMostRateErrorPpm off: no good clock is, so other devices might not
///   follow it. The time then goes on from the same moment at the rate of
///   this Mac's own clock.
///
/// Host time stands still in sleep, so each line is kept with the sleep it has
/// in it, and a servo's line from before a sleep is not taken after it.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class TimeToKeep {
public:
    /// The shorter wait counts for this long after this Mac was the
    /// grandmaster. More than OwnTimeFile::kEveryNs, plus the restart and the wait
    static constexpr uint64_t kLatelyNs = 90000000000ULL;
    /// Announce intervals to listen for then, in place of the full wait
    static constexpr double kShortWaitIntervals = 3.0;
    /// The rate of a followed master may be this far from this Mac's: 100 ppm
    /// for each clock
    static constexpr double kMostRateErrorPpm = 200.0;

    explicit TimeToKeep(uint64_t lockedForNs) : lockedForNs_(lockedForNs) {}

    /// This Mac's identity from now on. With another one, on another
    /// interface, nothing from before is kept.
    void listenAs(const std::string& identity) {
        if (identity == identity_) return;
        *this = TimeToKeep(lockedForNs_);
        identity_ = identity;
    }

    /// Go on with a time from before a restart. Call before listenAs().
    void resume(const std::string& identity, const OwnTime& time) {
        listenAs(identity);
        keep(time.line, time.asleepNs, true);
        masterAtNs_ = time.masterAtNs;
    }

    /// While this Mac is the grandmaster. Call regularly.
    void asMaster(const OwnMaster& own, uint64_t nowNs, uint64_t asleepNs) {
        keep(own.clock(), own.asleepNs(), true);
        masterAtNs_ = nowNs + asleepNs;
        lockedNs_ = 0;
        asleepNs_ = asleepNs;
    }

    /// While it isn't. Call regularly, with the servo as it is now.
    /// @param generation Different for each of the servo's timelines.
    void asReceiver(Servo::State state, uint32_t generation, const std::optional<Servo::Estimate>& line,
                    uint64_t nowNs, uint64_t asleepNs) {
        const bool locked = state == Servo::State::Locked;
        const bool slept = asleepNs_ && asleepNs >= *asleepNs_ + OwnMaster::kShortestSleepNs;
        if (generation != generation_ || !line) {
            lineIsFromBeforeSleep_ = false;
        } else if (slept) {
            // The Syncs from now on are ahead of it by the sleep, which starts a new timeline
            lineIsFromBeforeSleep_ = true;
        }
        if (generation != generation_ || state == Servo::State::Acquiring) {
            lockedNs_ = 0;
        } else if (locked && wasLocked_ && nowNs > lastNs_) {
            lockedNs_ += nowNs - lastNs_;
        }
        generation_ = generation;
        wasLocked_ = locked;
        lastNs_ = nowNs;
        asleepNs_ = asleepNs;
        if (locked && line && !lineIsFromBeforeSleep_ && lockedNs_ >= lockedForNs_) keep(*line, asleepNs, false);
    }

    /// Another master is there: the full wait counts again.
    void announceHeard() { masterAtNs_.reset(); }

    /// How long there must have been no Announce before this Mac takes over.
    /// @param fullWaitNs The wait when it wasn't the grandmaster lately.
    uint64_t waitNs(uint64_t fullWaitNs, int8_t logAnnounceInterval, uint64_t nowNs, uint64_t asleepNs) const {
        if (!masterAtNs_) return fullWaitNs;
        const uint64_t atNs = nowNs + asleepNs;
        if (atNs > *masterAtNs_ && atNs - *masterAtNs_ > kLatelyNs) return fullWaitNs;
        return std::min(fullWaitNs, static_cast<uint64_t>(kShortWaitIntervals * std::ldexp(1e9, logAnnounceInterval)));
    }

    /// Be the grandmaster from nowNs on, with the time kept.
    /// @return false if there is none.
    bool beginWith(OwnMaster& own, uint64_t nowNs, uint64_t asleepNs) const {
        if (!line_) return false;
        const bool isRateGood = std::fabs(line_->rate - 1.0) <= kMostRateErrorPpm * 1e-6;
        own.begin(nowNs, isRateGood ? *line_ : Servo::Estimate{nowNs, line_->masterAt(nowNs), 1.0}, lineAsleepNs_);
        own.addSleep(asleepNs);
        return true;
    }

    /// The time this Mac gave out itself. Empty if it never did, or if a followed master's has replaced it.
    std::optional<OwnTime> own() const {
        if (!line_ || !isOwn_) return std::nullopt;
        return OwnTime{*line_, lineAsleepNs_, masterAtNs_};
    }

private:
    void keep(const Servo::Estimate& line, uint64_t asleepNs, bool isOwn) {
        line_ = line;
        lineAsleepNs_ = asleepNs;
        isOwn_ = isOwn;
    }

    uint64_t lockedForNs_;
    std::string identity_;
    std::optional<Servo::Estimate> line_;
    uint64_t lineAsleepNs_{0};
    bool isOwn_{false};
    std::optional<uint64_t> masterAtNs_;

    // As of the last call of asReceiver() or asMaster()
    std::optional<uint64_t> asleepNs_;
    uint32_t generation_{0};
    uint64_t lastNs_{0};
    bool wasLocked_{false};
    uint64_t lockedNs_{0};  // on this timeline, since it was last Acquiring
    bool lineIsFromBeforeSleep_{false};
};

} // namespace Ptp
} // namespace AES67
