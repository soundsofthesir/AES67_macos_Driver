/// @file PtpClockControl.h
/// @brief Steers the device's media clock to follow PTP.

#pragma once

#include "MediaClock.h"
#include "../PTP/PtpServo.h"
#include <cstdint>
#include <optional>

namespace AES67 {

/// What the PTP slave knows, as the device clock needs it.
struct PtpReference {
    bool following{false};    // servo Locked or in Holdover: its estimate is worth following
    uint32_t generation{0};   // the servo's timeline: a new master or a step in its time
    Ptp::Servo::Estimate estimate;
};

/// Makes the media clock run at PTP's rate and in phase with it.
///
/// Media positions stay the device's own (they only ever move forward); PTP
/// time maps onto them through an integer offset, media position minus PTP
/// time in samples, chosen when PTP takes over. So taking over never jumps
/// the device clock: the rate follows PTP's, and the sub-sample remainder is
/// pulled in by a small rate correction (at most maxSlewPpm, removing phase
/// error over slewSeconds). A new PTP timeline, a new device timeline, or a
/// phase error beyond maxPhaseErrorSeconds (the clock was left to run on its
/// own, say) picks a new offset instead. A new device timeline that carried
/// the offset over keeps it.
///
/// While PTP is not following the clock keeps PTP's last rate. The phase
/// correction is taken out of it on the first such update: nothing would end
/// it, and 100 ppm is 6 ms a minute (#508). If the servo has also started a
/// new timeline (a new master being acquired, or after holdover expired), or
/// it has not been followed for unfollowedLimitSeconds, the control lets go
/// of the clock: no offset, not active, so the device may steer it another
/// way (#153). A shorter loss of lock on the same servo timeline keeps the
/// offset. Deterministic; not thread-safe.
class PtpClockControl {
public:
    struct Config {
        double slewSeconds{2.0};
        // Lock lost on the same servo timeline for this long: let go of the
        // clock (PtpClockSource uses the servo's holdover limit)
        double unfollowedLimitSeconds{60.0};
        double maxSlewPpm{100.0};
        double maxPhaseErrorSeconds{0.001};
    };

    struct Update {
        std::optional<double> samplesPerTick;  // set the media clock to this rate now
        bool offsetChanged{false};
    };

    PtpClockControl() : PtpClockControl(Config{}) {}
    explicit PtpClockControl(Config config) : config_(config) {}

    /// Call regularly (a few times per second).
    /// @param clock The media clock now; its generation tells a timeline restart.
    /// @param carriedOffset PTP's offset for the clock's timeline, if the
    ///        device carried one over a restart (TimelineRestart.h). The
    ///        control takes it on a new timeline. Picking one from the next
    ///        estimate instead would move the offset by the estimate's noise
    ///        and step transmit timestamps by part of a packet (#103).
    Update update(const MediaClock::Snapshot& clock, double sampleRate, uint64_t hostNow,
                  const PtpReference& reference, std::optional<int64_t> carriedOffset = std::nullopt);

    /// PTP has the clock: it set the offset for the clock's timeline as of
    /// the last update, on the servo timeline it was set for. A timeline
    /// restart shows only at the next update.
    bool active() const { return offset_.has_value(); }

    /// Media position minus PTP time in samples, while active.
    std::optional<int64_t> offset() const { return offset_; }

    /// PTP time plus the offset, minus media position, at the last update (samples).
    double phaseErrorSamples() const { return phaseError_; }

private:
    const Config config_;
    std::optional<int64_t> offset_;
    uint32_t clockGeneration_{0};
    uint32_t servoGeneration_{0};
    std::optional<uint64_t> unfollowedSince_;  // host time PTP stopped being followed
    std::optional<double> followedRate_;       // PTP's rate at the last update, if it was followed
    double phaseError_{0.0};
};

/// PTP time in samples at `sampleRate` (exact: 128-bit intermediate).
MediaPosition ptpSamples(uint64_t ptpNanoseconds, double sampleRate);

} // namespace AES67
