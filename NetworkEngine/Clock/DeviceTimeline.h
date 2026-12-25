/// @file DeviceTimeline.h
/// @brief Core Audio's view of the media clock: device sample time and zero timestamps.
///
/// Device sample time T is the media position measured from the current
/// timeline's origin (T = M - origin), so it starts near 0 whatever the media
/// clock's absolute value (PTP time in samples is ~1e14). RX and TX convert
/// between the two with the same snapshot, so they cannot disagree.

#pragma once

#include "MediaClock.h"
#include <cstdint>

namespace AES67 {

/// What GetZeroTimeStamp returns to the HAL.
struct ZeroTimeStamp {
    double sampleTime{0.0};
    uint64_t hostTime{0};
    uint64_t seed{0};
};

/// Device sample time at `host` on this snapshot's timeline.
inline int64_t deviceSampleTimeAt(const MediaClock::Snapshot& clock, uint64_t host) noexcept {
    return clock.sampleAt(host) - clock.origin;
}

/// The latest period boundary at or before `host`, with the host time at
/// which that boundary's sample starts. Real-time safe.
inline ZeroTimeStamp zeroTimeStampAt(const MediaClock::Snapshot& clock, uint64_t host, uint32_t period) noexcept {
    const int64_t now = deviceSampleTimeAt(clock, host);
    const auto p = static_cast<int64_t>(period);
    const int64_t boundary = (now >= 0 ? now / p : -((-now + p - 1) / p)) * p;  // floor to a multiple of p
    return {static_cast<double>(boundary), clock.hostAt(clock.origin + boundary), clock.generation};
}

/// Gives out each period's zero timestamp as it was first worked out. PTP, or
/// the clock recovered from a stream, corrects the clock's rate while it runs,
/// and the start of the current period, worked out again with the new rate,
/// moves by a few ticks: Core Audio would get one sample time with two host
/// times. Without this, programs on the device could start with a stopped clock
/// or an output time of 2^31 samples and stay silent (macOS 27.3.1). Why isn't
/// fully understood: other devices that repeat a sample time like this stayed
/// right. Kept, a correction reaches Core Audio with the next period, in full,
/// because every period is worked out from the clock and not from the one before.
///
/// Real-time safe: no lock and no memory. One caller at a time. libASPL calls
/// GetZeroTimeStampImpl under its IO lock.
class ZeroTimeStampKeeper {
public:
    ZeroTimeStamp at(const MediaClock::Snapshot& clock, uint64_t host, uint32_t period) noexcept {
        const ZeroTimeStamp latest = zeroTimeStampAt(clock, host, period);
        // Another seed is another timeline, which may start at any sample time
        if (latest.seed != kept_.seed || latest.sampleTime > kept_.sampleTime) kept_ = latest;
        return kept_;
    }

private:
    ZeroTimeStamp kept_;  // seed 0: none yet
};

} // namespace AES67
