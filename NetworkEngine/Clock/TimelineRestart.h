/// @file TimelineRestart.h
/// @brief Starting a new media timeline without losing PTP time.

#pragma once

#include "MediaClock.h"
#include "NetworkTimeMapping.h"
#include <cstdint>

namespace AES67 {

/// Start a new timeline `gapFrames` beyond the media clock's position at
/// `host`, so no media position is reused. Call with the clock's writer lock
/// held.
///
/// The network time mapping is an offset from one timeline's positions, so
/// it is written for the new timeline before that timeline is published: a
/// receive or transmit thread never pairs the new clock with the old offset.
///
/// With `keepNetworkTime` (the sample rate is unchanged) a mapping PTP has
/// fixed moves by exactly the gap and stays fixed, and the new timeline keeps
/// the old one's sub-sample phase and rate (`samplesPerTick` is not used).
/// PTP time maps to the same instant before and after, so transmit timestamps
/// stay on PTP time through the restart (#103). The carried offset is PTP's
/// offset for the new timeline: PtpClockControl takes it from the mapping
/// rather than picking one from its next estimate. Otherwise the mapping is forgotten: PTP samples at another rate
/// are another offset, and an anchor made from packet arrivals has no meaning
/// on a new timeline.
inline void restartTimeline(MediaClock& clock, NetworkTimeMapping& networkTime, uint64_t host, double samplesPerTick,
                            int64_t gapFrames, bool keepNetworkTime) noexcept {
    const MediaClock::Snapshot previous = clock.snapshot();
    const uint32_t generation = clock.nextGeneration();
    if (!previous.valid()) {
        networkTime.reset(generation);
        clock.reset(host, 0, samplesPerTick, 0.0, generation);
        return;
    }
    const MediaPosition at = previous.positionAt(host);
    const int64_t start = at.sample + gapFrames;
    const auto fixedOffset = networkTime.fixedOffsetFor(previous.generation);
    if (keepNetworkTime && fixedOffset) {
        // PTP's rate too, not the nominal one: until PTP's next update
        // (125 ms) the clock would otherwise drift off by most of a sample,
        // and PTP would then pick the offset one sample along
        networkTime.fix(*fixedOffset + gapFrames, generation);
        clock.reset(host, start, previous.samplesPerTick, at.fraction, generation);
        return;
    }
    networkTime.reset(generation);
    clock.reset(host, start, samplesPerTick, 0.0, generation);
}

} // namespace AES67
