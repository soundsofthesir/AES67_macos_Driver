/// @file TxTimeline.h
/// @brief A transmitter's RTP timeline: the media position of its next packet
/// and the RTP timestamp that position gets.

#pragma once

#include <cstdint>
#include <optional>

namespace AES67 {

/// Where a transmitter's next packet is on the media clock, and how media
/// positions map to RTP timestamps. The transmitter keeps one for its whole
/// life, so the timeline carries on when its thread is stopped and started
/// again (an interface change, a new channel mapping): a packet sent after
/// the restart is stamped as far on from the last one as the media clock
/// moved, and the outage stays in the RTP timeline (#146).
///
/// Only the transmit thread uses it while it runs; stop() joins the thread
/// before the next start() begins another.
class TxTimeline {
public:
    TxTimeline(int64_t framesPerPacket, uint32_t mediaClockOffset, int64_t maxLatePackets) noexcept
        : frames_(framesPerPacket), mediaClockOffset_(mediaClockOffset), maxLatePackets_(maxLatePackets) {}

    struct Followed {
        bool timelineRestart{false};   // moved onto a new clock generation from an earlier one
        uint64_t packetsPassedOver{0}; // whole packets the move to a new generation passed over
    };

    /// The transmit thread has started: the next follow() resumes from
    /// where the last thread left off.
    void threadStarted() noexcept { resuming_ = true; }

    /// Puts the next packet on the clock's current timeline. Call with each
    /// valid clock snapshot before position() or timestampFor().
    /// @param generation the clock's generation
    /// @param nowHost host time now
    /// @param nowSample the clock's media position at `nowHost`
    /// @param samplesPerTick the clock's rate, samples per host tick
    /// @param nextTimestamp the timestamp after the last packet sent
    /// @param ptpOffsetFor PTP's offset for a generation, while PTP has the clock
    template <typename PtpOffsetFor>
    Followed follow(uint32_t generation, uint64_t nowHost, int64_t nowSample, double samplesPerTick,
                    uint32_t nextTimestamp, PtpOffsetFor&& ptpOffsetFor) {
        (void)nowHost;
        (void)samplesPerTick;
        Followed result;
        if (have_ && generation == generation_) {
            if (resuming_) {
                // Same timeline as before the stop: carry on along the same
                // RTP line and packet grid, from the packet now in progress.
                // The packets the outage covered were never sent, so their
                // timestamps pass by with them
                const int64_t behind = floorDiv(nowSample - position_, frames_);
                if (behind > 0) position_ += behind * frames_;
                resuming_ = false;
            }
            return result;
        }
        resuming_ = false;

        // Start at the packet now in progress; keep the RTP timeline
        // continuous across the media clock's restarts
        position_ = floorDiv(nowSample, frames_) * frames_;
        if (const std::optional<int64_t> ptp = have_ ? ptpOffsetFor(generation) : std::nullopt) {
            // Still on PTP time (the device carried PTP's offset over):
            // carry on from the packet that was next, so the timestamps do
            // not step (#103). The new timeline's grid is out of phase with
            // the old one, so that packet starts up to a packet either side
            // of `position_`. A thread that noticed the restart late is
            // further past it: the packet is sent late, as it would have
            // been without the restart. Further off than a late thread
            // explains, only the packet grid is kept where it was in network
            // time, and the transmitter's late check skips
            const auto ahead = static_cast<int32_t>(static_cast<uint32_t>(position_ - *ptp) + mediaClockOffset_ -
                                                    nextTimestamp);
            const bool nextPacketIsNear = ahead > -frames_ && ahead <= (maxLatePackets_ + 1) * frames_;
            position_ -= nextPacketIsNear ? ahead : ahead - floorDiv(ahead, frames_) * frames_;
            if (!nextPacketIsNear && ahead > 0) {
                // Whole packets passed over: skipped, like any other the thread was too late for
                result.packetsPassedOver = static_cast<uint64_t>(floorDiv(ahead, frames_));
            }
        }
        rtpOffset_ = nextTimestamp - static_cast<uint32_t>(position_);
        result.timelineRestart = have_;
        generation_ = generation;
        have_ = true;
        return result;
    }

    /// Media position of the next packet's first frame.
    int64_t position() const noexcept { return position_; }

    /// Moves on by whole packets (sent, or skipped as too late).
    void advance(int64_t packets) noexcept { position_ += packets * frames_; }

    /// The next packet's RTP timestamp. With PTP: PTP time plus the SDP's
    /// mediaclk offset. Without: carry on along the line the last PTP packet
    /// was on, so leaving PTP does not jump. The line, not the last
    /// timestamp: packets skipped just before PTP let go must still move the
    /// timestamps.
    uint32_t timestampFor(std::optional<int64_t> ptpOffset) noexcept {
        if (ptpOffset) rtpOffset_ = mediaClockOffset_ - static_cast<uint32_t>(*ptpOffset);
        return static_cast<uint32_t>(position_) + rtpOffset_;
    }

    static int64_t floorDiv(int64_t value, int64_t divisor) noexcept {
        const int64_t quotient = value / divisor;
        return (value % divisor != 0 && (value < 0) != (divisor < 0)) ? quotient - 1 : quotient;
    }

private:
    const int64_t frames_;
    const uint32_t mediaClockOffset_;
    const int64_t maxLatePackets_;

    bool have_{false};         // a packet position has been chosen on some timeline
    bool resuming_{false};     // the thread started again and has not followed the clock yet
    uint32_t generation_{0};   // the clock generation position_ is on
    int64_t position_{0};      // media position of the next packet's first frame
    uint32_t rtpOffset_{0};    // RTP timestamp = position + rtpOffset (mod 2^32); with PTP, the PTP line
};

} // namespace AES67
