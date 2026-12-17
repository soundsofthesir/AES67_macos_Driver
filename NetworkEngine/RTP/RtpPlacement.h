/// @file RtpPlacement.h
/// @brief Where a received RTP packet belongs on the device's media timeline.
///
/// An AES67 RTP timestamp, minus the stream's SDP mediaclk offset, is network
/// media time. NetworkTimeMapping (Clock/NetworkTimeMapping.h) maps network media time to the device's local
/// media position; with PTP (step 2 phase 4) that map is fixed, and until then
/// it is anchored to packet arrival and re-anchored when the clocks drift. One
/// mapping is shared by all streams, so streams from senders on the same PTP
/// grandmaster stay sample-aligned. See Docs/Step2-Clocking-Plan.md.

#pragma once

#include "../Clock/NetworkTimeMapping.h"
#include <cstdint>
#include <cstdlib>
#include <string>

namespace AES67 {

/// The offset in an SDP's a=mediaclk:direct=<offset> (0 if none): RTP
/// timestamp minus network media time (PTP time in samples, with PTP).
inline uint32_t parseMediaClockOffset(const std::string& mediaClockType) {
    const auto at = mediaClockType.find("direct=");
    if (at == std::string::npos) {
        return 0;
    }
    return static_cast<uint32_t>(std::strtoul(mediaClockType.c_str() + at + 7, nullptr, 10));
}

/// Places one stream's packets. Receive thread only (not thread-safe).
///
/// A packet is playable when its end lands after the read point (local now
/// minus the link offset) and no more than two link offsets ahead of it.
/// Packets outside that window, or from another SSRC, are dropped unless a
/// sustained run agrees with itself, which marks a sender restart or clock
/// drift rather than a stray packet; the stream then follows the new source,
/// re-anchoring if its timestamps do not fit. A run must hold at least
/// kSourceSwitchPackets packets covering Config::sourceSwitchFrames (50 ms by
/// default) and half a link offset, with margins within a quarter of a link
/// offset of each other. A timeline change persists while a stall does not:
/// a stalled sender's late packets can keep pace for a few packets before
/// its catch-up burst (whose margins then grow by a packet each), so a
/// transient stall drops its late packets but never moves the timeline.
///
/// Under PTP's fixed mapping such an anchor is the stream's own. The stream
/// goes back to PTP's mapping after a run of its packets, as long as any run
/// must be, all land inside PTP's window with a quarter of a link offset to
/// spare at both ends, whether or not its own anchor still holds them. The
/// spare keeps a stream whose packets come near an edge of the window from
/// going back and forth (#315).
class RtpPlacement {
public:
    static constexpr int kSourceSwitchPackets = 4;
    static constexpr double kSourceSwitchSeconds = 0.05;

    struct Config {
        uint32_t mediaClockOffset{0};  // from the SDP a=mediaclk:direct=
        int64_t linkOffsetFrames{384};
        int64_t sourceSwitchFrames{2400};  // kSourceSwitchSeconds at the stream's rate (48 kHz here)
    };

    enum class Verdict { Accepted, Late, Early, Foreign };

    struct Result {
        Verdict verdict{Verdict::Late};
        int64_t position{0};   // local media position of the packet's first frame
        bool reanchored{false};
    };

    /// What made a re-anchor, for diagnostics (#315).
    struct Reanchor {
        // A margin is how far a packet's end landed ahead of the read point
        // when it arrived: at most 0 is late, above two link offsets early.
        // The packet that confirmed the re-anchor, by the mapping before it
        // (outside the window, except on going back to PTP's mapping, where
        // the stream's own anchor may still have held it) and after it
        int64_t margin{0};
        int64_t marginAfter{0};
        int64_t firstMargin{0};   // the run's first packet, by the mapping before
        int runPackets{0};        // packets in the run that confirmed it
        // Local position minus network time: what the stream was placed by
        // before, and after
        int64_t offsetBefore{0};
        int64_t offsetAfter{0};
        bool movedShared{false};  // moved the shared mapping, not only this stream's
        bool ptpFixed{false};     // the shared mapping was PTP's
        bool backToPtp{false};    // went back from the stream's own anchor to PTP's mapping
        int64_t arrival{0};       // local position the confirming packet arrived at
    };

    RtpPlacement(Config config, NetworkTimeMapping& mapping) noexcept;

    /// @param localArrival Local media position at which the packet arrived.
    Result place(uint32_t rtpTimestamp, uint32_t ssrc, uint32_t frames, int64_t localArrival) noexcept;

    /// Start over (receiver restarted or the local timeline changed).
    void reset() noexcept;

    uint64_t lateDrops() const noexcept { return lateDrops_; }
    uint64_t earlyDrops() const noexcept { return earlyDrops_; }
    uint64_t foreignDrops() const noexcept { return foreignDrops_; }
    uint64_t reanchors() const noexcept { return reanchors_; }
    /// The last re-anchor; all zero until reanchors() is above 0.
    const Reanchor& lastReanchor() const noexcept { return lastReanchor_; }

private:
    // Network time for a 32-bit timestamp: the value nearest `reference`.
    static int64_t unwrapNear(uint32_t networkTimestamp, int64_t reference) noexcept;

    // `shared` is the mapping's offset as read for this packet (never kUnset)
    int64_t positionOf(uint32_t networkTimestamp, int64_t localArrival, int64_t shared) const noexcept;
    int64_t marginOf(int64_t position, uint32_t frames, int64_t localArrival) const noexcept;
    bool inWindow(int64_t margin) const noexcept;
    // A run of this many packets and frames is long enough to move the timeline
    bool lastsLongEnough(int packets, int64_t frames) const noexcept;
    // From the stream's own anchor back onto PTP's fixed mapping (offset
    // `shared`), where this packet goes at `onPtp`; records `why`
    Result rejoinPtp(Reanchor why, int64_t shared, int64_t onPtp) noexcept;

    const Config config_;
    NetworkTimeMapping& mapping_;

    bool haveSource_{false};
    uint32_t ssrc_{0};
    // Which mapping this stream is placed by. followsShared_ is the state:
    // true until the stream anchors privately or re-anchors on its own, and
    // again after reset(). privateAdjust_ is added to the shared offset only
    // while followsShared_ is false; it is zero while the stream follows the
    // shared mapping, but a private anchor can also land on zero.
    bool followsShared_{true};
    int64_t privateAdjust_{0};

    int candidateCount_{0};
    uint32_t candidateSsrc_{0};
    uint32_t candidateTimestamp_{0};
    int64_t candidateFirstMargin_{0};
    int64_t candidateFrames_{0};

    // While off PTP's fixed mapping: this stream's packets in a row that fit
    // PTP's window with room to spare
    int ptpRunPackets_{0};
    int64_t ptpRunFrames_{0};
    int64_t ptpRunFirstMargin_{0};  // by the stream's own anchor

    uint64_t lateDrops_{0};
    uint64_t earlyDrops_{0};
    uint64_t foreignDrops_{0};
    uint64_t reanchors_{0};
    Reanchor lastReanchor_{};
};

} // namespace AES67
