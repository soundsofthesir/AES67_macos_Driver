/// @file RtpPlacement.cpp

#include "RtpPlacement.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>

namespace AES67 {

RtpPlacement::RtpPlacement(Config config, NetworkTimeMapping& mapping) noexcept
    : config_(config)
    , copyReachFrames_(std::llround(static_cast<double>(config.sourceSwitchFrames) * kCopyReachSeconds /
                                    kSourceSwitchSeconds))
    , mapping_(mapping)
    , recentMargin_(config.linkOffsetFrames)
    , olderMargin_(config.linkOffsetFrames)
{
}

void RtpPlacement::reset() noexcept {
    haveSource_ = false;
    senderRun_ = {};
    rivalCount_ = 0;
    ownAnchor_ = NetworkTimeMapping::kUnset;
    privateAdjust_ = 0;
    followsShared_ = true;
    placedShared_ = NetworkTimeMapping::kUnset;
    pushedFrom_ = NetworkTimeMapping::kUnset;
    restartMargins(config_.linkOffsetFrames);
    candidateCount_ = 0;
    ptpRunPackets_ = 0;
    runsFrom_ = INT64_MIN;
}

void RtpPlacement::resetOntoPtp(int64_t now) noexcept {
    reset();
    runsFrom_ = now;
}

bool RtpPlacement::SenderRun::add(uint32_t networkTimestamp, uint32_t frames) noexcept {
    const auto advance = static_cast<int32_t>(networkTimestamp - timestamp);
    const bool continues = packets > 0 && advance > 0 && advance <= kRunReachPackets * static_cast<int32_t>(frames);
    packets = continues ? packets + 1 : 1;
    timestamp = networkTimestamp;
    return packets >= kSourceSwitchPackets;
}

bool RtpPlacement::isCopy(uint32_t networkTimestamp, uint32_t last, uint32_t frames) const noexcept {
    const auto advance = static_cast<int32_t>(networkTimestamp - last);
    // By time as well: 16 packets of 125 us are only 2 ms (#526)
    const int64_t oldest = std::max(int64_t{kRunReachPackets} * frames, copyReachFrames_);
    return advance <= 0 && advance >= -oldest;
}

bool RtpPlacement::isCopyIn(const SenderRun& run, uint32_t networkTimestamp, uint32_t frames) const noexcept {
    return run.packets > 0 && isCopy(networkTimestamp, run.timestamp, frames);
}

template <typename Run>
Run& RtpPlacement::runFor(uint32_t ssrc, std::array<Run, kSenderRuns>& runs, int& used, uint32_t frames,
                          int64_t localArrival) const noexcept {
    const auto end = runs.begin() + used;
    const auto known = std::find_if(runs.begin(), end, [&](const Run& run) { return run.ssrc == ssrc; });
    if (known != end) {
        return *known;
    }
    auto slot = end;
    if (used < kSenderRuns) {
        ++used;
    } else {
        const auto worth = [&](const Run& run) {
            return isOver(run.heardAt, frames, localArrival) ? int64_t{0} : run.length();
        };
        slot = std::min_element(runs.begin(), end, [&](const Run& a, const Run& b) {
            const int64_t worthA = worth(a);
            const int64_t worthB = worth(b);
            return worthA != worthB ? worthA < worthB : a.heardAt > b.heardAt;
        });
    }
    *slot = Run{};
    slot->ssrc = ssrc;
    return *slot;
}

bool RtpPlacement::isOver(int64_t heardAt, uint32_t frames, int64_t localArrival) const noexcept {
    // Margins may differ by a quarter of a link offset from the first one's, so
    // two packets' by twice that
    return localArrival - heardAt > int64_t{kRunReachPackets} * frames + config_.linkOffsetFrames / 2;
}

bool RtpPlacement::waitsForSender(const CandidateRun& run, uint32_t frames, int64_t localArrival) const noexcept {
    if (run.ssrc == ssrc_) {
        return false;
    }
    const auto end = candidates_.begin() + candidateCount_;
    const auto own = std::find_if(candidates_.begin(), end, [&](const CandidateRun& c) { return c.ssrc == ssrc_; });
    return own != end && !isOver(own->heardAt, frames, localArrival) && 2 * own->length() >= run.length();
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

bool RtpPlacement::isRestart(int64_t step) const noexcept {
    return std::llabs(step) > 2 * config_.linkOffsetFrames;
}

void RtpPlacement::addMargin(int64_t margin, uint32_t frames) noexcept {
    if (recentMarginFrames_ >= config_.sourceSwitchFrames) {
        olderMargin_ = recentMargin_;
        recentMargin_ = margin;
        recentMarginFrames_ = 0;
    }
    recentMargin_ = std::max(recentMargin_, margin);
    recentMarginFrames_ += frames;
}

void RtpPlacement::restartMargins(int64_t margin) noexcept {
    recentMargin_ = margin;
    olderMargin_ = margin;
    recentMarginFrames_ = 0;
}

void RtpPlacement::followSharedMove(uint32_t networkTimestamp, uint32_t ssrc, uint32_t frames, int64_t localArrival,
                                    int64_t shared) noexcept {
    if (placedShared_ != NetworkTimeMapping::kUnset && shared != placedShared_ && !mapping_.fixed()) {
        if (!followsShared_) {
            privateAdjust_ -= shared - placedShared_;
        } else if (ssrc != ssrc_) {
            return;  // only the stream's own packets tell where it belongs
        } else if (!inWindow(marginOf(positionOf(networkTimestamp, localArrival, shared), frames, localArrival))) {
            if (pushedFrom_ == NetworkTimeMapping::kUnset) {
                pushedFrom_ = placedShared_;
            }
            if (isRestart(shared - placedShared_)) {
                privateAdjust_ = pushedFrom_ - shared;
                followsShared_ = false;
                pushedFrom_ = NetworkTimeMapping::kUnset;
            }
        }
    }
    placedShared_ = shared;
}

RtpPlacement::Result RtpPlacement::place(uint32_t rtpTimestamp, uint32_t ssrc, uint32_t frames,
                                         int64_t localArrival) noexcept {
    const uint32_t networkTimestamp = rtpTimestamp - config_.mediaClockOffset;
    const int64_t arrivalAnchor = localArrival - frames;  // a re-anchored packet ends at its arrival

    // The shared offset is read once and used for the whole packet: the
    // device can forget the mapping at any moment (the local timeline
    // restarted), and arithmetic with kUnset overflows (#103)
    int64_t shared = mapping_.offset();
    if (haveSource_ && shared == NetworkTimeMapping::kUnset && ownAnchor_ == NetworkTimeMapping::kUnset) {
        reset();  // forgotten under this stream: start over
    }

    // Whose stream is it? Settled once the sender is confirmed and placed
    tookOver_ = false;
    if (!haveSource_ || !confirmed_) {
        if (!haveSource_ && !confirmed_) {
            ssrc_ = ssrc;  // the first packet heard
        }
        if (ssrc == ssrc_) {
            if (!isCopyIn(senderRun_, networkTimestamp, frames)) {
                confirmed_ = senderRun_.add(networkTimestamp, frames) || confirmed_;
            }
        } else {
            RivalRun& rival = runFor(ssrc, rivals_, rivalCount_, frames, localArrival);
            // A copy doesn't complete the change either: it would anchor the
            // stream as late as it is old (#539)
            const bool copy = isCopyIn(rival.run, networkTimestamp, frames);
            const bool advanced = !copy && rival.run.add(networkTimestamp, frames);
            if (!copy) {
                rival.heardAt = localArrival;
                if (rival.run.packets == 1) {
                    rival.since = localArrival;
                }
            }
            // After a reset the confirmed sender may still be sending: a few
            // packets that arrive before its next one don't replace it (#107).
            // Its next packet ends this, so the run also measures its silence
            const bool replaces = !confirmed_ || localArrival - rival.since >= config_.sourceSwitchFrames;
            if (!advanced || !replaces) {
                ++foreignDrops_;
                return {Verdict::Foreign, arrivalAnchor, false};
            }
            reset();
            ssrc_ = ssrc;
            confirmed_ = true;
            tookOver_ = true;
        }
    }

    if (ownAnchor_ != NetworkTimeMapping::kUnset && ssrc == ssrc_) {
        if (shared == NetworkTimeMapping::kUnset && confirmed_) {
            shared = mapping_.anchorIfUnset(ownAnchor_);
        }
        if (shared != NetworkTimeMapping::kUnset) {
            // Anchored now. If by another stream, elsewhere, this one is
            // placed again, as by a first packet
            haveSource_ = shared == ownAnchor_;
            ownAnchor_ = NetworkTimeMapping::kUnset;
        }
    }
    if (ownAnchor_ != NetworkTimeMapping::kUnset) {
        shared = ownAnchor_;
    }

    if (!haveSource_) {
        // First packet: anchor the shared mapping if no stream has, then
        // follow it if this stream's timestamps fit, else anchor privately
        const int64_t anchor = arrivalAnchor - static_cast<int64_t>(networkTimestamp);
        haveSource_ = true;
        privateAdjust_ = 0;
        followsShared_ = true;
        if (shared == NetworkTimeMapping::kUnset && !confirmed_) {
            // One packet does not anchor what every stream is placed by
            ownAnchor_ = mapping_.suggestAnchor(anchor);
            const int64_t suggested = positionOf(networkTimestamp, localArrival, ownAnchor_);
            if (inWindow(marginOf(suggested, frames, localArrival))) {
                return {Verdict::Accepted, suggested, false};
            }
            ownAnchor_ = anchor;
            return {Verdict::Accepted, arrivalAnchor, false};
        }
        if (shared == NetworkTimeMapping::kUnset) {
            shared = mapping_.anchorIfUnset(anchor);
        }
        if (shared == NetworkTimeMapping::kUnset) {
            // Forgotten again between the anchor and the read: this packet
            // has no place, and the next one starts over
            reset();
            ++lateDrops_;
            return {Verdict::Late, arrivalAnchor, false};
        }
        placedShared_ = shared;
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

    followSharedMove(networkTimestamp, ssrc, frames, localArrival, shared);
    int64_t position = positionOf(networkTimestamp, localArrival, shared);
    const int64_t margin = marginOf(position, frames, localArrival);
    const int64_t marginTolerance = config_.linkOffsetFrames / 4;
    // What a re-anchor on this packet would record, but for the offsets after
    const auto reanchorOf = [&](int64_t firstMargin, int runPackets, int64_t marginAfter) {
        Reanchor why;
        why.margin = margin;
        why.marginAfter = marginAfter;
        why.firstMargin = firstMargin;
        why.runPackets = runPackets;
        why.offsetBefore = shared + privateAdjust_;
        why.arrival = localArrival;
        return why;
    };

    // PTP's mapping is right by definition. A stream that left it goes back
    // after a run of its packets, as long as any run must be, all land inside
    // PTP's window with a quarter of a link offset to spare at both ends,
    // whether or not its own anchor still holds them: if it does, they fit
    // both, and nothing else would bring it back. The spare keeps a stream
    // near an edge of the window from going back and forth (#315)
    const bool offPtp = !followsShared_ && mapping_.fixed();
    const int64_t onPtp = offPtp ? unwrapNear(networkTimestamp, localArrival - shared) + shared : position;
    const int64_t ptpMargin = marginOf(onPtp, frames, localArrival);
    const bool fitsPtp = offPtp && ptpMargin > marginTolerance &&
                         ptpMargin <= 2 * config_.linkOffsetFrames - marginTolerance;
    // A copy is no news of the sender: it neither adds to the run nor ends it,
    // though an old one is too late for PTP's window (#507)
    if (ssrc == ssrc_ && !(ptpRunPackets_ > 0 && isCopy(networkTimestamp, ptpRunTimestamp_, frames))) {
        if (!fitsPtp) {
            ptpRunPackets_ = 0;
        } else {
            if (ptpRunPackets_ == 0) {
                ptpRunFrames_ = 0;
                ptpRunFirstTimestamp_ = networkTimestamp;
                ptpRunFirstMargin_ = margin;
            }
            ++ptpRunPackets_;
            ptpRunFrames_ += frames;
            ptpRunTimestamp_ = networkTimestamp;
            // A burst sent all at once can't cover the time: its timestamps
            // would soon leave PTP's window (#455)
            if (lastsLongEnough(ptpRunPackets_, ptpRunFrames_,
                                coveredFrames(ptpRunFirstTimestamp_, networkTimestamp, frames))) {
                candidateCount_ = 0;
                return rejoinPtp(reanchorOf(ptpRunFirstMargin_, ptpRunPackets_, ptpMargin), shared, onPtp);
            }
        }
    }

    if (ssrc == ssrc_ && inWindow(margin)) {
        candidateCount_ = 0;
        pushedFrom_ = NetworkTimeMapping::kUnset;
        addMargin(margin, frames);
        return {Verdict::Accepted, position, false};
    }

    // Drops the packet, and leaves the timeline as it is
    const auto drop = [&]() -> Result {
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
    };
    if (localArrival < runsFrom_) {
        return drop();
    }

    // Another source, or a packet the window cannot hold. Count consecutive
    // packets from the same candidate whose timestamps advance plausibly and
    // whose margins agree (a catch-up burst's margins grow by a packet each).
    // A copy of one of them is dropped and leaves the run as it is (#507), and
    // so do other candidates' packets (#552).
    CandidateRun& run = runFor(ssrc, candidates_, candidateCount_, frames, localArrival);
    const bool copy = run.packets > 0 && isCopy(networkTimestamp, run.timestamp, frames);
    const auto advance = static_cast<int32_t>(networkTimestamp - run.timestamp);
    const bool continuesRun = run.packets > 0 && advance > 0 &&
                              advance <= kRunReachPackets * static_cast<int32_t>(frames) &&
                              std::llabs(margin - run.firstMargin) <= marginTolerance;
    if (continuesRun) {
        ++run.packets;
        run.received += frames;
    } else if (!copy) {
        run.packets = 1;
        run.received = frames;
        run.firstMargin = margin;
        run.firstTimestamp = networkTimestamp;
    }
    if (!copy) {
        run.timestamp = networkTimestamp;
        run.heardAt = localArrival;
        // The time the run's timestamps cover. A normal sender's advance by a
        // packet each, so this is the sum of its frames and costs it no time.
        // In a burst sent all at once they can hardly advance, or its margins
        // would not agree (#429)
        run.covered = coveredFrames(run.firstTimestamp, networkTimestamp, frames);
    }

    if (copy || !lastsLongEnough(run.packets, run.received, run.covered) ||
        waitsForSender(run, frames, localArrival)) {
        return drop();
    }

    // Confirmed: follow this source from now on
    const int runPackets = run.packets;
    candidateCount_ = 0;
    const bool sameSource = ssrc == ssrc_;
    if (!sameSource) {
        ptpRunPackets_ = 0;  // that run was the old source's
    }
    ssrc_ = ssrc;
    placedShared_ = shared;
    const int64_t pushedFrom = pushedFrom_;
    pushedFrom_ = NetworkTimeMapping::kUnset;
    if (inWindow(margin)) {
        // New SSRC on the same timeline (e.g. a PTP-locked sender restarted)
        restartMargins(margin);
        return {Verdict::Accepted, position, false};
    }

    Reanchor why = reanchorOf(run.firstMargin, runPackets, marginOf(arrivalAnchor, frames, localArrival));
    why.ptpFixed = mapping_.fixed();
    // Pushed out by another stream's move, it must not move the mapping back:
    // that would push the other one out in turn, and so on without end
    why.movedShared = sameSource && followsShared_ && !why.ptpFixed && pushedFrom == NetworkTimeMapping::kUnset;
    int64_t placedAt = arrivalAnchor;
    if (why.movedShared) {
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
        placedShared_ = shared + (arrivalAnchor - position);
    } else {
        // Where the packet goes by another shared offset, if it can be played
        // there with `spare` frames left at both ends of the window
        const auto fitsAt = [&](int64_t offset, int64_t spare) {
            const int64_t at = unwrapNear(networkTimestamp, localArrival - offset) + offset;
            const int64_t marginAt = marginOf(at, frames, localArrival);
            return marginAt > spare && marginAt <= 2 * config_.linkOffsetFrames - spare ? std::optional<int64_t>(at)
                                                                                        : std::nullopt;
        };
        // Drift moves the margins bit by bit, and a jump of the timestamps at once
        const bool jumped = std::llabs(run.firstMargin - std::max(recentMargin_, olderMargin_)) >
                            config_.linkOffsetFrames / 2;
        std::optional<int64_t> onShared;
        std::optional<int64_t> asBefore;
        if (!why.ptpFixed && !followsShared_ && jumped) {
            // As with a first packet: another stream of its sender may have
            // moved the shared mapping there
            onShared = fitsAt(shared, 0);
        } else if (!why.ptpFixed && pushedFrom != NetworkTimeMapping::kUnset) {
            // Its sender changed nothing: back where it was. Streams that were
            // pushed out together stay aligned. Not if it was near an edge of the
            // window there: jitter would go on taking packets outside
            asBefore = fitsAt(pushedFrom, marginTolerance);
        }
        followsShared_ = onShared.has_value();
        if (onShared) {
            placedAt = *onShared;
            privateAdjust_ = 0;
        } else if (asBefore) {
            placedAt = *asBefore;
            privateAdjust_ = pushedFrom - shared;
        } else {
            // This stream's timeline changed on its own (new session offset or
            // an unrelated clock): adjust only this stream
            privateAdjust_ += arrivalAnchor - position;
        }
    }
    ++reanchors_;
    why.marginAfter = marginOf(placedAt, frames, localArrival);
    why.offsetAfter = placedShared_ + privateAdjust_;
    restartMargins(why.marginAfter);
    lastReanchor_ = why;
    return {Verdict::Accepted, placedAt, true};
}

int64_t RtpPlacement::coveredFrames(uint32_t firstTimestamp, uint32_t timestamp, uint32_t frames) noexcept {
    // Signed, as a packet out of order can be from before the first
    return static_cast<int64_t>(static_cast<int32_t>(timestamp - firstTimestamp)) + frames;
}

bool RtpPlacement::lastsLongEnough(int packets, int64_t received, int64_t covered) const noexcept {
    return packets >= kSourceSwitchPackets &&
           std::min(received, covered) >= std::max(config_.sourceSwitchFrames, config_.linkOffsetFrames / 2);
}

RtpPlacement::Result RtpPlacement::rejoinPtp(Reanchor why, int64_t shared, int64_t onPtp) noexcept {
    why.offsetAfter = shared;
    why.ptpFixed = true;
    why.backToPtp = true;
    privateAdjust_ = 0;
    followsShared_ = true;
    ptpRunPackets_ = 0;
    ++reanchors_;
    lastReanchor_ = why;
    return {Verdict::Accepted, onPtp, true};
}

} // namespace AES67
