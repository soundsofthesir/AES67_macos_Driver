/// @file PtpServo.cpp

#include "PtpServo.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <cstdio>

namespace AES67 {
namespace Ptp {

bool gTraceOutliers = false;  // temporary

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
    congestionRecoveryCooldown_ = 0;
    rejected_.clear();
    stepCandidates_.clear();
    heldSpike_.reset();
    haveLine_ = false;
    slope_ = 1.0;
    intercept_ = 0.0;
    pathDelayNs_ = 0.0;
    pathDelayFloorNs_.reset();
    lonePullNs_ = 0.0;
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
    pathDelayNs_ = pathDelayNs;
    pathDelayFloorNs_ = pathDelayNs;
    // The line and its Syncs are kept, so which of them are left out of the
    // hull (#337) is kept too: they were judged against this line, which
    // the path does not change
    // Step detection compared Syncs and Delay_Reqs of the old path
    recent_.clear();
    downStep_.reset();
    stepCandidates_.clear();
    heldSpike_.reset();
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
    if (gTraceOutliers) std::fprintf(stderr, "TRACE state %d -> %d at %.3f\n", int(state_), int(next), samples_.empty() ? 0.0 : samples_.back().host / 1e9);
    state_ = next;
    if (next == State::Locked && !lockedOnce_ && config_.tResnap) markOnTheLockedLine();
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
        const double intervalNs = syncIntervalNs_ ? std::max(*syncIntervalNs_, recentSyncGapNs())
            : nanosBetween(samples_.back().host, samples_.front().host) / static_cast<double>(samples_.size() - 1);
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

    if (haveLine_) {
        // How far this Sync is from where the line says it should be: zero
        // for an unqueued packet, negative by its queueing otherwise
        const double error = nanosBetween(sample.master, p0_) - envelopeOffsetAt(sample.host);
        recent_.push_back(RecentSync{sample, error, LineSnapshot{h0_, p0_, slope_, intercept_}});
        if (recent_.size() > std::max(config_.stepBiasSamples, config_.downStepSamples + 1)) recent_.pop_front();
        trackDownStep();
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
            stepCandidates_.push_back(sample);
            markRejected();
            if (stepCandidates_.size() >= config_.stepConfirmSamples) {
                const std::vector<Sample> confirmed = stepCandidates_;
                restart();
                for (const auto& s : confirmed) addSample(s);
            } else if (state_ != State::Holdover) {
                // A rejected Sync says nothing good about the line: holdover
                // ends on an accepted Sync (judged by the hold test, so a
                // held line that still predicts returns to Locked), a
                // confirmed step or the holdover time limit, not here
                judgeLock();
            }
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
    // Only a locked line is trusted to say a Sync came on it. Before that,
    // or after Locked is lost, every Sync may be judged
    arrived.arrivalNs = state_ == State::Locked && error ? *error : std::numeric_limits<double>::infinity();
    addSample(arrived);
}

void Servo::addSample(const Sample& sample) {
    samples_.push_back(sample);
    const auto window = static_cast<uint64_t>(config_.windowSeconds * 1e9);
    while (samples_.size() > 2 && sample.host - samples_.front().host > window) {
        samples_.pop_front();
    }
    refit();
    updatePathDelay(false);
    estimates_.push_back(*estimate());
    if (estimates_.size() > config_.lockHistory) estimates_.pop_front();
    judgeLock();
}

void Servo::refit() {
    h0_ = samples_.front().host;
    p0_ = samples_.front().master;
    haveLine_ = true;
    const Fit fit = fitLine(samples_.size());
    slope_ = fit.slope;
    intercept_ = fit.intercept;
    if (config_.hullOutlierNs > 0.0 && (!config_.tGate || lockedOnce_) && settled()) judgeOutliers();
}

Servo::Fit Servo::fitLine(size_t skip) {
    // Upper convex hull of (x, y) = (host - h0, master - p0), x increasing
    std::vector<HullPoint>& hull = hull_;
    hull.clear();
    double meanX = 0.0;
    size_t count = 0;
    for (size_t i = 0; i < samples_.size(); ++i) {
        if (i == skip || samples_[i].outlier) continue;
        const HullPoint p{nanosBetween(samples_[i].host, h0_), nanosBetween(samples_[i].master, p0_), i};
        meanX += p.x;
        ++count;
        while (hull.size() >= 2) {
            const HullPoint& o = hull[hull.size() - 2];
            const HullPoint& a = hull.back();
            // Drop `a` unless it lies strictly above the segment o -> p
            const long double cross = static_cast<long double>(a.x - o.x) * (p.y - o.y) -
                                      static_cast<long double>(a.y - o.y) * (p.x - o.x);
            if (cross >= 0) hull.pop_back();
            else break;
        }
        hull.push_back(p);
    }
    if (count == 0) return Fit{1.0, 0.0};
    meanX /= static_cast<double>(count);

    // The hull edge spanning the mean time is the line closest to the
    // samples on average while above all of them
    size_t edge = 0;
    while (edge + 2 < hull.size() && hull[edge + 1].x <= meanX) ++edge;
    if (hull.size() < 2 || hull[edge + 1].x == hull[edge].x) {
        return Fit{1.0, hull.back().y - hull.back().x};
    }
    double slope = (hull[edge + 1].y - hull[edge].y) / (hull[edge + 1].x - hull[edge].x);

    // A longer baseline where the hull allows: the chord between the
    // vertices nearest a quarter and three quarters of the way across (the
    // ends of the hull are the oldest and newest Syncs, queued or not)
    const double first = hull.front().x;
    const double span = hull.back().x - first;
    auto nearest = [&hull](double x) {
        size_t best = 0;
        for (size_t i = 1; i < hull.size(); ++i) {
            if (std::fabs(hull[i].x - x) < std::fabs(hull[best].x - x)) best = i;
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
        if (hull[top].x - hull[a].x < hull[b].x - hull[top].x) a = top;
        else b = top;
    }
    if (a + 1 < b && a > 0 && b + 1 < hull.size() && hull[b].x > hull[a].x) {
        slope = (hull[b].y - hull[a].y) / (hull[b].x - hull[a].x);
    }

    // At that slope, the line resting on the hull
    double intercept = hull.front().y - slope * hull.front().x;
    for (const auto& p : hull) intercept = std::max(intercept, p.y - slope * p.x);
    return Fit{slope, intercept};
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

double Servo::outlierToleranceNs(size_t index) const {
    // A candidate has no company at its height among its neighbours, so the
    // unqueued Syncs that pin the line without it are at least as far away
    // as the furthest of them. A small error in that line's slope moves it
    // at this Sync by that much more
    const auto [from, to] = neighbourRange(index);
    const double reachNs = std::max(nanosBetween(samples_[index].host, samples_[from].host),
                                    nanosBetween(samples_[to].host, samples_[index].host));
    return config_.hullOutlierNs + config_.hullSlopeErrorPpm * 1e-6 * reachNs;
}

size_t Servo::agreeingNeighbours(size_t index, const Fit& fit) const {
    // Neighbours, those left out too, within hullOutlierNs of its height: a
    // run of Syncs above the line, each alone when it came, supports itself
    const double height = residual(index, fit);
    const auto [from, to] = neighbourRange(index);
    size_t agreeing = 0;
    for (size_t j = from; j <= to; ++j) {
        if (j != index && std::fabs(residual(j, fit) - height) <= config_.hullOutlierNs) ++agreeing;
    }
    return agreeing;
}

bool Servo::restsOnUnqueuedSyncs(size_t skip, const Fit& fit) const {
    // Unqueued Syncs sit within a few microseconds of the line, and queued
    // ones spread out far below it. The top of a cloud of queued Syncs has
    // as many just below it as on it. A line on such a cloud is no reason
    // to leave a Sync out
    size_t near = 0;
    size_t onLine = 0;
    size_t justBelow = 0;
    for (size_t i = 0; i < samples_.size(); ++i) {
        if (i == skip || samples_[i].outlier) continue;
        const double r = residual(i, fit);
        if (r >= -config_.hullOutlierNs) ++near;
        if (r >= -config_.hullTightNs) {
            ++onLine;
        } else if (r >= -(config_.hullTightNs + config_.hullOutlierNs)) {
            ++justBelow;
        }
    }
    return near >= config_.hullLineSyncs &&
           static_cast<double>(onLine) >= config_.hullTightRatio * static_cast<double>(justBelow);
}

void Servo::updateNeighbourReach() {
    // Neighbours are those within a span of time, not a count of Syncs. When
    // the master's Syncs carry their interval, extra Syncs, forged or not, do
    // not narrow it
    const double intervalNs = syncIntervalNs_ ? std::max(*syncIntervalNs_, recentSyncGapNs()) : recentSyncGapNs();
    neighbourReachNs_ = config_.hullNeighbourSyncs * intervalNs;
}

void Servo::markOnTheLockedLine() {
    // The line has just been checked by locking on it. Syncs that came before
    // and lie on it count as having arrived on it, except a hull vertex alone
    // at its height: that may be an early timestamp holding the line up
    updateNeighbourReach();
    const Fit line{slope_, intercept_};
    for (size_t i = 0; i < samples_.size(); ++i) {
        Sample& s = samples_[i];
        if (!std::isinf(s.arrivalNs)) continue;
        const double r = residual(i, line);
        if (std::fabs(r) > config_.hullOutlierNs) continue;
        const bool vertex = std::any_of(hull_.begin(), hull_.end(), [i](const HullPoint& h) { return h.index == i; });
        if (vertex && agreeingNeighbours(i, line) < config_.hullSupportSyncs) continue;
        s.arrivalNs = r;
    }
}

void Servo::judgeOutliers() {
    updateNeighbourReach();
    // Syncs left out that now have company at their height come back: the
    // line follows a small step up once its unqueued Syncs gather, however
    // sparse they are
    bool readmitted = false;
    const Fit before{slope_, intercept_};
    for (size_t i = 0; i < samples_.size(); ++i) {
        if (config_.tReadmit && samples_[i].outlier && agreeingNeighbours(i, before) >= config_.hullSupportSyncs) {
            if (gTraceOutliers) std::fprintf(stderr, "TRACE back t=%.3f r=%.1f\n", samples_[i].host / 1e9, residual(i, before) / 1e3);
            samples_[i].outlier = false;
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
    // Each vertex that arrived above the line and has no company at its
    // height is refitted without. It leaves the hull if it is well above
    // that line and the line rests on enough Syncs. A few refits per Sync
    // at most
    constexpr size_t kMaxRefits = 4;
    size_t refits = 0;
    while (refits < kMaxRefits) {
        const Fit current{slope_, intercept_};
        outlierCandidates_.clear();
        for (const HullPoint& v : hull_) {
            // Only a Sync that arrived above the line as it stood: one that
            // came on the line is never left out, however many sit below it
            if ((config_.tSnapshot == 0 || (config_.tSnapshot == 1 ? samples_[v.index].arrivalNs > config_.hullOutlierNs : std::fabs(samples_[v.index].arrivalNs) > config_.hullOutlierNs)) &&
                agreeingNeighbours(v.index, current) < config_.hullSupportSyncs) {
                outlierCandidates_.push_back(Outlier{residual(v.index, current), v.index});
            }
        }
        if (gTraceOutliers && refits == 0 && samples_.back().arrivalNs > 150000.0) {
            const size_t n = samples_.size() - 1;
            bool vertex = false;
            for (const HullPoint& v : hull_) vertex = vertex || v.index == n;
            std::fprintf(stderr, "TRACE new t=%.3f arr=%.1f r=%.1f vertex=%d agree=%zu cands=%zu\n", samples_[n].host / 1e9,
                         samples_[n].arrivalNs / 1e3, residual(n, current) / 1e3, int(vertex), agreeingNeighbours(n, current),
                         outlierCandidates_.size());
            if (vertex) {
                const Fit w = fitLine(n);
                std::fprintf(stderr, "TRACE   without r'=%.1f tol=%.1f agree'=%zu rests=%d\n", residual(n, w) / 1e3,
                             outlierToleranceNs(n) / 1e3, agreeingNeighbours(n, w), int(restsOnUnqueuedSyncs(n, w)));
                fitLine(samples_.size());
            }
        }
        // The newest first: a Sync is judged when it arrives, however many
        // older candidates were kept before it
        std::sort(outlierCandidates_.begin(), outlierCandidates_.end(),
                  [this](const Outlier& a, const Outlier& b) { return config_.tNewest ? a.index > b.index : a.residual > b.residual; });
        bool dropped = false;
        for (const Outlier& candidate : outlierCandidates_) {
            if (refits++ == kMaxRefits) break;
            const Fit without = fitLine(candidate.index);  // replaces hull_
            if (residual(candidate.index, without) <= outlierToleranceNs(candidate.index)) {
                if (gTraceOutliers && nanosBetween(samples_[candidate.index].master, p0_) -
                                              (slope_ * nanosBetween(samples_[candidate.index].host, h0_)) > -1e18 &&
                    samples_[candidate.index].arrivalNs > 150000.0) {
                    std::fprintf(stderr, "TRACE kept t=%.3f now=%.3f arr=%.1f r'=%.1f; rests on:", samples_[candidate.index].host / 1e9,
                                 samples_.back().host / 1e9, samples_[candidate.index].arrivalNs / 1e3,
                                 residual(candidate.index, without) / 1e3);
                    for (const HullPoint& h : hull_) {
                        if (residual(h.index, without) > -5000.0) {
                            std::fprintf(stderr, " [t=%.3f arr=%.1f]", samples_[h.index].host / 1e9, samples_[h.index].arrivalNs / 1e3);
                        }
                    }
                    std::fprintf(stderr, "\n");
                }
                continue;
            }
            if (agreeingNeighbours(candidate.index, without) >= config_.hullSupportSyncs) continue;
            if (!restsOnUnqueuedSyncs(candidate.index, without)) continue;
            if (gTraceOutliers) {
                std::fprintf(stderr, "TRACE out t=%.3f now=%.3f r=%.1f r'=%.1f arr=%.1f state=%d slope=%.3f slope'=%.3f\n",
                             samples_[candidate.index].host / 1e9, samples_.back().host / 1e9, candidate.residual / 1e3,
                             residual(candidate.index, without) / 1e3, samples_[candidate.index].arrivalNs / 1e3,
                             int(state_), (current.slope - 1) * 1e6, (without.slope - 1) * 1e6);
            }
            samples_[candidate.index].outlier = true;
            slope_ = without.slope;
            intercept_ = without.intercept;
            dropped = true;
            break;  // hull_ is the hull without it: judge the new line's vertices
        }
        if (config_.tTogether && !dropped && outlierCandidates_.size() >= 2) dropped = dropTogether();
        if (!dropped) return;
    }
}

bool Servo::dropTogether() {
    // Two lone Syncs above the line can hold it up for each other: without
    // either one, the line rests on the other. Refit without all of them;
    // each that is well above that line and still alone leaves the hull
    for (const Outlier& candidate : outlierCandidates_) samples_[candidate.index].outlier = true;
    const Fit without = fitLine(samples_.size());
    for (const Outlier& candidate : outlierCandidates_) samples_[candidate.index].outlier = false;
    if (!restsOnUnqueuedSyncs(samples_.size(), without)) return false;
    bool dropped = false;
    for (const Outlier& candidate : outlierCandidates_) {
        if (residual(candidate.index, without) > outlierToleranceNs(candidate.index) &&
            agreeingNeighbours(candidate.index, without) < config_.hullSupportSyncs) {
            if (gTraceOutliers) {
                std::fprintf(stderr, "TRACE together t=%.3f now=%.3f r'=%.1f arr=%.1f state=%d slope'=%.3f\n",
                             samples_[candidate.index].host / 1e9, samples_.back().host / 1e9,
                             residual(candidate.index, without) / 1e3, samples_[candidate.index].arrivalNs / 1e3,
                             int(state_), (without.slope - 1) * 1e6);
            }
            samples_[candidate.index].outlier = true;
            dropped = true;
        }
    }
    if (!dropped) return false;
    const Fit fit = fitLine(samples_.size());
    slope_ = fit.slope;
    intercept_ = fit.intercept;
    return true;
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

double Servo::recentSyncGapNs() const {
    // Up to the latest 15 gaps; with an even count the upper middle one is taken
    std::array<double, 15> gaps{};
    if (samples_.size() < 2) return 0.0;
    size_t count = 0;
    for (size_t i = samples_.size() - 1; i > 0 && count < gaps.size(); --i) {
        gaps[count++] = nanosBetween(samples_[i].host, samples_[i - 1].host);
    }
    if (count == 0) return 0.0;
    const auto middle = gaps.begin() + static_cast<std::ptrdiff_t>(count / 2);
    std::nth_element(gaps.begin(), middle, gaps.begin() + static_cast<std::ptrdiff_t>(count));
    return *middle;
}

bool Servo::settled() const {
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
        if (fix && !d.twiceDelay) d.twiceDelay = newest;
        if (newest > 0.0) twice.push_back(TwiceDelay{newest, i});
    }
    if (twice.empty()) return false;
    std::sort(twice.begin(), twice.end(),
              [](const TwiceDelay& a, const TwiceDelay& b) {
                  return a.value < b.value || (a.value == b.value && a.index < b.index);
              });
    const auto far = [this](double below, double above) {
        return above - below > config_.delayIsolationFraction * above + config_.delayIsolationNs;
    };
    // Skip each lowest exchange that is alone: far below the next and below
    // the current path delay, and not confirmed. The path delay is taken as
    // it would be without a lone exchange's pull: against the lowered one, a
    // forged reply that was skipped could pass and be used outright, moving
    // it further
    size_t used = 0;
    if (twice.size() >= config_.delayIsolationHistory) {
        const double unpulled = 2.0 * (pathDelayNs_ + lonePullNs_);
        while (used + 1 < twice.size() && !delays_[twice[used].index].confirmed &&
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
            delays_[twice[used].index].confirmed = true;
            delays_[twice[j].index].confirmed = true;
        }
    }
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

void Servo::judgeLock() {
    const size_t rejected = static_cast<size_t>(std::count(rejected_.begin(), rejected_.end(), true));
    const bool consistent = !rejected_.empty() &&
        static_cast<double>(rejected) <= config_.maxRejectedFraction * static_cast<double>(rejected_.size());
    const bool enough = settled() && predictionErrors_.size() >= config_.lockHistory;

    bool predicts = false;
    if (enough) {
        // Enough recent Syncs land on the line: unqueued ones on a real
        // network do; scrambled timestamps only touch it now and then.
        // A line in holdover was locked and has not moved since (holdover
        // accepts no Syncs before this one), so it is judged as still held
        // (#242): the device clock follows it through holdover, and the
        // first Sync after a pause is often a delayed one
        const bool holding = state_ == State::Locked || state_ == State::Holdover;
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
    transitionTo((enough && predicts && consistent && plausible && !steppedDown) ? State::Locked : State::Acquiring);
}

std::optional<Servo::Estimate> Servo::estimate() const {
    if (!haveLine_ || samples_.empty()) {
        return std::nullopt;
    }
    Estimate e;
    e.hostAnchorNs = samples_.back().host;
    e.masterAnchorNs = p0_ + static_cast<uint64_t>(std::llround(envelopeOffsetAt(e.hostAnchorNs) + pathDelayNs_));
    e.rate = slope_;
    return e;
}

} // namespace Ptp
} // namespace AES67
