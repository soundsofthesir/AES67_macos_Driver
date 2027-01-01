/// @file PtpServo.cpp

#include "PtpServo.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <utility>

namespace AES67 {
namespace Ptp {

namespace {

double nanosBetween(uint64_t later, uint64_t earlier) {
    return static_cast<double>(static_cast<int64_t>(later - earlier));
}

// Sync intervals we time out by: 1/128 s to 16 s
constexpr int8_t kMinLogSyncInterval = -7;
constexpr int8_t kMaxLogSyncInterval = 4;
constexpr int8_t kUnspecifiedLogInterval = 0x7F;

double medianOf(const std::deque<double>& values) {
    std::vector<double> sorted(values.begin(), values.end());
    std::sort(sorted.begin(), sorted.end());
    const size_t mid = sorted.size() / 2;
    return sorted.size() % 2 ? sorted[mid] : 0.5 * (sorted[mid - 1] + sorted[mid]);
}

// A line is trusted (trustedLine) from this fraction of a full window on
constexpr double kTrustedSpanFraction = 0.5;
// From this fraction of it on, the window counts as full (releaseSlope)
constexpr double kFullWindowFraction = 0.9;
// The earlier pieces of a fall raise a Delay_Req by at most this much more. The
// slopes of the lines differ too, and the older it is, the more that adds
constexpr double kEarlierPiecesNs = 125000.0;

// A gap (trackGap): longer than this many Sync intervals, and than this
// fraction of the window
constexpr double kGapIntervals = 3.0;
constexpr double kGapWindowFraction = 1.0 / 16.0;
// After a gap, Syncs are kept for at most this many windows
constexpr uint64_t kGapMaxWindows = 2;

// The most Syncs looked at for a small step down: a flood of them does not
// grow the list
constexpr size_t kMaxSmallDownSyncs = 512;

} // namespace

uint64_t Servo::Estimate::masterAt(uint64_t hostNs) const {
    const double elapsed = nanosBetween(hostNs, hostAnchorNs);
    return masterAnchorNs + static_cast<uint64_t>(std::llround(rate * elapsed));
}

Servo::Servo(Config config) : config_(config) {
    // delays_ holds at most delaySamples, so updatePathDelay never grows this
    twiceDelays_.reserve(config_.delaySamples + 1);
}

void Servo::startTimeline() {
    samples_.clear();
    delays_.clear();
    predictionErrors_.clear();
    estimates_.clear();
    lockedOnce_ = false;
    recent_.clear();
    downStep_.reset();
    upStep_.reset();
    upWithDelays_.reset();
    smallDown_.reset();
    lastTrusted_.reset();
    loneAbove_.clear();
    heldSlope_.reset();
    keptRate_.reset();
    fallingFrom_.reset();
    congestionRecoveryCooldown_ = 0;
    rejected_.clear();
    stepCandidates_.clear();
    heldSpike_.reset();
    burstStart_.reset();
    gap_.reset();
    haveLine_ = false;
    slope_ = 1.0;
    intercept_ = 0.0;
    pathDelayNs_ = 0.0;
    pathDelayFloorNs_.reset();
    lonePullNs_ = 0.0;
    delayRemeasuredHigher_ = false;
    unqueued_.reset();
    searchedNs_.reset();
    transitionTo(State::Acquiring);
}

void Servo::reset() {
    startTimeline();
    syncIntervalNs_.reset();  // a different master may send at another rate
    ++generation_;
}

void Servo::setSyncInterval(int8_t logInterval) {
    if (logInterval == kUnspecifiedLogInterval) return;
    syncIntervalNs_ = std::ldexp(1e9, std::clamp(logInterval, kMinLogSyncInterval, kMaxLogSyncInterval));
}

std::optional<double> Servo::lockedLineError(uint64_t hostReceiveNs, uint64_t masterSendNs, double correctionNs) const {
    if (!haveLine_ || !lockedOnce_ || state_ == State::Acquiring) return std::nullopt;
    const uint64_t master = masterSendNs + static_cast<uint64_t>(std::llround(correctionNs));
    return nanosBetween(master, p0_) - envelopeOffsetAt(hostReceiveNs);
}

std::optional<double> Servo::lockedLineDelayResidual(uint64_t hostSendNs, uint64_t masterReceiveNs,
                                                     double correctionNs) const {
    if (!haveLine_ || !lockedOnce_ || state_ == State::Acquiring) return std::nullopt;
    const uint64_t master = masterReceiveNs - static_cast<uint64_t>(std::llround(correctionNs));
    return nanosBetween(master, p0_) - envelopeOffsetAt(hostSendNs);
}

void Servo::changePath(double pathDelayNs) {
    delays_.clear();
    lonePullNs_ = 0.0;
    delayRemeasuredHigher_ = false;
    pathDelayNs_ = pathDelayNs;
    pathDelayFloorNs_ = pathDelayNs;
    // The line and its Syncs are kept, so which of them are left out of the
    // hull (#337) is kept too: they were judged against this line, which
    // the path does not change. So are the rate held since a small step up
    // (heldSlope_) or after a gap (keptRate_), which is the master's, the last
    // trusted line, and the count of lone Syncs above the line (loneAbove_),
    // which tells how often timestamps come early
    // Step detection compared Syncs and Delay_Reqs of the old path
    recent_.clear();
    downStep_.reset();
    upStep_.reset();
    upWithDelays_.reset();
    smallDown_.reset();
    stepCandidates_.clear();
    heldSpike_.reset();
    gap_.reset();
    congestionRecoveryCooldown_ = 0;
}

void Servo::restart() {
    // A path delay measured on a locked line, or itself kept from one
    const std::optional<double> kept = lockedOnce_ && pathDelayNs_ > 0.0 ? std::optional<double>(pathDelayNs_)
                                                                          : pathDelayFloorNs_;
    reset();
    pathDelayFloorNs_ = kept;
    if (kept) pathDelayNs_ = *kept;
}

bool Servo::transitionTo(State next) {
    // Only a locked line is held over: an unlocked one was never checked
    if (next == State::Holdover && state_ != State::Locked) return false;
    state_ = next;
    if (next == State::Locked && !lockedOnce_) markOnTheLockedLine();
    if (next == State::Locked) lockedOnce_ = true;
    return true;
}

void Servo::holdover(uint64_t hostNowNs) {
    if (transitionTo(State::Holdover)) holdoverSinceNs_ = hostNowNs;
}

void Servo::tick(uint64_t hostNowNs) {
    if (state_ == State::Locked && samples_.size() >= 2) {
        // The interval the master says it sends at, or the gaps its Syncs
        // really come at if those are longer (the median, so one gap does not
        // count): a master that understates its interval would otherwise drop
        // to holdover between Syncs. The window's average is only for Syncs
        // that carry no interval: a gap in the window inflates it, and a
        // master that goes silent after one is noticed late
        // Repeats are left out of both: microseconds apart, they would make
        // the interval too short (#358)
        const double intervalNs = syncIntervalNs_ ? std::max(*syncIntervalNs_, recentSyncGapNs(false))
                                                  : averageSyncGapNs();
        const double timeoutNs = std::max(static_cast<double>(config_.syncReceiptTimeout) * intervalNs,
                                          config_.minSyncReceiptTimeoutSeconds * 1e9);
        if (nanosBetween(hostNowNs, lastSyncNs_) > timeoutNs) {
            holdover(hostNowNs);
        }
    }
    if (state_ == State::Holdover && nanosBetween(hostNowNs, holdoverSinceNs_) > config_.holdoverLimitSeconds * 1e9) {
        restart();
    }
}

double Servo::envelopeOffsetAt(uint64_t hostNs) const {
    return intercept_ + slope_ * nanosBetween(hostNs, h0_);
}

void Servo::onSync(uint64_t hostReceiveNs, uint64_t masterSendNs, double correctionNs) {
    const Sample sample{hostReceiveNs, masterSendNs + static_cast<uint64_t>(std::llround(correctionNs)), false};
    lastSyncNs_ = hostReceiveNs;
    const bool repeated = receivedStart_ && repeats(sample, *receivedStart_);
    if (!repeated) receivedStart_ = sample;

    if (haveLine_) {
        // How far this Sync is from where the line says it should be: zero
        // for an unqueued packet, negative by its queueing otherwise
        const double error = nanosBetween(sample.master, p0_) - envelopeOffsetAt(sample.host);
        recent_.push_back(RecentSync{sample, error, LineSnapshot{h0_, p0_, slope_, intercept_}});
        if (recent_.size() > std::max(config_.stepBiasSamples, config_.downStepSamples + 1)) recent_.pop_front();
        trackDownStep();
        // Repeats say nothing new about a small step, and would fill the lists (#469)
        if (!repeated) {
            trackUpStep(sample, error);
            trackUpStepWithDelays(sample, error);
            trackSmallDownStep(sample, error);
        }
        const bool downStepConfirmed = downStepEvidence();
        // A receive-queue episode can leave the line resting on queued Syncs.
        // Once the queue drains, clean Syncs land above that line: let enough
        // of them land on it before reading one above it as a step up
        const bool isCongested = congested();
        if (isCongested && !downStepConfirmed) {
            congestionRecoveryCooldown_ = config_.stepBiasSamples;
        } else if (recoveringFromCongestion()) {
            if (error <= config_.positiveStepThresholdNs) --congestionRecoveryCooldown_;
            else congestionRecoveryCooldown_ = config_.stepBiasSamples;
        }
        // Queueing never makes a Sync early, so one well above the line is a
        // step candidate on its own. Queueing does make Syncs late, by any
        // amount, so a Sync below the line is a candidate only once a
        // Delay_Req confirms the master's time moved down. Both need a
        // settled line: a young one is too rough to tell a step from its
        // own slope
        const bool stepUp = error > config_.positiveStepThresholdNs && !isCongested && !recoveringFromCongestion();
        const bool stepDown = error < -config_.downStepThresholdNs && downStepConfirmed;
        // Far off the line. Above it is a step. Below it, a settled line
        // waits for the Delay_Req comparison. With no Delay_Reqs to compare
        // (the master never answered them, or has stopped), the Syncs alone
        // have to do, once they have stayed below the line longer than a
        // queueing episode lasts (#236): queueing ends with the Syncs back on
        // the line, so the line is kept while they are below it
        const bool syncsAlone = downStepSuspected() &&
            (!downStep_->baselineMinNs || !delayReqsAnswered(sample.host)) &&
            nanosBetween(sample.host, downStep_->firstBelowHostNs) >= config_.syncOnlyStepDownSeconds * 1e9;
        const bool farAbove = error > config_.stepThresholdNs;
        const bool farBelow = error < -config_.stepThresholdNs && (!settled() || downStepConfirmed || syncsAlone);
        const bool candidate = farAbove || farBelow || (settled() && (stepUp || stepDown));
        if (candidate) {
            // A held Sync is used only when the next one is far above the
            // line too; a step candidate starts its own count
            if (heldSpike_) {
                heldSpike_.reset();
                markRejected();
            }
            // A step in the master's time, or a stray: only consecutive Syncs
            // that agree with each other confirm a step. After a step they
            // still differ by their queueing, so they agree to within the
            // queueing this path has shown. Not so for Syncs below the line
            // that no Delay_Req has confirmed: those may be queueing
            // themselves, and close agreement is all that tells a step from it
            const bool unconfirmedBelow = error < 0 && !downStepConfirmed;
            const double tolerance = config_.stepAgreementNs + (unconfirmedBelow ? 0.0 : observedQueueingNs());
            const bool agrees = !stepPending() ||
                std::fabs(nanosBetween(sample.master, stepCandidates_.back().master) -
                          nanosBetween(sample.host, stepCandidates_.back().host)) < tolerance;
            if (!agrees) stepCandidates_.clear();
            if (!stepPending() || !(inBurstOfLastCandidate(sample.host) || repeats(sample, stepCandidates_.back()))) {
                stepCandidates_.push_back(sample);
            }
            markRejected();
            if (stepCandidates_.size() >= config_.stepConfirmSamples) {
                const std::vector<Sample> confirmed = stepCandidates_;
                restart();
                for (const auto& s : confirmed) addSample(s);
            } else if (upStepConfirmed()) {
                followUpStep(UpStep(*upStep_));  // a copy: following it clears upStep_
            } else if (upStepWithDelaysConfirmed()) {
                followUpStep(UpStep(upWithDelays_->step));
            } else if (state_ != State::Holdover) {
                // A rejected Sync says nothing good about the line: holdover
                // ends on an accepted Sync (judged by the hold test, so a
                // held line that still predicts returns to Locked), a
                // confirmed step or the holdover time limit, not here
                judgeLock();
            }
            return;
        }
        if (upStepConfirmed()) {
            followUpStep(UpStep(*upStep_));
            return;
        }
        if (upStepWithDelaysConfirmed()) {
            followUpStep(UpStep(upWithDelays_->step));
            return;
        }
        if (smallDown_ && smallDown_->heightNs) {
            followSmallDownStep();
            return;
        }
        stepCandidates_.clear();
        if (heldSpike_) {
            // This Sync decides the held one: far above the line as well, the
            // two are a run (the line catching up, or a step) and both are
            // used; otherwise the held one was alone and is dropped
            const HeldSync held = *heldSpike_;
            heldSpike_.reset();
            if (error > config_.spikeThresholdNs) accept(held.sample, held.error);
            else markRejected();
        } else if (spike(error)) {
            heldSpike_ = HeldSync{sample, error};
            return;
        }
        accept(sample, error);
        return;
    }
    accept(sample, std::nullopt);
}

bool Servo::spike(double error) const {
    // A line through one Sync has no slope yet: the next Sync may be far
    // above it just from the master's rate
    return config_.spikeThresholdNs > 0.0 && error > config_.spikeThresholdNs && samples_.size() >= 2;
}

bool Servo::inBurstOfLastCandidate(uint64_t hostNs) const {
    return std::fabs(nanosBetween(hostNs, stepCandidates_.back().host)) < burstGapNs();
}

double Servo::burstGapNs() const {
    if (samples_.size() < 3) return 0.0;  // too few gaps to judge by
    // The average gap between the Syncs in the window, or the interval they
    // carry if that is shorter: the carried one may be missing or too long.
    // The longest gap is left out, or one outage would make Syncs one
    // interval apart look like a burst. Several outages still raise the
    // average: they can once over three quarters of the window, other than its
    // longest gap, is missing.
    // This needs Syncs from more than two intervals in the window. Before
    // that the average is the spacing within a burst, or there is none, and
    // only repeats() tells the Syncs of a burst
    double longestNs = 0.0;
    for (size_t i = 1; i < samples_.size(); ++i) {
        longestNs = std::max(longestNs, nanosBetween(samples_[i].host, samples_[i - 1].host));
    }
    double intervalNs = (nanosBetween(samples_.back().host, samples_.front().host) - longestNs) /
                        static_cast<double>(samples_.size() - 2);
    if (syncIntervalNs_) intervalNs = std::min(intervalNs, *syncIntervalNs_);
    return config_.stepBurstIntervals * intervalNs;
}

bool Servo::repeats(const SyncTimes& later, const SyncTimes& earlier) const {
    return std::fabs(nanosBetween(later.hostReceiveNs, earlier.hostReceiveNs)) < config_.repeatGapNs &&
           std::fabs(nanosBetween(later.masterSendNs, earlier.masterSendNs)) < config_.repeatGapNs;
}

bool Servo::repeats(const Sample& later, const Sample& earlier) const {
    return repeats(SyncTimes{later.host, later.master}, SyncTimes{earlier.host, earlier.master});
}

void Servo::markRejected() {
    rejected_.push_back(true);
    if (rejected_.size() > config_.lockHistory) rejected_.pop_front();
}

void Servo::accept(const Sample& sample, std::optional<double> error) {
    if (error) {
        predictionErrors_.push_back(*error);
        if (predictionErrors_.size() > std::max(config_.lockHistory, config_.holdHistory)) {
            predictionErrors_.pop_front();
        }
    }
    rejected_.push_back(false);
    if (rejected_.size() > config_.lockHistory) rejected_.pop_front();
    Sample arrived = sample;
    // Only a line this timeline has locked on is trusted to say a Sync came
    // on it. Before that, every Sync may be judged
    if (lockedOnce_ && error && burstStart_ && repeats(sample, *burstStart_) &&
        std::isfinite(burstStart_->arrivalNs)) {
        // The first of a Sync and its repeats may have lifted the line, and
        // the repeats would then seem to come on it. So a repeat is measured
        // against the line as it stood before the first (#469)
        arrived.arrivalNs = burstStart_->arrivalNs + nanosBetween(sample.master, burstStart_->master) -
                            slope_ * nanosBetween(sample.host, burstStart_->host);
        arrived.assumedOnLine = burstStart_->assumedOnLine;
        if (arrived.arrivalNs > config_.hullLiftNs) cameAboveNs_ = sample.host;
    } else if (lockedOnce_ && error) {
        arrived.arrivalNs = *error;
        // An early Sync may have lifted the line, and the next early one comes
        // on the lifted line. The line of the unqueued Syncs is better to
        // judge by. But two above that one may be a step up: the second is
        // taken as on the line until Syncs come on that one again
        const double above = unqueued_ ? std::max(*error, syncResidual(unqueued_->line, sample)) : *error;
        if (above > config_.hullLiftNs) {
            cameAboveNs_ = sample.host;
            arrived.assumedOnLine = unqueued_ && unqueued_->waiting + 1 >= config_.unqueuedLine.changeSyncs;
            if (!arrived.assumedOnLine) arrived.arrivalNs = above;
        }
    }
    addSample(arrived);
}

void Servo::addSample(const Sample& sample) {
    const bool repeated = burstStart_ && repeats(sample, *burstStart_);
    if (!repeated) burstStart_ = sample;
    samples_.push_back(sample);
    samples_.back().repeated = repeated;
    std::optional<uint64_t> remeasureFromNs = trackGap();
    if (const auto fromNs = dropOldSyncs()) remeasureFromNs = fromNs;
    const std::optional<KeptRate> kept = keptRate_;
    const LineSnapshot before{h0_, p0_, slope_, intercept_};
    refit();
    // After a gap, and while a rate is kept, the lines below say when they are measured again
    const bool afterGap = gap_ || remeasureFromNs || kept;
    if (lockedOnce_ && !afterGap) raiseDelaysAsLineFell(before, sample);
    if (remeasureFromNs) raiseDelays(*remeasureFromNs);
    // Released: against a rate that was too high, the Delay_Reqs read low
    if (kept && !keptRate_) raiseDelays(kept->sinceNs);
    updatePathDelay(false);
    // The estimates after a Sync and after its repeats agree whether the line
    // is right or not, so only the last of them is kept (#341)
    if (repeated && !estimates_.empty()) estimates_.pop_back();
    estimates_.push_back(*estimate());
    if (estimates_.size() > config_.lockHistory) estimates_.pop_front();
    judgeLock();
}

double Servo::gapLimitNs() const {
    return std::max(kGapIntervals * syncIntervalNs(), kGapWindowFraction * config_.windowSeconds * 1e9);
}

void Servo::startGap(uint64_t lastSyncNs, bool isLong) {
    SyncGap next{LineSnapshot{h0_, p0_, slope_, intercept_}, lastSyncNs, lastSyncNs, isLong};
    if (gap_) next.syncsInRow = gap_->syncsInRow;
    if (gapHolds()) {
        next.remeasureFromNs = gap_->remeasureFromNs;
        next.wasHeld = gap_->wasHeld;
        if (gap_->waits && !gap_->reached) {
            // If it waits already, maybe only for Syncs above the line, it
            // waits on from the first Sync after this gap
            next.waits = true;
            next.missed = waitsAfterGap() ? std::max(gap_->missed, config_.gapMissSyncs) : gap_->missed;
        }
    }
    gap_ = next;
}

std::optional<uint64_t> Servo::trackGap() {
    const size_t n = samples_.size();
    if (config_.gapKeepSyncs == 0 || !lockedOnce_ || n < 3) return std::nullopt;
    const Sample& newest = samples_[n - 1];
    const uint64_t beforeNs = samples_[n - 2].host;
    const double missingNs = nanosBetween(newest.host, beforeNs);
    if (missingNs > gapLimitNs()) {
        startGap(beforeNs, missingNs >= config_.gapWaitFraction * config_.windowSeconds * 1e9);
    }
    if (!gap_) return std::nullopt;

    const double height = syncResidual(gap_->line, newest);
    const double toleranceNs = gapToleranceNs();
    if (std::fabs(height) <= toleranceNs) gap_->reached = true;
    if (!newest.repeated) {
        ++gap_->syncs;
        ++gap_->syncsInRow;
        if (!gap_->reached) ++gap_->missed;
        if (height > toleranceNs) ++gap_->above;
    }

    std::optional<uint64_t> fromNs;
    if (gap_->old != SyncGap::Old::Gone) fromNs = gap_->remeasureFromNs;
    const size_t judged = newestSyncs(config_.gapContradictSyncs);
    if (gapHolds() && judged > 0 && gap_->syncsInRow >= config_.gapContradictSyncs &&
        highestFrom(judged) < -toleranceNs) {
        lowerDelaysAfterGap(samples_[judged - 1].host);
        gap_->old = SyncGap::Old::Wrong;
    }
    if (gap_->syncs < config_.gapKeepSyncs) return std::nullopt;
    keepRateAfterGap();
    gap_.reset();
    return fromNs;
}

double Servo::gapToleranceNs() const {
    return config_.gapLineNs + config_.gapLinePpm * 1e-6 * nanosBetween(samples_.back().host, gap_->startNs);
}

size_t Servo::newestSyncs(size_t count) const {
    size_t i = samples_.size();
    while (i > 0 && count > 0) {
        if (!samples_[--i].repeated) --count;
    }
    return i;
}

std::pair<size_t, size_t> Servo::withRepeats(size_t index) const {
    size_t from = index;
    while (from > 0 && samples_[from].repeated) --from;
    size_t to = index;
    while (to + 1 < samples_.size() && samples_[to + 1].repeated) ++to;
    return {from, to};
}

double Servo::highestFrom(size_t index) const {
    double highest = -std::numeric_limits<double>::infinity();
    for (size_t i = index; i < samples_.size(); ++i) {
        highest = std::max(highest, syncResidual(gap_->line, samples_[i]));
    }
    return highest;
}

void Servo::lowerDelaysAfterGap(uint64_t sinceHostNs) {
    // Moved down to the highest new Sync, the line from before the gap is near
    // the new one. Only the newer half of the Syncs judged say how far: with
    // gaps in a row, the older ones may be from before the change
    const double movedNs = highestFrom(newestSyncs((config_.gapContradictSyncs + 1) / 2));
    for (DelayPair& d : delays_) {
        if (d.twiceDelay && nanosBetween(d.hostSend, sinceHostNs) >= 0) {
            d.twiceDelay = delayResidual(gap_->line, d) - movedNs;
        }
    }
}

void Servo::raiseDelays(uint64_t sinceHostNs) {
    for (DelayPair& d : delays_) {
        if (!d.twiceDelay || nanosBetween(d.hostSend, sinceHostNs) < 0) continue;
        raiseDelay(d, nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend));
    }
    dropBrokenConfirmations();
}

void Servo::raiseDelaysAsLineFell(const LineSnapshot& before, const Sample& newest) {
    const LineSnapshot now{h0_, p0_, slope_, intercept_};
    const double fellNs = syncResidual(now, newest) - syncResidual(before, newest);
    if (fellNs <= config_.hullLiftNs) return;
    // Against the line between two pieces of a fall, an older Delay_Req still
    // reads as low as before the first: that line has only come down at its end
    if (!fallingFrom_ || nanosBetween(fellAtNs_, samples_.front().host) < 0) fallingFrom_ = before;
    fellAtNs_ = newest.host;
    const double fellInAllNs = syncResidual(now, newest) - syncResidual(*fallingFrom_, newest);
    // Not measured against the new line: it may still run from the Syncs before
    // a step to those after it, right at its newest end and too high before that
    for (DelayPair& d : delays_) {
        if (!d.twiceDelay || nanosBetween(d.hostSend, samples_.front().host) < 0) continue;
        const double byThisFall = delayResidual(before, d) + fellNs;
        const double byAll = delayResidual(*fallingFrom_, d) + fellInAllNs;
        raiseDelay(d, std::max(byThisFall, std::min(byAll, byThisFall + kEarlierPiecesNs)));
    }
    dropBrokenConfirmations();
}

void Servo::raiseDelay(DelayPair& delay, double twiceDelay) {
    if (twiceDelay <= *delay.twiceDelay) return;
    if (delayFarBelow(*delay.twiceDelay, twiceDelay)) delayRemeasuredHigher_ = true;
    delay.twiceDelay = twiceDelay;
}

void Servo::keepRateAfterGap() {
    if (config_.gapKeepRateNs <= 0.0 || heldSlope_ || !gapHolds()) return;
    // Kept since an earlier gap: slope_ is that rate, and its limit still counts from there
    if (keptRate_) return;
    if (std::fabs(highestFrom(newestSyncs(config_.gapContradictSyncs))) > config_.gapKeepRateNs) return;
    const uint64_t firstNs = samples_[newestSyncs(gap_->syncs)].host;
    if (nanosBetween(samples_.back().host, firstNs) < config_.minSpanSeconds * 1e9) return;
    // slope_ is still from the refit before this Sync, with those from before the gap
    keptRate_ = KeptRate{slope_, firstNs};
}

void Servo::releaseRateAfterGap() {
    if (!keptRate_) return;
    const double windowNs = config_.windowSeconds * 1e9;
    if (nanosBetween(samples_.back().host, keptRate_->sinceNs) >= kFullWindowFraction * windowNs) {
        keptRate_.reset();
        return;
    }
    const Fit line = fitLine(samples_.size());
    for (size_t i = newestSyncs(config_.gapContradictSyncs); i < samples_.size(); ++i) {
        if (residual(i, line) >= -config_.gapLineNs) return;
    }
    keptRate_.reset();
}

size_t Servo::maxSyncs() const {
    const auto most = static_cast<size_t>(config_.maxSyncsPerSecond * config_.windowSeconds);
    return std::max<size_t>({most, config_.minSamples, 3});
}

bool Servo::cutShort() const {
    return samples_.size() >= maxSyncs() &&
           nanosBetween(samples_.back().host, samples_.front().host) < config_.minSpanSeconds * 1e9;
}

std::optional<uint64_t> Servo::dropOldSyncs() {
    const bool tooMany = samples_.size() > maxSyncs();
    while (samples_.size() > maxSyncs()) samples_.pop_front();
    const auto window = static_cast<uint64_t>(config_.windowSeconds * 1e9);
    const auto span = [this] { return samples_.back().host - samples_.front().host; };
    if (span() <= window && !tooMany) return std::nullopt;
    const bool keeps = gap_ && gap_->old != SyncGap::Old::Wrong;
    const double limitNs = keeps ? gapLimitNs() : 0.0;
    // The time from one Sync to the next, not counting gaps
    const auto heardAfterNs = [this, limitNs](size_t i) {
        const double ns = nanosBetween(samples_[i + 1].host, samples_[i].host);
        return ns > limitNs ? 0.0 : ns;
    };
    double heardNs = 0.0;
    for (size_t i = 0; keeps && i + 1 < samples_.size(); ++i) heardNs += heardAfterNs(i);
    while (samples_.size() > 2 && span() > window) {
        if (keeps) {
            heardNs -= heardAfterNs(0);
            const bool needed = heardNs < kFullWindowFraction * static_cast<double>(window);
            if (needed && span() <= kGapMaxWindows * window) break;
        }
        samples_.pop_front();
    }
    if (!gapHolds() || samples_.front().host <= gap_->startNs) return std::nullopt;
    gap_->old = SyncGap::Old::Gone;
    return gap_->remeasureFromNs;
}

void Servo::refit() {
    const LineSnapshot before = unqueued_ ? unqueued_->line : LineSnapshot{h0_, p0_, slope_, intercept_};
    h0_ = samples_.front().host;
    p0_ = samples_.front().master;
    listWindow();
    haveLine_ = true;
    releaseSlope();
    releaseRateAfterGap();
    // Before the first lock, the Syncs to leave out are chosen anew each time
    if (!lockedOnce_ && unqueued_ && !unqueued_->early.empty()) {
        for (Sample& s : samples_) s.outlier = false;
    }
    const Fit fit = fitLine(samples_.size());
    slope_ = fit.slope;
    intercept_ = fit.intercept;
    unqueued_.reset();
    if (config_.hullOutlierNs <= 0.0 || !settled()) return;
    // Once Locked, no Sync has come too early unless one came above the line
    if (!lockedOnce_ || nanosBetween(cameAboveNs_, h0_) >= 0.0) findUnqueuedLine(before);
    if (unqueued_) leaveOutEarly();
    // Without the line of the unqueued Syncs, there is nothing to judge a
    // Sync against before the first lock: a lone unqueued Sync above a cloud
    // of queued ones is as alone as an early timestamp above a clean line
    if (!lockedOnce_) return;
    judgeOutliers();
}

void Servo::findUnqueuedLine(const LineSnapshot& before) {
    // The same line from h0_ and p0_
    const Fit lineBefore{before.slope, before.intercept + before.slope * nanosBetween(h0_, before.hostOrigin) -
                                           nanosBetween(p0_, before.masterOrigin)};
    const bool first = !lockedOnce_ || nanosBetween(firstLockNs_, h0_) >= 0.0;
    const UnqueuedLine finder(config_.unqueuedLine, windowSyncs_, burstGapNs(), config_.maxRateErrorPpm, first);
    const uint64_t nowNs = samples_.back().host;
    const bool search = !searchedNs_ || std::fabs(nanosBetween(nowNs, *searchedNs_)) >= config_.unqueuedSearchNs;
    const std::optional<Fit> line = finder.find({lineBefore, Fit{slope_, intercept_}}, search);
    if (!line) {
        if (search) searchedNs_ = nowNs;
        return;
    }
    const UnqueuedLine::Early early = finder.early(*line);
    unqueued_ = Unqueued{LineSnapshot{h0_, p0_, line->slope, line->intercept}, {}, early.waiting};
    if (lockedOnce_ && early.waiting == 0) {
        for (Sample& s : samples_) {
            if (!s.assumedOnLine) continue;
            s.assumedOnLine = false;
            const double above = syncResidual(unqueued_->line, s);
            if (above > config_.hullLiftNs) s.arrivalNs = above;
        }
    }
    for (const size_t i : early.syncs) {
        // A Sync that came on the line since the first lock is never left out
        if (std::fabs(samples_[i].arrivalNs) > config_.hullLiftNs) unqueued_->early.push_back(i);
    }
}

bool Servo::cameEarly(size_t index) const {
    return unqueued_ && std::binary_search(unqueued_->early.begin(), unqueued_->early.end(), index);
}

void Servo::leaveOutEarly() {
    std::optional<uint64_t> since;
    for (const size_t i : unqueued_->early) {
        if (samples_[i].outlier) continue;
        samples_[i].outlier = true;
        if (!since) since = samples_[i].host;
    }
    if (!since) return;
    const Fit fit = fitLine(samples_.size());
    slope_ = fit.slope;
    intercept_ = fit.intercept;
    if (lockedOnce_) remeasureDelays(*since);
}

void Servo::listWindow() {
    windowSyncs_.resize(samples_.size());
    UnqueuedLine::Sync* next = windowSyncs_.data();
    for (const Sample& s : samples_) *next++ = {nanosBetween(s.host, h0_), nanosBetween(s.master, p0_), s.repeated};
    listHeard();
}

void Servo::listHeard() {
    // fitLine takes the slope between the hull's vertices near a quarter and
    // three quarters of the way across the window. With a gap there, such a
    // vertex can be one of a few Syncs just after the gap, or just before it,
    // and those may all be queued. So a gap with few Syncs on one side is left
    // out of the way. One with enough on both sides is not: if the master's
    // rate changed, the Syncs from before it would hold the old rate for
    // longer. Nor is one without enough on either side for a line of their
    // own: the slope would come from a few seconds within one of two small
    // groups, and the gap would stretch its error
    const size_t count = windowSyncs_.size();
    windowHeard_.resize(count);
    const UnqueuedLine::Sync* const window = windowSyncs_.data();
    double* const heard = windowHeard_.data();
    const bool on = config_.gapKeepSyncs > 0 && lockedOnce_;
    const double limitNs = gapLimitNs();
    size_t before = 0, after = 0;  // counting a Sync and its repeats once
    for (size_t i = 0; i < count; ++i) {
        if (!window[i].repeated) ++after;
    }
    double leftOutNs = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double ns = i > 0 ? window[i].host - window[i - 1].host : 0.0;
        if (on && ns > limitNs && std::min(before, after) < config_.gapContradictSyncs &&
            std::max(before, after) >= config_.gapKeepSyncs) {
            leftOutNs += ns;
        }
        if (!window[i].repeated) {
            ++before;
            --after;
        }
        heard[i] = window[i].host - leftOutNs;
    }
}

std::optional<double> Servo::buildHull(size_t skip) {
    // Upper convex hull of (x, y) = (host - h0, master - p0), x increasing.
    // This goes over the whole window up to several times for each Sync, so it
    // works on plain arrays
    const size_t samples = samples_.size();
    if (hullPoints_.size() < samples) hullPoints_.resize(samples);
    HullPoint* const hull = hullPoints_.data();
    const UnqueuedLine::Sync* const window = windowSyncs_.data();
    const double* const heard = windowHeard_.data();
    size_t size = 0;
    double sumHeard = 0.0;
    size_t count = 0;
    const auto [skipFrom, skipTo] = skip < samples ? withRepeats(skip) : std::pair<size_t, size_t>{samples, samples};
    for (size_t i = 0; i < samples; ++i) {
        if ((i >= skipFrom && i <= skipTo) || samples_[i].outlier) continue;
        const HullPoint p{window[i].host, heard[i], window[i].master, i};
        sumHeard += p.heard;
        ++count;
        while (size >= 2) {
            const HullPoint& o = hull[size - 2];
            const HullPoint& a = hull[size - 1];
            // Drop `a` unless it lies strictly above the segment o -> p
            const long double cross = static_cast<long double>(a.x - o.x) * (p.y - o.y) -
                                      static_cast<long double>(a.y - o.y) * (p.x - o.x);
            if (cross >= 0) --size;
            else break;
        }
        hull[size++] = p;
    }
    hull_.assign(hull, hull + size);
    if (count == 0) return std::nullopt;
    return sumHeard / static_cast<double>(count);
}

Servo::Fit Servo::fitLine(size_t skip) {
    const std::optional<double> mean = buildHull(skip);
    if (!mean) return Fit{1.0, 0.0};
    const double meanHeard = *mean;
    const std::vector<HullPoint>& hull = hull_;
    const auto restingOnHull = [&hull](double slope) {
        double intercept = hull.front().y - slope * hull.front().x;
        for (const auto& p : hull) intercept = std::max(intercept, p.y - slope * p.x);
        return Fit{slope, intercept};
    };
    if (heldSlope_) return restingOnHull(*heldSlope_);
    if (keptRate_) return restingOnHull(keptRate_->slope);
    // Only one Sync and its repeats so far (#341): as with one Sync alone,
    // there is no rate yet. The slope between them is timestamp noise, and
    // the next Sync, an interval later, would look like a step
    if (hull.back().x - hull.front().x < config_.repeatGapNs &&
        std::fabs(hull.back().y - hull.front().y) < config_.repeatGapNs) {
        return restingOnHull(1.0);
    }

    // The hull edge spanning the mean time is the line closest to the
    // samples on average while above all of them
    size_t edge = 0;
    while (edge + 2 < hull.size() && hull[edge + 1].heard <= meanHeard) ++edge;
    if (hull.size() < 2 || hull[edge + 1].x == hull[edge].x) {
        return Fit{1.0, hull.back().y - hull.back().x};
    }
    double slope = (hull[edge + 1].y - hull[edge].y) / (hull[edge + 1].x - hull[edge].x);

    // A longer baseline where the hull allows: the chord between the
    // vertices nearest a quarter and three quarters of the way across (the
    // ends of the hull are the oldest and newest Syncs, queued or not)
    const double first = hull.front().heard;
    const double span = hull.back().heard - first;
    auto nearest = [&hull](double heard) {
        size_t best = 0;
        for (size_t i = 1; i < hull.size(); ++i) {
            if (std::fabs(hull[i].heard - heard) < std::fabs(hull[best].heard - heard)) best = i;
        }
        return best;
    };
    size_t a = nearest(first + span / 4), b = nearest(first + 3 * span / 4);
    // When the window starts or ends in a long queueing episode, the hull
    // bends down to the queued end, and the vertices on the bend are queued
    // Syncs. A chord to one of them cuts under the hull: move that end in to
    // the vertex furthest above the chord until the hull between is straight
    while (a + 1 < b && hull[b].x > hull[a].x) {
        const double chord = (hull[b].y - hull[a].y) / (hull[b].x - hull[a].x);
        size_t top = a;
        double sag = 0.0;
        for (size_t i = a + 1; i < b; ++i) {
            const double above = hull[i].y - (hull[a].y + chord * (hull[i].x - hull[a].x));
            if (above > sag) {
                sag = above;
                top = i;
            }
        }
        if (sag <= config_.maxChordSagNs) break;
        if (hull[top].heard - hull[a].heard < hull[b].heard - hull[top].heard) a = top;
        else b = top;
    }
    if (a + 1 < b && a > 0 && b + 1 < hull.size() && hull[b].x > hull[a].x) {
        slope = (hull[b].y - hull[a].y) / (hull[b].x - hull[a].x);
    }

    // At that slope, the line resting on the hull
    return restingOnHull(slope);
}

double Servo::residual(size_t index, const Fit& fit) const {
    const Sample& s = samples_[index];
    return nanosBetween(s.master, p0_) - (fit.intercept + fit.slope * nanosBetween(s.host, h0_));
}

std::pair<size_t, size_t> Servo::neighbourRange(size_t index) const {
    const double reachNs = neighbourReachNs_;
    const uint64_t host = samples_[index].host;
    size_t from = index;
    while (from > 0 && index - from < config_.hullMaxNeighbourSyncs &&
           nanosBetween(host, samples_[from - 1].host) <= reachNs) {
        --from;
    }
    size_t to = index;
    while (to + 1 < samples_.size() && to - index < config_.hullMaxNeighbourSyncs &&
           nanosBetween(samples_[to + 1].host, host) <= reachNs) {
        ++to;
    }
    return {from, to};
}

bool Servo::isNew(size_t index) const {
    const double newNs = neighbourReachNs_ * config_.hullNewSyncs / config_.hullNeighbourSyncs;
    return nanosBetween(samples_.back().host, samples_[index].host) < newNs;
}

double Servo::outlierToleranceNs(size_t index) const {
    // A candidate has no company at its height among its neighbours, so the
    // unqueued Syncs that pin the line without it are at least as far away
    // as the furthest of them. A small error in that line's slope moves it
    // at this Sync by that much more
    const auto [from, to] = neighbourRange(index);
    const double reachNs = std::max(nanosBetween(samples_[index].host, samples_[from].host),
                                    nanosBetween(samples_[to].host, samples_[index].host));
    const double tolerance = config_.hullLiftNs + config_.hullSlopeErrorPpm * 1e-6 * reachNs;
    const bool arrivedBelow = samples_[index].arrivalNs < 0.0;
    return isNew(index) || arrivedBelow ? std::max(config_.hullMinLiftNs, tolerance) : tolerance;
}

size_t Servo::agreeingNeighbours(size_t index, const Fit& fit) const {
    // Neighbours, those left out too, within hullOutlierNs of its height: a
    // run of Syncs above the line, each alone when it came, supports itself.
    // But not older ones that came too early: two or three of those are near
    // each other's height by chance now and then. A new one may be the first
    // of a step up. A Sync and its repeats are one neighbour, and the
    // Sync's own repeats are none: all are early by the same amount (#469)
    const double height = residual(index, fit);
    const auto [from, to] = neighbourRange(index);
    const auto [ownFrom, ownTo] = withRepeats(index);
    size_t agreeing = 0;
    bool counted = false;  // this Sync, or one it repeats
    for (size_t j = from; j <= to; ++j) {
        if (!samples_[j].repeated) counted = false;
        if (counted || (j >= ownFrom && j <= ownTo)) continue;
        if (std::fabs(residual(j, fit) - height) > config_.hullOutlierNs) continue;
        if (!isNew(j) && cameEarly(j)) continue;
        ++agreeing;
        counted = true;
    }
    return agreeing;
}

bool Servo::restsOnEnoughSyncs(size_t skip, const Fit& fit) const {
    const auto [skipFrom, skipTo] = withRepeats(skip);
    size_t near = 0;
    bool counted = false;  // this Sync, or one it repeats
    for (size_t i = 0; i < samples_.size() && near < config_.hullLineSyncs; ++i) {
        if (!samples_[i].repeated) counted = false;
        if (counted || (i >= skipFrom && i <= skipTo) || samples_[i].outlier) continue;
        if (residual(i, fit) < -config_.hullOutlierNs) continue;
        ++near;
        counted = true;
    }
    return near >= config_.hullLineSyncs;
}

void Servo::updateNeighbourReach() {
    // Neighbours are those within a span of time, not a count of Syncs. When
    // the master's Syncs carry their interval, extra Syncs, forged or not, do
    // not narrow it. When they carry none, the gaps to repeats must not: they
    // would leave a Sync no neighbours but its own repeats (#469)
    const double intervalNs = std::max(syncIntervalNs_.value_or(0.0), recentSyncGapNs(false));
    neighbourReachNs_ = config_.hullNeighbourSyncs * intervalNs;
}

void Servo::markOnTheLockedLine() {
    // The line has just been checked by locking on it. Syncs that came before
    // and lie on it count as having arrived on it, except a hull vertex alone
    // at its height, and one above the line of the unqueued Syncs: those may
    // be early timestamps holding the line up. Before the first lock no Sync
    // is judged by its neighbours, so hull_ is still this line's
    updateNeighbourReach();
    firstLockNs_ = samples_.back().host;
    cameAboveNs_ = firstLockNs_;
    const Fit line{slope_, intercept_};
    for (size_t i = 0; i < samples_.size(); ++i) {
        Sample& s = samples_[i];
        if (!std::isinf(s.arrivalNs)) continue;
        const double r = residual(i, line);
        if (std::fabs(r) > config_.hullLiftNs) continue;
        const bool vertex = std::any_of(hull_.begin(), hull_.end(), [i](const HullPoint& h) { return h.index == i; });
        if (vertex && agreeingNeighbours(i, line) < config_.hullSupportSyncs) continue;
        if (unqueued_ && syncResidual(unqueued_->line, s) > config_.hullLiftNs) continue;
        s.arrivalNs = r;
        s.assumedOnLine = !unqueued_;
    }
}

void Servo::remeasureDelays(uint64_t sinceHostNs) {
    for (DelayPair& d : delays_) {
        if (d.twiceDelay && static_cast<int64_t>(d.measuredAtNs - sinceHostNs) >= 0) {
            const double before = *d.twiceDelay;
            d.twiceDelay = nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);
            d.lastMeasuredAtNs = samples_.back().host;
            if (delayFarBelow(before, *d.twiceDelay)) delayRemeasuredHigher_ = true;
        }
    }
    dropBrokenConfirmations();
}

bool Servo::delayFarBelow(double below, double above) const {
    return above - below > config_.delayIsolationFraction * above + config_.delayIsolationNs;
}

void Servo::dropBrokenConfirmations() {
    for (DelayPair& d : delays_) {
        if (!d.confirmedTwiceDelay || !d.twiceDelay) continue;
        const auto other = std::find_if(delays_.begin(), delays_.end(),
                                        [&d](const DelayPair& o) { return o.hostSend == d.confirmedByHostSend; });
        if (other == delays_.end() || !other->twiceDelay) continue;
        const auto [low, high] = std::minmax(*d.twiceDelay, *other->twiceDelay);
        if (!delayFarBelow(low, high)) continue;
        d.confirmedTwiceDelay.reset();
        // The path delay may have come down toward the lower one while that
        // counted as confirmed. Judge it as if the path delay had not
        lonePullNs_ = std::max(lonePullNs_, high / 2.0 - pathDelayNs_);
    }
}

bool Servo::leaveOutWithRepeats(size_t index, const Fit& without) {
    const auto [from, to] = withRepeats(index);
    bool someStay = false;
    for (size_t i = from; i <= to; ++i) {
        if (samples_[i].outlier) continue;
        const bool early = residual(i, without) > outlierToleranceNs(i) &&
                           std::fabs(samples_[i].arrivalNs) > config_.hullLiftNs;
        samples_[i].outlier = early;
        someStay = someStay || !early;
    }
    return someStay;
}

void Servo::judgeOutliers() {
    updateNeighbourReach();
    const Fit before{slope_, intercept_};
    // The oldest Sync that came back or was left out: the path delays
    // measured since then were measured against a line that was wrong
    std::optional<uint64_t> changedSince;
    const auto changed = [this, &changedSince](size_t index) {
        const uint64_t host = samples_[index].host;
        if (!changedSince || static_cast<int64_t>(host - *changedSince) < 0) changedSince = host;
    };
    // Syncs left out that now have company at their height come back: the
    // line follows a small step up that was not recognised (#339) once its
    // unqueued Syncs gather, however sparse they are
    bool readmitted = false;
    for (size_t i = 0; i < samples_.size(); ++i) {
        if (samples_[i].outlier && !cameEarly(i) && agreeingNeighbours(i, before) >= config_.hullSupportSyncs) {
            samples_[i].outlier = false;
            changed(i);
            readmitted = true;
        }
    }
    if (readmitted) {
        const Fit fit = fitLine(samples_.size());
        slope_ = fit.slope;
        intercept_ = fit.intercept;
    }
    // Unqueued Syncs lie on the line, and so near each other. A broken
    // timestamp early by less than spikeThresholdNs lands above it alone: as
    // a hull vertex it lifts the line, or tilts it at an end of the chord.
    // Each vertex that arrived away from the line and has no company at its
    // height is refitted without. It leaves the hull if it is well above
    // that line and the line rests on enough Syncs. A few refits per Sync
    // at most
    constexpr size_t kMaxRefits = 4;
    size_t refits = 0;
    while (refits < kMaxRefits) {
        const Fit current{slope_, intercept_};
        outlierCandidates_.clear();
        // hull_ runs oldest to newest; the newest is judged first, so a Sync
        // is judged when it arrives, however many older ones were kept
        for (auto v = hull_.rbegin(); v != hull_.rend(); ++v) {
            // A Sync that came on the line is never left out, however many
            // sit below it. Nor is one well below the line: it does not hold
            // the line up
            if (residual(v->index, current) >= -config_.hullLiftNs && !cameEarly(v->index) &&
                std::fabs(samples_[v->index].arrivalNs) > config_.hullLiftNs &&
                agreeingNeighbours(v->index, current) < config_.hullSupportSyncs) {
                // Of a Sync and its repeats, the highest stands for all
                if (!outlierCandidates_.empty() &&
                    withRepeats(v->index).first == withRepeats(outlierCandidates_.back()).first) {
                    size_t& last = outlierCandidates_.back();
                    if (residual(v->index, current) > residual(last, current)) last = v->index;
                } else {
                    outlierCandidates_.push_back(v->index);
                }
            }
        }
        bool dropped = false;
        for (const size_t candidate : outlierCandidates_) {
            if (refits++ == kMaxRefits) break;
            const Fit without = fitLine(candidate);  // replaces hull_
            if (residual(candidate, without) <= outlierToleranceNs(candidate)) continue;
            if (agreeingNeighbours(candidate, without) >= config_.hullSupportSyncs) continue;
            if (!restsOnEnoughSyncs(candidate, without)) continue;
            changed(candidate);
            slope_ = without.slope;
            intercept_ = without.intercept;
            if (leaveOutWithRepeats(candidate, without)) {
                const Fit fit = fitLine(samples_.size());
                slope_ = fit.slope;
                intercept_ = fit.intercept;
            }
            dropped = true;
            break;  // hull_ is the hull without it: judge the new line's vertices
        }
        if (!dropped) break;
    }
    if (changedSince) remeasureDelays(*changedSince);
}

bool Servo::onDelay(uint64_t hostSendNs, uint64_t masterReceiveNs, double correctionNs) {
    delays_.push_back(DelayPair{hostSendNs, masterReceiveNs - static_cast<uint64_t>(std::llround(correctionNs)), {}});
    if (delays_.size() > config_.delaySamples) delays_.pop_front();
    const bool used = updatePathDelay(true);
    // This exchange may be the one that shows a suspected step down is real:
    // stop reporting Locked on the old time now, not at the next Sync
    if (state_ == State::Locked && downStepEvidence()) transitionTo(State::Acquiring);
    return used;
}

double Servo::syncIntervalNs() const {
    return std::max(syncIntervalNs_.value_or(0.0), recentSyncGapNs());
}

double Servo::recentSyncGapNs(bool withRepeats) const {
    // Up to the latest 15 gaps; with an even count the upper middle one is taken
    std::array<double, 15> gaps{};
    size_t count = 0;
    std::optional<uint64_t> next;  // the Sync after the gap
    for (auto s = samples_.rbegin(); s != samples_.rend() && count < gaps.size(); ++s) {
        if (s->repeated && !withRepeats) continue;
        if (next) gaps[count++] = nanosBetween(*next, s->host);
        next = s->host;
    }
    if (count == 0) return 0.0;
    const auto middle = gaps.begin() + static_cast<std::ptrdiff_t>(count / 2);
    std::nth_element(gaps.begin(), middle, gaps.begin() + static_cast<std::ptrdiff_t>(count));
    return *middle;
}

double Servo::averageSyncGapNs() const {
    size_t syncs = 0;
    uint64_t firstNs = 0, lastNs = 0;
    for (const Sample& s : samples_) {
        if (s.repeated) continue;
        if (syncs++ == 0) firstNs = s.host;
        lastNs = s.host;
    }
    return syncs < 2 ? 0.0 : nanosBetween(lastNs, firstNs) / static_cast<double>(syncs - 1);
}

bool Servo::settled() const {
    if (heldSlope_) return true;  // the rate is known from before the step
    return samples_.size() >= config_.minSamples &&
           nanosBetween(samples_.back().host, samples_.front().host) >= config_.minSpanSeconds * 1e9;
}

bool Servo::agrees() const {
    if (estimates_.size() < config_.lockHistory) return false;
    const Estimate& now = estimates_.back();
    return std::all_of(estimates_.begin(), estimates_.end(), [this, &now](const Estimate& e) {
        return std::fabs(nanosBetween(e.masterAt(now.hostAnchorNs), now.masterAnchorNs)) <= config_.lockAgreementNs;
    });
}

double Servo::observedQueueingNs() const {
    // Accepted Syncs sit below the line by their queueing
    double worst = 0.0;
    for (double error : predictionErrors_) worst = std::max(worst, -error);
    return worst;
}

bool Servo::delayReqsAnswered(uint64_t hostNowNs) const {
    if (delays_.size() < std::max<size_t>(config_.downStepBaselineDelays, 2)) return false;
    const double intervalNs = nanosBetween(delays_.back().hostSend, delays_.front().hostSend) /
                              static_cast<double>(delays_.size() - 1);
    const double timeoutNs = std::max(static_cast<double>(config_.delayReceiptTimeout) * intervalNs,
                                      config_.minDelayReceiptTimeoutSeconds * 1e9);
    return nanosBetween(hostNowNs, delays_.back().hostSend) <= timeoutNs;
}

bool Servo::congested() const {
    if (recent_.size() < config_.stepBiasSamples) return false;
    std::deque<double> errors;
    for (auto it = recent_.end() - static_cast<std::ptrdiff_t>(config_.stepBiasSamples); it != recent_.end(); ++it) {
        errors.push_back(it->error);
    }
    return medianOf(errors) < -config_.negativeStepBiasNs;
}

double Servo::syncResidual(const LineSnapshot& line, const Sample& sample) {
    return nanosBetween(sample.master, line.masterOrigin) -
           (line.intercept + line.slope * nanosBetween(sample.host, line.hostOrigin));
}

double Servo::delayResidual(const LineSnapshot& line, const DelayPair& delay) {
    // t4 against the line at t3: the host-to-master delay, plus any step in
    // the master's time since the line was fitted
    return nanosBetween(delay.masterReceive, line.masterOrigin) -
           (line.intercept + line.slope * nanosBetween(delay.hostSend, line.hostOrigin));
}

void Servo::trackDownStep() {
    // Suspected while the newest downStepSamples Syncs are all well below the
    // line: the least queued of them decides, so ordinary jitter can't
    const size_t k = config_.downStepSamples;
    bool suspected = settled() && recent_.size() >= k + 1;
    for (size_t i = recent_.size() - std::min(k, recent_.size()); suspected && i < recent_.size(); ++i) {
        suspected = recent_[i].error < -config_.downStepThresholdNs;
    }
    if (!suspected) {
        downStep_.reset();
        return;
    }
    if (downStepSuspected()) return;
    // The step, if there was one, came after the last Sync on the line.
    // Delay_Reqs sent before that Sync are the baseline, measured against the
    // line fitted before the first Sync below it; later ones are the evidence
    const RecentSync& first = recent_[recent_.size() - k];
    DownStep d{first.line, recent_[recent_.size() - k - 1].sample.host, first.sample.host, std::nullopt};
    size_t count = 0;
    double minimum = 0.0;
    for (const auto& delay : delays_) {
        if (static_cast<int64_t>(delay.hostSend - d.cutoffHostNs) >= 0) continue;
        const double r = delayResidual(d.line, delay);
        if (count == 0 || r < minimum) minimum = r;
        ++count;
    }
    // Enough exchanges that the baseline includes an unqueued one
    if (count >= config_.downStepBaselineDelays) d.baselineMinNs = minimum;
    downStep_ = d;
}

bool Servo::downStepEvidence() const {
    // Queueing only raises a Delay_Req's residual; a step down in the
    // master's time lowers it by the step. One exchange below every baseline
    // one by most of the threshold is a step
    if (!downStep_ || !downStep_->baselineMinNs) return false;
    const double limit = *downStep_->baselineMinNs - 0.75 * config_.downStepThresholdNs;
    return std::any_of(delays_.begin(), delays_.end(), [this, limit](const DelayPair& delay) {
        return static_cast<int64_t>(delay.hostSend - downStep_->cutoffHostNs) >= 0 &&
               delayResidual(downStep_->line, delay) < limit;
    });
}

bool Servo::trustedLine(const Fit& fit, bool allowLeftOut) const {
    // Unqueued Syncs lie within timestamp noise of the line. Queued ones
    // spread out below it, so a line that only touches a few of them has as
    // many Syncs in the next band down as in the one at the top. The pile has
    // to reach both ends of the window, or the line may be tilted. Syncs
    // older than the window, kept after a gap, don't count
    const double windowNs = config_.windowSeconds * 1e9;
    size_t first = 0;
    while (nanosBetween(samples_.back().host, samples_[first].host) > windowNs) ++first;
    if (samples_.size() - first < config_.minSamples) return false;
    const double span = nanosBetween(samples_.back().host, samples_[first].host);
    if (span < kTrustedSpanFraction * windowNs) return false;
    const double maxGapNs = config_.trustMaxGapFraction * windowNs;
    const double burstNs = burstGapNs();
    std::optional<uint64_t> lastPileNs, lastNextNs;  // the Syncs of one burst share their queueing: count one (#193)
    const auto sameBurst = [burstNs](uint64_t host, std::optional<uint64_t>& last) {
        if (last && nanosBetween(host, *last) < burstNs) return true;
        last = host;
        return false;
    };
    size_t pile = 0, next = 0, older = 0, newest = 0;
    for (size_t i = first; i < samples_.size(); ++i) {
        if (i > first && nanosBetween(samples_[i].host, samples_[i - 1].host) > maxGapNs) return false;
        // With early timestamps about, the line may rest on one that has not
        // been found yet. Or the Sync left out is genuine, and the line is off
        if (samples_[i].outlier) {
            if (allowLeftOut) continue;
            return false;
        }
        // Repeats that all carry one send time are each a little lower, and
        // would count in the next band too (#469)
        if (samples_[i].repeated) continue;
        const double below = -residual(i, fit);
        if (below > 2.0 * config_.trustBandNs) continue;
        if (below > config_.trustBandNs) {
            if (!sameBurst(samples_[i].host, lastNextNs)) ++next;
            continue;
        }
        if (sameBurst(samples_[i].host, lastPileNs)) continue;
        ++pile;
        const double age = nanosBetween(samples_.back().host, samples_[i].host);
        if (age >= span / 2.0) ++older;
        if (age <= span / 3.0) ++newest;
    }
    return pile >= config_.trustSyncs && pile >= next + config_.trustExcessSyncs && older >= config_.trustOlderSyncs &&
           newest >= config_.trustNewestSyncs;
}

bool Servo::remembersTrustedLine(uint64_t nowNs) const {
    return lastTrusted_ && config_.trustMemorySyncs > 0.0 &&
           nanosBetween(nowNs, lastTrusted_->atNs) <=
               std::min(config_.trustMemorySyncs * syncIntervalNs(), config_.windowSeconds * 1e9);
}

bool Servo::confirmsLastTrusted() const {
    if (!lastTrusted_) return false;
    const LineSnapshot& last = lastTrusted_->line;
    const auto isNear = [this, &last](uint64_t host) {
        const double lastOffset = last.intercept + last.slope * nanosBetween(host, last.hostOrigin);
        return std::fabs(envelopeOffsetAt(host) + nanosBetween(p0_, last.masterOrigin) - lastOffset) <=
               config_.hullLiftNs;
    };
    return isNear(h0_) && isNear(samples_.back().host) && trustedLine(Fit{slope_, intercept_}, true);
}

std::optional<Servo::LineSnapshot> Servo::lineBelow(const Sample& sample, double error) {
    const double windowNs = config_.windowSeconds * 1e9;
    const LineSnapshot own{h0_, p0_, slope_, intercept_};
    const bool isTrusted = trustedLine(Fit{slope_, intercept_});
    if (isTrusted || confirmsLastTrusted()) lastTrusted_ = TrustedLine{own, samples_.back().host};
    if (isTrusted && error > config_.hullLiftNs) return own;
    // With a Sync left out, the servo's own line is never trusted. The
    // line of the unqueued Syncs can do, but not just after the first
    // lock: it may be that of Syncs all held for about the same time
    std::optional<LineSnapshot> line;
    const double span = nanosBetween(samples_.back().host, samples_.front().host);
    if (unqueued_ && span >= kTrustedSpanFraction * windowNs) line = unqueued_->line;
    else if (!isTrusted && remembersTrustedLine(sample.host)) line = lastTrusted_->line;
    if (line && syncResidual(*line, sample) <= config_.hullLiftNs) line.reset();
    return line;
}

void Servo::endUpStepSuspicion() {
    for (const auto& s : upStep_->syncs) {
        if (s.counts && s.aboveNs > config_.upStepMinNs) loneAbove_.push_back(s.sample.host);
    }
    upStep_.reset();
}

void Servo::trackUpStep(const Sample& sample, double error) {
    if (config_.upStepSyncs == 0 || !lockedOnce_) return;
    const double windowNs = config_.windowSeconds * 1e9;
    while (!loneAbove_.empty() && nanosBetween(sample.host, loneAbove_.front()) > windowNs) loneAbove_.pop_front();
    // Once too old, it stays forgotten when the Sync interval gets longer,
    // which lost Syncs can do too: it is measured
    if (!remembersTrustedLine(samples_.back().host)) lastTrusted_.reset();
    constexpr size_t kMaxSyncs = 512;  // a flood of Syncs does not grow the list
    if (upStep_ && (upStep_->syncs.size() >= kMaxSyncs ||
                    nanosBetween(sample.host, upStep_->syncs.front().sample.host) > windowNs / 2.0)) {
        endUpStepSuspicion();
        lastTrusted_.reset();
    }
    if (!upStep_) {
        // Long after the newest Sync, a small error in the rate is a large
        // one in the line
        if (nanosBetween(sample.host, samples_.back().host) > config_.trustMaxGapFraction * windowNs) {
            lastTrusted_.reset();
            return;
        }
        const std::optional<LineSnapshot> line = lineBelow(sample, error);
        if (!line) return;
        upStep_ = UpStep{*line, {}, 0, 0, 0, false, std::nullopt};
    }
    UpStep& step = *upStep_;
    const double above = syncResidual(step.line, sample);
    // Syncs of one burst share their queueing, so they count once
    const auto last = std::find_if(step.syncs.rbegin(), step.syncs.rend(), [](const auto& s) { return s.counts; });
    const bool counts = last == step.syncs.rend() || nanosBetween(sample.host, last->sample.host) >= burstGapNs();
    step.syncs.push_back(UpStep::Counted{sample, above, counts});
    if (!counts) return;
    ++step.counted;
    if (above > config_.upStepMinNs) ++step.above;
    else if (std::fabs(above) <= config_.hullLiftNs) ++step.onLine;
    if (step.onLine >= 2 * (std::max<size_t>(step.above, 1) + 1)) {
        endUpStepSuspicion();
        return;
    }
    judgeUpStep();
}

void Servo::judgeUpStep() {
    UpStep& step = *upStep_;
    // The highest height that enough of them share. Unqueued Syncs lie there;
    // one above it alone is an early timestamp
    std::vector<double> heights;
    for (const auto& s : step.syncs) {
        if (s.counts && s.aboveNs > config_.upStepMinNs) heights.push_back(s.aboveNs);
    }
    step.heightNs = agreedHeight(heights);
    // After a change of rate, a Sync halfway through is half as high as one
    // at the end
    const uint64_t firstHost = step.syncs.front().sample.host;
    const double halfNs = nanosBetween(step.syncs.back().sample.host, firstHost) / 2.0;
    step.rising = !heights.empty() && std::none_of(step.syncs.begin(), step.syncs.end(), [&](const auto& s) {
        return nanosBetween(s.sample.host, firstHost) <= halfNs &&
               s.aboveNs >= config_.upStepEarlyFraction * heights.front();
    });
}

std::optional<double> Servo::agreedHeight(std::vector<double>& heights) const {
    std::sort(heights.begin(), heights.end(), std::greater<double>());
    const size_t others = config_.upStepPileSyncs - 1;
    for (size_t i = 0; i + others < heights.size(); ++i) {
        if (heights[i] - heights[i + others] <= config_.hullOutlierNs) return heights[i];
    }
    return std::nullopt;
}

bool Servo::upStepSuspected() const {
    if (!upStep_ || upStep_->rising) return false;
    // Where early timestamps are common, a few close together are no step
    const size_t early = std::max(loneAbove_.size(), unqueued_ ? unqueued_->early.size() : 0);
    const size_t needed = config_.upStepSyncs + early;
    return 2 * upStep_->above >= 2 * needed + upStep_->onLine &&
           static_cast<double>(upStep_->above) >= config_.upStepShare * static_cast<double>(upStep_->counted);
}

std::optional<Servo::UpStepWithDelays> Servo::startUpStepWithDelays(const Sample& sample, double error) const {
    const double windowNs = config_.windowSeconds * 1e9;
    // A line younger than that is often still tilted
    if (nanosBetween(samples_.back().host, samples_.front().host) < kTrustedSpanFraction * windowNs) return std::nullopt;
    if (nanosBetween(sample.host, samples_.back().host) > config_.trustMaxGapFraction * windowNs) return std::nullopt;
    LineSnapshot line{h0_, p0_, slope_, intercept_};
    if (upStep_ && syncResidual(upStep_->line, sample) > config_.hullLiftNs) line = upStep_->line;
    else if (error <= config_.hullLiftNs) return std::nullopt;
    const std::optional<UnqueuedDelays> before = unqueuedDelays(line, sample.host);
    if (!before) return std::nullopt;
    return UpStepWithDelays{UpStep{line, {}, 0, 0, 0, false, std::nullopt}, *before};
}

void Servo::trackUpStepWithDelays(const Sample& sample, double error) {
    // While the rate is held after a small step, the line is still settling
    if (config_.upDelaysNear == 0 || !lockedOnce_ || heldSlope_) return;
    const double windowNs = config_.windowSeconds * 1e9;
    if (upWithDelays_) {
        const auto& syncs = upWithDelays_->step.syncs;
        if (syncs.size() >= kMaxSmallDownSyncs ||
            nanosBetween(sample.host, syncs.back().sample.host) > config_.trustMaxGapFraction * windowNs ||
            nanosBetween(sample.host, syncs.front().sample.host) > windowNs / 2.0) {
            upWithDelays_.reset();
        }
    }
    if (!upWithDelays_) upWithDelays_ = startUpStepWithDelays(sample, error);
    if (!upWithDelays_) return;
    UpStep& step = upWithDelays_->step;
    const double above = syncResidual(step.line, sample);
    const auto last = std::find_if(step.syncs.rbegin(), step.syncs.rend(), [](const auto& s) { return s.counts; });
    const bool counts = last == step.syncs.rend() || nanosBetween(sample.host, last->sample.host) >= burstGapNs();
    step.syncs.push_back(UpStep::Counted{sample, above, counts});
    if (!counts) return;
    if (above > config_.upStepMinNs) ++step.above;
    else if (std::fabs(above) <= config_.hullLiftNs) ++step.onLine;
    if (step.onLine >= 2 * (std::max<size_t>(step.above, 1) + 1)) {
        upWithDelays_.reset();
        return;
    }
    if (step.above >= config_.upStepSyncs) judgeUpStepWithDelays();
}

void Servo::judgeUpStepWithDelays() {
    UpStep& step = upWithDelays_->step;
    const bool earlySyncs = !loneAbove_.empty() || (unqueued_ && !unqueued_->early.empty()) ||
                            std::any_of(samples_.begin(), samples_.end(), [](const Sample& s) { return s.outlier; });
    // The first Sync above the line may be an early one from before the step.
    // So try the next ones too
    constexpr size_t kMaxStarts = 8;
    size_t starts = 0;
    for (size_t i = 0; i < step.syncs.size() && starts < kMaxStarts && !step.heightNs; ++i) {
        if (!step.syncs[i].counts || step.syncs[i].aboveNs <= config_.hullLiftNs) continue;
        ++starts;
        step.heightNs = stepHeightFrom(i, earlySyncs);
    }
}

std::optional<double> Servo::stepHeightFrom(size_t first, bool earlySyncs) const {
    const std::vector<UpStep::Counted>& syncs = upWithDelays_->step.syncs;
    const double toleranceNs = config_.hullOutlierNs;
    const uint64_t firstNs = syncs[first].sample.host;
    const double halfNs = nanosBetween(syncs.back().sample.host, firstNs) / 2.0;
    std::vector<double> heights;
    size_t counted = 0, onLine = 0;
    double highestInFirstHalf = 0.0;
    for (size_t i = first; i < syncs.size(); ++i) {
        const UpStep::Counted& s = syncs[i];
        if (nanosBetween(s.sample.host, firstNs) <= halfNs) highestInFirstHalf = std::max(highestInFirstHalf, s.aboveNs);
        if (!s.counts) continue;
        ++counted;
        if (s.aboveNs > config_.upStepMinNs) heights.push_back(s.aboveNs);
        else if (std::fabs(s.aboveNs) <= config_.hullLiftNs) ++onLine;
    }
    if (2 * heights.size() < 2 * config_.upStepSyncs + onLine ||
        static_cast<double>(heights.size()) < config_.upStepShare * static_cast<double>(counted)) {
        return std::nullopt;
    }
    const std::optional<double> height = agreedHeight(heights);
    if (!height || highestInFirstHalf < config_.upStepEarlyFraction * *height) return std::nullopt;
    const std::ptrdiff_t allowed = earlySyncs ? 1 : 0;
    const auto higher = std::count_if(heights.begin(), heights.end(), [&](double h) { return h > *height + toleranceNs; });
    const auto between = std::count_if(syncs.begin(), syncs.begin() + static_cast<std::ptrdiff_t>(first), [&](const auto& s) {
        return s.counts && s.aboveNs > config_.hullLiftNs && s.aboveNs < *height - toleranceNs;
    });
    if (higher > allowed || between > allowed) return std::nullopt;
    const auto agrees = [&](const UpStep::Counted& s) { return s.counts && std::fabs(s.aboveNs - *height) <= toleranceNs; };
    const auto oldest = std::find_if(syncs.begin() + static_cast<std::ptrdiff_t>(first), syncs.end(), agrees);
    const auto newest = std::find_if(syncs.rbegin(), syncs.rend(), agrees);
    if (nanosBetween(newest->sample.host, oldest->sample.host) < config_.upDelaysSpanSeconds * 1e9) return std::nullopt;
    return delaysRoseBy(*height, firstNs) ? height : std::nullopt;
}

bool Servo::delaysRoseBy(double height, uint64_t sinceHostNs) const {
    const UnqueuedDelays& before = upWithDelays_->before;
    const double limit = before.residualNs + height - config_.hullOutlierNs;
    size_t sent = 0, low = 0, near = 0;
    for (const DelayPair& d : delays_) {
        if (nanosBetween(d.hostSend, sinceHostNs) < 0.0) continue;
        ++sent;
        const double r = delayResidual(upWithDelays_->step.line, d);
        if (r < limit) ++low;
        else if (r <= limit + 2.0 * config_.hullOutlierNs) ++near;
    }
    // Without a step, those since would lie as those from before do
    const auto end = std::lower_bound(before.all.begin(), before.all.end(), limit);
    const double expected = static_cast<double>(sent) * static_cast<double>(end - before.all.begin()) /
                            static_cast<double>(before.all.size());
    return expected >= config_.upDelaysExpected && static_cast<double>(low) <= config_.upDelaysLow * expected &&
           near >= config_.upDelaysNear;
}

void Servo::followUpStep(const UpStep& step) {
    const double height = *step.heightNs;
    // The first of those that agree on the height. One above the line before
    // it may be an early timestamp from before the step
    const auto first = std::find_if(step.syncs.begin(), step.syncs.end(), [this, height](const auto& s) {
        return s.counts && s.aboveNs <= height && s.aboveNs >= height - config_.hullOutlierNs;
    });
    std::vector<Sample> since;
    for (auto s = first; s != step.syncs.end(); ++s) {
        if (s->aboveNs > height + config_.hullOutlierNs) continue;  // an early timestamp
        since.push_back(Sample{s->sample.host, s->sample.master, false, s->aboveNs - height});
    }
    if (height > config_.positiveStepThresholdNs) {
        // A step that starts a new timeline, but whose Syncs never came three
        // in a row far enough above the line
        restart();
        for (Sample s : since) {
            s.arrivalNs = std::numeric_limits<double>::infinity();
            addSample(s);
        }
        return;
    }
    // Step detection compares Delay_Reqs from before with those after: move
    // the earlier ones up too, or they would hide a step down. When the step
    // came is not known: even a Sync at its height may be an early timestamp
    // from before it. An exchange from before the step that is not moved
    // reads low by the height, and the path delay follows it down. One from
    // after it that is moved reads high, as a queued one does. So move all
    for (DelayPair& d : delays_) d.masterReceive += static_cast<uint64_t>(std::llround(height));
    moveLine(step.line.slope, since, step.syncs.front().sample.host);
}

void Servo::moveLine(double slope, const std::vector<Sample>& since, uint64_t remeasureFromNs) {
    // A Delay_Req from before the step may have been measured again since, on
    // a line the step had lifted: it is measured again below too (#362)
    for (DelayPair& d : delays_) d.measuredAtNs = d.lastMeasuredAtNs;
    // The new Syncs are too few to give a rate. The old line gives it
    heldSlope_ = slope;
    keptRate_.reset();
    fallingFrom_.reset();
    samples_.assign(since.begin(), since.end());
    burstStart_ = samples_.back();
    predictionErrors_.clear();
    estimates_.clear();
    recent_.clear();
    downStep_.reset();
    upStep_.reset();
    upWithDelays_.reset();
    smallDown_.reset();
    lastTrusted_.reset();
    stepCandidates_.clear();
    heldSpike_.reset();
    gap_.reset();
    congestionRecoveryCooldown_ = 0;
    refit();
    // The Syncs off the old line may have moved it: those measured since the
    // first of them are measured again
    remeasureDelays(remeasureFromNs);
    updatePathDelay(false);
    estimates_.push_back(*estimate());
    judgeLock();
}

std::optional<Servo::UnqueuedDelays> Servo::unqueuedDelays(const LineSnapshot& line, uint64_t beforeHostNs) const {
    std::vector<double> residuals;
    for (const DelayPair& d : delays_) {
        if (nanosBetween(d.hostSend, beforeHostNs) < 0.0) residuals.push_back(delayResidual(line, d));
    }
    if (residuals.size() < config_.downStepBaselineDelays) return std::nullopt;
    std::sort(residuals.begin(), residuals.end());
    // One low one alone may be forged
    for (size_t i = 0; i + 1 < residuals.size(); ++i) {
        if (residuals[i + 1] - residuals[i] <= config_.hullOutlierNs) return UnqueuedDelays{residuals[i], residuals};
    }
    return std::nullopt;
}

std::optional<size_t> Servo::lastOnLine(const LineSnapshot& line) const {
    const double windowNs = config_.windowSeconds * 1e9;
    const uint64_t nowNs = samples_.back().host;
    size_t passed = 0;
    for (size_t i = samples_.size(); i-- > 0;) {
        // The first of a Sync and its repeats: when all carry the same send
        // time, the later ones are below the line by their spacing (#469)
        if (samples_[i].repeated) continue;
        if (nanosBetween(nowNs, samples_[i].host) > config_.smallDownWindows * windowNs) break;
        if (std::fabs(syncResidual(line, samples_[i])) <= config_.hullLiftNs) return i;
        if (++passed >= kMaxSmallDownSyncs || i == 0) break;
        if (nanosBetween(samples_[i].host, samples_[i - 1].host) > config_.trustMaxGapFraction * windowNs) break;
    }
    return std::nullopt;
}

std::optional<Servo::SmallDownStep> Servo::startSmallDownStep(const Sample& sample, double error) const {
    const double windowNs = config_.windowSeconds * 1e9;
    if (error >= -config_.hullLiftNs) return std::nullopt;
    if (nanosBetween(sample.host, samples_.back().host) > config_.trustMaxGapFraction * windowNs) return std::nullopt;
    LineSnapshot line{h0_, p0_, slope_, intercept_};
    std::optional<size_t> lastOn;
    const auto use = [&](const LineSnapshot& candidate) {
        if (syncResidual(candidate, sample) >= -config_.hullLiftNs) return false;
        lastOn = lastOnLine(candidate);
        if (lastOn) line = candidate;
        return lastOn.has_value();
    };
    // The same lines as in lineBelow
    const double span = nanosBetween(samples_.back().host, samples_.front().host);
    const bool found = (trustedLine(Fit{slope_, intercept_}) && use(line)) ||
                       (unqueued_ && span >= kTrustedSpanFraction * windowNs && use(unqueued_->line)) ||
                       (remembersTrustedLine(sample.host) && use(lastTrusted_->line));
    if (!found) return std::nullopt;
    const uint64_t lastOnNs = samples_[*lastOn].host;
    const std::optional<UnqueuedDelays> before = unqueuedDelays(line, lastOnNs);
    if (!before) return std::nullopt;
    const double burstNs = burstGapNs();
    size_t counted = 0, onLine = 0;
    std::vector<UpStep::Counted> since;
    std::optional<uint64_t> lastNs;  // the Syncs of one burst share their queueing: count one (#193)
    for (size_t i = 0; i < samples_.size(); ++i) {
        const Sample& s = samples_[i];
        const bool counts = !lastNs || nanosBetween(s.host, *lastNs) >= burstNs;
        if (counts) lastNs = s.host;
        const double above = syncResidual(line, s);
        if (i > *lastOn) {
            if (!s.repeated) since.push_back(UpStep::Counted{s, above, counts});
        } else if (counts) {
            ++counted;
            if (std::fabs(above) <= config_.hullLiftNs) ++onLine;
        }
    }
    return SmallDownStep{line, lastOnNs, static_cast<double>(onLine) / static_cast<double>(counted), *before,
                         unqueued_ && !unqueued_->early.empty(), std::move(since)};
}

void Servo::trackSmallDownStep(const Sample& sample, double error) {
    if (config_.smallDownDelays == 0 || !lockedOnce_) return;
    if (smallDown_) {
        const double windowNs = config_.windowSeconds * 1e9;
        const double gapNs = nanosBetween(sample.host, smallDown_->syncs.back().sample.host);
        if (smallDown_->syncs.size() >= kMaxSmallDownSyncs || gapNs > config_.trustMaxGapFraction * windowNs ||
            nanosBetween(sample.host, smallDown_->lastOnNs) > config_.smallDownWindows * windowNs ||
            std::fabs(syncResidual(smallDown_->line, sample)) <= config_.hullLiftNs) {
            smallDown_.reset();
        }
    }
    if (!smallDown_) smallDown_ = startSmallDownStep(sample, error);
    if (!smallDown_) return;
    std::vector<UpStep::Counted>& syncs = smallDown_->syncs;
    const auto last = std::find_if(syncs.rbegin(), syncs.rend(), [](const auto& s) { return s.counts; });
    const bool counts = last == syncs.rend() || nanosBetween(sample.host, last->sample.host) >= burstGapNs();
    syncs.push_back(UpStep::Counted{sample, syncResidual(smallDown_->line, sample), counts});
    judgeSmallDownStep();
}

size_t Servo::delaysMovedBy(double height, uint64_t sinceHostNs) const {
    const UnqueuedDelays& before = smallDown_->before;
    const double toleranceNs = config_.hullOutlierNs;
    size_t sent = 0, near = 0, below = 0;
    for (const DelayPair& d : delays_) {
        if (nanosBetween(d.hostSend, sinceHostNs) < 0.0) continue;
        ++sent;
        const double by = delayResidual(smallDown_->line, d) - before.residualNs;
        if (std::fabs(by - height) <= toleranceNs) ++near;
        if (by < -toleranceNs) ++below;
    }
    // Moved down by the step, those from before would lie as those since do
    const auto enough = [&](size_t count, double upToNs) {
        const auto end = std::upper_bound(before.all.begin(), before.all.end(), before.residualNs + upToNs);
        const double share = static_cast<double>(end - before.all.begin()) / static_cast<double>(before.all.size());
        return static_cast<double>(count) >= config_.smallDownDelayShare * share * static_cast<double>(sent);
    };
    return enough(near, toleranceNs) && enough(below, -height - toleranceNs) ? near : 0;
}

void Servo::judgeSmallDownStep() {
    SmallDownStep& step = *smallDown_;
    step.suspected = false;
    step.heightNs.reset();
    // Without a low Delay_Req there is nothing to look for. Most of the time
    // there is none
    const double lowNs = step.before.residualNs - config_.smallDownMinNs + config_.hullOutlierNs;
    if (std::none_of(delays_.begin(), delays_.end(), [&](const DelayPair& d) {
            return nanosBetween(d.hostSend, step.lastOnNs) > 0.0 && delayResidual(step.line, d) < lowNs;
        })) {
        return;
    }
    // When the step came is not known. Going back from the newest Sync, it may
    // have come after each one that is higher than all since. The earliest
    // such moment that passes is taken
    const double toleranceNs = config_.hullOutlierNs;
    const auto expected = [&step](size_t syncs) { return static_cast<double>(syncs) * step.onLineShare; };
    const bool earlySyncs = step.earlySyncs || !loneAbove_.empty() || (unqueued_ && !unqueued_->early.empty());
    double height = -std::numeric_limits<double>::infinity();
    size_t counted = 0, early = 0;
    for (size_t i = step.syncs.size(); i-- > 0;) {
        const UpStep::Counted& first = step.syncs[i];
        // Queueing never puts a Sync above the line, before the step or after
        // it, so this one is an early timestamp
        if (first.aboveNs > config_.hullLiftNs) continue;
        if (first.counts) ++counted;
        // One below it may be too, where they are about
        if (earlySyncs && counted > 1 && first.aboveNs > height + toleranceNs &&
            (early < config_.smallDownEarlySyncs ||
             static_cast<double>(early + 1) <= config_.upStepShare * static_cast<double>(counted))) {
            ++early;
            continue;
        }
        height = std::max(height, first.aboveNs);
        if (height > -config_.smallDownMinNs) return;
        if (i > 0 && step.syncs[i - 1].aboveNs <= height + toleranceNs) continue;
        if (expected(counted) < config_.smallDownExpected) continue;
        const uint64_t firstNs = first.sample.host;
        const double halfNs = nanosBetween(step.syncs.back().sample.host, firstNs) / 2.0;
        size_t pile = 0, newerPile = 0, falling = 0;
        for (size_t j = 0; j < step.syncs.size(); ++j) {
            const UpStep::Counted& s = step.syncs[j];
            if (!s.counts) continue;
            if (j < i) {
                if (s.aboveNs > height + toleranceNs && s.aboveNs < -config_.hullLiftNs) ++falling;
            } else if (std::fabs(s.aboveNs - height) <= toleranceNs) {
                ++pile;
                if (nanosBetween(s.sample.host, firstNs) >= halfNs) ++newerPile;
            }
        }
        if (pile < config_.smallDownPile || newerPile == 0) continue;
        if (expected(falling) > config_.smallDownFalling) continue;
        const size_t moved = delaysMovedBy(height, firstNs);
        if (moved > 0) step.suspected = true;
        if (moved >= config_.smallDownDelays) {
            step.heightNs = height;
            step.first = i;
        }
    }
}

void Servo::followSmallDownStep() {
    const SmallDownStep step = *smallDown_;
    const double height = *step.heightNs;
    const bool isLarge = height < -config_.downStepThresholdNs;
    std::vector<Sample> since;
    for (size_t i = step.first; i < step.syncs.size(); ++i) {
        const UpStep::Counted& s = step.syncs[i];
        if (s.aboveNs > height + config_.hullOutlierNs) continue;  // an early timestamp
        const double arrivalNs = isLarge ? std::numeric_limits<double>::infinity() : s.aboveNs - height;
        since.push_back(Sample{s.sample.host, s.sample.master, false, arrivalNs});
    }
    if (isLarge) {
        restart();
        for (const Sample& s : since) addSample(s);
        return;
    }
    // Move the Delay_Reqs that were surely sent before the step. One from
    // before it that is not moved reads high, as a queued one does. One from
    // after it that is moved would read low, and pull the path delay down
    const auto movedBy = static_cast<uint64_t>(std::llround(height));
    for (DelayPair& d : delays_) {
        if (nanosBetween(d.hostSend, step.lastOnNs) < 0.0) d.masterReceive += movedBy;
    }
    // From the last Sync on the old line: one sent just after that may be from
    // after the step, and was still measured against the old line
    moveLine(step.line.slope, since, step.lastOnNs);
}

void Servo::releaseSlope() {
    if (!heldSlope_) return;
    const double span = nanosBetween(samples_.back().host, samples_.front().host);
    const double windowNs = config_.windowSeconds * 1e9;
    if (span < kTrustedSpanFraction * windowNs) return;
    const double held = *heldSlope_;
    heldSlope_.reset();
    // Once they fill the window, take the rate they give, as on any other
    // line. Before that, only if they give a trusted line
    if (span < kFullWindowFraction * windowNs && !trustedLine(fitLine(samples_.size()))) heldSlope_ = held;
}

bool Servo::updatePathDelay(bool newExchange) {
    if (!haveLine_ || delays_.empty()) {
        return true;  // nothing to measure against yet
    }
    // t4 = E(t3) + 2 x delay + queueing: the least-queued exchange gives the
    // delay. A forged Delay_Resp can claim any t4 (#149), so a delay of zero
    // or less is never used, and on a long enough history an exchange that
    // would lower the path delay a lot is used only with another near it.
    // Queueing only adds delay, so genuine unqueued exchanges come in
    // company; a real fall in the path delay shows in the next exchange too
    const bool fix = lockedOnce_;
    std::vector<TwiceDelay>& twice = twiceDelays_;  // sized once, so no allocation per packet
    twice.clear();
    double newest = 0.0;
    for (size_t i = 0; i < delays_.size(); ++i) {
        DelayPair& d = delays_[i];
        newest = d.twiceDelay ? *d.twiceDelay : nanosBetween(d.masterReceive, p0_) - envelopeOffsetAt(d.hostSend);
        if (fix && !d.twiceDelay) {
            d.twiceDelay = newest;
            d.measuredAtNs = d.lastMeasuredAtNs = samples_.back().host;
        }
        if (newest > 0.0) twice.push_back(TwiceDelay{newest, i});
    }
    if (twice.empty()) return false;
    std::sort(twice.begin(), twice.end(),
              [](const TwiceDelay& a, const TwiceDelay& b) {
                  return a.value < b.value || (a.value == b.value && a.index < b.index);
              });
    const auto far = [this](double below, double above) {
        return delayFarBelow(below, above);
    };
    // Skip each lowest exchange that is alone: far below the next and below
    // the current path delay, and not confirmed. The path delay is taken as
    // it would be without a lone exchange's pull: against the lowered one, a
    // forged reply that was skipped could pass and be used outright, moving
    // it further
    // A mark holds only near the reading it was given for: measured again
    // against a raised line, a forged reply can read far lower
    const auto confirmed = [this, &far](const TwiceDelay& t) {
        const std::optional<double>& reading = delays_[t.index].confirmedTwiceDelay;
        return reading && !far(t.value, *reading);
    };
    size_t used = 0;
    if (twice.size() >= config_.delayIsolationHistory) {
        if (delayRemeasuredHigher_) {
            // The path delay may have come down on exchanges that read low
            // against a line that was too high, and now read higher. A forged
            // reply near it would pass and be used outright. Judge against the
            // lowest exchange that is not alone, if that is higher (#362)
            size_t paired = 0;
            while (paired + 1 < twice.size() && far(twice[paired].value, twice[paired + 1].value)) ++paired;
            if (paired + 1 < twice.size()) {
                lonePullNs_ = std::max(lonePullNs_, twice[paired].value / 2.0 - pathDelayNs_);
            }
        }
        const double unpulled = 2.0 * (pathDelayNs_ + lonePullNs_);
        while (used + 1 < twice.size() && !confirmed(twice[used]) &&
               far(twice[used].value, twice[used + 1].value) && far(twice[used].value, unpulled)) {
            ++used;
        }
        // The one used is confirmed with each exchange within the margin
        // above it, when there is one. On a busy path the next unqueued
        // exchange pairs with the last for only a few exchanges, while the
        // path delay is still falling at the capped rate: confirmed, it stays
        // used once the last leaves (#331). A skipped one is never confirmed.
        // Only once the delays are fixed (from the first lock): before that
        // each is re-measured against the newest line, so a pair then may
        // not be one against the line the servo locks on
        for (size_t j = used + 1; fix && j < twice.size() && !far(twice[used].value, twice[j].value); ++j) {
            DelayPair& low = delays_[twice[used].index];
            DelayPair& near = delays_[twice[j].index];
            low.confirmedTwiceDelay = twice[used].value;
            low.confirmedByHostSend = near.hostSend;
            near.confirmedTwiceDelay = twice[j].value;
            near.confirmedByHostSend = low.hostSend;
        }
    }
    delayRemeasuredHigher_ = false;
    // A skipped exchange may still lower the path delay by delayLonePullNs
    // from the one used (#314), so on a path where every queued exchange is
    // held at least Q, a lone unqueued one leaves it at most
    // Q / 2 - delayLonePullNs high, not Q / 2, until a second one comes. A
    // forged one far below moves it by delayLonePullNs and no more
    const double measured = std::max(twice.front().value, twice[used].value - 2.0 * config_.delayLonePullNs) / 2.0;
    lonePullNs_ = twice[used].value / 2.0 - measured;

    if (pathDelayFloorNs_) {
        // A new timeline of the same master: no lower than the last one's
        // until this one has locked with a history of its own
        pathDelayNs_ = std::max(*pathDelayFloorNs_, measured);
        if (lockedOnce_ && twice.size() >= config_.delayIsolationHistory) pathDelayFloorNs_.reset();
    } else if (!lockedOnce_ || measured >= pathDelayNs_) {
        pathDelayNs_ = measured;  // acquiring, or a rise: at once
    } else if (newExchange) {
        const double maxFall = (config_.delayMaxFallFraction * pathDelayNs_ + config_.delayMaxFallNs) *
                               secondsSincePreviousExchange();
        pathDelayNs_ = std::max(measured, pathDelayNs_ - maxFall);
    }
    return newest > 0.0 && newest >= twice[used].value;
}

double Servo::secondsSincePreviousExchange() const {
    // t3 is our own send time, so a forged Delay_Resp cannot stretch it
    if (delays_.size() < 2) return config_.delayMaxFallGapSeconds;
    const double seconds = nanosBetween(delays_.back().hostSend, delays_[delays_.size() - 2].hostSend) / 1e9;
    return std::clamp(seconds, 0.0, config_.delayMaxFallGapSeconds);
}

bool Servo::waitsAfterGap() const {
    if (!gapHolds() || !gap_->waits) return false;
    return (!gap_->reached && gap_->missed >= config_.gapMissSyncs) || gap_->above >= config_.gapAboveSyncs;
}

void Servo::judgeLock() {
    // A line that was held until it had to wait for the Syncs after a gap is
    // judged as still held once one of them has reached it
    const bool waits = waitsAfterGap();
    if (waits && (state_ == State::Locked || state_ == State::Holdover)) gap_->wasHeld = true;
    const bool heldAgain = !waits && gapHolds() && gap_->wasHeld && gap_->reached;
    if (heldAgain) gap_->wasHeld = false;

    const size_t rejected = static_cast<size_t>(std::count(rejected_.begin(), rejected_.end(), true));
    const bool consistent = !rejected_.empty() &&
        static_cast<double>(rejected) <= config_.maxRejectedFraction * static_cast<double>(rejected_.size());
    // After a small step settled() does not ask for a span, so cutShort() does
    const bool enough = settled() && !cutShort() && predictionErrors_.size() >= config_.lockHistory;

    bool predicts = false;
    if (enough) {
        // Enough recent Syncs land on the line: unqueued ones on a real
        // network do; scrambled timestamps only touch it now and then.
        // A line in holdover was locked and has not moved since (holdover
        // accepts no Syncs before this one), so it is judged as still held
        // (#242): the device clock follows it through holdover, and the
        // first Sync after a pause is often a delayed one
        const bool holding = state_ == State::Locked || state_ == State::Holdover || heldAgain;
        const double threshold = holding ? 2.0 * config_.lockThresholdNs : config_.lockThresholdNs;
        const size_t history = std::min(predictionErrors_.size(), holding ? config_.holdHistory : config_.lockHistory);
        const auto recent = predictionErrors_.end() - static_cast<std::ptrdiff_t>(history);
        const auto good = std::count_if(recent, predictionErrors_.end(),
                                        [threshold](double error) { return std::fabs(error) <= threshold; });
        const double fraction = holding ? config_.holdGoodFraction : config_.lockGoodFraction;
        predicts = static_cast<double>(good) >= fraction * static_cast<double>(history);
        if (!holding) predicts = predicts && agrees();
    }
    const bool plausible = std::fabs(slope_ - 1.0) <= config_.maxRateErrorPpm * 1e-6;
    // Syncs below the line alone may be receive queueing. Lock drops only
    // once a Delay_Req confirms the master's time moved down
    const bool steppedDown = downStepEvidence();
    // Syncs above a sound line are never queueing: while a step up is
    // suspected, the line is most likely the old time (#339). Nor do Syncs and
    // a Delay_Req move down together (#367)
    const bool smallStep = upStepSuspected() || (smallDown_ && smallDown_->suspected);
    transitionTo((enough && predicts && consistent && plausible && !steppedDown && !smallStep && !waits)
                     ? State::Locked
                     : State::Acquiring);
}

std::optional<Servo::Estimate> Servo::estimate() const {
    if (!haveLine_ || samples_.empty()) {
        return std::nullopt;
    }
    Estimate e;
    e.hostAnchorNs = samples_.back().host;
    const double offset = envelopeOffsetAt(e.hostAnchorNs) + pathDelayNs_;
    e.masterAnchorNs = p0_ + static_cast<uint64_t>(std::llround(offset));
    e.rate = slope_;
    return e;
}

} // namespace Ptp
} // namespace AES67
