/// @file RtpPlacement.cpp

#include "RtpPlacement.h"
#include <algorithm>
#include <cstdlib>

namespace AES67 {

RtpPlacement::RtpPlacement(Config config, NetworkTimeMapping& mapping) noexcept
    : config_(config)
    , mapping_(mapping)
{
}

void RtpPlacement::reset() noexcept {
    haveSource_ = false;
    ssrc_ = 0;
    privateAdjust_ = 0;
    followsShared_ = true;
    candidateCount_ = 0;
}

int64_t RtpPlacement::unwrapNear(uint32_t networkTimestamp, int64_t reference) noexcept {
    const auto delta = static_cast<int32_t>(networkTimestamp - static_cast<uint32_t>(reference));
    return reference + delta;
}

int64_t RtpPlacement::positionOf(uint32_t networkTimestamp, int64_t localArrival, int64_t shared) const noexcept {
    const int64_t offset = shared + privateAdjust_;
    return unwrapNear(networkTimestamp, localArrival - offset) + offset;
}

int64_t RtpPlacement::marginOf(int64_t position, uint32_t frames, int64_t localArrival) const noexcept {
    // How far the packet's end lands ahead of the read point when it arrives
    return position + frames - (localArrival - config_.linkOffsetFrames);
}

bool RtpPlacement::inWindow(int64_t margin) const noexcept {
    return margin > 0 && margin <= 2 * config_.linkOffsetFrames;
}

RtpPlacement::Result RtpPlacement::place(uint32_t rtpTimestamp, uint32_t ssrc, uint32_t frames,
                                         int64_t localArrival) noexcept {
    const uint32_t networkTimestamp = rtpTimestamp - config_.mediaClockOffset;
    const int64_t arrivalAnchor = localArrival - frames;  // a re-anchored packet ends at its arrival

    // The shared offset is read once and used for the whole packet: the
    // device can forget the mapping at any moment (the local timeline
    // restarted), and arithmetic with kUnset overflows (#103)
    int64_t shared = mapping_.offset();
    if (haveSource_ && shared == NetworkTimeMapping::kUnset) {
        reset();  // forgotten under this stream: start over
    }
    if (!haveSource_) {
        // First packet: anchor the shared mapping if no stream has, then
        // follow it if this stream's timestamps fit, else anchor privately
        haveSource_ = true;
        ssrc_ = ssrc;
        privateAdjust_ = 0;
        followsShared_ = true;
        shared = mapping_.anchorIfUnset(arrivalAnchor - static_cast<int64_t>(networkTimestamp));
        if (shared == NetworkTimeMapping::kUnset) {
            // Forgotten again between the anchor and the read: this packet
            // has no place, and the next one starts over
            reset();
            ++lateDrops_;
            return {Verdict::Late, arrivalAnchor, false};
        }
        int64_t position = positionOf(networkTimestamp, localArrival, shared);
        if (inWindow(marginOf(position, frames, localArrival))) {
            return {Verdict::Accepted, position, false};
        }
        if (!mapping_.fixed()) {
            privateAdjust_ = arrivalAnchor - position;
            followsShared_ = false;
            return {Verdict::Accepted, arrivalAnchor, false};
        }
        // PTP's mapping is right by definition: one packet that does not fit
        // (a straggler stamped before the sender moved onto PTP time) earns
        // no anchor of its own. Only a sustained run does, below.
    }

    int64_t position = positionOf(networkTimestamp, localArrival, shared);
    const int64_t margin = marginOf(position, frames, localArrival);
    if (ssrc == ssrc_ && inWindow(margin)) {
        candidateCount_ = 0;
        return {Verdict::Accepted, position, false};
    }

    // Another source, or a packet the window cannot hold. Count consecutive
    // packets from the same candidate whose timestamps advance plausibly and
    // whose margins agree (a catch-up burst's margins grow by a packet each).
    const auto advance = static_cast<int32_t>(networkTimestamp - candidateTimestamp_);
    const int64_t marginTolerance = config_.linkOffsetFrames / 4;
    const bool continuesCandidate = candidateCount_ > 0 && ssrc == candidateSsrc_ && advance > 0 &&
                                    advance <= 16 * static_cast<int32_t>(frames) &&
                                    std::llabs(margin - candidateFirstMargin_) <= marginTolerance;
    if (continuesCandidate) {
        ++candidateCount_;
        candidateFrames_ += frames;
    } else {
        candidateCount_ = 1;
        candidateFrames_ = frames;
        candidateFirstMargin_ = margin;
    }
    candidateSsrc_ = ssrc;
    candidateTimestamp_ = networkTimestamp;

    const bool confirmed = candidateCount_ >= kSourceSwitchPackets &&
                           candidateFrames_ >= std::max(config_.sourceSwitchFrames, config_.linkOffsetFrames / 2);
    if (!confirmed) {
        if (ssrc != ssrc_) {
            ++foreignDrops_;
            return {Verdict::Foreign, position, false};
        }
        if (margin <= 0) {
            ++lateDrops_;
            return {Verdict::Late, position, false};
        }
        ++earlyDrops_;
        return {Verdict::Early, position, false};
    }

    // Confirmed: follow this source from now on
    const int runPackets = candidateCount_;
    candidateCount_ = 0;
    const bool sameSource = ssrc == ssrc_;
    ssrc_ = ssrc;
    if (inWindow(margin)) {
        // New SSRC on the same timeline (e.g. a PTP-locked sender restarted)
        return {Verdict::Accepted, position, false};
    }

    const int64_t offsetBefore = shared + privateAdjust_;
    const bool ptpFixed = mapping_.fixed();
    const bool moveShared = sameSource && followsShared_ && !ptpFixed;
    // PTP's mapping is right by definition. A stream that left it (a run of
    // packets that came too late, say) goes back to it when a run fits it
    // again. Anchoring that run on its arrival instead would leave the
    // stream off PTP time by the packets' transit time for good (#315)
    const bool offPtp = ptpFixed && !followsShared_;
    const int64_t onPtp = offPtp ? unwrapNear(networkTimestamp, localArrival - shared) + shared : position;
    const bool backToPtp = offPtp && inWindow(marginOf(onPtp, frames, localArrival));
    const int64_t placedAt = backToPtp ? onPtp : arrivalAnchor;
    if (moveShared) {
        // Drift between the local clock and network time: move the shared
        // mapping so every stream on it stays aligned (never PTP's: it is
        // right by definition, and this stream has left PTP time). Only from
        // the offset this packet was placed by: if PTP fixed the mapping or
        // another stream re-anchored it since, theirs stands, and this packet,
        // placed by the old offset, is dropped (#112)
        if (!mapping_.reanchorIf(shared, shared + (arrivalAnchor - position))) {
            if (margin <= 0) {
                ++lateDrops_;
                return {Verdict::Late, position, false};
            }
            ++earlyDrops_;
            return {Verdict::Early, position, false};
        }
    } else if (backToPtp) {
        privateAdjust_ = 0;
        followsShared_ = true;
    } else {
        // This stream's timeline changed on its own (new session offset or an
        // unrelated clock): adjust only this stream
        privateAdjust_ += arrivalAnchor - position;
        followsShared_ = false;
    }
    ++reanchors_;
    lastReanchor_ = Reanchor{margin, candidateFirstMargin_, runPackets, offsetBefore,
                             offsetBefore + (placedAt - position), moveShared, ptpFixed, localArrival};
    return {Verdict::Accepted, placedAt, true};
}

} // namespace AES67
