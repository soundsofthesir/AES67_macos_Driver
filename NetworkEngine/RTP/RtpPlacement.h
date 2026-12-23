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
#include <algorithm>
#include <array>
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
/// offset of each other. Its timestamps must advance by that much too: with
/// margins that agree, the packets then also took about that long to arrive,
/// so a burst sent all at once is no run, however many packets it has (#429).
/// A packet that arrives again, up to kRunReachPackets or kCopyReachSeconds
/// later, whichever is longer, neither adds to a run nor breaks it (#507, #526).
/// A sender that jumps back by no more than that looks the same until it passes
/// where it was, and is followed after that.
/// A timeline change persists while a stall does not:
/// a stalled sender's late packets can keep pace for a few packets before
/// its catch-up burst (whose margins then grow by a packet each), so a
/// transient stall drops its late packets but never moves the timeline.
///
/// The first packet's sender is only a guess: anyone can send to the group.
/// Its packets play at once, but it moves nothing other streams use until
/// kSourceSwitchPackets of its packets have advanced plausibly. Until then
/// another sender that manages that first takes its place, so a stray packet
/// costs the real sender a few packets, not the anchor. A confirmed sender
/// stays the stream's sender across reset(): another one takes over then only
/// if nothing comes from it for Config::sourceSwitchFrames (#107).
///
/// Anyone's packets can come between those of a new sender, so each sender has
/// a run of its own, up to kSenderRuns of them (#552). When all are taken, see
/// runFor(). The first sender whose run is long enough is followed, and all
/// runs end: of senders that send equally often one wins, and its packets then
/// keep ending the others' runs. The stream's own sender goes first if it is
/// sending again outside the window, see waitsForSender().
///
/// Under PTP's fixed mapping such an anchor is the stream's own. The stream
/// goes back to PTP's mapping after a run of its packets, as long as any run
/// must be, all land inside PTP's window with a quarter of a link offset to
/// spare at both ends, whether or not its own anchor still holds them. The
/// spare keeps a stream whose packets come near an edge of the window from
/// going back and forth (#315).
///
/// Without PTP, one stream placed again moves the shared mapping under all
/// others (#543). A stream with its own anchor corrects it by the move and
/// stays where it is. A stream that follows the mapping goes along with a move
/// of up to two link offsets, as drift makes. If that puts it outside its window
/// for as long as any run must last, it goes back to its place with an anchor of
/// its own: moving the mapping back would push the other stream out in turn,
/// without end. A larger move is another stream's restart: this one goes along
/// if its next packet fits there, and else keeps its place with an anchor of its
/// own at once. See isRestart().
class RtpPlacement {
public:
    static constexpr int kSourceSwitchPackets = 4;
    static constexpr double kSourceSwitchSeconds = 0.05;
    // How far a packet's timestamp can be from the last one of a run, in packets
    static constexpr int32_t kRunReachPackets = 16;
    // How old a copy of a run's packet can be, if that is more than kRunReachPackets
    static constexpr double kCopyReachSeconds = 0.016;
    // Senders whose runs are kept side by side
    static constexpr int kSenderRuns = 4;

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

    /// Forget where the stream was placed (the local timeline changed, or PTP
    /// fixed the mapping). A confirmed sender is kept.
    void reset() noexcept;

    /// PTP set the mapping: reset(), and packets that arrived before `now` (a
    /// local position) can't start or join a run that moves the timeline. They
    /// waited in the socket while the receive thread was held up, and their
    /// sender may have stamped them before it moved onto PTP time too. They say
    /// nothing of where its packets belong now (#315).
    void resetOntoPtp(int64_t now) noexcept;

    /// The last packet placed took the stream over from a sender that was
    /// never confirmed, so margins may have jumped.
    bool tookOver() const noexcept { return tookOver_; }

    /// `ssrc` is not the stream's confirmed sender.
    bool isForeign(uint32_t ssrc) const noexcept { return confirmed_ && ssrc != ssrc_; }

    /// The stream has its own anchor: moves of an arrival anchor that streams
    /// share don't move it, and so leave its margins as they were.
    bool hasOwnAnchor() const noexcept { return !followsShared_; }

    uint64_t lateDrops() const noexcept { return lateDrops_; }
    uint64_t earlyDrops() const noexcept { return earlyDrops_; }
    uint64_t foreignDrops() const noexcept { return foreignDrops_; }
    uint64_t reanchors() const noexcept { return reanchors_; }
    /// The last re-anchor; all zero until reanchors() is above 0.
    const Reanchor& lastReanchor() const noexcept { return lastReanchor_; }

private:
    // Packets from one sender whose timestamps advance plausibly. Copies and
    // packets a little out of order (isCopyIn()) are not added: they neither
    // lengthen the run nor break it.
    struct SenderRun {
        int packets{0};
        uint32_t timestamp{0};

        /// @return The run is long enough to confirm the sender.
        bool add(uint32_t networkTimestamp, uint32_t frames) noexcept;
    };

    // The run of a sender that may take over while ssrc_ is unconfirmed or not placed
    struct RivalRun {
        uint32_t ssrc{0};
        SenderRun run;
        int64_t since{0};    // local position its first packet arrived at
        int64_t heardAt{0};  // and its last one

        int64_t length() const noexcept { return run.packets; }
    };

    // The run of a sender whose packets the window can't hold, or that isn't ssrc_
    struct CandidateRun {
        uint32_t ssrc{0};
        int packets{0};
        uint32_t timestamp{0};
        uint32_t firstTimestamp{0};
        int64_t firstMargin{0};
        int64_t received{0};  // frames in its packets
        int64_t covered{0};   // frames its timestamps cover
        int64_t heardAt{0};   // local position its last packet arrived at

        int64_t length() const noexcept { return std::min(received, covered); }
    };

    // The run of `ssrc` among the first `used` of `runs`, or a new empty one.
    // If all are taken, it replaces one that is over, or else the shortest. Of
    // equally short ones it replaces the one heard last: more equal senders
    // than there are runs would otherwise replace each other's forever
    template <typename Run>
    Run& runFor(uint32_t ssrc, std::array<Run, kSenderRuns>& runs, int& used, uint32_t frames,
                int64_t localArrival) const noexcept;
    // Nothing came for so long that the next packet can't continue a candidate's
    // run: its timestamp would be out of reach, or its margin would not agree.
    // A rival's run has no margins and could go on, but gives up its place too
    bool isOver(int64_t heardAt, uint32_t frames, int64_t localArrival) const noexcept;
    // `run`, of another sender, is long enough, but ssrc_ has a run at least
    // half as long that may still complete. A shorter one doesn't count: a few
    // late packets must not hold the stream
    bool waitsForSender(const CandidateRun& run, uint32_t frames, int64_t localArrival) const noexcept;

    // The packet is the last one of a run again, or one from a little before it
    bool isCopy(uint32_t networkTimestamp, uint32_t last, uint32_t frames) const noexcept;
    bool isCopyIn(const SenderRun& run, uint32_t networkTimestamp, uint32_t frames) const noexcept;

    // Network time for a 32-bit timestamp: the value nearest `reference`.
    static int64_t unwrapNear(uint32_t networkTimestamp, int64_t reference) noexcept;

    // `shared` is the mapping's offset as read for this packet (never kUnset)
    int64_t positionOf(uint32_t networkTimestamp, int64_t localArrival, int64_t shared) const noexcept;
    int64_t marginOf(int64_t position, uint32_t frames, int64_t localArrival) const noexcept;
    bool inWindow(int64_t margin) const noexcept;
    // A step of the timeline too large to be drift. Drift is noticed as soon as
    // it takes the packets out of the window, and a re-anchor puts them a link
    // offset inside. The run that confirms it lets margins differ by a quarter
    // of a link offset twice (of its first packet from the edge, and of its
    // last from the first), so drift makes steps of 1 to 1.5 link offsets, at
    // any rate and latency. The limit is the window's width: beyond it no
    // packet fits both before and after, so one packet tells which it is on
    bool isRestart(int64_t step) const noexcept;
    // A packet of the stream landed inside the window
    void addMargin(int64_t margin, uint32_t frames) noexcept;
    // The stream was placed anew: margins from before don't count
    void restartMargins(int64_t margin) noexcept;
    // `shared` differs from the offset the stream was placed by: go along, or
    // keep the stream where it is. `ssrc` and the rest are the packet's
    void followSharedMove(uint32_t networkTimestamp, uint32_t ssrc, uint32_t frames, int64_t localArrival,
                          int64_t shared) noexcept;
    // Frames from the start of a run's first packet to the end of this one, by
    // their timestamps. Below zero if this one is from well before the first
    static int64_t coveredFrames(uint32_t firstTimestamp, uint32_t timestamp, uint32_t frames) noexcept;
    // A run is long enough to move the timeline: enough packets, and both the
    // frames received and the frames its timestamps cover last long enough
    bool lastsLongEnough(int packets, int64_t received, int64_t covered) const noexcept;
    // From the stream's own anchor back onto PTP's fixed mapping (offset
    // `shared`), where this packet goes at `onPtp`; records `why`
    Result rejoinPtp(Reanchor why, int64_t shared, int64_t onPtp) noexcept;

    const Config config_;
    const int64_t copyReachFrames_;  // kCopyReachSeconds at the stream's rate
    NetworkTimeMapping& mapping_;

    bool haveSource_{false};  // the stream is placed, by the packets of ssrc_
    uint32_t ssrc_{0};
    bool confirmed_{false};   // ssrc_ is the stream's sender, not just the first heard
    SenderRun senderRun_;     // of ssrc_, until it is confirmed
    std::array<RivalRun, kSenderRuns> rivals_{};
    int rivalCount_{0};       // rivals_ in use
    bool tookOver_{false};
    // The anchor an unconfirmed stream is placed by while the shared mapping
    // has none. It becomes the shared one once the sender is confirmed.
    int64_t ownAnchor_{NetworkTimeMapping::kUnset};
    // Which mapping this stream is placed by. followsShared_ is the state:
    // true until the stream anchors privately or re-anchors on its own, and
    // again after reset(). privateAdjust_ is added to the shared offset only
    // while followsShared_ is false; it is zero while the stream follows the
    // shared mapping, but a private anchor can also land on zero.
    bool followsShared_{true};
    int64_t privateAdjust_{0};
    // The shared offset the stream was last placed by. privateAdjust_ is
    // relative to it.
    int64_t placedShared_{NetworkTimeMapping::kUnset};
    // The shared offset the stream was on before another stream's move put it
    // outside its window. kUnset again once a packet lands inside.
    int64_t pushedFrom_{NetworkTimeMapping::kUnset};
    // The largest margin of the last packets of ssrc_ inside the window, in two
    // halves of 50 ms of audio each. The largest, as a packet can be late but
    // not early: one that is late is then not taken for a jump. A first packet
    // anchored to its arrival has a margin of one link offset.
    int64_t recentMargin_;
    int64_t olderMargin_;
    int64_t recentMarginFrames_{0};

    // No run counts packets that arrived before this local position
    int64_t runsFrom_{INT64_MIN};
    int candidateCount_{0};
    std::array<CandidateRun, kSenderRuns> candidates_{};  // the first candidateCount_ are in use

    // While off PTP's fixed mapping: this stream's packets in a row that fit
    // PTP's window with room to spare
    int ptpRunPackets_{0};
    int64_t ptpRunFrames_{0};
    uint32_t ptpRunFirstTimestamp_{0};
    uint32_t ptpRunTimestamp_{0};   // of its last packet
    int64_t ptpRunFirstMargin_{0};  // by the stream's own anchor

    uint64_t lateDrops_{0};
    uint64_t earlyDrops_{0};
    uint64_t foreignDrops_{0};
    uint64_t reanchors_{0};
    Reanchor lastReanchor_{};
};

} // namespace AES67
