/// @file PtpDelayReqTimes.h
/// @brief The send time (t3) of the Delay_Req awaiting its Delay_Resp.

#pragma once

#include <cstdint>
#include <optional>

namespace AES67 {
namespace Ptp {

/// macOS has no transmit timestamps. A Delay_Req sent to the multicast group
/// comes back on our own event socket (IP_MULTICAST_LOOP), and the copy can
/// carry a kernel receive stamp taken while sendto() was still running. That
/// stamp is closer to the wire than a time read before sendto() (#122).
///
/// The stamp is used only when it falls between the times read just before
/// and just after sendto(). The looped copy is made before the packet goes
/// to the driver, so such a stamp is never later than the wire time and the
/// path delay can only get closer to the truth. A stamp taken after sendto()
/// returned may have waited for another thread, so it is not used. Without
/// a usable loopback (hybrid mode sends unicast, which does not loop back)
/// t3 is the time read before sendto(), as before.
///
/// A usable loopback is queued on the event socket before sendto() returns,
/// and the receive loop drains the event socket before the general socket,
/// so it is normally seen before the Delay_Resp. If the Delay_Resp is seen
/// first, it is answered with the time before sendto(), and the loopback
/// that follows finds nothing outstanding. A loopback for any other
/// sequenceId is ignored. Not thread-safe.
class DelayReqTimes {
public:
    /// A Delay_Req went out. Replaces any request still outstanding.
    /// @param beforeNs Host time read just before sendto().
    /// @param afterNs Host time read just after sendto() returned.
    void sent(uint16_t sequenceId, uint64_t beforeNs, uint64_t afterNs) {
        outstanding_ = Outstanding{sequenceId, beforeNs, afterNs > beforeNs ? afterNs : beforeNs, std::nullopt};
    }

    /// Our own Delay_Req came back with a kernel receive stamp.
    /// @return true if the stamp is now t3 of the outstanding request.
    bool onLoopback(uint16_t sequenceId, uint64_t kernelNs) {
        if (!outstanding_ || outstanding_->sequenceId != sequenceId || outstanding_->kernelNs) return false;
        if (kernelNs < outstanding_->beforeNs || kernelNs > outstanding_->afterNs) return false;
        outstanding_->kernelNs = kernelNs;
        return true;
    }

    /// The sequenceId the next Delay_Resp must answer, if a request is outstanding
    std::optional<uint16_t> sequenceId() const {
        return outstanding_ ? std::optional<uint16_t>(outstanding_->sequenceId) : std::nullopt;
    }

    /// t3 of the outstanding request: the kernel stamp if one was taken, else the time before sendto()
    std::optional<uint64_t> t3() const {
        if (!outstanding_) return std::nullopt;
        return outstanding_->kernelNs ? *outstanding_->kernelNs : outstanding_->beforeNs;
    }

    /// Whether t3() comes from the kernel
    bool fromKernel() const { return outstanding_ && outstanding_->kernelNs.has_value(); }

    /// The request was answered, or will not be: later loopbacks and Delay_Resps for it are ignored.
    void clear() { outstanding_.reset(); }

private:
    struct Outstanding {
        uint16_t sequenceId;
        uint64_t beforeNs;
        uint64_t afterNs;
        std::optional<uint64_t> kernelNs;
    };

    std::optional<Outstanding> outstanding_;
};

} // namespace Ptp
} // namespace AES67
