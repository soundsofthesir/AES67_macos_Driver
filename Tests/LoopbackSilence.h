//
// LoopbackSilence.h
// AES67 macOS Driver
// How much silence a loopback test may accept (#536). A busy machine makes
// packets late, and then silence is right. The receiver's word that a packet
// was late is not enough: a receiver that calls every packet late would pass.
// So a drop counts only if the test's own arrival log has a late packet for it.
//

#pragma once

#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "RxTestSupport.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace AES67::TestSupport {

/// How many packets may be unheard. A packet that reached this host too late
/// may be dropped (lateDrops), or heard in part while its playout passes. One
/// the receive thread wrote after playout had passed it counts as
/// missedPlayout (#185). A packet that arrived late and was still written can
/// be in both counts, and is excused once. A drop is excused only if a packet
/// did arrive late. With neither count, nothing is excused.
inline size_t excusedPackets(size_t arrivedLate, const RTPReceiver::PlacementStatistics& stats) {
    const size_t dropped = std::min(static_cast<size_t>(stats.lateDrops), arrivedLate);
    return std::max(arrivedLate, dropped + static_cast<size_t>(stats.missedPlayout));
}

/// Whether `silent` samples of one channel are explained: by packets the
/// transmitter skipped, by excusedPackets(), or by `spare` samples that the
/// test accounts for itself.
inline bool silenceExplained(size_t silent, size_t spare, uint64_t skipped, size_t arrivedLate,
                             const RTPReceiver::PlacementStatistics& stats) {
    return silent <= spare + (static_cast<size_t>(skipped) + excusedPackets(arrivedLate, stats)) * kFramesPerPacket;
}

/// The skipped and missed packets above are the driver's own counts. A driver
/// at fault could explain all silence with them, so a test must also hear
/// audio. One long hold-up can silence a whole stretch, so tests try a few
/// times until one stretch passes this.
inline bool heardEnough(size_t heard, size_t of) { return heard * 2 >= of; }

/// How many packets that hold any of the positions [from, to) arrived too late
/// to be played whole. For a stream on PTP time: `ptpOffset` is a position less
/// its PTP time, and `mediaClockOffset` what the stream adds to its timestamps.
inline size_t lateOnPtp(const std::vector<ArrivalLog::Arrival>& arrivals, uint32_t ssrc,
                        const MediaClock::Snapshot& clock, int64_t ptpOffset, uint32_t mediaClockOffset, int64_t from,
                        int64_t to) {
    return static_cast<size_t>(std::count_if(arrivals.begin(), arrivals.end(), [&](const ArrivalLog::Arrival& a) {
        if (a.ssrc != ssrc || a.hostTime == 0) return false;
        const int64_t arrived = clock.sampleAt(a.hostTime);
        const uint32_t due = static_cast<uint32_t>(arrived - ptpOffset) + mediaClockOffset;
        const int64_t position = arrived + static_cast<int32_t>(a.timestamp - due);
        return position + kFramesPerPacket > from && position < to && arrived - kTestLinkOffset > position;
    }));
}

} // namespace AES67::TestSupport
