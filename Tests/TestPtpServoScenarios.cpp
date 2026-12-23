//
// TestPtpServoScenarios.cpp
// AES67 macOS Driver
// The PTP servo on the networks it will meet: busy switches, lost packets,
// an asymmetric path, a grandmaster that jumps or is replaced. Each scenario
// runs 5 minutes of virtual time with three seeds (a few with one) and measures:
//   - restarts: new timelines the servo starts after the first minute, and
//     in it
//   - locked: the share of time the servo reports Locked
//   - wrong while locked: how long it reports Locked while its phase is
//     off by more than the servo's lock threshold (100 us)
//   - worst while locked: the furthest its phase is off while it reports Locked
//   - final phase and rate error
//   - the time of the first lock, if within the first minute
// A change to the servo that helps one scenario must not break another, so
// every servo change runs all of them.
// A scenario in which the master goes quiet also records the servo's states
// through the outage: Locked, Holdover, then Locked again, and nothing else.
//
// Every scenario has limits the servo must meet. A scenario with a known gap
// also names its issue and a target: its limits are what the servo does
// today, so a change can't make it worse, and the test says when a change
// meets the target, so the target can become the limits.
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

using namespace PtpServoSim;

namespace {

constexpr double kWarmupSeconds = 60.0;
constexpr double kEventSeconds = 120.0;  // when a scenario's event (a jump, a new master) happens
constexpr double kEndSeconds = 360.0;
constexpr double kSampleSeconds = 0.125;
constexpr double kPathDelaySettledUs = 20.0;
constexpr uint32_t kSeeds[] = {11, 12, 13};
const double kLonePullUs = Servo::Config{}.delayLonePullNs / 1000.0;
// A jump is confirmed by stepConfirmSamples Syncs, 0.375 s at 8 Sync/s and
// 3 s at 1 Sync/s: the servo can't know sooner, so it may stay Locked on the
// old time that long, plus one measurement
double confirmSeconds(double syncHz) {
    return static_cast<double>(Servo::Config{}.stepConfirmSamples) / syncHz + kSampleSeconds;
}
// A jump down looks like queueing until a Delay_Req sent after it comes
// back: up to one Delay_Req interval (1 s here) plus a Sync
double downJumpSeconds(double syncHz) { return 1.0 + 1.0 / syncHz; }

struct Limits {
    uint32_t minRestarts{0};
    uint32_t maxRestarts{0};
    uint32_t maxWarmupRestarts{std::numeric_limits<uint32_t>::max()};  // in the first minute
    double minLockedFraction{0.9};
    double maxWrongWhileLockedSeconds{0.0};
    double maxWorstWhileLockedUs{std::numeric_limits<double>::infinity()};  // most bound only the time over 100 us
    double maxFinalPhaseUs{30.0};
    double maxFinalRatePpm{1.0};
    // From this time on (0: off), the furthest the phase may be off while Locked
    double settledFromSeconds{0.0};
    double maxWorstSettledUs{std::numeric_limits<double>::infinity()};
    // The first minute, from the first lock: how long Locked and over 100 us off
    double maxWrongInWarmupSeconds{std::numeric_limits<double>::infinity()};
    // How long after kEventSeconds the path delay may be over kPathDelaySettledUs off
    double maxPathDelaySettleSeconds{std::numeric_limits<double>::infinity()};
};

struct KnownGap {
    std::string issue;
    Limits target;
};

struct Scenario {
    std::string name;
    double syncHz{8.0};
    double delayReqHz{1.0};  // 0: the master never answers Delay_Reqs
    Network network;
    Forgery forgery;
    NoisyDelayResps noisyDelayResps{};
    std::function<void(Master&)> event;  // applied at kEventSeconds, if set
    std::function<void(Network&)> pathEvent{};  // likewise
    Limits limits;
    double expectedPhaseBiasUs{0.0};  // a phase offset PTP cannot see (an asymmetric path)
    std::optional<KnownGap> gap;
    std::vector<uint32_t> moreSeeds{};  // run as well as kSeeds: seeds that once went wrong
    bool carriesInterval{true};  // with bursts: the Syncs carry their interval, as the receiver passes on
    bool oneSeed{false};  // only the first of kSeeds, to save time: every seed gives about the same
};

struct Result {
    uint32_t restarts{0};
    uint32_t warmupRestarts{0};
    double lockedFraction{0.0};
    double worstWhileLockedUs{0.0};
    double worstSettledUs{0.0};  // the furthest off while Locked from the limits' settledFromSeconds
    double wrongWhileLockedSeconds{0.0};
    double finalPhaseUs{0.0};
    double finalRatePpm{0.0};
    double wrongInWarmupSeconds{0.0};  // as wrongWhileLockedSeconds, in the warmup
    // How long after kEventSeconds the path delay is last over
    // kPathDelaySettledUs from the true one
    double pathDelaySettleSeconds{0.0};
    double firstLockSeconds{-1.0};  // -1: not within the warmup
    // With an outage: the states the servo went through from the outage
    // until it was Locked again after Holdover, each change once
    std::vector<Servo::State> outagePath;
};

// #279: a locked servo holds over while the master is quiet, and the first
// Sync back returns it to Locked without passing through Acquiring
const std::vector<Servo::State> kHeldOverPath{Servo::State::Locked, Servo::State::Holdover, Servo::State::Locked};

const char* stateName(Servo::State state) {
    switch (state) {
    case Servo::State::Acquiring: return "Acquiring";
    case Servo::State::Locked: return "Locked";
    case Servo::State::Holdover: return "Holdover";
    }
    return "?";
}

std::string pathText(const std::vector<Servo::State>& path) {
    std::string text;
    for (const Servo::State state : path) text += (text.empty() ? "" : ", ") + std::string(stateName(state));
    return text.empty() ? "nothing" : text;
}

Result run(const Scenario& s, uint32_t seed) {
    Result r;
    Simulation sim(Master{}, s.network, s.syncHz, seed);
    sim.delayReqHz = s.delayReqHz;
    sim.forgery = s.forgery;
    sim.noisyDelayResps = s.noisyDelayResps;
    const bool bursts = s.network.bursts.everySeconds > 0;
    if (bursts && s.carriesInterval) sim.logSyncInterval = static_cast<int8_t>(std::lround(-std::log2(s.syncHz)));
    const double lockThresholdUs = Servo::Config{}.lockThresholdNs / 1000.0;
    // Stepped through, which exchanges the same packets as one call
    for (double t = kSampleSeconds; t <= kWarmupSeconds; t += kSampleSeconds) {
        sim.runUntil(t);
        if (bursts) sim.servo.tick(sim.nowNs());
        const Run m = sim.measure();
        if (m.state != Servo::State::Locked) continue;
        if (r.firstLockSeconds < 0) r.firstLockSeconds = t;
        if (std::fabs(m.phaseErrorNs / 1000.0 - s.expectedPhaseBiasUs) > lockThresholdUs) {
            r.wrongInWarmupSeconds += kSampleSeconds;
        }
    }
    sim.runUntil(kWarmupSeconds);
    const uint32_t startGeneration = sim.measure().generation;
    r.warmupRestarts = startGeneration - 1;
    int samples = 0;
    int locked = 0;
    bool eventDone = false;
    bool pathEventDone = false;
    const bool outage = s.network.outageSeconds > 0;
    bool outagePathDone = false;
    for (double t = kWarmupSeconds + kSampleSeconds; t <= kEndSeconds; t += kSampleSeconds) {
        if (s.event && !eventDone && t >= kEventSeconds) {
            s.event(sim.master());
            eventDone = true;
        }
        if (s.pathEvent && !pathEventDone && t >= kEventSeconds) {
            s.pathEvent(sim.network());
            pathEventDone = true;
        }
        sim.runUntil(t);
        // The receiver ticks the servo; only an outage or a gap needs it
        // here, and ticking only then leaves every other scenario as it was
        if (outage || bursts) sim.servo.tick(sim.nowNs());
        const Run m = sim.measure();
        if (outage && !outagePathDone && t >= s.network.outageStartSeconds) {
            if (r.outagePath.empty() || r.outagePath.back() != m.state) r.outagePath.push_back(m.state);
            const auto held = std::find(r.outagePath.begin(), r.outagePath.end(), Servo::State::Holdover);
            outagePathDone = held != r.outagePath.end() && r.outagePath.back() == Servo::State::Locked;
        }
        ++samples;
        if (t >= kEventSeconds &&
            std::fabs(m.pathDelayNs - sim.network().delayNs) / 1000.0 > kPathDelaySettledUs) {
            r.pathDelaySettleSeconds = t + kSampleSeconds - kEventSeconds;
        }
        if (m.state == Servo::State::Locked) {
            ++locked;
            const double offUs = std::fabs(m.phaseErrorNs / 1000.0 - s.expectedPhaseBiasUs);
            r.worstWhileLockedUs = std::max(r.worstWhileLockedUs, offUs);
            if (s.limits.settledFromSeconds > 0 && t >= s.limits.settledFromSeconds) {
                r.worstSettledUs = std::max(r.worstSettledUs, offUs);
            }
            if (offUs > lockThresholdUs) r.wrongWhileLockedSeconds += kSampleSeconds;
        }
    }
    const Run end = sim.measure();
    r.restarts = end.generation - startGeneration;
    r.lockedFraction = static_cast<double>(locked) / samples;
    r.finalPhaseUs = std::fabs(end.phaseErrorNs / 1000.0 - s.expectedPhaseBiasUs);
    r.finalRatePpm = std::fabs(end.rateErrorPpm);
    return r;
}

std::vector<std::string> failures(const Result& r, const Limits& l) {
    std::vector<std::string> f;
    char buf[160];
    if (!r.outagePath.empty() && r.outagePath != kHeldOverPath) {
        f.emplace_back("through the outage went " + pathText(r.outagePath) + ", expected " + pathText(kHeldOverPath));
    }
    if (r.restarts < l.minRestarts || r.restarts > l.maxRestarts) {
        std::snprintf(buf, sizeof buf, "%u restarts, expected %u to %u", r.restarts, l.minRestarts, l.maxRestarts);
        f.emplace_back(buf);
    }
    if (r.warmupRestarts > l.maxWarmupRestarts) {
        std::snprintf(buf, sizeof buf, "%u restarts in the first minute, expected at most %u", r.warmupRestarts,
                      l.maxWarmupRestarts);
        f.emplace_back(buf);
    }
    if (r.lockedFraction < l.minLockedFraction) {
        std::snprintf(buf, sizeof buf, "locked %.0f%% of the time, needs %.0f%%", 100 * r.lockedFraction,
                      100 * l.minLockedFraction);
        f.emplace_back(buf);
    }
    if (r.wrongWhileLockedSeconds > l.maxWrongWhileLockedSeconds) {
        std::snprintf(buf, sizeof buf, "Locked but over 100 us off for %.3f s (worst %.0f us), limit %.3f s",
                      r.wrongWhileLockedSeconds, r.worstWhileLockedUs, l.maxWrongWhileLockedSeconds);
        f.emplace_back(buf);
    }
    if (r.wrongInWarmupSeconds > l.maxWrongInWarmupSeconds) {
        std::snprintf(buf, sizeof buf, "Locked but over 100 us off for %.3f s of the first minute, limit %.3f s",
                      r.wrongInWarmupSeconds, l.maxWrongInWarmupSeconds);
        f.emplace_back(buf);
    }
    if (r.pathDelaySettleSeconds > l.maxPathDelaySettleSeconds) {
        std::snprintf(buf, sizeof buf, "path delay over %.0f us off until %.3f s after the event, limit %.0f s",
                      kPathDelaySettledUs, r.pathDelaySettleSeconds, l.maxPathDelaySettleSeconds);
        f.emplace_back(buf);
    }
    if (r.worstWhileLockedUs > l.maxWorstWhileLockedUs) {
        std::snprintf(buf, sizeof buf, "Locked but off by up to %.1f us, limit %.0f us", r.worstWhileLockedUs,
                      l.maxWorstWhileLockedUs);
        f.emplace_back(buf);
    }
    if (l.settledFromSeconds > 0 && r.worstSettledUs > l.maxWorstSettledUs) {
        std::snprintf(buf, sizeof buf, "Locked but off by up to %.1f us from %.0f s, limit %.0f us", r.worstSettledUs,
                      l.settledFromSeconds, l.maxWorstSettledUs);
        f.emplace_back(buf);
    }
    if (r.finalPhaseUs > l.maxFinalPhaseUs) {
        std::snprintf(buf, sizeof buf, "final phase off by %.1f us, limit %.0f us", r.finalPhaseUs, l.maxFinalPhaseUs);
        f.emplace_back(buf);
    }
    if (r.finalRatePpm > l.maxFinalRatePpm) {
        std::snprintf(buf, sizeof buf, "final rate off by %.2f ppm, limit %.1f ppm", r.finalRatePpm,
                      l.maxFinalRatePpm);
        f.emplace_back(buf);
    }
    return f;
}

Network congested(double minMs, double maxMs, double seconds, bool syncOnly = false,
                  double startSeconds = kWarmupSeconds + 10.0) {
    Network n;
    n.congestion.startSeconds = startSeconds;
    n.congestion.everySeconds = 20.0;
    n.congestion.seconds = seconds;
    n.congestion.minNs = minMs * 1e6;
    n.congestion.maxNs = maxMs * 1e6;
    n.congestion.syncOnly = syncOnly;
    return n;
}

// The servo follows a jump with one new timeline, and is Locked on the old
// time only until the jump is confirmed
Limits followsJump(double syncHz = 8.0) {
    Limits l;
    l.minRestarts = 1;
    l.maxRestarts = 1;
    l.minLockedFraction = 0.8;
    l.maxWrongWhileLockedSeconds = confirmSeconds(syncHz);
    return l;
}

Scenario jump(double stepMs, double syncHz = 8.0) {
    Scenario s;
    char name[64];
    if (syncHz == 8.0) std::snprintf(name, sizeof name, "master jumps %+g ms", stepMs);
    else std::snprintf(name, sizeof name, "master jumps %+g ms, %g Sync/s", stepMs, syncHz);
    s.name = name;
    s.syncHz = syncHz;
    const auto stepNs = static_cast<int64_t>(stepMs * 1e6);
    s.event = [stepNs](Master& m) { m.stepNs = stepNs; };
    s.limits = followsJump(syncHz);
    return s;
}

// #138, #226: a small jump down is told apart from queueing by the next
// Delay_Req, so it may stay Locked on the old time longer than a jump up
// (and, at a slow Sync rate, as long as the Syncs take to confirm it)
Scenario smallDownJump(double stepMs, double syncHz = 8.0) {
    Scenario s = jump(stepMs, syncHz);
    s.limits.maxWrongWhileLockedSeconds = std::max(downJumpSeconds(syncHz), confirmSeconds(syncHz));
    return s;
}

// #339: a step up under positiveStepThresholdNs starts no new timeline. Over
// upStepMinNs, the servo stops being Locked once enough Syncs lie above a
// line it trusts, and follows the step once enough of them agree. The limit,
// lockedSeconds, is how long it stays Locked on the old time at the worst of
// the seeds here, rounded up; the target is the time that confirms a larger
// step. The queued Syncs after a small step lie below the old line or near
// it, so it takes more Syncs to see. At about 1 in 50 of 2320 other seeds
// at 1 Sync/s the step is missed or seen late, and the servo stays Locked on
// the old time for 20 to 94 s
Scenario smallUpJump(double stepMs, double syncHz, double lockedSeconds) {
    Scenario s = jump(stepMs, syncHz);
    s.limits.minRestarts = 0;
    s.limits.maxRestarts = 0;
    Limits target = s.limits;
    s.limits.maxWrongWhileLockedSeconds = lockedSeconds;
    if (lockedSeconds > target.maxWrongWhileLockedSeconds) s.gap = KnownGap{"#339", target};
    return s;
}

// #367: a small step down is followed once three Delay_Reqs have moved with the
// Syncs. About one in five here is unqueued, so that takes several seconds.
// lockedSeconds limits how long the servo stays Locked on the old time. Before
// this, it was up to 94 s
Scenario verySmallDownJump(double stepMs, double syncHz, double lockedSeconds) {
    Scenario s = jump(stepMs, syncHz);
    s.limits.minRestarts = 0;
    s.limits.maxRestarts = 0;
    s.limits.maxWrongWhileLockedSeconds = lockedSeconds;
    return s;
}

std::vector<Scenario> scenarios() {
    std::vector<Scenario> all;

    for (double hz : {1.0, 8.0, 16.0}) {
        Scenario s;
        s.name = "quiet network, " + std::to_string(static_cast<int>(hz)) + " Sync/s";
        s.syncHz = hz;
        // #337 review: on seed 2020 the line is tilted for a while after the
        // first lock. Code that followed small steps up took that for one,
        // and was Locked up to 161 us off for 43 s, with nothing wrong on
        // the network
        if (hz == 1.0) s.moreSeeds = {2020};
        all.push_back(s);
    }

    // A busy switch or Wi-Fi link: every packet held up for a few seconds,
    // every 20 s, from after the first lock. Nothing about the master
    // changed, so nothing may restart
    struct Busy { double minMs, maxMs, seconds; bool syncOnly; };
    for (const Busy b : {Busy{0.6, 1.5, 3, false}, Busy{1.2, 2.0, 2, false}, Busy{1.5, 3.0, 2, false},
                         Busy{1.5, 3.0, 5, false}, Busy{3.0, 5.0, 2, false}, Busy{1.5, 3.0, 2, true}}) {
        Scenario s;
        char name[96];
        std::snprintf(name, sizeof name, "%s held %g-%g ms for %g s every 20 s", b.syncOnly ? "Syncs" : "all packets",
                      b.minMs, b.maxMs, b.seconds);
        s.name = name;
        s.network = congested(b.minMs, b.maxMs, b.seconds, b.syncOnly);
        all.push_back(s);
    }

    {
        // #213: the first line is fitted to queued Syncs. A path delay
        // measured against it must not be kept, or the servo reports Locked
        // about one path delay off
        Scenario s;
        s.name = "starts while all packets are held 1.5-3 ms for 5 s every 20 s";
        s.network = congested(1.5, 3.0, 5, false, 0.0);
        all.push_back(s);
    }

    {
        // #192: a Sync can only land above the line by a broken timestamp,
        // or by the line catching up. One in 40 here is timestamped 1-5 ms
        // early. On a settled line one more than 0.5 ms above is a step
        // candidate and rejected. While the line is young, or catching up
        // after congestion, a step up is not judged, and before #192 a lone
        // early Sync then went onto the hull and lifted the line for a whole
        // window (locked 14% of the time, 10 restarts). Held until the next
        // Sync, it is dropped. An early Sync that lands less than 0.5 ms above
        // the line (on a queued one) went onto the hull and left the servo
        // Locked over 100 us off for 5.3 s; since #337 it leaves the hull
        Scenario s;
        s.name = "all packets held 1.5-3 ms for 2 s every 20 s, 1 Sync in 40 timestamped 1-5 ms early";
        s.network = congested(1.5, 3.0, 2, false);
        s.network.spikeFraction = 1.0 / 40;
        all.push_back(s);
    }

    // #337: early timestamps that land less than 0.5 ms above the line are
    // neither step candidates nor held (#192), and went onto the hull. One
    // in 40 here is 0.2-1 ms early, on a quiet network, during congestion
    // and at 1 Sync/s. Those well above the line the unqueued Syncs lie on
    // leave the hull, and so does each that is alone among the Syncs around it.
    // TestPtpServoEarlySyncs has them from before the first lock
    for (const bool busy : {false, true}) {
        Scenario s;
        s.name = busy ? "all packets held 1.5-3 ms for 2 s every 20 s, 1 Sync in 40 timestamped 0.2-1 ms early"
                      : "1 Sync in 40 timestamped 0.2-1 ms early";
        if (busy) s.network = congested(1.5, 3.0, 2, false);
        s.network.spikeFraction = 1.0 / 40;
        s.network.spikeMinNs = 0.2e6;
        s.network.spikeMaxNs = 1e6;
        all.push_back(s);
    }
    {
        Scenario s;
        s.name = "1 Sync in 40 timestamped 0.2-1 ms early, 1 Sync/s";
        s.syncHz = 1.0;
        s.network.spikeFraction = 1.0 / 40;
        s.network.spikeMinNs = 0.2e6;
        s.network.spikeMaxNs = 1e6;
        all.push_back(s);
    }

    for (double loss : {0.05, 0.3}) {
        Scenario s;
        s.name = std::to_string(static_cast<int>(loss * 100)) + "% of packets lost";
        s.network.lossFraction = loss;
        all.push_back(s);
    }

    {
        // PTP assumes the path is symmetric; half the difference shows as a
        // constant phase offset, which is all the servo may be off by
        Scenario s;
        s.name = "Syncs take 200 us longer than Delay_Reqs";
        s.network.asymmetryNs = 200000.0;
        s.expectedPhaseBiasUs = -100.0;
        all.push_back(s);
    }

    all.push_back(jump(+20));
    all.push_back(jump(-20));
    for (double ms : {+1.0, +3.0}) all.push_back(jump(ms));
    for (double ms : {-1.0, -3.0}) all.push_back(smallDownJump(ms));
    // #337, #339: a step up under positiveStepThresholdNs, on a busy and a
    // sparse path. One of 0.1 ms is under upStepMinNs: the line rests on the
    // first unqueued Sync after it at once (hullMinLiftNs)
    all.push_back(smallUpJump(+0.1, 8.0, 0.0));
    all.push_back(smallUpJump(+0.3, 8.0, 2.0));
    all.push_back(smallUpJump(+0.1, 1.0, 0.125));
    all.push_back(smallUpJump(+0.3, 1.0, 7.0));
    {
        Scenario s = smallUpJump(+0.3, 8.0, 2.0);
        s.name += ", 5% of Syncs unqueued";
        s.network.cleanFraction = 0.05;
        all.push_back(s);
    }
    all.push_back(verySmallDownJump(-0.3, 8.0, 8.0));
    all.push_back(verySmallDownJump(-0.3, 1.0, 30.0));
    // #229: at 1 Sync/s the new timeline has few Syncs when it could first
    // lock, so its line is still moving
    for (double ms : {+20.0, -20.0, +1.0}) all.push_back(jump(ms, 1.0));
    all.push_back(smallDownJump(-1.0, 1.0));

    // #145: Syncs held over the 10 ms step threshold by nearly the same
    // amount each time look like a step down. Nothing about the master
    // changed, so nothing may restart
    struct Held { double minMs, maxMs, seconds; bool syncOnly; };
    for (const Held h : {Held{12.0, 12.5, 0.5, false}, Held{20.0, 20.3, 2, false}, Held{20.0, 20.3, 2, true},
                         Held{15.0, 25.0, 3, false}}) {
        Scenario s;
        char name[96];
        std::snprintf(name, sizeof name, "%s held %g-%g ms for %g s every 20 s",
                      h.syncOnly ? "Syncs" : "all packets", h.minMs, h.maxMs, h.seconds);
        s.name = name;
        s.network = congested(h.minMs, h.maxMs, h.seconds, h.syncOnly);
        all.push_back(s);
    }
    {
        // One long excursion: the servo may lose lock while no Sync is
        // clean, but must not follow the queue as if it were the master
        Scenario s;
        s.name = "all packets held 20-20.3 ms for 20 s, once";
        s.network = congested(20.0, 20.3, 20, false, kEventSeconds);
        s.network.congestion.everySeconds = 1e9;
        s.limits.minLockedFraction = 0.85;
        all.push_back(s);
    }
    // #145: a real jump on a path whose delay varies by more than 1 ms from
    // one Sync to the next still has to be followed
    for (double ms : {+20.0, -20.0, +1000.0, -1000.0}) {
        Scenario s = jump(ms);
        s.name += ", path jitter 3 ms";
        s.network.jitterNs = 3e6;
        all.push_back(s);
    }

    // #236: a master that never answers Delay_Reqs leaves only the Syncs to
    // tell a jump down from queueing. The path delay is never measured
    // either, so the phase is off by it (300 us), and is judged against
    // that. Queueing ends with the Syncs back on the line, before they could
    // confirm a jump down, so nothing may restart
    const double unmeasuredPathDelayUs = -Network{}.delayNs / 1000.0;
    struct Alone { double minMs, maxMs, seconds; };
    for (const Alone h : {Alone{12.0, 12.5, 0.5}, Alone{20.0, 20.3, 2}, Alone{15.0, 25.0, 3}}) {
        Scenario s;
        char name[96];
        std::snprintf(name, sizeof name, "no Delay_Resp, Syncs held %g-%g ms for %g s every 20 s", h.minMs, h.maxMs,
                      h.seconds);
        s.name = name;
        s.delayReqHz = 0;
        s.network = congested(h.minMs, h.maxMs, h.seconds);
        s.expectedPhaseBiasUs = unmeasuredPathDelayUs;
        all.push_back(s);
    }

    // #236: a real jump with no Delay_Resp is still followed. A jump down
    // is held as queueing until its Syncs have stayed below the line for
    // syncOnlyStepDownSeconds, then confirmed, so the servo stays Locked on
    // the old time that long (plus one Sync for timestamp noise)
    for (double ms : {+20.0, -20.0}) {
        Scenario s = jump(ms);
        s.name = "no Delay_Resp, " + s.name;
        s.delayReqHz = 0;
        s.expectedPhaseBiasUs = unmeasuredPathDelayUs;
        if (ms < 0) {
            s.limits.maxWrongWhileLockedSeconds =
                Servo::Config{}.syncOnlyStepDownSeconds + confirmSeconds(s.syncHz) + 1.0 / s.syncHz;
        }
        all.push_back(s);
    }

    // #242, #279: the master goes quiet for 5 s. The servo holds over, then
    // the first Sync back returns it to Locked on the same timeline, never
    // Acquiring. In the second, every Sync from 3 s before the outage to 2 s
    // after it is 120-180 us late: within the hold threshold (200 us), but
    // none within the acquisition threshold (100 us), so a held line judged
    // as if acquiring would fall to Acquiring on the first Sync back
    {
        Scenario s;
        s.name = "the master goes quiet for 5 s";
        s.network.outageStartSeconds = kEventSeconds;
        s.network.outageSeconds = 5.0;
        all.push_back(s);
        s.name = "the master goes quiet for 5 s, Syncs around it 120-180 us late";
        s.network.congestion = congested(0.12, 0.18, 10, true, kEventSeconds - 3.0).congestion;
        s.network.congestion.everySeconds = 1e9;
        all.push_back(s);
    }

    {
        // #149: a host copying the master's identity answers one Delay_Req
        // in 100 first, claiming a 30 us path delay. The path delay comes from
        // the last 64 exchanges, so each forged one is alone among them. One
        // forged reply moves the path delay by at most the larger of
        // delayLonePullNs (50 us) and half the isolation margin (35 us at
        // 300 us) while it is in the history (#314): 50 us here, plus 15 us
        Scenario s;
        s.name = "every 100th Delay_Resp forged with a 30 us path delay";
        s.forgery.every = 100;
        s.limits.maxWorstWhileLockedUs = kLonePullUs + 15.0;
        s.limits.maxFinalPhaseUs = kLonePullUs + 15.0;
        all.push_back(s);
        // The worst claim: just below the isolation margin once the path
        // delay is 50 us lower, which could pass that check and be used
        // outright (77.5 us)
        s.name = "every 100th Delay_Resp forged with a 222.5 us path delay";
        s.forgery.oneWayNs = 222500.0;
        all.push_back(s);
    }

    {
        // #149: a busy path toward the master, where few Delay_Reqs go
        // unqueued and the rest are held 150-500 us. The path delay may be up
        // to half that floor high (75 us) while no unqueued exchange is in the
        // history, as with a plain minimum; the check on a lone low exchange
        // must not hold it there once one is
        Scenario s;
        s.name = "Delay_Reqs 5% unqueued, the rest held 150-500 us";
        s.network.delayReqCleanFraction = 0.05;
        s.network.delayReqQueueFloorNs = 150000.0;
        s.limits.maxFinalPhaseUs = 80.0;
        // With no unqueued exchange in the history nothing can do better than
        // half the floor (75 us), so the bound is that plus 20 us
        s.limits.maxWorstWhileLockedUs = 95.0;
        all.push_back(s);
    }

    {
        // #314: a busier path still, every queued Delay_Req held 240 us or
        // more. The first unqueued one comes at the 40th exchange (40 s, after
        // lock but inside the 60 s warmup, so the path delay half the floor
        // high before it is not measured); then one every 60, so from then on
        // the history always holds one. Alone among them, it may lower the
        // path delay to delayLonePullNs (50 us) below the least-queued of the
        // rest, so the phase stays within half the floor less that (70 us),
        // plus 20 us, until the second comes at the 100th exchange. The two
        // share the history for 4 exchanges; the path delay comes down at the
        // capped rate, about 10 us a second, and here is within the isolation
        // margin of them by the time the older leaves, so it stays down even
        // without #331. Settled by 120 s, within 30 us
        Scenario s;
        s.name = "Delay_Reqs 1 in 60 unqueued, the rest held 240-500 us";
        s.network.delayReqQueueFloorNs = 240000.0;
        s.network.delayReqCleanFirst = 40;
        s.network.delayReqCleanEvery = 60;
        s.limits.maxWorstWhileLockedUs = 240.0 / 2 - kLonePullUs + 20.0;
        s.limits.settledFromSeconds = 120.0;
        s.limits.maxWorstSettledUs = 30.0;
        all.push_back(s);
    }

    {
        // #331: the same with every queued Delay_Req held 320 us or more.
        // Half the floor less delayLonePullNs is 110 us, over the 100 us lock
        // threshold. From the first unqueued exchange (40 s) to the second
        // (100 s) the phase stays within that, plus 20 us, and is wrong while
        // Locked from the end of the 60 s warmup to the second (40 s) and
        // 5 s at most of the capped fall that follows. 4 exchanges are too
        // few for the path delay to come within the isolation margin before
        // the older one leaves: before #331 the newer was then judged alone,
        // the path delay went back up, and it was wrong while Locked to the
        // end. The newer stays confirmed now, so it comes down and stays
        // down. The
        // stretch before the second unqueued exchange is left: a genuine lone
        // exchange can't be told from a forged reply, so doing better there
        // needs authenticated Delay_Resps (#312)
        Scenario s;
        s.name = "Delay_Reqs 1 in 60 unqueued, the rest held 320-500 us";
        s.network.delayReqQueueFloorNs = 320000.0;
        s.network.delayReqCleanFirst = 40;
        s.network.delayReqCleanEvery = 60;
        s.limits.maxWorstWhileLockedUs = 320.0 / 2 - kLonePullUs + 20.0;
        s.limits.maxWrongWhileLockedSeconds = 100.0 - kWarmupSeconds + 5.0;
        s.limits.settledFromSeconds = 120.0;
        s.limits.maxWorstSettledUs = 30.0;
        Limits target = s.limits;
        target.maxWrongWhileLockedSeconds = 0.0;
        s.gap = KnownGap{"#312", target};
        all.push_back(s);
    }

    // #193: Syncs that do not come one interval apart
    using Cause = SyncBursts::Cause;
    const auto addBursts = [&all](const char* name, double hz, const SyncBursts& bursts, double minLocked,
                                  double wrongSeconds = 0.0, double wrongInWarmupSeconds = 0.0,
                                  const std::vector<uint32_t>& moreSeeds = {}) {
        Scenario s;
        s.name = name;
        s.syncHz = hz;
        s.moreSeeds = moreSeeds;
        s.network.bursts = bursts;
        s.limits.minLockedFraction = minLocked;
        s.limits.maxWrongWhileLockedSeconds = wrongSeconds;
        s.limits.maxWrongInWarmupSeconds = wrongInWarmupSeconds;
        all.push_back(s);
    };
    // The network holds the Syncs of a few seconds and delivers them at once,
    // or the master stalls and then sends them all. The servo holds over
    // while it hears nothing for longer than its timeout, so it is Locked
    // less of the time. The burst itself does no harm: late Syncs are below
    // the line, and the last one is on time
    addBursts("Syncs held 1 s every 10 s, then 8 at once", 8, {0, 10, 1, Cause::HeldByNetwork}, 0.9);
    addBursts("Syncs held 4 s every 20 s, then 4 at once, 1 Sync/s", 1, {0, 20, 4, Cause::HeldByNetwork}, 0.85);
    addBursts("the master stalls 3 s every 20 s, then sends 24 Syncs at once", 8, {0, 20, 3, Cause::MasterStalled},
              0.85);
    // Nothing for a while, and no burst after it. Few Syncs are then left in
    // the window, and without those from before the gap the first ones back
    // can tilt the line (#342): these extra seeds were then Locked and over
    // 100 us off for 3 to 19 s. Those over 45000 were so for 1 to 21 s before
    // the gap was left out of the way across the window
    addBursts("no Syncs for 5 s every 20 s", 8, {5, 20, 5, Cause::Dropped}, 0.75);
    addBursts("no Syncs for 10 s every 20 s, 1 Sync/s", 1, {5, 20, 10, Cause::Dropped}, 0.5, 0, 0, {5010, 5028});
    addBursts("no Syncs for 30 s every 60 s, 1 Sync/s", 1, {60, 60, 30, Cause::Dropped}, 0.4, 0, 0, {45120, 45126});
    addBursts("no Syncs for 55 s every 120 s", 8, {60, 120, 55, Cause::Dropped}, 0.4, 0, 0, {5028, 45038});
    addBursts("no Syncs for 55 s every 120 s, 1 Sync/s", 1, {60, 120, 55, Cause::Dropped}, 0.4, 0, 0,
              {5034, 5035, 45008, 45155});
    {
        // 8 of 9 Syncs come late, up to 1 s. The line rests on the latest of
        // them, and the on-time Syncs are rejected. The servo can't do better
        // than not report Locked, and the rejected Syncs of a burst each have
        // to count against it for that
        addBursts("Syncs held 1 s every 1.125 s", 8, {0, 1.125, 1, Cause::HeldByNetwork}, 0.0);
        all.back().limits.maxFinalPhaseUs = std::numeric_limits<double>::infinity();
        all.back().limits.maxFinalRatePpm = std::numeric_limits<double>::infinity();
    }
    // The master sends each Sync 4 times in quick succession. Before #341 a
    // line through the first burst took its rate from timestamp noise, and
    // the next bursts started new timelines, up to 48 in the first minute on
    // 200 other seeds. And 4 bursts gave the 16 estimates it takes to lock,
    // so at 1 Sync/s the servo could lock over 100 us off. Now a burst counts
    // as one Sync for both, whether the Syncs carry their interval or not
    const auto sentFourTimes = [](double hz) { return SyncBursts{0, 1.0 / hz, 0.01, Cause::MasterStalled, 3}; };
    for (const bool carried : {true, false}) {
        addBursts("each Sync sent 4 times, 1 Sync/s", 1, sentFourTimes(1), 0.9);
        if (!carried) all.back().name += ", no interval carried";
        all.back().carriesInterval = carried;
        all.back().limits.maxWarmupRestarts = 0;
    }
    // A jump then starts one new timeline, confirmed by three bursts. One
    // confirmed by three Syncs of the same burst has a line with a slope made
    // of timestamp noise, and the next bursts start more timelines
    const auto addJump = [&](Scenario s) {
        s.name += ", each Sync sent 4 times";
        s.network.bursts = sentFourTimes(s.syncHz);
        s.limits.maxWrongInWarmupSeconds = 0.0;
        s.limits.maxWarmupRestarts = 0;
        all.push_back(s);
    };
    for (const double ms : {+20.0, -20.0, +1.0}) addJump(jump(ms, 1.0));
    addJump(smallDownJump(-1.0, 1.0));
    // One at 8 Sync/s: 32 Syncs a second take most of a minute under the
    // thread sanitizer
    addJump(jump(+1.0));

    // #194: noisy Delay_Resps while Locked. A run every 80 s, so that one has
    // left the 64-exchange history before the next comes. t4 holds the path
    // delay twice, so a reply 400 us low claims a path delay 200 us low
    const auto noisy = [](const char* name, unsigned count, double minUs, double maxUs, double worstUs) {
        Scenario s;
        s.name = name;
        s.noisyDelayResps = {kEventSeconds + 0.25, 80.0, count, minUs * 1000.0, maxUs * 1000.0};
        s.limits.maxWorstWhileLockedUs = worstUs;
        return s;
    };
    // One low reply moves the path delay by delayLonePullNs at most (#314),
    // also when it is the first after a gap
    all.push_back(noisy("one Delay_Resp 400 us low every 80 s", 1, -400, -400, kLonePullUs + 15.0));
    all.push_back(noisy("the master goes quiet for 5 s, the first Delay_Resp back 400 us low", 1, -400, -400,
                        kLonePullUs + 15.0));
    all.back().network.outageStartSeconds = kEventSeconds;
    all.back().network.outageSeconds = 5.0;
    all.back().noisyDelayResps.startSeconds = kEventSeconds + 5.25;
    // High ones look like queueing, and a lower one is always in the history
    all.push_back(noisy("4 Delay_Resps in a row 0.2-5 ms high every 80 s", 4, 200, 5000, 15.0));
    // Low ones within the isolation margin of each other are used outright,
    // as a real fall of the path delay is. So the path delay can follow a run
    // as far as it claims: 100 us here, the lock threshold
    all.push_back(noisy("4 Delay_Resps in a row up to 200 us either way every 80 s", 4, -200, 200, 105.0));
    // Known gap: a run that claims more. The servo is Locked over 100 us off
    // until the run leaves the history. Letting replies support each other
    // only when they are 4 exchanges apart closes it for runs of 4. Some real
    // falls are then followed later, and some small steps up (#339) sooner.
    // Authentication (#312) helps only if the replies are forged, not if our
    // own send times (t3) are late or the line is off
    for (const bool random : {true, false}) {
        Scenario s = noisy(random ? "4 Delay_Resps in a row up to 400 us either way every 80 s"
                                  : "4 Delay_Resps in a row 400 us low every 80 s",
                           4, -400, random ? 400 : -400, kLonePullUs + 15.0);
        Limits target = s.limits;
        // Two random ones near each other by chance are still used, so the
        // target for those is the lock threshold, as above
        if (random) target.maxWorstWhileLockedUs = 105.0;
        s.limits.maxWorstWhileLockedUs = 205.0;
        s.limits.maxWrongWhileLockedSeconds = random ? 55.0 : 155.0;
        s.oneSeed = !random;
        s.gap = KnownGap{"#312", target};
        all.push_back(s);
    }
    {
        // Known gap: one low reply before the first lock. The path delay is
        // the plain minimum until the history holds 32 exchanges, enough to
        // call the reply alone. That is at 32 s. From then on the reply moves
        // the path delay by delayLonePullNs at most. Before #362 it was used
        // until it left the history, at 66 s: it was near the path delay it
        // had set, and that counted for it. One that
        // comes just after the first lock, while the history is still short,
        // also counts: at 8.5 s it put the servo over 100 us off for 3 to 7 s
        // at most seeds
        Scenario s = noisy("one Delay_Resp 400 us low at 2.5 s, before the first lock", 1, -400, -400,
                           kLonePullUs + 15.0);
        s.noisyDelayResps.startSeconds = 2.25;
        s.noisyDelayResps.everySeconds = 1e9;
        s.limits.maxWrongInWarmupSeconds = 0.0;
        const Limits target = s.limits;
        s.limits.maxWrongInWarmupSeconds = 25.0;
        s.oneSeed = true;
        s.gap = KnownGap{"#312", target};
        all.push_back(s);
    }
    // #194: a real change of the path delay is followed, both ways. The Syncs
    // and the Delay_Reqs from before it take a window and a history to leave,
    // and the servo stays Locked meanwhile, except for about 27 s at +200 us.
    // The limits are what it does today at the worst of these three seeds,
    // rounded up to the next 5 s. They catch a change that follows these much
    // later, not one that is slower at a few other seeds
    // At -200 us the Syncs come in above the line, as after a small step up
    // (#339), and the line follows them within a few Syncs. The path delay
    // falls at a capped rate, so the phase stays off until it has caught up.
    // At 8 Sync/s the servo is Locked again after about 2 s, and then over
    // 100 us off for about 14 s. At 1 Sync/s the 16 Syncs it takes to lock
    // mostly last until the path delay is close, and are over a tenth of the
    // run with the time before
    struct PathChange { double us, hz, wrongSeconds, settleSeconds, minLocked{0.9}; };
    for (const PathChange c : {PathChange{-80, 8, 0, 95}, PathChange{+80, 8, 0, 95}, PathChange{-200, 8, 15, 40},
                               PathChange{+200, 8, 35, 100}, PathChange{-200, 1, 0, 45, 0.8}}) {
        Scenario s;
        char name[96];
        std::snprintf(name, sizeof name, "the path delay changes %+g us, %g Sync/s", c.us, c.hz);
        s.name = name;
        s.syncHz = c.hz;
        s.pathEvent = [c](Network& n) { n.delayNs += c.us * 1000.0; };
        s.limits.maxWrongWhileLockedSeconds = c.wrongSeconds;
        s.limits.maxPathDelaySettleSeconds = c.settleSeconds;
        s.limits.minLockedFraction = c.minLocked;
        all.push_back(s);
    }

    {
        Scenario s;
        s.name = "a different grandmaster takes over";
        s.event = [](Master& m) {
            m.epochNs = kWingEpochNs;
            m.skewPpm = -30.0;
        };
        s.limits = followsJump();
        all.push_back(s);
    }
    return all;
}

}  // namespace

// With no arguments, every scenario with the seeds above, as CI runs it. With
// a first and a last seed, every scenario with those, to see how the servo
// does on seeds nobody tuned it to. That takes minutes under a sanitizer
int main(int argc, char** argv) {
    std::vector<uint32_t> chosenSeeds;
    if (argc == 3) {
        const unsigned long last = std::strtoul(argv[2], nullptr, 10);
        for (unsigned long seed = std::strtoul(argv[1], nullptr, 10); seed <= last; ++seed) {
            chosenSeeds.push_back(static_cast<uint32_t>(seed));
        }
    }
    int passed = 0;
    int failed = 0;
    int gapsOpen = 0;
    for (const Scenario& s : scenarios()) {
        std::printf("%s%s\n", s.name.c_str(), s.gap ? (" (known gap " + s.gap->issue + ")").c_str() : "");
        std::vector<uint32_t> seeds = chosenSeeds;
        if (seeds.empty()) {
            seeds.assign(std::begin(kSeeds), s.oneSeed ? std::begin(kSeeds) + 1 : std::end(kSeeds));
            seeds.insert(seeds.end(), s.moreSeeds.begin(), s.moreSeeds.end());
        }
        bool meetsLimits = true;
        bool meetsTarget = true;
        for (uint32_t seed : seeds) {
            const Result r = run(s, seed);
            std::printf("  seed %u: %u restarts, locked %.0f%%, wrong while locked %.3f s (worst %.1f us), "
                        "final %.1f us, %.3f ppm, first lock %.3f s, in the first minute wrong %.3f s, "
                        "%u restarts\n",
                        seed, r.restarts, 100 * r.lockedFraction, r.wrongWhileLockedSeconds, r.worstWhileLockedUs,
                        r.finalPhaseUs, r.finalRatePpm, r.firstLockSeconds, r.wrongInWarmupSeconds, r.warmupRestarts);
            if (s.pathEvent) {
                std::printf("  seed %u: path delay within %.0f us from %.3f s after the event\n", seed,
                            kPathDelaySettledUs, r.pathDelaySettleSeconds);
            }
            if (s.limits.settledFromSeconds > 0) {
                std::printf("  seed %u: worst while locked from %.0f s %.1f us\n", seed, s.limits.settledFromSeconds,
                            r.worstSettledUs);
            }
            for (const std::string& f : failures(r, s.limits)) {
                meetsLimits = false;
                std::fprintf(stderr, "  FAIL: %s, seed %u: %s\n", s.name.c_str(), seed, f.c_str());
            }
            if (s.gap && !failures(r, s.gap->target).empty()) meetsTarget = false;
        }
        ++(meetsLimits ? passed : failed);
        if (s.gap) {
            if (meetsTarget) {
                std::printf("  NOTE: meets the target for %s; make the target this scenario's limits\n",
                            s.gap->issue.c_str());
            } else {
                ++gapsOpen;
            }
        }
    }
    std::printf("\nPTP servo scenarios: %d passed, %d failed, %d known gaps open\n", passed, failed, gapsOpen);
    return failed == 0 ? 0 : 1;
}
