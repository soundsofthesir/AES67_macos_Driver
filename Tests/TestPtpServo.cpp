//
// TestPtpServo.cpp
// AES67 macOS Driver
// The PTP servo: from Sync and Delay_Req timestamps to a model of the
// master's clock in host time. A simulated master with a skewed clock, a
// network delay and positive jitter (queueing only ever delays) checks the
// plan's exit targets: frequency lock within about 30 s and phase settled
// within about 2 minutes at 1 Sync per second. Every timestamp also carries
// +/-5 us of noise either way, as kernel timestamps do. Deterministic (fixed
// seeds).
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <utility>

// Counts every allocation in this program, so a test can check that a code
// path makes none
namespace {
std::size_t allocations = 0;
}

void* operator new(std::size_t size) {
    ++allocations;
    if (void* p = std::malloc(size != 0 ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace AES67::Ptp;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

using namespace PtpServoSim;

void testLocksAtOneSyncPerSecond() {
    std::cout << "1 Sync/s, +50 ppm, 0.5 ms jitter: frequency in 30 s, phase in 2 min" << std::endl;
    Simulation sim(Master{}, Network{}, 1.0);
    sim.runUntil(30);
    const Run at30 = sim.measure();
    std::cout << "  30 s: rate error " << at30.rateErrorPpm << " ppm" << std::endl;
    CHECK(std::fabs(at30.rateErrorPpm) < 0.5, "frequency within 0.5 ppm by 30 s (" << at30.rateErrorPpm << ")");
    sim.runUntil(120);
    const Run at120 = sim.measure();
    std::cout << "  120 s: phase error " << at120.phaseErrorNs / 1000 << " us, path delay "
              << at120.pathDelayNs / 1000 << " us" << std::endl;
    CHECK(std::fabs(at120.phaseErrorNs) < 20000, "phase within 20 us by 2 min (" << at120.phaseErrorNs << " ns)");
    CHECK(at120.state == Servo::State::Locked, "locked by 2 min");
    CHECK(std::fabs(at120.pathDelayNs - 300000) < 5000, "path delay within 5 us of 300 us (" << at120.pathDelayNs << ")");
}

void testFasterSyncLocksSooner() {
    std::cout << "8 Sync/s: phase settled within 30 s" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 2);
    sim.runUntil(30);
    const Run r = sim.measure();
    CHECK(std::fabs(r.phaseErrorNs) < 20000 && r.state == Servo::State::Locked,
          "locked with phase within 20 us (" << r.phaseErrorNs << " ns)");
}

void testEpochsAndSkews() {
    std::cout << "Any epoch and skew: TAI and a console's power-on time, -100 to +100 ppm" << std::endl;
    for (uint64_t epoch : {kTaiEpochNs, kWingEpochNs}) {
        for (double skew : {-100.0, 0.0, 100.0}) {
            Master m;
            m.epochNs = epoch;
            m.skewPpm = skew;
            Simulation sim(m, Network{}, 4.0, 3);
            sim.runUntil(90);
            const Run r = sim.measure();
            CHECK(std::fabs(r.phaseErrorNs) < 20000 && std::fabs(r.rateErrorPpm) < 0.5,
                  (epoch == kTaiEpochNs ? "TAI" : "power-on") << " epoch, " << skew << " ppm: phase "
                      << r.phaseErrorNs << " ns, rate " << r.rateErrorPpm << " ppm");
        }
    }
}

void testOutliersAreIgnored() {
    std::cout << "Packets held up 50 ms (1 in 50) do not move the clock" << std::endl;
    Network network;
    network.outlierFraction = 0.02;
    Simulation sim(Master{}, network, 4.0, 4);
    sim.runUntil(120);
    const Run r = sim.measure();
    CHECK(std::fabs(r.phaseErrorNs) < 20000 && r.state == Servo::State::Locked,
          "still locked within 20 us (" << r.phaseErrorNs << " ns)");
}

void testLockIsJudgedIndependently() {
    std::cout << "Lock is judged by prediction, so garbage never looks locked" << std::endl;
    Simulation early(Master{}, Network{}, 1.0, 5);
    early.runUntil(3);
    CHECK(early.measure().state == Servo::State::Acquiring, "not locked on a few samples");

    // Two masters on one domain, interleaved: their times disagree by seconds
    Servo servo;
    Master a, b;
    b.epochNs += 7000000000ULL;
    bool everLocked = false;
    for (int i = 1; i <= 200; ++i) {
        const uint64_t host = static_cast<uint64_t>(i) * 250000000ULL;
        const Master& m = (i % 2) ? a : b;
        servo.onSync(host + 300000, m.at(host), 0.0);
        everLocked = everLocked || servo.state() == Servo::State::Locked;
    }
    CHECK(!everLocked, "interleaved masters must never be reported as locked");

    // Timestamps that are wrong by a few milliseconds (Syncs paired with the
    // wrong Follow_Up, or two closely matched masters): never rejected as
    // steps, but never predictable either
    Servo scrambled;
    std::mt19937 rng(9);
    std::uniform_real_distribution<double> wrongBy(-3e6, 3e6);
    Master m;
    bool lockedOnScrambled = false;
    for (int i = 1; i <= 480; ++i) {
        const uint64_t host = static_cast<uint64_t>(i) * 250000000ULL;
        scrambled.onSync(host + 300000, m.at(host) + static_cast<uint64_t>(std::llround(wrongBy(rng))), 0.0);
        lockedOnScrambled = lockedOnScrambled || scrambled.state() == Servo::State::Locked;
    }
    CHECK(!lockedOnScrambled, "timestamps wrong by milliseconds must never be reported as locked");
}

void testGrandmasterTimeStep() {
    std::cout << "A jump in the master's time is detected and followed" << std::endl;
    Simulation sim(Master{}, Network{}, 4.0, 6);
    sim.runUntil(60);
    const uint32_t before = sim.measure().generation;
    sim.master().stepNs = 1000000000;  // the grandmaster's time jumps 1 s
    sim.runUntil(180);
    const Run r = sim.measure();
    CHECK(r.generation == before + 1, "the jump starts one new timeline (generation " << r.generation << ")");
    CHECK(std::fabs(r.phaseErrorNs) < 20000 && r.state == Servo::State::Locked,
          "and locks to the new time (" << r.phaseErrorNs << " ns)");
}

// #193: how many Syncs, one interval apart, it takes to confirm a 20 ms jump
// after 40 s, when the first one after the jump comes `copies` times, 20 us
// apart. In the 40 s the Syncs stop for gapSeconds, 5 s before the end. 0 if
// five are not enough
int syncsToConfirmAJump(double syncHz, std::optional<int8_t> logInterval, int copies, double gapSeconds = 0.0) {
    Servo servo;
    Master m;
    const auto interval = static_cast<uint64_t>(1e9 / syncHz);
    const auto send = [&](uint64_t at) {
        if (logInterval) servo.setSyncInterval(*logInterval);
        servo.onSync(at + 300000, m.at(at), 0.0);
    };
    uint64_t at = interval;
    const auto gapEnd = 35000000000ULL + static_cast<uint64_t>(gapSeconds * 1e9);
    for (; at <= gapEnd + 5000000000ULL; at += interval) {
        if (at <= 35000000000ULL || at > gapEnd) send(at);
    }
    const uint32_t before = servo.generation();
    m.stepNs = 20000000;
    for (int syncs = 1; syncs <= 5; ++syncs, at += interval) {
        for (int copy = 0; copy < (syncs == 1 ? copies : 1); ++copy) send(at + static_cast<uint64_t>(copy) * 20000);
        if (servo.generation() != before) return syncs;
    }
    return 0;
}

void testABurstConfirmsAStepOnce() {
    std::cout << "Syncs that arrive together count once toward a step, whatever interval they carry" << std::endl;
    // None, the right one, 16 s, 1/128 s
    for (const double hz : {1.0, 8.0}) {
        const auto right = static_cast<int8_t>(hz == 1.0 ? 0 : -3);
        for (const std::optional<int8_t> log : {std::optional<int8_t>{}, std::optional<int8_t>{right},
                                                std::optional<int8_t>{int8_t{4}}, std::optional<int8_t>{int8_t{-7}}}) {
            const std::string carried = log ? std::to_string(*log) : "none";
            for (const int copies : {1, 2, 8}) {
                const int syncs = syncsToConfirmAJump(hz, log, copies);
                CHECK(syncs == 3, hz << " Sync/s, log interval " << carried << ", " << copies
                                     << " at once: the third interval confirms the jump (" << syncs << ")");
            }
        }
    }
    // A 55 s gap in the window must not count toward the average interval,
    // which is all there is when the Syncs carry none, or 16 s
    for (const double hz : {1.0, 8.0}) {
        const auto right = static_cast<int8_t>(hz == 1.0 ? 0 : -3);
        for (const std::optional<int8_t> log :
             {std::optional<int8_t>{}, std::optional<int8_t>{right}, std::optional<int8_t>{int8_t{4}}}) {
            const int syncs = syncsToConfirmAJump(hz, log, 8, 55.0);
            CHECK(syncs == 3, "after a 55 s gap, " << hz << " Sync/s, log interval "
                                                   << (log ? std::to_string(*log) : "none")
                                                   << ": the third interval confirms the jump (" << syncs << ")");
        }
    }
}

// #341: a master that sends each Sync `copies` times, 20 us apart, each with
// its own send time or all with the first one's. The path takes 300 us, and
// every timestamp has 5 us of noise either way
struct RepeatingMaster {
    Servo servo;
    Master master;
    double syncHz{1.0};
    std::optional<int8_t> logInterval;  // what the Syncs carry, if anything
    int copies{4};
    bool sameSendTime{false};
    uint64_t lateNs{0};  // how long the network holds a Sync and its repeats
    uint64_t at{1000000000};
    std::mt19937 rng{341};

    RepeatingMaster(Servo::Config config, double hz, std::optional<int8_t> carried)
        : servo(config), syncHz(hz), logInterval(carried) {}

    void sync() {
        std::uniform_int_distribution<int64_t> noise(-5000, 5000);
        for (int copy = 0; copy < copies; ++copy) {
            const uint64_t sent = at + static_cast<uint64_t>(copy) * 20000;
            if (logInterval) servo.setSyncInterval(*logInterval);
            servo.onSync(sent + 300000 + lateNs + static_cast<uint64_t>(noise(rng)), master.at(sameSendTime ? at : sent),
                         0.0);
        }
        at += static_cast<uint64_t>(1e9 / syncHz);
    }
    // For this long. Returns how many new timelines the servo started
    uint32_t run(double seconds) {
        const uint32_t before = servo.generation();
        const uint64_t end = at + static_cast<uint64_t>(seconds * 1e9);
        while (at < end) sync();
        return servo.generation() - before;
    }
};

// A line through one Sync and its repeats took its rate from timestamp noise,
// and the next Sync and its repeats then confirmed a step, over and over
void testRepeatedSyncsStartNoNewTimeline() {
    std::cout << "Each Sync sent 4 times starts no new timeline: at start-up, on a new master, after holdover"
              << std::endl;
    for (const double hz : {1.0, 8.0}) {
        const auto right = static_cast<int8_t>(hz == 1.0 ? 0 : -3);
        for (const std::optional<int8_t> log : {std::optional<int8_t>{}, std::optional<int8_t>{right}}) {
            for (const bool sameSendTime : {false, true}) {
                RepeatingMaster m(Servo::Config{}, hz, log);
                m.sameSendTime = sameSendTime;
                const std::string name = std::to_string(static_cast<int>(hz)) + " Sync/s, " +
                                         (log ? "interval carried" : "no interval carried") +
                                         (sameSendTime ? ", the same send time" : "");
                const uint32_t atStart = m.run(40);
                CHECK(atStart == 0, name << ": none at start-up (" << atStart << ")");
                CHECK(m.servo.state() == Servo::State::Locked, name << ": locked after 40 s");
                m.servo.reset();
                m.master.epochNs = kWingEpochNs;
                const uint32_t afterReset = m.run(40);
                CHECK(afterReset == 0, name << ": none on a new master (" << afterReset << ")");
                // The master goes for longer than the holdover limit
                m.servo.holdover(m.at);
                m.at += 70000000000ULL;
                const uint32_t before = m.servo.generation();
                m.servo.tick(m.at);
                CHECK(m.servo.generation() == before + 1, name << ": holdover that runs out starts one");
                const uint32_t afterHoldover = m.run(40);
                CHECK(afterHoldover == 0, name << ": and none after that (" << afterHoldover << ")");
            }
        }
    }
}

// Lock needs 16 estimates that agree. The ones a Sync and its repeats give
// agree with each other, and 4 Syncs sent 4 times gave all 16
void testRepeatedSyncsCountOnceTowardLock() {
    std::cout << "At 1 Sync/s it takes 16 Syncs to lock, however many times each is sent" << std::endl;
    for (const int copies : {1, 2, 4, 8}) {
        RepeatingMaster m(Servo::Config{}, 1.0, std::nullopt);
        m.copies = copies;
        int syncs = 0;
        while (m.servo.state() != Servo::State::Locked && syncs < 60) {
            m.sync();
            ++syncs;
        }
        std::cout << "  sent " << copies << " times: locked after " << syncs << " Syncs" << std::endl;
        CHECK(syncs >= 16 && syncs <= 25, "each sent " << copies << " times: locked after " << syncs << " Syncs");
    }
}

// Until the window holds a few intervals, the gaps in it don't tell the Syncs
// of a burst (#193). After two Syncs, the network holds the third and its
// repeats for 20 ms, or the master's time jumps by 20 ms
void testOneSyncAndItsRepeatsConfirmNoStepOnAYoungLine() {
    std::cout << "After two Syncs, the third and its repeats count once toward a step" << std::endl;
    for (const std::optional<int8_t> log : {std::optional<int8_t>{}, std::optional<int8_t>{int8_t{0}}}) {
        const std::string name = log ? "interval carried" : "no interval carried";
        RepeatingMaster held(Servo::Config{}, 1.0, log);
        held.run(2);
        held.lateNs = 20000000;
        uint32_t restarts = held.run(1);
        held.lateNs = 0;
        restarts += held.run(30);
        CHECK(restarts == 0, name << ": one held for 20 ms starts no new timeline (" << restarts << ")");

        RepeatingMaster jump(Servo::Config{}, 1.0, log);
        jump.run(2);
        jump.master.stepNs = 20000000;
        const uint32_t early = jump.run(2);
        const uint32_t third = jump.run(1);
        const uint32_t later = jump.run(30);
        CHECK(early == 0 && third == 1 && later == 0,
              name << ": the third Sync after a jump starts the only new timeline (" << early << ", " << third << ", "
                   << later << ")");
    }
}

// Syncs sent once are not taken for repeats, also when the network holds
// them and then delivers them together: the servo does the same as without
// the check. A master that stalls and then sends many at once is the
// exception, as those are sent close together too
void testSyncsSentOnceAreNotRepeats() {
    std::cout << "Syncs sent once: the same with and without looking for repeats" << std::endl;
    Servo::Config off;
    off.repeatGapNs = 0.0;
    for (const double hz : {1.0, 16.0, 128.0}) {
        for (const bool held : {false, true}) {
            Network network;
            // From the start, all the Syncs of 2 s at once every 10 s
            if (held) network.bursts = SyncBursts{0, 10, 2, SyncBursts::Cause::HeldByNetwork};
            Simulation with(Master{}, network, hz, 341), without(Master{}, network, hz, 341, off);
            const double seconds = hz > 100.0 ? 16.0 : 60.0;  // to save time under the thread sanitizer
            int differ = 0;
            for (double t = 0.125; t <= seconds; t += 0.125) {
                if (t == seconds / 2.0) with.master().stepNs = without.master().stepNs = 20000000;
                with.runUntil(t);
                without.runUntil(t);
                const Run a = with.measure(), b = without.measure();
                if (a.state != b.state || a.generation != b.generation || a.phaseErrorNs != b.phaseErrorNs) ++differ;
            }
            CHECK(differ == 0, hz << " Sync/s" << (held ? ", held and delivered together" : "") << ": " << differ
                                  << " measurements differ");
        }
    }
}

// #138: a step of a few ms is below the 10 ms step threshold; it must be
// confirmed as a step, not fitted as ordinary Syncs that tilt the line (or,
// negative, left on the old line while the Syncs fall below it)
void testSmallGrandmasterStepIsFollowed() {
    std::cout << "A jump of 1, 3 or 5 ms, either way, in the master's time is detected and followed" << std::endl;
    constexpr double syncHz = 8.0;
    constexpr double syncInterval = 1.0 / syncHz;
    const Servo::Config config{};
    // Positive steps need three agreeing Syncs (0.375 s at 8 Hz). A negative
    // step also needs a Delay_Req sent after it (one a second here), then
    // three agreeing Syncs: 1 s + 3 * 125 ms = 1.375 s worst case
    const double negativeStepLimit = 1.0 + static_cast<double>(config.stepConfirmSamples) * syncInterval;
    for (const int64_t stepNs : {1000000LL, -1000000LL, 3000000LL, -3000000LL, 5000000LL, -5000000LL}) {
        Simulation sim(Master{}, Network{}, syncHz, 8);
        sim.runUntil(60);
        const uint32_t before = sim.measure().generation;
        sim.master().stepNs = stepNs;
        const double resetLimit = stepNs > 0 ? 0.5 : negativeStepLimit;
        double resetDelay = 0.0;
        for (double elapsed = syncInterval; elapsed <= resetLimit + syncInterval / 2; elapsed += syncInterval) {
            sim.runUntil(60.0 + elapsed);
            if (sim.measure().generation != before) {
                resetDelay = elapsed;
                break;
            }
        }
        CHECK(resetDelay > 0.0 && resetDelay <= resetLimit,
              "a " << stepNs / 1000000 << " ms step starts a new timeline within " << resetLimit
                   << " s (observed " << resetDelay << " s)");

        int lockedWhileWrong = 0;
        for (double t = 60.0 + resetLimit + syncInterval; t <= 120.0; t += syncInterval) {
            sim.runUntil(t);
            const Run s = sim.measure();
            if (std::fabs(s.phaseErrorNs) > config.lockThresholdNs &&
                s.state == Servo::State::Locked) {
                ++lockedWhileWrong;
            }
        }
        const Run r = sim.measure();
        CHECK(r.generation == before + 1,
              "a " << stepNs / 1000000 << " ms step starts one new timeline (generation " << r.generation << ")");
        CHECK(std::fabs(r.rateErrorPpm) < 5.0,
              "a " << stepNs / 1000000 << " ms step leaves the rate within 5 ppm (" << r.rateErrorPpm << " ppm)");
        CHECK(std::fabs(r.phaseErrorNs) < 50000 && r.state == Servo::State::Locked,
              "a " << stepNs / 1000000 << " ms step is locked to within 50 us (" << r.phaseErrorNs << " ns)");
        CHECK(std::fabs(r.pathDelayNs - 300000) < 5000,
              "a " << stepNs / 1000000 << " ms step: path delay within 5 us of 300 us (" << r.pathDelayNs << ")");
        CHECK(lockedWhileWrong == 0,
              "a " << stepNs / 1000000 << " ms step: locked while the phase was off by over 100 us at "
                   << lockedWhileWrong << " points after the reset bound");
    }
}

// #226: a jump down can't be told from queueing until a Delay_Req sent
// after it comes back. Lock must drop by then, wherever the jump falls
// between Delay_Reqs and however often they are sent
void testDownStepDropsLockByNextDelayReq() {
    std::cout << "A small jump down drops lock by the first Delay_Req sent after it" << std::endl;
    constexpr double syncHz = 8.0;
    constexpr double syncInterval = 1.0 / syncHz;
    constexpr double dt = 1.0 / 64;
    const Servo::Config config{};
    for (const double delayReqHz : {1.0, 16.0}) {
        // The Sync side needs three Syncs under the line whatever the Delay_Req rate
        const double limit = std::max(1.0 / delayReqHz, static_cast<double>(config.stepConfirmSamples) * syncInterval) +
                             syncInterval;
        for (const double stepAt : {60.49, 60.51}) {
            for (const int64_t stepNs : {-1000000LL, -3000000LL}) {
                Simulation sim(Master{}, Network{}, syncHz, 5);
                sim.delayReqHz = delayReqHz;
                sim.runUntil(stepAt);
                const uint32_t before = sim.measure().generation;
                sim.master().stepNs = stepNs;
                double wrongWhileLocked = 0.0;
                for (double t = stepAt + dt; t <= stepAt + 5.0; t += dt) {
                    sim.runUntil(t);
                    const Run r = sim.measure();
                    if (r.state == Servo::State::Locked && std::fabs(r.phaseErrorNs) > config.lockThresholdNs) {
                        wrongWhileLocked += dt;
                    }
                }
                const Run r = sim.measure();
                CHECK(r.generation == before + 1,
                      stepNs / 1000000 << " ms at " << stepAt << " s, " << delayReqHz
                                       << " Delay_Req/s: one new timeline (generation " << r.generation << ")");
                CHECK(wrongWhileLocked <= limit,
                      stepNs / 1000000 << " ms at " << stepAt << " s, " << delayReqHz << " Delay_Req/s: Locked on the old time for "
                                       << wrongWhileLocked << " s, limit " << limit << " s");
            }
        }
    }
}

// #138: a single Sync a little above the line (not a step) must not start a
// new timeline or drop lock: queueing never makes a Sync early, so only a
// sustained bias counts
void testIsolatedPositiveExcursionIsNotAStep() {
    std::cout << "Isolated Syncs 1.5 ms above the line do not start a new timeline or drop lock" << std::endl;
    Servo servo;
    Master m;
    for (int i = 1; i <= 800; ++i) {
        const uint64_t host = static_cast<uint64_t>(i) * 125000000ULL;
        uint64_t master = m.at(host);
        if (i > 200 && i % 25 == 0) master += 1500000;  // one Sync in 25, 1.5 ms late on the master side
        servo.onSync(host + 300000, master, 0.0);
    }
    CHECK(servo.generation() == 1, "isolated excursions start no new timeline (generation " << servo.generation() << ")");
    CHECK(servo.state() == Servo::State::Locked, "still locked after them (state " << int(servo.state()) << ")");
}

// #192: while the line catches up after congestion a step up is not judged,
// so a Sync above the line used to go straight onto the hull. One broken
// timestamp then lifted the line for a whole window. Syncs here arrive 8 per
// second over a 300 us path; heldNs is queueing, negative for an early
// timestamp. Returns the phase at the last Sync
struct EarlySyncRun {
    double phaseNs;
    Servo::State state;
    uint32_t generation;
};

EarlySyncRun runEarlySync(int64_t earlyNs, int64_t stepNs, int64_t heldNs = 2000000) {
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    auto send = [&](int i, int64_t queuedNs) {
        const uint64_t at = static_cast<uint64_t>(i) * kInterval;
        servo.onSync(at + kDelay + static_cast<uint64_t>(queuedNs), m.at(at), 0.0);
    };
    int i = 1;
    for (; i <= 240; ++i) send(i, 0);       // 30 s on the line: locked
    for (; i <= 256; ++i) send(i, heldNs);  // 2 s held: congested
    m.stepNs = stepNs;
    send(i++, heldNs - earlyNs);
    for (; i <= 280; ++i) send(i, heldNs);
    for (; i <= 400; ++i) send(i, 0);  // 15 s on the line again
    const uint64_t at = 400 * kInterval;
    EarlySyncRun r{1e18, servo.state(), servo.generation()};
    if (const auto e = servo.estimate()) {
        r.phaseNs = static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at)));
    }
    return r;
}

void testLoneEarlySyncWhileCongestedIsDropped() {
    std::cout << "A lone Sync 3 ms above the line during congestion does not lift the line" << std::endl;
    const EarlySyncRun r = runEarlySync(5000000, 0);  // 2 ms held, 5 ms early: 3 ms above
    CHECK(std::fabs(r.phaseNs) < 20000, "phase within 20 us (" << r.phaseNs << " ns)");
    CHECK(r.state == Servo::State::Locked, "still locked (state " << int(r.state) << ")");
    CHECK(r.generation == 1, "no new timeline (generation " << r.generation << ")");
}

void testStepUpDuringCongestionIsFollowed() {
    std::cout << "A 5 ms step up during congestion is still followed" << std::endl;
    const EarlySyncRun r = runEarlySync(0, 5000000);
    CHECK(std::fabs(r.phaseNs) < 20000, "phase within 20 us of the new time (" << r.phaseNs << " ns)");
    CHECK(r.state == Servo::State::Locked, "locked on it (state " << int(r.state) << ")");
}

// #192: before the line has settled a step up is not judged either. A lone
// early Sync 2.5 s in used to lift the young line for a whole window
void testLoneEarlySyncOnAYoungLineIsDropped() {
    std::cout << "A lone Sync 3 ms above a young line does not lift it" << std::endl;
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    for (int i = 1; i <= 320; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * kInterval;
        const uint64_t early = i == 20 ? 3000000 : 0;
        servo.onSync(at + kDelay - early, m.at(at), 0.0);
    }
    const uint64_t at = 320 * kInterval;
    const auto e = servo.estimate();
    const double phase = e ? static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))) : 1e18;
    CHECK(std::fabs(phase) < 20000, "phase within 20 us (" << phase << " ns)");
    CHECK(servo.state() == Servo::State::Locked, "locked (state " << int(servo.state()) << ")");
}

// #337: Syncs 8 per second over a 300 us path, every third unqueued and the
// rest held 100-400 us. From 10 s, every 40th is timestamped earlyNs early
// and is not queued, so it lands that far above the line: less than
// positiveStepThresholdNs and spikeThresholdNs, so neither a step candidate
// nor held. From 30 s the master's time is stepNs later. Returns the phase
// at the last Sync, 120 s in, once the Syncs from before the step have left
// the 64 s window
EarlySyncRun runSmallEarlySyncs(int64_t earlyNs, int64_t stepNs) {
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    constexpr int kLast = 960;
    auto phaseAt = [&](uint64_t at) {
        const auto e = servo.estimate();
        return e ? static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))) : 1e18;
    };
    for (int i = 1; i <= kLast; ++i) {
        if (i == 240) m.stepNs = stepNs;
        const uint64_t at = static_cast<uint64_t>(i) * kInterval;
        const uint64_t queued = i % 3 == 0 ? 0 : 100000 + static_cast<uint64_t>(i * 37 % 300) * 1000;
        const bool early = i > 80 && i % 40 == 0;
        servo.onSync(at + kDelay + (early ? 0 : queued) - (early ? static_cast<uint64_t>(earlyNs) : 0), m.at(at), 0.0);
    }
    EarlySyncRun r{phaseAt(kLast * kInterval), servo.state(), servo.generation()};
    return r;
}

void testSmallEarlySyncsDoNotLiftTheLine() {
    std::cout << "Lone Syncs 0.3 ms above the line, 1 in 40, do not lift it" << std::endl;
    const EarlySyncRun r = runSmallEarlySyncs(300000, 0);
    CHECK(std::fabs(r.phaseNs) < 20000, "phase within 20 us (" << r.phaseNs << " ns)");
    CHECK(r.state == Servo::State::Locked, "locked (state " << int(r.state) << ")");
    CHECK(r.generation == 1, "no new timeline (generation " << r.generation << ")");
}

void testSmallRiseOfTheLineIsFollowed() {
    std::cout << "Unqueued Syncs that all land 0.3 ms above the line move it there" << std::endl;
    const EarlySyncRun r = runSmallEarlySyncs(0, 300000);
    CHECK(std::fabs(r.phaseNs) < 20000, "phase within 20 us of the new time (" << r.phaseNs << " ns)");
    CHECK(r.state == Servo::State::Locked, "locked (state " << int(r.state) << ")");
    CHECK(r.generation == 1, "no new timeline (generation " << r.generation << ")");
}

// #337 review: Syncs that sit below the line are never evidence against a
// Sync on it. The genuine Syncs come at syncHz over a 300 us path, a fifth
// unqueued and the rest held up to 0.5 ms, all with +/-5 us of timestamp
// noise. From 30 s, about when the servo first locks at 1 Sync/s, 16 more
// Syncs per genuine one claim a time 400 us behind the line: forged, or
// queued by the same amount. Less than downStepThresholdNs, so no step down
// is suspected. The unqueued genuine Syncs are alone at their height among
// their neighbours, but they lie on the line, and must not leave it.
// Whenever the servo reports Locked, it is within 100 us. Returns the
// furthest off while Locked
double worstLockedAmongLowSyncs(double syncHz, uint32_t seed) {
    Servo servo;
    Master m;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    constexpr uint64_t kDelay = 300000;
    const auto interval = static_cast<uint64_t>(1e9 / syncHz);
    const uint64_t gap = interval / 17;
    double worstLocked = 0.0;
    for (uint64_t at = interval; at <= 120000000000ULL; at += interval) {
        for (uint64_t k = 0; k < 17; ++k) {
            const uint64_t sent = at + k * gap;
            const auto noise = static_cast<int64_t>(std::llround(10000.0 * unit(rng) - 5000.0));
            if (k == 0) {
                const double queued = unit(rng) < 0.2 ? 0.0 : 500000.0 * unit(rng);
                servo.onSync(sent + kDelay + static_cast<uint64_t>(queued) + static_cast<uint64_t>(noise), m.at(sent),
                             0.0);
            } else if (sent > 30000000000ULL) {
                servo.onSync(sent + kDelay + static_cast<uint64_t>(noise), m.at(sent) - 400000, 0.0);
            } else {
                continue;
            }
            const auto e = servo.estimate();
            if (e && servo.state() == Servo::State::Locked) {
                const double phase = static_cast<double>(static_cast<int64_t>(e->masterAt(sent + kDelay) - m.at(sent)));
                worstLocked = std::max(worstLocked, std::fabs(phase));
            }
        }
    }
    return worstLocked;
}

void testSyncsBelowTheLineDoNotPullItDown() {
    std::cout << "16 Syncs per genuine one, 400 us below the line, do not pull it down onto them" << std::endl;
    for (const double hz : {1.0, 8.0}) {
        // One seed at 8 Sync/s: 136 Syncs a second take minutes under the
        // thread sanitizer
        for (uint32_t seed = 1; seed <= (hz > 1.0 ? 1U : 3U); ++seed) {
            const double worst = worstLockedAmongLowSyncs(hz, seed);
            CHECK(worst <= 100000, hz << " Sync/s, seed " << seed << ": never Locked more than 100 us off (" << worst
                                      << " ns)");
        }
    }
}

// #337 review: at 1 Sync/s, one Sync in `every` unqueued and the rest held
// 220-300 us, starting with an unqueued one. Each unqueued Sync is alone
// above the others among its neighbours. They are the line, so they must not
// be left out: a line on the queued Syncs is about 250 us late. Returns how
// far off the line was at worst once the window was full (64 s), and at
// worst while the servo reported Locked
struct SparseRun {
    double worstLine{0.0};
    double worstLocked{0.0};
};

SparseRun sparseUnqueuedPath(int every, double hullOutlierNs) {
    Servo::Config config{};
    config.hullOutlierNs = hullOutlierNs;
    Servo servo(config);
    Master m;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> held(220000.0, 300000.0);
    constexpr uint64_t kDelay = 300000;
    SparseRun r;
    for (int i = 1; i <= 900; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * 1000000000ULL;
        const auto queued = i % every == 1 ? 0 : static_cast<uint64_t>(held(rng));
        servo.onSync(at + kDelay + queued, m.at(at), 0.0);
        const auto e = servo.estimate();
        if (!e || i < 64) continue;
        const double phase = std::fabs(static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))));
        r.worstLine = std::max(r.worstLine, phase);
        if (servo.state() == Servo::State::Locked) r.worstLocked = std::max(r.worstLocked, phase);
    }
    return r;
}

void testALoneUnqueuedSyncOnASparsePathIsKept() {
    std::cout << "1 Sync/s, 1 in 32 or 64 unqueued, the rest held 220-300 us: no worse than without leaving out (1 in 64 is not solved)"
              << std::endl;
    const double on = Servo::Config{}.hullOutlierNs;
    // One in 32: the window always holds an unqueued Sync
    const SparseRun r32 = sparseUnqueuedPath(32, on);
    CHECK(r32.worstLocked <= 100000, "1 in 32: never Locked more than 100 us off (" << r32.worstLocked << " ns)");
    // One in 64 is NOT solved: the servo is Locked about 260 us off, and
    // about 290 us off with nothing left out. The 64 s window always holds an
    // unqueued Sync, but mostly only one. The slope is taken along an edge of
    // the hull between that one and a queued Sync, so the line tilts by up to
    // 300 us over the length of the edge, and is that far off at its newest
    // end. This only checks that leaving Syncs out does not make it worse,
    // locked or not
    for (const int every : {32, 64}) {
        const SparseRun with = sparseUnqueuedPath(every, on);
        const SparseRun without = sparseUnqueuedPath(every, 0.0);
        std::cout << "  1 in " << every << ": line at worst " << with.worstLine << " ns (" << without.worstLine
                  << " without leaving out), Locked at worst " << with.worstLocked << " ns (" << without.worstLocked
                  << ")" << std::endl;
        CHECK(with.worstLine <= without.worstLine + 5000,
              "1 in " << every << ": line no further off than without leaving out (" << with.worstLine << " vs "
                      << without.worstLine << " ns)");
        CHECK(with.worstLocked <= without.worstLocked + 5000,
              "1 in " << every << ": no further off while Locked than without leaving out (" << with.worstLocked
                      << " vs " << without.worstLocked << " ns)");
    }
}

// #337 review: the Syncs that confirm a step are added to the new timeline
// after it starts, not as they arrive. One of them here is an early
// timestamp, 80 us above the others: within stepAgreementNs, so it confirms
// the step, but at the start of the new line's hull it would tilt the line for
// a whole window, by 2 ppm when checked here. Once the new timeline locks it
// is judged like any other Sync.
// Syncs 8 per second over a 300 us path, every third unqueued and the rest
// held 20-119 us, too little to count as congestion, which would put off
// reading the step; the master steps 2 ms at 30 s. Checked 40 s later, while
// the early Sync is still in the window
void testAnEarlySyncConfirmingAStepIsJudged() {
    std::cout << "An early timestamp among the Syncs that confirm a step does not tilt the new line" << std::endl;
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    constexpr int kLast = 240 + 320;
    for (int i = 1; i <= kLast; ++i) {
        if (i == 240) m.stepNs = 2000000;
        const uint64_t at = static_cast<uint64_t>(i) * kInterval;
        uint64_t queued = i % 3 == 0 ? 0 : 20000 + static_cast<uint64_t>(i * 37 % 100) * 1000;
        if (i >= 240 && i <= 242) queued = 0;
        const uint64_t early = i == 241 ? 80000 : 0;
        servo.onSync(at + kDelay + queued - early, m.at(at), 0.0);
    }
    const uint64_t at = static_cast<uint64_t>(kLast) * kInterval;
    const auto e = servo.estimate();
    const double phase = e ? static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))) : 1e18;
    const double trueRate = static_cast<double>(m.at(at + 1000000000ULL) - m.at(at)) / 1e9;
    const double ratePpm = e ? (e->rate - trueRate) * 1e6 : 1e18;
    CHECK(servo.generation() == 2, "one new timeline (generation " << servo.generation() << ")");
    CHECK(servo.state() == Servo::State::Locked, "locked (state " << int(servo.state()) << ")");
    CHECK(std::fabs(phase) < 20000, "phase within 20 us of the new time (" << phase << " ns)");
    CHECK(std::fabs(ratePpm) < 0.5, "rate within 0.5 ppm (" << ratePpm << " ppm)");
}

// #337 review: a Delay_Req is measured against the line when it comes. While
// an early timestamp holds the line too high, the path delay comes out too
// low, and used to stay so for the whole history (64 exchanges) after the
// Sync was left out: the phase went from half the lift early to half the
// lift late. Syncs 8 per second over a 300 us path, every third unqueued
// and the rest held 20-119 us, a Delay_Req after each Sync. A Sync 90 us
// early at 5 s is on the line the servo first locks on
void testLeavingASyncOutCorrectsThePathDelay() {
    std::cout << "Leaving out an early Sync also corrects the path delays measured against it" << std::endl;
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    double worstLocked = 0.0;
    uint64_t at = 0;
    for (int i = 1; i <= 160; ++i) {
        at = static_cast<uint64_t>(i) * kInterval;
        const uint64_t queued = i % 3 == 0 || i == 40 ? 0 : 20000 + static_cast<uint64_t>(i * 37 % 100) * 1000;
        servo.onSync(at + kDelay + queued - (i == 40 ? 90000 : 0), m.at(at), 0.0);
        const uint64_t sent = at + kDelay + 1000000;
        servo.onDelay(sent, m.at(sent + kDelay), 0.0);
        const auto e = servo.estimate();
        if (i > 120 && e) {  // from 15 s
            const double phase = static_cast<double>(static_cast<int64_t>(e->masterAt(at) - m.at(at)));
            worstLocked = std::max(worstLocked, std::fabs(phase));
        }
    }
    CHECK(servo.state() == Servo::State::Locked, "locked (state " << int(servo.state()) << ")");
    CHECK(std::fabs(servo.pathDelayNs() - kDelay) < 10000, "path delay within 10 us (" << servo.pathDelayNs() << " ns)");
    CHECK(worstLocked < 20000, "phase within 20 us from 15 s (" << worstLocked << " ns)");
}

// #337 review: a step up under positiveStepThresholdNs starts no new
// timeline. A step down 15 s later must not be hidden by it, though the
// Delay_Reqs from before the step up claim an earlier time (#339). The master steps up 0.3 ms at
// 40 s and down 0.6 ms at 55 s
void testAStepDownAfterASmallStepUpIsFollowed() {
    std::cout << "A 0.6 ms step down 15 s after a 0.3 ms step up is followed" << std::endl;
    Servo servo;
    Master m;
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr uint64_t kDelay = 300000;
    double wrongSeconds = 0.0;
    uint64_t at = 0;
    for (int i = 1; i <= 640; ++i) {
        if (i == 320) m.stepNs = 300000;
        if (i == 440) m.stepNs = -300000;
        at = static_cast<uint64_t>(i) * kInterval;
        const uint64_t queued = i % 3 == 0 ? 0 : 20000 + static_cast<uint64_t>(i * 37 % 100) * 1000;
        servo.onSync(at + kDelay + queued, m.at(at), 0.0);
        if (i % 8 == 4) servo.onDelay(at + kDelay + 1000000, m.at(at + 2 * kDelay + 1000000), 0.0);
        const auto e = servo.estimate();
        if (i < 440 || !e || servo.state() != Servo::State::Locked) continue;
        const double phase = static_cast<double>(static_cast<int64_t>(e->masterAt(at) - m.at(at)));
        if (std::fabs(phase) > 100000) wrongSeconds += 0.125;
    }
    const auto e = servo.estimate();
    const double phase = e ? static_cast<double>(static_cast<int64_t>(e->masterAt(at) - m.at(at))) : 1e18;
    CHECK(servo.generation() == 2, "one new timeline (generation " << servo.generation() << ")");
    CHECK(servo.state() == Servo::State::Locked, "locked (state " << int(servo.state()) << ")");
    CHECK(wrongSeconds <= 2.0, "at most 2 s Locked on the old time (" << wrongSeconds << " s)");
    CHECK(std::fabs(phase) < 20000, "phase within 20 us at the end (" << phase << " ns)");
}

// #339: Syncs over a 300 us path. After changeAtSeconds the master's time is stepNs later
// and its rate ratePpm higher. heldNs gives each Sync's queueing by its number
// from the change on, negative for an early timestamp
struct SmallStepRun {
    double wrongSyncs{0};      // Syncs after which the servo was Locked over 100 us off
    double unlockedSyncs{0};   // Syncs after which it was not Locked, from the change on
    double worstLaterNs{0};    // furthest off while Locked, from 40 Syncs after the change
    Servo::State state{Servo::State::Acquiring};
    uint32_t generation{0};
};

template <typename Held>
SmallStepRun runSmallStep(double syncHz, int64_t stepNs, double ratePpm, Held heldNs, int changeAtSeconds = 80) {
    Servo servo;
    Master m;
    const auto interval = static_cast<uint64_t>(1e9 / syncHz);
    constexpr uint64_t kDelay = 300000;
    const int changeAt = static_cast<int>(changeAtSeconds * syncHz);  // the window is full
    const int last = changeAt + static_cast<int>(120 * syncHz);
    SmallStepRun r;
    for (int i = 1; i <= last; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * interval;
        if (i == changeAt) {
            // The rate turns here: no jump from it at this moment
            m.stepNs = stepNs - std::llround(ratePpm * 1e-6 * static_cast<double>(at));
            m.skewPpm += ratePpm;
        }
        servo.onSync(at + kDelay + static_cast<uint64_t>(heldNs(i - changeAt)), m.at(at), 0.0);
        if (i < changeAt) continue;
        const auto e = servo.estimate();
        if (!e || servo.state() != Servo::State::Locked) {
            ++r.unlockedSyncs;
            continue;
        }
        const double phase = std::fabs(static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))));
        if (phase > 100000) ++r.wrongSyncs;
        if (i >= changeAt + 40) r.worstLaterNs = std::max(r.worstLaterNs, phase);
    }
    r.state = servo.state();
    r.generation = servo.generation();
    return r;
}

int64_t everyThirdUnqueued(int i) { return i % 3 == 0 ? 0 : 100000 + static_cast<int64_t>((i + 3000) * 37 % 300) * 1000; }

void testASmallStepUpIsFollowedSoon() {
    std::cout << "A step up of 0.2 to 0.45 ms is followed within a few Syncs, on the same timeline" << std::endl;
    for (const double hz : {1.0, 8.0}) {
        for (const int64_t stepNs : {200000, 300000, 450000}) {
            const SmallStepRun r = runSmallStep(hz, stepNs, 0.0, everyThirdUnqueued);
            const std::string name = std::to_string(stepNs / 1000) + " us at " + std::to_string(static_cast<int>(hz)) + " Sync/s";
            CHECK(r.wrongSyncs <= 16, name << ": Locked on the old time for " << r.wrongSyncs << " Syncs, limit 16");
            CHECK(r.unlockedSyncs <= 40, name << ": Locked again within 40 Syncs (" << r.unlockedSyncs << ")");
            CHECK(r.worstLaterNs < 50000, name << ": then within 50 us while Locked (" << r.worstLaterNs << " ns)");
            CHECK(r.state == Servo::State::Locked, name << ": locked at the end (state " << int(r.state) << ")");
            CHECK(r.generation == 1, name << ": no new timeline (generation " << r.generation << ")");
        }
    }
}

// #339: a sound line can have too few unqueued Syncs to be trusted just when
// the step comes. The step is then measured from the last trusted line
void testASmallStepUpOnALineTrustedBeforeIsFollowed() {
    std::cout << "A step up of 0.3 ms is followed at 1 Sync/s while the line is not trusted" << std::endl;
    // Only 5 of the 64 Syncs before the step are unqueued. 25 s earlier there were enough
    const auto fewUnqueued = [](int i) {
        if (i >= 0 || i <= -55) return everyThirdUnqueued(i);
        return i == -30 || i == -10 ? int64_t{0} : 100000 + static_cast<int64_t>((i + 3000) * 37 % 300) * 1000;
    };
    // An early Sync is in the window from 82 s before the step on, and is left
    // out. The Syncs held 30 us keep the line of the unqueued ones from being found
    const auto withEarly = [](int i) {
        if (i >= 0) return everyThirdUnqueued(i);
        if (i == -82 || i == -18) return int64_t{-300000};
        if (i % 8 == 0) return int64_t{0};
        if (i % 16 == -4) return int64_t{30000};
        return 100000 + static_cast<int64_t>((i + 3000) * 37 % 300) * 1000;
    };
    const auto check = [](const SmallStepRun& r, const std::string& name) {
        CHECK(r.wrongSyncs <= 16, name << ": Locked on the old time for " << r.wrongSyncs << " Syncs, limit 16");
        CHECK(r.worstLaterNs < 50000, name << ": then within 50 us while Locked (" << r.worstLaterNs << " ns)");
        CHECK(r.state == Servo::State::Locked, name << ": locked at the end (state " << int(r.state) << ")");
        CHECK(r.generation == 1, name << ": no new timeline (generation " << r.generation << ")");
    };
    check(runSmallStep(1.0, 300000, 0.0, fewUnqueued), "few unqueued Syncs");
    check(runSmallStep(1.0, 300000, 0.0, withEarly, 160), "early Syncs left out");
}

// #367: Syncs and one Delay_Req a second over a 300 us path. After 80 s the
// master's time is stepNs later, just after a Sync and before a Delay_Req.
// syncHeldNs and delayHeldNs give the queueing of each by its number from then
// on. A negative one reads too low
struct StepWithDelaysRun {
    double wrongSeconds{0};     // Locked over 100 us off
    double worstLineNs{0};      // furthest off the line was, not counting the path delay, from the change on
    double worstLaterNs{0};     // furthest off while Locked, from 45 s after the change
    double lowestLaterDelayNs{1e18};  // the lowest path delay from then on
    Servo::State state{Servo::State::Acquiring};
    uint32_t generation{0};
};

template <typename SyncHeld, typename DelayHeld>
StepWithDelaysRun runStepWithDelays(int syncHz, int64_t stepNs, SyncHeld syncHeldNs, DelayHeld delayHeldNs,
                                    const Servo::Config& config = {}) {
    Servo servo(config);
    Master m;
    constexpr uint64_t kDelay = 300000;
    const uint64_t interval = 1000000000ULL / static_cast<uint64_t>(syncHz);
    const int changeAt = 80 * syncHz;  // the window is full
    StepWithDelaysRun r;
    for (int i = 1; i <= 200 * syncHz; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * interval;
        servo.onSync(at + kDelay + static_cast<uint64_t>(syncHeldNs(i - changeAt)), m.at(at), 0.0);
        if (i == changeAt) m.stepNs = stepNs;
        if (i % syncHz == 0) {
            const uint64_t sent = at + kDelay + 1000000;
            servo.onDelay(sent, m.at(sent + kDelay) + static_cast<uint64_t>(delayHeldNs((i - changeAt) / syncHz)), 0.0);
        }
        const auto e = servo.estimate();
        if (!e || i < changeAt) continue;
        const double phase = static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at + kDelay)));
        const double line = static_cast<double>(static_cast<int64_t>(e->masterAt(at + kDelay) - m.at(at))) - servo.pathDelayNs();
        r.worstLineNs = std::max(r.worstLineNs, std::fabs(line));
        const bool later = i >= changeAt + 45 * syncHz;
        if (later) r.lowestLaterDelayNs = std::min(r.lowestLaterDelayNs, servo.pathDelayNs());
        if (servo.state() != Servo::State::Locked) continue;
        if (std::fabs(phase) > 100000) r.wrongSeconds += 1.0 / syncHz;
        if (later) r.worstLaterNs = std::max(r.worstLaterNs, std::fabs(phase));
    }
    r.state = servo.state();
    r.generation = servo.generation();
    return r;
}

void testASmallStepDownIsFollowed() {
    std::cout << "A step down of 0.2 to 0.45 ms is followed on the same timeline" << std::endl;
    for (const int hz : {1, 8}) {
        for (const int64_t stepNs : {-200000, -300000, -450000}) {
            const StepWithDelaysRun r = runStepWithDelays(hz, stepNs, everyThirdUnqueued, everyThirdUnqueued);
            const std::string name = std::to_string(stepNs / 1000) + " us at " + std::to_string(hz) + " Sync/s";
            const double limit = hz == 1 ? 12.0 : 5.0;
            CHECK(r.wrongSeconds <= limit, name << ": Locked on the old time for " << r.wrongSeconds << " s, limit " << limit);
            CHECK(r.worstLaterNs < 50000, name << ": within 50 us while Locked from 45 s on (" << r.worstLaterNs << " ns)");
            CHECK(r.lowestLaterDelayNs > 290000, name << ": the path delay is back at 300 us (" << r.lowestLaterDelayNs << " ns)");
            CHECK(r.state == Servo::State::Locked, name << ": locked at the end (state " << int(r.state) << ")");
            CHECK(r.generation == 1, name << ": no new timeline (generation " << r.generation << ")");
        }
    }
}

// #367: when the step comes, the line is not trusted, or the Sync just before
// the first one below it is not on it, or an early Sync comes after the step
void testASmallStepDownIsFoundLater() {
    std::cout << "A step down of 0.3 ms at 1 Sync/s is found when the first Sync after it can't show it" << std::endl;
    // Only 5 of the 64 Syncs before the step are unqueued. 25 s earlier there were enough
    const auto fewUnqueued = [](int i) {
        if (i >= 0 || i <= -55) return everyThirdUnqueued(i);
        return i == -30 || i == -10 ? int64_t{0} : 100000 + static_cast<int64_t>((i + 3000) * 37 % 300) * 1000;
    };
    // The first Sync after the step is 0.2 ms above the old line
    const auto earlyFirst = [](int i) { return i == 1 ? int64_t{-500000} : everyThirdUnqueued(i); };
    // Nothing was early before these two, which are 0.2 ms above the old line
    const auto earlyAbove = [](int i) { return i == 5 || i == 8 ? int64_t{-500000} : everyThirdUnqueued(i); };
    // An early Sync before the step is left out. One after it is halfway up to the old line
    const auto earlyLater = [](int i) {
        if (i == -20) return int64_t{-300000};
        return i == 8 ? int64_t{-150000} : everyThirdUnqueued(i);
    };
    const auto check = [](const auto& syncHeld, const std::string& name, double limit) {
        const StepWithDelaysRun r = runStepWithDelays(1, -300000, syncHeld, everyThirdUnqueued);
        CHECK(r.wrongSeconds <= limit, name << ": Locked on the old time for " << r.wrongSeconds << " s, limit " << limit);
        CHECK(r.worstLaterNs < 50000, name << ": within 50 us while Locked from 45 s on (" << r.worstLaterNs << " ns)");
        CHECK(r.lowestLaterDelayNs > 290000, name << ": the path delay is back at 300 us (" << r.lowestLaterDelayNs << " ns)");
        CHECK(r.state == Servo::State::Locked, name << ": locked at the end (state " << int(r.state) << ")");
        CHECK(r.generation == 1, name << ": no new timeline (generation " << r.generation << ")");
    };
    // About 1 Sync in 11 was on the line, so it takes about 33 until 3 of them
    // should have been (smallDownExpected)
    check(fewUnqueued, "few unqueued Syncs before it", 36.0);
    check(earlyFirst, "an early Sync just after it", 16.0);
    check(earlyAbove, "two Syncs above the old line 5 and 8 s after it", 16.0);
    check(earlyLater, "an early Sync 8 s after it", 16.0);
}

// #367: every Sync held 300 us for 30 s looks like a step down. It is not one
// unless the Delay_Reqs moved with them
void testQueuedSyncsAreNotASmallStepDown() {
    std::cout << "Syncs all held 300 us for 30 s are not taken for a step down" << std::endl;
    for (const int hz : {1, 8}) {
        const auto held = [hz](int i) {
            return i >= 0 && i < 30 * hz ? 300000 + static_cast<int64_t>(i * 37 % 10) * 1000 : everyThirdUnqueued(i);
        };
        const auto oneLow = [](int i) { return i == 5 ? int64_t{-300000} : everyThirdUnqueued(i); };
        // 9 in 10 held for as long as the Syncs. The others look like a step
        const auto mostHeld = [](int i) {
            return (i + 3000) % 10 == 4 && i > 0 ? int64_t{0} : 300000 + int64_t{(i + 3000) % 7} * 1000;
        };
        // At 1 Sync/s the queued Syncs tilt the line, so compare with a servo
        // that doesn't look for small steps down
        Servo::Config off;
        off.smallDownDelays = 0;
        const auto check = [&](const char* name, const auto& delayHeld) {
            const StepWithDelaysRun r = runStepWithDelays(hz, 0, held, delayHeld);
            const StepWithDelaysRun without = runStepWithDelays(hz, 0, held, delayHeld, off);
            CHECK(r.worstLineNs <= without.worstLineNs, hz << " Sync/s, " << name << ": the line moves no further ("
                                                           << r.worstLineNs << " ns, " << without.worstLineNs << ")");
            CHECK(r.generation == 1, hz << " Sync/s, " << name << ": no new timeline (generation " << r.generation << ")");
        };
        check("Delay_Reqs as before", everyThirdUnqueued);
        check("one Delay_Resp 300 us low", oneLow);
        check("most Delay_Reqs held too", mostHeld);
    }
}

// #339: after a change of rate the Syncs also come in above the line, but a
// little higher each time
void testAChangeOfRateIsNotASmallStep() {
    std::cout << "A master whose rate rises by 10 ppm at 8 Sync/s is followed without losing lock" << std::endl;
    const SmallStepRun r = runSmallStep(8.0, 0, 10.0, everyThirdUnqueued);
    CHECK(r.unlockedSyncs == 0, "never loses lock (" << r.unlockedSyncs << " Syncs not Locked)");
    CHECK(r.wrongSyncs == 0, "never Locked over 100 us off (" << r.wrongSyncs << " Syncs)");
}

// #339: two early timestamps close together are not enough for a step
void testTwoEarlySyncsAreNotASmallStep() {
    std::cout << "Two Syncs 0.2 ms early, 1 s apart, do not lose the lock" << std::endl;
    const SmallStepRun r = runSmallStep(8.0, 0, 0.0, [](int i) {
        return i == 0 || i == 8 ? int64_t{-200000} : everyThirdUnqueued(i);
    });
    CHECK(r.unlockedSyncs == 0, "never loses lock (" << r.unlockedSyncs << " Syncs not Locked)");
}

// #339: with every third Sync held by about the step, those lie on the old
// line and speak against it
void testASmallStepWithEveryThirdSyncHeldIsFollowed() {
    std::cout << "A 0.3 ms step up with every third Sync held 0.3 ms is followed" << std::endl;
    for (const double hz : {1.0, 8.0}) {
        const SmallStepRun r = runSmallStep(hz, 300000, 0.0, [](int i) { return (i + 3000) % 3 == 2 ? int64_t{300000} : int64_t{0}; });
        CHECK(r.generation == 1, hz << " Sync/s: no new timeline (generation " << r.generation << ")");
        CHECK(r.wrongSyncs <= 8, hz << " Sync/s: Locked on the old time for " << r.wrongSyncs << " Syncs, limit 8");
        CHECK(r.worstLaterNs < 50000, hz << " Sync/s: then within 50 us while Locked (" << r.worstLaterNs << " ns)");
        CHECK(r.state == Servo::State::Locked, hz << " Sync/s: locked at the end (state " << int(r.state) << ")");
    }
}

// #339: a step just over positiveStepThresholdNs, with every third Sync held
// 0.3 ms. That one is never far enough above the line to be a step candidate,
// so three in a row never come. The step was then missed for a whole window
void testAStepWithEveryThirdSyncHeldIsFollowed() {
    std::cout << "A 0.7 ms step up with every third Sync held 0.3 ms starts a new timeline" << std::endl;
    const SmallStepRun r = runSmallStep(8.0, 700000, 0.0, [](int i) { return (i + 3000) % 3 == 2 ? int64_t{300000} : int64_t{0}; });
    CHECK(r.generation == 2, "one new timeline (generation " << r.generation << ")");
    CHECK(r.wrongSyncs <= 5, "Locked on the old time for " << r.wrongSyncs << " Syncs, limit 5");
    CHECK(r.state == Servo::State::Locked, "locked at the end (state " << int(r.state) << ")");
}

// A step up of stepNs in the master's time, over a 300 us path with one Sync
// and one Delay_Req a second
struct DelaysAcrossAStep {
    int64_t stepNs{300000};
    int unqueuedEvery{3};   // Syncs; one of them is the first after the step
    int64_t earlyNs{0};     // the Sync 6 s before the step is this early
    uint64_t lowNs{0};      // the first Delay_Resp after the step claims a time this much too early
};

struct LowestPathDelay {
    double ns{1e18};        // from 10 s before the step to 70 s after it
    double lockedNs{1e18};  // while Locked
};

LowestPathDelay lowestPathDelay(const Servo::Config& config, const DelaysAcrossAStep& c) {
    Servo servo(config);
    Master m;
    constexpr uint64_t kDelay = 300000;
    constexpr int kStepAt = 81;
    LowestPathDelay lowest;
    for (int i = 1; i <= kStepAt + 70; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * 1000000000ULL;
        if (i == kStepAt) m.stepNs = c.stepNs;
        const int n = i - kStepAt + 3000;
        int64_t held = n % c.unqueuedEvery == 0 ? 0 : 100000 + static_cast<int64_t>(n * 37 % 300) * 1000;
        if (c.earlyNs != 0 && i == kStepAt - 6) held = -c.earlyNs;
        servo.onSync(at + kDelay + static_cast<uint64_t>(held), m.at(at), 0.0);
        const uint64_t sent = at + kDelay + 1000000;
        servo.onDelay(sent, m.at(sent + kDelay) - (i == kStepAt ? c.lowNs : 0), 0.0);
        if (i < kStepAt - 10) continue;
        lowest.ns = std::min(lowest.ns, servo.pathDelayNs());
        if (servo.state() == Servo::State::Locked) lowest.lockedNs = std::min(lowest.lockedNs, servo.pathDelayNs());
    }
    return lowest;
}

// #339: a step is followed from the Syncs that agree on its height. An early
// timestamp before it, at that height or not, must not make the Delay_Reqs
// between the two count as sent after the step: they would read 0.3 ms low.
// Only while Locked: before the step is followed, the early Sync and the first
// ones after the step can tilt the line for a few seconds
void testAnEarlySyncBeforeASmallStepKeepsThePathDelay() {
    std::cout << "An early Sync 6 s before a 0.3 ms step up does not move the path delay" << std::endl;
    for (const int64_t earlyNs : {0, 250000, 300000}) {
        DelaysAcrossAStep c;
        c.earlyNs = earlyNs;
        const double lowest = lowestPathDelay(Servo::Config{}, c).lockedNs;
        CHECK(std::fabs(lowest - 300000) < 5000,
              earlyNs / 1000 << " us early: the path delay stays at 300 us while Locked (lowest " << lowest << " ns)");
    }
}

// #314, #331, #339: a forged Delay_Resp right after the step can claim a time
// that reads the same on the old line as the exchanges from before, or near
// them, so it is confirmed with them. Once the line has moved up it reads far
// lower, and must then count as one alone
void checkForgedReplyAcrossAStep(const char* name, const Servo::Config& config, DelaysAcrossAStep c, uint64_t lowNs) {
    const double without = lowestPathDelay(config, c).ns;
    c.lowNs = lowNs;
    const double with = lowestPathDelay(config, c).ns;
    std::cout << "  " << name << ": lowest path delay " << without / 1000 << " us, with the forged reply "
              << with / 1000 << " us" << std::endl;
    CHECK(without - with <= config.delayLonePullNs + 5000,
          name << ": moved by at most delayLonePullNs plus noise (" << without - with << " ns)");
}

void testOneForgedReplyAcrossASmallStepMovesThePathDelayALittle() {
    std::cout << "One forged Delay_Resp across a small step up moves the path delay by at most 50 us" << std::endl;
    checkForgedReplyAcrossAStep("followed", Servo::Config{}, DelaysAcrossAStep{}, 300000);
    // Not followed, the Syncs are let back into the line once enough of them
    // agree, and the exchanges measured since are measured again. The path
    // delay then falls without any forged reply too (#339)
    Servo::Config notFollowed;
    notFollowed.upStepSyncs = 0;
    DelaysAcrossAStep sparse;
    sparse.stepNs = 250000;
    sparse.unqueuedEvery = 5;
    checkForgedReplyAcrossAStep("not followed", notFollowed, sparse, 400000);
}

// #339: nothing known about a small step up is left after reset(), or on a new
// timeline. Two servos get the same Syncs, except that one sees a disturbance
// just before. From then on both must report the same
enum class Disturbance { SuspectedStep, LoneEarlySync, FollowedStep };

int64_t earlyBy(Disturbance d, int i) {
    switch (d) {
    case Disturbance::SuspectedStep: return i < 3 ? 150000 + i * 50000 : 0;  // no two agree
    case Disturbance::LoneEarlySync: return i == 0 ? 200000 : 0;
    case Disturbance::FollowedStep: return 300000;
    }
    return 0;
}

int syncsThatDiffer(Disturbance disturbance, bool reset) {
    constexpr uint64_t kInterval = 125000000ULL;
    constexpr int kDisturbed = 640;  // the window is full
    const int kNew = kDisturbed + (disturbance == Disturbance::SuspectedStep ? 3 : 24);
    Servo disturbed, plain;
    Master m;
    int differ = 0;
    for (int i = 1; i <= kNew + 480; ++i) {
        const uint64_t at = static_cast<uint64_t>(i) * kInterval;
        if (i == kNew) {
            // Another rate, and 20 ms later: a step that starts a new timeline
            m.skewPpm += 30.0;
            m.stepNs = 20000000;
            if (reset) {
                disturbed.reset();
                plain.reset();
            }
        }
        if (i == kNew + 360) m.stepNs += 300000;  // 45 s on, a small step up
        const uint64_t host = at + 300000 + static_cast<uint64_t>(everyThirdUnqueued(i));
        const int64_t early = i >= kDisturbed && i < kNew ? earlyBy(disturbance, i - kDisturbed) : 0;
        plain.onSync(host, m.at(at), 0.0);
        disturbed.onSync(early ? at + 300000 - static_cast<uint64_t>(early) : host, m.at(at), 0.0);
        if (i < kNew + 8) continue;  // 1 s to confirm the step
        const auto a = disturbed.estimate(), b = plain.estimate();
        const bool same = disturbed.state() == plain.state() && a.has_value() == b.has_value() &&
                          (!a || a->masterAt(at) == b->masterAt(at));
        if (!same) ++differ;
    }
    return differ;
}

void testNothingOfASmallStepIsLeftOnANewTimeline() {
    std::cout << "A small step up leaves nothing behind after a reset or on a new timeline" << std::endl;
    for (const bool reset : {true, false}) {
        for (const Disturbance d : {Disturbance::SuspectedStep, Disturbance::LoneEarlySync, Disturbance::FollowedStep}) {
            const int differ = syncsThatDiffer(d, reset);
            CHECK(differ == 0, (reset ? "reset" : "new timeline") << ", disturbance " << static_cast<int>(d)
                                   << ": the same as without it (" << differ << " Syncs differ)");
        }
    }
}

// #211: sustained receive queueing creates a negative Sync bias, but cannot
// move the reciprocal Delay_Req measurements down like a master-time step.
void testSustainedQueueBurstsAreNotSteps() {
    std::cout << "Sustained millisecond queue bursts do not start a new timeline" << std::endl;
    struct Burst { double minNs; double maxNs; double durationSeconds; };
    for (const Burst burst : {Burst{1200000.0, 2000000.0, 2.0},
                              Burst{1500000.0, 3000000.0, 2.0},
                              Burst{1500000.0, 3000000.0, 5.0},
                              Burst{600000.0, 1500000.0, 3.0},
                              Burst{1000000.0, 3000000.0, 3.0}}) {
        Network network;
        network.burstEverySeconds = 20.0;
        network.burstSeconds = burst.durationSeconds;
        network.burstMinNs = burst.minNs;
        network.jitterNs = burst.maxNs;
        Simulation sim(Master{}, network, 8.0, 3);
        double changedAt = 0.0;
        for (double t = 0.125; t <= 300.0; t += 0.125) {
            sim.runUntil(t);
            if (changedAt == 0.0 && sim.measure().generation != 1) changedAt = t;
        }
        CHECK(sim.measure().generation == 1,
              "queueing " << burst.minNs / 1e6 << "-" << burst.maxNs / 1e6 << " ms for "
                          << burst.durationSeconds << " s does not change generation ("
                          << sim.measure().generation << ", first change at " << changedAt << " s)");
    }
}

// #211: a queue burst from the first Sync leaves the young line resting on
// queued Syncs. When the queue drains, clean Syncs land above that line, which
// must be read as the line catching up (congestion recovery), not as a step
// up in the master's time. Seed 4 is a run in which that happens just after
// the line settles: without the recovery guard it starts a new timeline at
// 9.75 s.
void testQueueRecoveryAfterStartupBurstIsNotAStep() {
    std::cout << "Clean Syncs after a startup queue burst do not start a new timeline" << std::endl;
    Network network;
    network.burstEverySeconds = 10.0;
    network.burstSeconds = 8.0;
    network.burstMinNs = 1500000.0;
    network.jitterNs = 3000000.0;
    Simulation sim(Master{}, network, 8.0, 4);
    double changedAt = 0.0;
    for (double t = 0.125; t <= 60.0; t += 0.125) {
        sim.runUntil(t);
        if (changedAt == 0.0 && sim.measure().generation != 1) changedAt = t;
    }
    CHECK(sim.measure().generation == 1,
          "recovery from a startup burst does not change generation (" << sim.measure().generation
                                                                       << ", first change at " << changedAt << " s)");
}

// #145: with no Delay_Resp there is nothing to compare a step down against,
// so the Syncs alone have to confirm it
void testStepDownWithoutDelayResponsesIsFollowed() {
    std::cout << "master jumps -20 ms, no Delay_Resp: followed on the Syncs alone" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 5);
    sim.delayReqHz = 0;  // none at all, not even the first
    sim.runUntil(60);
    const uint32_t before = sim.measure().generation;
    sim.master().stepNs = -20000000;
    sim.runUntil(90);
    const Run r = sim.measure();
    CHECK(r.generation == before + 1, "one new timeline (" << r.generation - before << ")");
    CHECK(r.state == Servo::State::Locked, "locked on the new time");
    // No Delay_Resp ever came, so neither timeline has a path delay, and the
    // phase is off by the whole 300 us
    CHECK(r.pathDelayNs == 0.0, "no path delay without a Delay_Resp (" << r.pathDelayNs << ")");
    CHECK(std::fabs(r.phaseErrorNs + 300000) < 20000,
          "phase off by the missing path delay only (" << r.phaseErrorNs << " ns)");
}

// #145: the master answered Delay_Reqs, then stopped, then jumped down. No
// Delay_Req will ever confirm the jump, so after a few unanswered intervals
// the Syncs alone must
void testStepDownAfterDelayResponsesStopIsFollowed() {
    std::cout << "master stops answering Delay_Reqs, then jumps -20 ms: followed on the Syncs alone" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 5);
    sim.runUntil(60);
    CHECK(sim.measure().state == Servo::State::Locked, "locked before the jump");
    const uint32_t before = sim.measure().generation;
    sim.delayReqHz = 1e-9;
    sim.runUntil(62);  // the Delay_Req already due goes out, then no more
    sim.master().stepNs = -20000000;
    // Within the Delay_Req receipt timeout (4 s since the last answer) plus
    // the Syncs that confirm a step
    // Until then the servo can't tell the jump from queueing, and may stay
    // Locked on the old time: no longer than it takes to confirm
    double wrongWhileLockedSeconds = 0.0;
    for (double t = 62.125; t <= 67.0; t += 0.125) {
        sim.runUntil(t);
        const Run m = sim.measure();
        if (m.state == Servo::State::Locked && std::fabs(m.phaseErrorNs) > 1e6) wrongWhileLockedSeconds += 0.125;
    }
    CHECK(sim.measure().generation == before + 1, "a new timeline within 5 s of the jump ("
                                                      << sim.measure().generation - before << ")");
    CHECK(wrongWhileLockedSeconds <= 5.0, "Locked on the old time no longer than that (" << wrongWhileLockedSeconds
                                                                                         << " s)");
    sim.runUntil(75);
    CHECK(sim.measure().state != Servo::State::Locked || std::fabs(sim.measure().phaseErrorNs) < 1e6,
          "and not again once the jump is confirmed");
    sim.runUntil(100);
    const Run r = sim.measure();
    CHECK(r.generation == before + 1, "one new timeline (" << r.generation - before << ")");
    CHECK(r.state == Servo::State::Locked, "locked on the new time");
    // The new timeline measures no path delay of its own: it keeps the one
    // the old timeline measured (#149), near 300 us, so the phase is near too
    CHECK(std::fabs(r.pathDelayNs - 300000) < 10000,
          "the path delay from before the jump is kept (" << r.pathDelayNs << ")");
    CHECK(std::fabs(r.phaseErrorNs - (r.pathDelayNs - 300000)) < 20000,
          "phase off by the path delay's error only (" << r.phaseErrorNs << " ns, path delay " << r.pathDelayNs << ")");
}

// #236: with no Delay_Resp, Syncs held 20 ms for 3 s look like a jump down.
// The servo keeps the old line while they are held, and the Syncs come back
// to it: no new timeline. A real jump down never comes back, and is followed
// once the Syncs have stayed below the line for syncOnlyStepDownSeconds:
// that, plus the Syncs that confirm a step and one for timestamp noise
void testSyncOnlyQueueingKeepsTheLineAndARealJumpIsFollowed() {
    for (const double syncHz : {8.0, 1.0}) {
        std::cout << "no Delay_Resp, " << syncHz << " Sync/s: Syncs held 20 ms for 3 s keep the line, "
                  << "a -20 ms jump is followed" << std::endl;
        Servo servo;
        Master master;
        const auto syncInterval = static_cast<uint64_t>(1e9 / syncHz);
        const uint64_t pathDelay = 300000;
        uint64_t i = 0;
        auto syncsUntil = [&](double seconds, uint64_t heldNs) {
            while (static_cast<double>((i + 1) * syncInterval) <= seconds * 1e9) {
                const uint64_t t = ++i * syncInterval;
                servo.onSync(t + pathDelay + heldNs + (i % 3) * 100000, master.at(t), 0.0);
            }
        };
        auto phaseNs = [&]() {
            const uint64_t now = i * syncInterval;
            const auto e = servo.estimate();
            return e ? static_cast<double>(static_cast<int64_t>(e->masterAt(now) - master.at(now))) : 1e18;
        };
        syncsUntil(60, 0);
        CHECK(servo.state() == Servo::State::Locked, "locked before the queueing");
        const uint32_t before = servo.generation();
        syncsUntil(63, 20000000);
        CHECK(servo.generation() == before, "no new timeline while the Syncs are held ("
                                                << servo.generation() - before << ")");
        syncsUntil(80, 0);
        CHECK(servo.generation() == before, "none once they are back on the line (" << servo.generation() - before
                                                                                      << ")");
        CHECK(servo.state() == Servo::State::Locked, "locked on the old line");
        CHECK(std::fabs(phaseNs() + static_cast<double>(pathDelay)) < 20000, "phase off by the path delay only ("
                                                                                 << phaseNs() << " ns)");

        const Servo::Config config;
        const double followSeconds = config.syncOnlyStepDownSeconds +
                                     static_cast<double>(config.stepConfirmSamples + 1) / syncHz;
        master.stepNs = -20000000;
        syncsUntil(80 + config.syncOnlyStepDownSeconds, 0);
        CHECK(servo.generation() == before, "a jump down is held as queueing for "
                                                << config.syncOnlyStepDownSeconds << " s ("
                                                << servo.generation() - before << ")");
        syncsUntil(80 + followSeconds, 0);
        CHECK(servo.generation() == before + 1, "and followed within " << followSeconds << " s ("
                                                                       << servo.generation() - before << ")");
        syncsUntil(150, 0);
        CHECK(servo.generation() == before + 1, "one new timeline (" << servo.generation() - before << ")");
        CHECK(servo.state() == Servo::State::Locked, "locked on the new time");
        CHECK(std::fabs(phaseNs() + static_cast<double>(pathDelay)) < 20000, "phase off by the path delay only ("
                                                                                 << phaseNs() << " ns)");
    }
}

// #236: the wait before Syncs alone confirm a jump down starts at the first
// Sync below the line, not the last one on it. After a gap in the Syncs
// (here 5 s, and a return from Holdover), queueing when they resume still
// keeps the line
void testSyncOnlyQueueingAfterASyncGapKeepsTheLine() {
    std::cout << "no Delay_Resp: Syncs held 20 ms for 3 s after a 5 s gap keep the line" << std::endl;
    Servo servo;
    Master master;
    const uint64_t syncInterval = 125000000, pathDelay = 300000;
    uint64_t i = 0;
    auto syncsUntil = [&](double seconds, uint64_t heldNs) {
        while (static_cast<double>((i + 1) * syncInterval) <= seconds * 1e9) {
            const uint64_t t = ++i * syncInterval;
            servo.onSync(t + pathDelay + heldNs + (i % 3) * 100000, master.at(t), 0.0);
        }
    };
    syncsUntil(60, 0);
    CHECK(servo.state() == Servo::State::Locked, "locked before the gap");
    const uint32_t before = servo.generation();
    i = static_cast<uint64_t>(65e9) / syncInterval;
    servo.tick(i * syncInterval);
    CHECK(servo.state() == Servo::State::Holdover, "holding over through the gap");
    syncsUntil(68, 20000000);
    CHECK(servo.generation() == before, "no new timeline while the Syncs are held (" << servo.generation() - before
                                                                                     << ")");
    syncsUntil(85, 0);
    CHECK(servo.generation() == before, "none once they are back on the line (" << servo.generation() - before << ")");
    CHECK(servo.state() == Servo::State::Locked, "locked on the old line");
}

// Two Syncs with the same receive time (a duplicated packet) leave the hull
// with two points at one x: the slope must stay finite
void testDuplicateSyncTimesKeepTheSlopeFinite() {
    std::cout << "Syncs with equal receive times: the estimate stays finite" << std::endl;
    Servo servo;
    Master master;
    const uint64_t syncInterval = 125000000, pathDelay = 300000;
    for (uint64_t i = 1; i <= 8 * 30; ++i) {
        const uint64_t t = i * syncInterval;
        servo.onSync(t + pathDelay, master.at(t), 0.0);
        servo.onSync(t + pathDelay, master.at(t) - (i % 3) * 40000, 0.0);
    }
    const auto e = servo.estimate();
    CHECK(e && std::isfinite(e->rate), "the rate is finite");
    CHECK(e && std::fabs(e->rate - 1.00005) < 1e-6, "and is the master's (" << (e ? e->rate : 0.0) << ")");
}

// #145: a jump on a path where every other Sync is held 3 ms, so no two
// consecutive Syncs after the jump agree to within 1 ms. They differ only by
// queueing the path has already shown, which must not stop the jump being
// confirmed
void testStepOnAnAlternatingPathIsFollowed() {
    std::cout << "master jumps +/-20 ms, every other Sync held 3 ms: followed" << std::endl;
    for (const int64_t stepNs : {int64_t{20000000}, int64_t{-20000000}}) {
        Servo servo;
        Master master;
        const uint64_t syncInterval = 125000000, pathDelay = 300000;
        uint32_t before = 0;
        for (uint64_t i = 1; i <= 8 * 150; ++i) {
            const uint64_t t = i * syncInterval;
            if (i == 8 * 120) {
                before = servo.generation();
                CHECK(servo.state() == Servo::State::Locked, "locked before the jump");
                master.stepNs = stepNs;
            }
            servo.onSync(t + pathDelay + (i % 2 ? 3000000 : 0), master.at(t), 0.0);
            if (i % 8 == 4) servo.onDelay(t + 1000, master.at(t + 1000 + pathDelay), 0.0);
        }
        const uint64_t now = 8 * 150 * syncInterval;
        const auto e = servo.estimate();
        const double phase = e ? static_cast<double>(static_cast<int64_t>(e->masterAt(now) - master.at(now))) : 1e18;
        CHECK(servo.generation() == before + 1, "one new timeline after a " << stepNs << " ns jump ("
                                                    << servo.generation() - before << ")");
        CHECK(servo.state() == Servo::State::Locked, "locked 30 s after a " << stepNs << " ns jump");
        CHECK(std::fabs(phase) < 20000, "phase within 20 us (" << phase << " ns)");
    }
}

void testHoldover() {
    std::cout << "Holdover keeps time when the master goes quiet, then resumes" << std::endl;
    Simulation sim(Master{}, Network{}, 4.0, 7);
    sim.runUntil(120);
    const uint32_t generation = sim.measure().generation;
    sim.servo.holdover(sim.nowNs());
    sim.skipTo(150);  // 30 s without the master
    sim.servo.tick(sim.nowNs());
    const Run quiet = sim.measure();
    CHECK(quiet.state == Servo::State::Holdover, "in holdover");
    CHECK(std::fabs(quiet.phaseErrorNs) < 50000, "30 s of holdover drifts under 50 us (" << quiet.phaseErrorNs << " ns)");
    sim.runUntil(200);
    const Run back = sim.measure();
    CHECK(back.state == Servo::State::Locked && back.generation == generation,
          "the master's return resumes the same timeline, without a step");
    CHECK(std::fabs(back.phaseErrorNs) < 20000, "within 20 us again (" << back.phaseErrorNs << " ns)");
}

// #109: a master that returns on a new epoch must not report Locked while
// its first Syncs are only step candidates
void testHoldoverStepIsNotLocked() {
    std::cout << "A new epoch after holdover stays in holdover until the step is confirmed" << std::endl;
    Simulation sim(Master{}, Network{}, 4.0, 7);
    sim.runUntil(120);
    const uint32_t generation = sim.measure().generation;
    CHECK(sim.measure().state == Servo::State::Locked, "locked before the master goes");
    sim.servo.holdover(sim.nowNs());
    sim.master().stepNs = 1000000000;  // the master reboots 1 s off
    const size_t confirm = Servo::Config{}.stepConfirmSamples;
    for (size_t i = 1; i < confirm; ++i) {
        sim.runUntil(120.0 + 0.25 * static_cast<double>(i));  // one Sync
        CHECK(sim.measure().state == Servo::State::Holdover,
              "rejected Sync " << i << ": still in holdover (state " << int(sim.measure().state) << ")");
    }
    sim.runUntil(120.0 + 0.25 * static_cast<double>(confirm));
    const Run stepped = sim.measure();
    CHECK(stepped.state == Servo::State::Acquiring && stepped.generation == generation + 1,
          "the confirmed step starts a new timeline, acquiring (state " << int(stepped.state) << ", generation "
                                                                        << stepped.generation << ")");
}

// #53: an Announce timeout before lock must not turn an unchecked line
// into one the device clock follows
void testNoHoldoverBeforeLock() {
    std::cout << "A master lost before lock leaves the servo acquiring, not in holdover" << std::endl;
    // The issue's case: two Syncs 125 ms apart, the first queued 1 ms
    Servo servo;
    const uint64_t t1 = kTaiEpochNs;
    servo.onSync(1000000 + 1000000, t1, 0.0);
    servo.onSync(126000000, t1 + 125000000, 0.0);
    CHECK(servo.estimate().has_value(), "a line from two Syncs");
    servo.holdover(200000000);
    CHECK(servo.state() == Servo::State::Acquiring, "two Syncs: still acquiring (state " << int(servo.state()) << ")");

    Simulation sim(Master{}, Network{}, 4.0, 8);
    sim.runUntil(5);  // too short a span to lock
    CHECK(sim.measure().state == Servo::State::Acquiring, "5 s of Syncs: acquiring");
    sim.servo.holdover(sim.nowNs());
    CHECK(sim.measure().state == Servo::State::Acquiring, "5 s of Syncs, then the master goes: still acquiring");
}

// #53: a line can only be followed at a rate a real clock could have
void testImplausibleRateNeverLocks() {
    std::cout << "A line more than 500 ppm from the host clock never locks" << std::endl;
    for (double skew : {-2000.0, 1000.0, 8000.0}) {
        Master m;
        m.skewPpm = skew;
        Simulation sim(m, Network{}, 4.0, 9);
        bool everLocked = false;
        for (int t = 10; t <= 120; t += 2) {
            sim.runUntil(t);
            everLocked = everLocked || sim.measure().state == Servo::State::Locked;
        }
        CHECK(!everLocked, skew << " ppm never locks");
    }
    Master m;
    m.skewPpm = 400.0;
    Simulation sim(m, Network{}, 4.0, 9);
    sim.runUntil(120);
    CHECK(sim.measure().state == Servo::State::Locked, "400 ppm locks");
}

// #54: Syncs stopping while the master still announces
void testSyncTimeout() {
    std::cout << "Locked without Syncs for 3 intervals (at least 1 s): holdover" << std::endl;
    // 1 Sync/s: the last at about 119.0 s, timeout 3 s
    Simulation slow(Master{}, Network{}, 1.0, 10);
    slow.runUntil(120);
    CHECK(slow.measure().state == Servo::State::Locked, "1 Sync/s: locked");
    slow.skipTo(121.5);
    slow.servo.tick(slow.nowNs());
    CHECK(slow.measure().state == Servo::State::Locked, "2.5 s after the last Sync: still locked");
    slow.skipTo(122.5);
    slow.servo.tick(slow.nowNs());
    CHECK(slow.measure().state == Servo::State::Holdover, "3.5 s after it: holdover");

    // 4 Sync/s: 3 intervals is 0.75 s, so the 1 s floor applies
    Simulation fast(Master{}, Network{}, 4.0, 10);
    fast.runUntil(120);
    const uint32_t generation = fast.measure().generation;
    fast.skipTo(120.6);
    fast.servo.tick(fast.nowNs());
    CHECK(fast.measure().state == Servo::State::Locked, "4 Sync/s, 0.85 s after the last Sync: still locked");
    fast.skipTo(121.5);
    fast.servo.tick(fast.nowNs());
    CHECK(fast.measure().state == Servo::State::Holdover, "1.75 s after it: holdover");
    fast.runUntil(170);
    const Run back = fast.measure();
    CHECK(back.state == Servo::State::Locked && back.generation == generation,
          "Syncs returning resume the same timeline");
}

// #139: the Sync receipt timeout comes from the interval the master's Syncs
// carry. The window's average interval grows after a gap in the Syncs: here
// 10 s at 8 per second, 45 s of silence, then 3 s more put it near 0.56 s
// (58 s over 103 gaps), so 3 intervals were about 1.7 s and a master that
// stopped again was noticed that late. With the advertised 1/8 s the 1 s
// floor applies
void testSyncTimeoutUsesTheAdvertisedInterval() {
    std::cout << "#139: the Sync timeout follows the Syncs' own interval, not the window's average" << std::endl;
    constexpr uint64_t kInterval = 125000000;  // 8 Sync/s, no queueing, no noise
    auto run = [](bool advertised) {
        Servo servo;
        uint64_t host = 0;
        auto sync = [&servo, &host, advertised] {
            host += kInterval;
            if (advertised) servo.setSyncInterval(-3);
            servo.onSync(host, kTaiEpochNs + host, 0.0);
        };
        for (int i = 0; i < 80; ++i) sync();  // 10 s
        servo.holdover(host + kInterval);
        host += 45ULL * 1000000000ULL;  // silent, then back within the holdover limit
        for (int i = 0; i < 24; ++i) sync();  // 3 s
        const Servo::State before = servo.state();
        servo.tick(host + 1500000000ULL);  // 1.5 s after the last Sync
        return std::make_pair(before, servo.state());
    };
    const auto withInterval = run(true);
    CHECK(withInterval.first == Servo::State::Locked, "locked again after the gap");
    CHECK(withInterval.second == Servo::State::Holdover,
          "1.5 s without Syncs at 8 per second: holdover (state " << int(withInterval.second) << ")");
    const auto withoutInterval = run(false);
    CHECK(withoutInterval.first == Servo::State::Locked && withoutInterval.second == Servo::State::Locked,
          "Syncs that carry no interval still use the window's average");

    // The unspecified value is ignored, and an interval out of range is clamped
    Servo servo;
    uint64_t host = 0;
    for (int i = 0; i < 160; ++i) {
        host += kInterval;
        servo.setSyncInterval(i < 80 ? 0x7F : 6);  // 64 s, clamped to 16 s
        servo.onSync(host, kTaiEpochNs + host, 0.0);
    }
    CHECK(servo.state() == Servo::State::Locked, "locked");
    servo.tick(host + 47000000000ULL);
    CHECK(servo.state() == Servo::State::Locked, "47 s without Syncs at a clamped 16 s interval: still locked");
    servo.tick(host + 49000000000ULL);
    CHECK(servo.state() == Servo::State::Holdover, "49 s: holdover");

    // A master that understates its interval: it says 1/8 s and sends once a
    // second. The gaps it really sends at set the timeout, 3 s, or it would
    // drop to holdover between every two Syncs
    Servo slow;
    host = 0;
    for (int i = 0; i < 40; ++i) {
        host += 1000000000ULL;
        slow.setSyncInterval(-3);
        slow.onSync(host, kTaiEpochNs + host, 0.0);
    }
    CHECK(slow.state() == Servo::State::Locked, "1 Sync/s advertised as 8: locked");
    slow.tick(host + 1500000000ULL);
    CHECK(slow.state() == Servo::State::Locked, "1.5 s after a Sync: still locked");
    slow.tick(host + 3500000000ULL);
    CHECK(slow.state() == Servo::State::Holdover, "3.5 s after it: holdover");
}

// #358: repeats 20 us apart made the average gap between Syncs a quarter of
// the interval, and the median gap 20 us. A master at 1 Sync/s then went to
// holdover 1 s after a Sync. The interval carried is none, the right one, or
// 1/8 s, which is too short
void testSyncTimeoutCountsRepeatedSyncsOnce() {
    std::cout << "#358: the Sync timeout is the same when each Sync is sent 4 times" << std::endl;
    for (const std::optional<int8_t> log :
         {std::optional<int8_t>{}, std::optional<int8_t>{int8_t{0}}, std::optional<int8_t>{int8_t{-3}}}) {
        for (const int copies : {4, 1}) {
            RepeatingMaster m(Servo::Config{}, 1.0, log);
            m.copies = copies;
            const std::string name = "log interval " + (log ? std::to_string(*log) : std::string("none")) +
                                     ", each sent " + std::to_string(copies) + " times";
            m.run(40);
            CHECK(m.servo.state() == Servo::State::Locked, name << ": locked");
            const uint64_t lastNs = m.at - 1000000000;
            m.servo.tick(lastNs + 2500000000ULL);
            CHECK(m.servo.state() == Servo::State::Locked, name << ": 2.5 s after the last Sync: still locked");
            m.servo.tick(lastNs + 3500000000ULL);
            CHECK(m.servo.state() == Servo::State::Holdover, name << ": 3.5 s after it: holdover");
        }
    }
}

// #139: the same grandmaster by another sender. The locked line judges the
// new path's Syncs without taking them, and changePath() keeps the line,
// lock and generation while the old path's Delay_Req history goes
void testChangePathKeepsTheLine() {
    std::cout << "#139: another path to the same grandmaster keeps a locked line" << std::endl;
    constexpr uint64_t kInterval = 125000000;
    constexpr uint64_t kPathDelay = 300000;
    Servo servo;
    uint64_t host = 0;
    CHECK(!servo.lockedLineError(1, kTaiEpochNs, 0.0), "no line: nothing to judge by");
    for (int i = 0; i < 40; ++i) {
        host += kInterval;
        servo.onSync(host + kPathDelay, kTaiEpochNs + host, 0.0);
    }
    CHECK(servo.state() == Servo::State::Acquiring && !servo.lockedLineError(host, kTaiEpochNs + host, 0.0),
          "a line not yet locked: nothing to judge by");
    for (int i = 0; i < 160; ++i) {
        host += kInterval;
        servo.onSync(host + kPathDelay, kTaiEpochNs + host, 0.0);
        servo.onDelay(host + kPathDelay, kTaiEpochNs + host + 2 * kPathDelay, 0.0);
    }
    CHECK(servo.state() == Servo::State::Locked, "locked");
    const double pathDelay = servo.pathDelayNs();
    CHECK(std::fabs(pathDelay - kPathDelay) < 1000, "path delay 300 us (" << pathDelay << ")");
    const uint32_t generation = servo.generation();

    // The new path is 40 us shorter
    host += kInterval;
    const auto error = servo.lockedLineError(host + kPathDelay - 40000, kTaiEpochNs + host, 0.0);
    CHECK(error && std::fabs(*error - 40000) < 1000, "its Sync lands 40 us above the line");
    const auto residual = servo.lockedLineDelayResidual(host + kPathDelay - 40000,
                                                        kTaiEpochNs + host + 2 * (kPathDelay - 40000), 0.0);
    CHECK(residual && std::fabs(*residual - 2 * (kPathDelay - 40000) - 40000) < 1000,
          "its exchange lands twice the new path delay above the line, plus the 40 us");
    CHECK(servo.state() == Servo::State::Locked, "judging them changes nothing");
    servo.changePath(pathDelay);
    CHECK(servo.state() == Servo::State::Locked && servo.generation() == generation,
          "the line, lock and generation are kept");
    CHECK(servo.pathDelayNs() == pathDelay, "the carried path delay stands until the new path has its own");
    // 70 s: the old path's Syncs leave the 64 s window
    for (int i = 0; i < 560; ++i) {
        host += kInterval;
        servo.onSync(host + kPathDelay - 40000, kTaiEpochNs + host, 0.0);
        servo.onDelay(host + kPathDelay - 40000, kTaiEpochNs + host + 2 * (kPathDelay - 40000), 0.0);
    }
    CHECK(servo.state() == Servo::State::Locked && servo.generation() == generation,
          "still locked on the same timeline");
    CHECK(std::fabs(servo.pathDelayNs() - (kPathDelay - 40000)) < 2000,
          "the path delay comes down to the new path's 260 us once its floor is released (" << servo.pathDelayNs()
                                                                                             << ")");
    const auto estimate = servo.estimate();
    CHECK(estimate && std::fabs(static_cast<double>(static_cast<int64_t>(estimate->masterAt(host) -
                                                                         (kTaiEpochNs + host)))) < 2000,
          "and the estimate is the master's time");
}

// #54: holdover does not last for ever
void testHoldoverEnds() {
    std::cout << "Holdover gives up after 60 s: acquiring, on a new timeline" << std::endl;
    Simulation sim(Master{}, Network{}, 4.0, 12);
    sim.runUntil(120);
    const uint32_t generation = sim.measure().generation;
    sim.servo.holdover(sim.nowNs());
    sim.skipTo(179);
    sim.servo.tick(sim.nowNs());
    CHECK(sim.measure().state == Servo::State::Holdover, "59 s: still in holdover");
    sim.skipTo(181);
    sim.servo.tick(sim.nowNs());
    const Run after = sim.measure();
    CHECK(after.state == Servo::State::Acquiring && !sim.servo.estimate() && after.generation == generation + 1,
          "61 s: acquiring, no estimate, a new timeline (state " << int(after.state) << ", generation "
                                                                    << after.generation << ")");
    sim.runUntil(300);
    CHECK(sim.measure().state == Servo::State::Locked, "and locks again when Syncs return");
}

// #242: holdover keeps a locked line, so the first Sync accepted after it
// is judged by the hold test, not the acquisition test. Here every recent
// Sync is 150 us late: within the hold threshold (200 us), outside the
// acquisition threshold (100 us), so the acquisition test would drop the
// held line to Acquiring and the device clock would stop following it
void testHoldoverReturnsToLockedOnFirstSync() {
    std::cout << "The first Sync after holdover is judged as a held lock" << std::endl;
    Servo servo;
    constexpr uint64_t kInterval = 250000000;  // 4 Sync/s, no queueing, no noise
    uint64_t host = 0;
    auto sync = [&servo, &host](uint64_t lateNs) {
        host += kInterval;
        servo.onSync(host + lateNs, kTaiEpochNs + host, 0.0);
    };
    for (int i = 0; i < 400; ++i) sync(0);
    CHECK(servo.state() == Servo::State::Locked, "100 s of clean Syncs: locked");
    const uint32_t generation = servo.generation();
    const size_t late = Servo::Config{}.lockHistory - 1;
    for (size_t i = 0; i < late; ++i) sync(150000);
    CHECK(servo.state() == Servo::State::Locked, late << " Syncs 150 us late: still locked");

    servo.holdover(host + kInterval);
    CHECK(servo.state() == Servo::State::Holdover, "the master goes: holdover");
    host += 5 * 1000000000ULL;  // 5 s without Syncs
    sync(150000);
    CHECK(servo.state() == Servo::State::Locked && servo.generation() == generation,
          "the first Sync back, 150 us late: locked on the same timeline (state " << int(servo.state())
                                                                                  << ")");
}

// #279: the hold test can also fail on the first Sync after holdover. Here
// the held line is only just good enough to stay locked (as few good recent
// Syncs as the hold test allows), and the master's rate changed while it was
// quiet, so the first Sync back lands 300 us above the line: outside the hold
// threshold (200 us), short of a step (500 us). The line no longer predicts,
// so the servo drops to Acquiring on the same timeline. The same Sync on the
// line returns it to Locked, so the drop is down to the line alone
void testHoldoverFallsToAcquiringWhenLineNoLongerPredicts() {
    std::cout << "A held line that no longer predicts drops to Acquiring" << std::endl;
    const Servo::Config config;
    Servo servo(config);
    constexpr uint64_t kInterval = 250000000;  // 4 Sync/s, no queueing, no noise
    uint64_t host = 0;
    // A Sync that arrives lateNs after the line predicts, or masterAheadNs
    // earlier in the master's time than the line predicts
    auto sync = [&host](Servo& s, uint64_t lateNs, uint64_t masterAheadNs) {
        s.onSync(host + lateNs, kTaiEpochNs + host + masterAheadNs, 0.0);
    };
    for (int i = 0; i < 400; ++i) {
        host += kInterval;
        sync(servo, 0, 0);
    }
    CHECK(servo.state() == Servo::State::Locked, "100 s of clean Syncs: locked");
    const uint32_t generation = servo.generation();
    const auto good = static_cast<size_t>(std::ceil(config.holdGoodFraction * static_cast<double>(config.holdHistory)));
    for (size_t i = 0; i < config.holdHistory - good; ++i) {
        host += kInterval;
        sync(servo, 300000, 0);
    }
    CHECK(servo.state() == Servo::State::Locked,
          config.holdHistory - good << " Syncs 300 us late, " << good << " good ones left: still locked");

    servo.holdover(host + kInterval);
    CHECK(servo.state() == Servo::State::Holdover, "the master goes: holdover");
    host += 5 * 1000000000ULL;  // 5 s without Syncs
    Servo onLine = servo;
    sync(onLine, 0, 0);
    CHECK(onLine.state() == Servo::State::Locked && onLine.generation() == generation,
          "the first Sync back on the line: locked (state " << int(onLine.state()) << ")");
    sync(servo, 0, 300000);
    CHECK(servo.state() == Servo::State::Acquiring && servo.generation() == generation,
          "the first Sync back 300 us above the line: acquiring on the same timeline (state "
              << int(servo.state()) << ", generation " << servo.generation() << ")");
}

// #242: holdover() is a transition from Locked only. Called again while in
// holdover it changes nothing, so the holdover limit runs from the first call
void testHoldoverOnlyFromLocked() {
    std::cout << "Holdover is entered once, from Locked, and its limit runs from then" << std::endl;
    Simulation sim(Master{}, Network{}, 4.0, 12);
    sim.runUntil(120);
    const uint32_t generation = sim.measure().generation;
    sim.servo.holdover(sim.nowNs());
    sim.skipTo(150);
    sim.servo.holdover(sim.nowNs());  // the Announce timeout repeats
    sim.servo.tick(sim.nowNs());
    CHECK(sim.measure().state == Servo::State::Holdover, "30 s: still in holdover");
    sim.skipTo(181);
    sim.servo.tick(sim.nowNs());
    CHECK(sim.measure().state == Servo::State::Acquiring && sim.measure().generation == generation + 1,
          "61 s after the first call: acquiring on a new timeline (state " << int(sim.measure().state) << ")");
    sim.servo.holdover(sim.nowNs());
    CHECK(sim.measure().state == Servo::State::Acquiring, "acquiring: holdover() changes nothing");
}

// Over many networks, not one lucky run: once settled, the servo stays
// locked almost all the time, and whenever it says it is locked, its phase
// is close. A deliberately harsh network: 80% of packets queued up to 0.5 ms.
void testStaysLockedAndAccurate() {
    std::cout << "20 networks at 1 and 8 Sync/s: locked >= 95% of the time, within 50 us when locked" << std::endl;
    double worstLocked = 0;
    double leastLocked = 100;
    for (double hz : {1.0, 8.0}) {
        for (uint32_t seed = 11; seed <= 20; ++seed) {
            Simulation sim(Master{}, Network{}, hz, seed);
            int locked = 0;
            int total = 0;
            for (int t = 121; t <= 600; ++t) {
                sim.runUntil(t);
                const Run r = sim.measure();
                ++total;
                if (r.state == Servo::State::Locked) {
                    ++locked;
                    worstLocked = std::max(worstLocked, std::fabs(r.phaseErrorNs));
                }
            }
            leastLocked = std::min(leastLocked, 100.0 * locked / total);
        }
    }
    std::cout << "  least locked run " << leastLocked << "%, worst phase while locked " << worstLocked / 1000 << " us"
              << std::endl;
    CHECK(leastLocked >= 95.0, "every run should be locked at least 95% of the time (" << leastLocked << "%)");
    CHECK(worstLocked < 50000, "phase within 50 us whenever locked (" << worstLocked << " ns)");
}

// Delays on macOS come in bursts: whole seconds in which every packet is
// late. Lock must ride through them, as the estimate does
void testStaysLockedThroughBursts() {
    std::cout << "16 Sync/s, every packet late for 1 s in 4: stays locked, within 50 us" << std::endl;
    Network bursty;
    bursty.burstEverySeconds = 4.0;
    bursty.burstSeconds = 1.0;
    double leastLocked = 100;
    double worstLocked = 0;
    for (uint32_t seed = 31; seed <= 40; ++seed) {
        Simulation sim(Master{}, bursty, 16.0, seed);
        int locked = 0;
        int total = 0;
        for (double t = 30; t <= 300; t += 0.25) {
            sim.runUntil(t);
            const Run r = sim.measure();
            ++total;
            if (r.state == Servo::State::Locked) {
                ++locked;
                worstLocked = std::max(worstLocked, std::fabs(r.phaseErrorNs));
            }
        }
        leastLocked = std::min(leastLocked, 100.0 * locked / total);
    }
    std::cout << "  least locked run " << leastLocked << "%, worst phase while locked " << worstLocked / 1000 << " us"
              << std::endl;
    CHECK(leastLocked >= 99.0, "locked at least 99% of the time (" << leastLocked << "%)");
    CHECK(worstLocked < 50000, "phase within 50 us whenever locked (" << worstLocked << " ns)");
}

// #149: a forged Delay_Resp can claim any t4. One that puts the path delay
// at zero or less is not used. One alone far below every other exchange and
// the current path delay is not used either, but lowers the path delay by
// delayLonePullNs while it is in the history (#314), and no further; a
// genuine one is used. A real fall in the path delay is taken up once a
// second exchange shows it, and then followed at the capped rate
void testForgedDelayRespCannotPinThePathDelay() {
    std::cout << "A forged Delay_Resp cannot pin the path delay; a real change is followed" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 5);
    sim.runUntil(120);
    // Within 5 us of it from here on: the oldest exchange leaves the history
    // as each new one comes, which can move the least-queued a little
    const double steady = sim.servo.pathDelayNs();
    CHECK(sim.servo.state() == Servo::State::Locked && std::fabs(steady - 300000) < 5000,
          "locked with the path delay near 300 us (" << steady << ")");
    Master& master = sim.master();
    uint64_t t3 = sim.nowNs();
    auto next = [&t3] { t3 += 1000000000; };  // 1 s apart: the fall cap is per second

    // t4 at the master's time for t3 less the path delay: no delay at all
    next();
    CHECK(!sim.servo.onDelay(t3, master.at(t3) - 300000, 0.0), "a zero delay is not used");
    CHECK(std::fabs(sim.servo.pathDelayNs() - steady) < 5000,
          "a zero delay leaves the path delay (" << sim.servo.pathDelayNs() << ")");
    next();
    CHECK(!sim.servo.onDelay(t3, t3, 0.0), "t4 equal to t3 is not used");
    CHECK(std::fabs(sim.servo.pathDelayNs() - steady) < 5000,
          "t4 equal to t3 leaves the path delay (" << sim.servo.pathDelayNs() << ")");
    // 30 us each way: clearly above zero, so only the check on a lone low
    // exchange stands in its way
    const Servo::Config config;
    next();
    CHECK(!sim.servo.onDelay(t3, master.at(t3) - 300000 + 60000, 0.0), "a 30 us delay among 300 us ones is not used");
    CHECK(sim.servo.pathDelayNs() >= steady - config.delayLonePullNs && sim.servo.pathDelayNs() < steady - 1000,
          "a 30 us delay lowers the path delay, by at most " << config.delayLonePullNs << " ns (" << steady
                                                              << " to " << sim.servo.pathDelayNs() << ")");
    // Genuine replies from here on; the forged one stays in the history for
    // 63 more exchanges. The path delay falls, at the capped rate, to
    // delayLonePullNs below them and stops there
    double lowest = sim.servo.pathDelayNs();
    for (int i = 0; i < 63; ++i) {
        next();
        CHECK(sim.servo.onDelay(t3, master.at(t3 + 300000), 0.0), "a genuine reply is used");
        lowest = std::min(lowest, sim.servo.pathDelayNs());
    }
    CHECK(std::fabs(lowest - (300000 - config.delayLonePullNs)) < 5000,
          "while the forged reply is in the history, the path delay is lowered by " << config.delayLonePullNs
                                                                                    << " ns and no more (" << lowest
                                                                                    << ")");
    next();
    CHECK(sim.servo.onDelay(t3, master.at(t3 + 300000), 0.0), "a genuine reply is used");
    CHECK(std::fabs(sim.servo.pathDelayNs() - 300000) < 5000,
          "once the forged reply leaves the history, the path delay is back near 300 us ("
              << sim.servo.pathDelayNs() << ")");

    // The Delay_Req path gets 200 us shorter. Only Delay_Reqs are fed here,
    // so the Sync line stays put and the path delay, half the round trip,
    // falls from 300 to 200 us. The first exchange is alone, so it may lower
    // the path delay only by delayLonePullNs, and once locked only at the
    // capped rate
    const double first = sim.servo.pathDelayNs();
    next();
    CHECK(!sim.servo.onDelay(t3, master.at(t3 + 100000), 0.0), "the first exchange at the new delay waits for a second");
    const double firstFall = config.delayMaxFallFraction * first + config.delayMaxFallNs;
    CHECK(sim.servo.pathDelayNs() >= first - firstFall - 1 && sim.servo.pathDelayNs() < first - 1000,
          "one exchange lowers the path delay, by at most " << firstFall << " ns (" << first << " to "
                                                             << sim.servo.pathDelayNs() << ")");
    const double before = sim.servo.pathDelayNs();
    next();
    CHECK(sim.servo.onDelay(t3, master.at(t3 + 100000), 0.0), "a second exchange at the new delay is used");
    const double maxFall = config.delayMaxFallFraction * before + config.delayMaxFallNs;
    CHECK(sim.servo.pathDelayNs() < before - 1000 && sim.servo.pathDelayNs() >= before - maxFall - 1,
          "the path delay starts down, by at most " << maxFall << " ns (" << before << " to "
                                                     << sim.servo.pathDelayNs() << ")");
    for (int i = 0; i < 40; ++i) {
        next();
        sim.servo.onDelay(t3, master.at(t3 + 100000), 0.0);
    }
    CHECK(std::fabs(sim.servo.pathDelayNs() - 200000) < 5000,
          "40 exchanges later it has reached 200 us (" << sim.servo.pathDelayNs() << ")");
}

// How far one forged reply claiming oneWayNs, among exchanges at 300 us, moves
// the path delay over the 64 exchanges it stays in the history
double singleForgedReplyMove(double oneWayNs) {
    Simulation sim(Master{}, Network{}, 8.0, 5);
    sim.runUntil(120);
    const double steady = sim.servo.pathDelayNs();
    Master& master = sim.master();
    uint64_t t3 = sim.nowNs() + 1000000000;
    sim.servo.onDelay(t3, master.at(t3) - 300000 + static_cast<uint64_t>(2.0 * oneWayNs), 0.0);
    double lowest = sim.servo.pathDelayNs();
    for (int i = 0; i < 63; ++i) {
        t3 += 1000000000;
        sim.servo.onDelay(t3, master.at(t3 + 300000), 0.0);
        lowest = std::min(lowest, sim.servo.pathDelayNs());
    }
    return steady - lowest;
}

// #314: one forged reply moves the path delay by at most the larger of
// delayLonePullNs and half the isolation margin (0.1 x 300 us + 5 us = 35 us),
// wherever it claims to be. The worst was just below the margin: skipped at
// first, it pulled the path delay down by delayLonePullNs, then passed the
// check against the lowered path delay and was used outright (77.5 us for a
// 222.5 us claim)
void testOneForgedReplyMovesThePathDelayALittle() {
    std::cout << "One forged Delay_Resp moves the path delay by at most the stated bound" << std::endl;
    const Servo::Config config;
    const double margin = (config.delayIsolationFraction * 600000 + config.delayIsolationNs) / 2.0;
    const double bound = std::max(config.delayLonePullNs, margin);
    for (double claimUs : {30.0, 150.0, 200.0, 215.0, 220.0, 222.5, 225.0, 230.0, 245.0, 260.0, 265.0, 280.0}) {
        const double moved = singleForgedReplyMove(claimUs * 1000.0);
        std::cout << "  claiming " << claimUs << " us moves it " << moved / 1000 << " us" << std::endl;
        CHECK(moved <= bound + 5000, "a forged " << claimUs << " us reply moves the path delay at most " << bound
                                                 << " ns plus noise (" << moved << ")");
    }
}

// #331: a busy path toward the master, every exchange held 320-396 us
// except the ones fed as unqueued or forged. Feeds Delay_Reqs 1 s apart
struct BusyPath {
    Simulation sim{Master{}, Network{}, 8.0, 5};
    uint64_t t3{0};
    int n{0};

    BusyPath() {
        sim.runUntil(120);
        t3 = sim.nowNs();
    }
    void queued() {
        t3 += 1000000000;
        const uint64_t queueing = 320000 + static_cast<uint64_t>(n++ % 20) * 4000;
        sim.servo.onDelay(t3, sim.master().at(t3 + 300000 + queueing), 0.0);
    }
    // A reply claiming oneWayNs: 300 us is a genuine unqueued one
    void claiming(double oneWayNs) {
        t3 += 1000000000;
        sim.servo.onDelay(t3, sim.master().at(t3) - 300000 + static_cast<uint64_t>(2.0 * oneWayNs), 0.0);
    }
};

// #331: an unqueued exchange that pairs with another near it stays used once
// that one leaves the history, and stops counting once it leaves itself. Here
// a forged reply 20 us low pairs with a genuine one 4 exchanges before the
// genuine one leaves, while the path delay is still high: it keeps the path
// delay coming down, to no more than half the isolation margin below 300 us,
// and once it leaves the history the path delay goes back up
void testConfirmedExchangeCountsOnlyWhileInTheHistory() {
    std::cout << "A confirmed exchange counts until it leaves the history, and no longer" << std::endl;
    const Servo::Config config;
    BusyPath path;
    CHECK(path.sim.servo.state() == Servo::State::Locked, "locked");
    for (size_t i = 0; i < config.delaySamples; ++i) path.queued();
    CHECK(path.sim.servo.pathDelayNs() > 450000,
          "with only queued exchanges in the history the path delay is high (" << path.sim.servo.pathDelayNs() << ")");
    path.claiming(300000);
    for (size_t i = 0; i + 4 < config.delaySamples; ++i) path.queued();
    path.claiming(280000);
    for (int i = 0; i < 2; ++i) path.queued();
    // The genuine one is still in the history: the oldest of the 64
    const double paired = path.sim.servo.pathDelayNs();
    CHECK(path.sim.servo.state() == Servo::State::Locked, "still locked with the pair in the history");
    CHECK(paired > 320000, "the path delay is still coming down at the capped rate (" << paired << ")");
    path.queued();
    const double alone = path.sim.servo.pathDelayNs();
    CHECK(path.sim.servo.state() == Servo::State::Locked, "still locked once the genuine one has left");
    CHECK(alone < paired, "once the genuine one has left, the confirmed forged one still counts and the path delay "
                          "keeps falling (" << paired << " to " << alone << ")");
    // The forged one leaves after delaySamples - 1 more exchanges after it;
    // 3 have come so far
    double lowest = alone;
    for (size_t i = 3; i + 1 < config.delaySamples; ++i) {
        path.queued();
        lowest = std::min(lowest, path.sim.servo.pathDelayNs());
    }
    const double margin = (config.delayIsolationFraction * 600000 + config.delayIsolationNs) / 2.0;
    CHECK(std::fabs(lowest - 280000) < 5000, "it comes down to the forged reply's 280 us (" << lowest << ")");
    CHECK(lowest >= 300000 - margin - 5000,
          "no more than half the isolation margin, " << margin << " ns, below the genuine one (" << lowest << ")");
    path.queued();
    CHECK(path.sim.servo.state() == Servo::State::Locked, "still locked once the forged one has left");
    CHECK(path.sim.servo.pathDelayNs() > 450000,
          "once the confirmed reply leaves the history it no longer counts (" << path.sim.servo.pathDelayNs() << ")");
}

// #331: on a busy path where genuine unqueued exchanges come once in 40 and
// confirm each other, one forged reply, wherever it claims to be and whether
// it comes alone or right after a genuine one, moves the path delay by at
// most the larger of delayLonePullNs and half the isolation margin over the
// 64 exchanges it is in the history. It cannot confirm itself: only one used
// with another near it is confirmed, and a skipped one never is
double forgedMoveOnBusyPath(double oneWayNs, bool afterGenuine) {
    BusyPath path;
    const size_t history = Servo::Config{}.delaySamples;
    int sinceGenuine = 0;
    auto next = [&] {
        if (++sinceGenuine == 40) {
            path.claiming(300000);
            sinceGenuine = 0;
        } else {
            path.queued();
        }
    };
    for (size_t i = 0; i < 3 * history; ++i) next();
    const double steady = path.sim.servo.pathDelayNs();
    CHECK(std::fabs(steady - 300000) < 5000, "genuine unqueued exchanges once in 40 keep the path delay at 300 us ("
                                                 << steady << ")");
    while (sinceGenuine != (afterGenuine ? 0 : 20)) next();
    path.claiming(oneWayNs);
    ++sinceGenuine;
    double lowest = path.sim.servo.pathDelayNs();
    for (size_t i = 0; i + 1 < history; ++i) {
        next();
        lowest = std::min(lowest, path.sim.servo.pathDelayNs());
    }
    return steady - lowest;
}

void testForgedReplyCannotConfirmItself() {
    std::cout << "On a busy path one forged Delay_Resp still moves the path delay by at most the stated bound"
              << std::endl;
    const Servo::Config config;
    const double margin = (config.delayIsolationFraction * 600000 + config.delayIsolationNs) / 2.0;
    const double bound = std::max(config.delayLonePullNs, margin);
    for (bool afterGenuine : {false, true}) {
        for (double claimUs : {30.0, 150.0, 200.0, 250.0, 260.0, 265.0, 270.0, 280.0, 290.0}) {
            const double moved = forgedMoveOnBusyPath(claimUs * 1000.0, afterGenuine);
            std::cout << "  claiming " << claimUs << " us" << (afterGenuine ? " right after a genuine one" : "")
                      << " moves it " << moved / 1000 << " us" << std::endl;
            CHECK(moved <= bound + 5000, "a forged " << claimUs << " us reply moves the path delay at most " << bound
                                                     << " ns plus noise (" << moved << ")");
        }
    }
}

// #149: forged Delay_Resps that answer every Delay_Req, claiming 9% less each
// second, never stand alone, so only the cap on how fast a locked path delay
// may fall holds them back. Returns the seconds of forged replies, from 120 s,
// until the path delay is 100 us (the lock threshold) below where it stood; 0
// if it never gets there by 240 s. A change that makes it quicker fails the
// tests that use it
int secondsToForge100us(Simulation& sim) {
    sim.forgery = Forgery{1, 120.0, 0.91 * 300000.0, std::pow(0.91, 1.0 / sim.delayReqHz)};
    sim.runUntil(120);
    const double steady = sim.servo.pathDelayNs();
    for (int t = 121; t <= 240; ++t) {
        sim.runUntil(t);
        if (sim.servo.pathDelayNs() < steady - 100000) return t - 120;
    }
    return 0;
}

void testForgedRampIsSlowed() {
    std::cout << "A forged ramp of Delay_Resps moves the path delay only at the capped rate" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 6);
    const int seconds = secondsToForge100us(sim);
    std::cout << "  100 us off after " << seconds << " s of forged replies" << std::endl;
    CHECK(seconds > 0, "the ramp moves the path delay 100 us within 120 s");
    CHECK(seconds >= 15, "the ramp takes at least 15 s to move the path delay 100 us (" << seconds << " s)");
}

// #313: the master sets the Delay_Req rate, up to 128 per second, and a
// forger can ask for that too. The cap is per second, so the same forged ramp
// takes as long at that rate as at one per second. A cap per exchange let it
// follow the forged claims, 9% a second
void testForgedRampIsSlowedAtAHighDelayReqRate() {
    std::cout << "At 128 Delay_Req per second, a forged ramp is no faster" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 6);
    sim.delayReqHz = 128.0;
    const int seconds = secondsToForge100us(sim);
    std::cout << "  100 us off after " << seconds << " s of forged replies" << std::endl;
    CHECK(seconds > 0, "the ramp moves the path delay 100 us within 120 s");
    CHECK(seconds >= 15, "the ramp takes at least 15 s to move the path delay 100 us (" << seconds << " s)");
}

// #149: on a busy path toward the master, unqueued Delay_Reqs are rare. After
// a stretch with none in the history, a plain minimum drops to the first one
// at once; the servo lowers the path delay only by delayLonePullNs until a
// second comes (#314), and falls at the capped rate. The path delay is then
// high by up to half the queueing floor (75 us here), as a plain minimum's is
// during the stretch itself. Bounds how often and how far
void testBusyPathIsNotRaised() {
    std::cout << "Few unqueued Delay_Reqs: the path delay stays as low as a plain minimum's" << std::endl;
    Network busy;
    busy.delayReqCleanFraction = 0.05;
    busy.delayReqQueueFloorNs = 150000.0;
    Servo::Config plain;
    plain.delayIsolationHistory = 1000000;
    plain.delayMaxFallFraction = 1.0;
    for (uint32_t seed : {21u, 22u, 23u}) {
        Simulation checked(Master{}, busy, 8.0, seed);
        Simulation minimum(Master{}, busy, 8.0, seed, plain);
        int higher = 0;
        int samples = 0;
        double worst = 0;
        for (int t = 121; t <= 600; ++t) {
            checked.runUntil(t);
            minimum.runUntil(t);
            const double excess = checked.servo.pathDelayNs() - minimum.servo.pathDelayNs();
            worst = std::max(worst, excess);
            if (excess > 5000) ++higher;
            ++samples;
        }
        std::cout << "  seed " << seed << ": more than 5 us higher for " << higher << " of " << samples
                  << " s, at most " << worst / 1000 << " us" << std::endl;
        CHECK(higher <= samples * 15 / 100, "seed " << seed << ": higher than a plain minimum at most 15% of the time ("
                                                    << higher << " of " << samples << " s)");
        CHECK(worst < 85000, "seed " << seed << ": never more than half the floor plus 10 us higher (" << worst << " ns)");
    }
}

// #149: a step in the master's time starts a new timeline. Forged Syncs can
// cause one, so the path delay must not start again from nothing: a forged
// Delay_Resp in the new timeline's first exchanges can't lower it
void testRestartKeepsThePathDelay() {
    std::cout << "A new timeline of the same master keeps the path delay" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 7);
    sim.runUntil(120);
    const double steady = sim.servo.pathDelayNs();
    const uint32_t generation = sim.servo.generation();
    sim.master().stepNs = 20000000;
    sim.runUntil(121);
    CHECK(sim.servo.generation() == generation + 1, "a 20 ms step starts a new timeline");
    CHECK(sim.servo.pathDelayNs() >= steady - 5000,
          "the new timeline starts no lower than the path delay (" << sim.servo.pathDelayNs() << ")");
    const uint64_t t3 = sim.nowNs() + 100000000;
    const bool counted = sim.servo.onDelay(t3, sim.master().at(t3) - 300000 + 60000, 0.0);
    // Too few exchanges yet to call it alone, so it counts: only the path
    // delay kept from the old timeline holds it off
    CHECK(counted, "the new timeline has too few exchanges to set a forged reply aside");
    CHECK(sim.servo.pathDelayNs() >= steady - 5000,
          "a forged 30 us reply early in the new timeline does not lower it (" << sim.servo.pathDelayNs() << ")");
    sim.runUntil(240);
    CHECK(sim.servo.state() == Servo::State::Locked && std::fabs(sim.servo.pathDelayNs() - 300000) < 10000,
          "locked again with the path delay near 300 us (" << sim.servo.pathDelayNs() << ")");
}

// #329: the path delay is worked out on every Sync and Delay_Resp, on the PTP
// thread, at up to 128 Delay_Reqs a second. It must not allocate each time.
// The deque of exchanges allocates a block now and then, so a few are allowed
void testPathDelayDoesNotAllocatePerExchange() {
    std::cout << "Working out the path delay does not allocate per exchange" << std::endl;
    Simulation sim(Master{}, Network{}, 8.0, 5);
    sim.runUntil(120);
    CHECK(sim.servo.state() == Servo::State::Locked, "locked, with a full history of exchanges");
    Master& master = sim.master();
    uint64_t t3 = sim.nowNs();
    constexpr int kExchanges = 2000;
    const std::size_t before = allocations;
    for (int i = 0; i < kExchanges; ++i) {
        t3 += 7812500;  // 128 a second
        sim.servo.onDelay(t3, master.at(t3 + 300000), 0.0);
    }
    const std::size_t made = allocations - before;
    std::cout << "  " << made << " allocations in " << kExchanges << " exchanges" << std::endl;
    CHECK(made < kExchanges / 4, "far fewer allocations than exchanges (" << made << ")");
    CHECK(std::fabs(sim.servo.pathDelayNs() - 300000) < 10000,
          "and the path delay is still near 300 us (" << sim.servo.pathDelayNs() << ")");
}

// #329: the simulation's Delay_Reqs held at least delayReqQueueFloorNs, with
// the floor above jitterNs, are held at the floor: never less, and the extra
// over it is never negative. The path delay is then half the round trip
// with the floor added: (300 + 300 + 200) / 2 = 400 us
void testSimulationHoldsAtTheFloorAboveJitter() {
    std::cout << "Simulation: a Delay_Req queue floor above the jitter holds every Delay_Req at the floor" << std::endl;
    Network network;
    network.jitterNs = 100000.0;
    network.delayReqCleanFraction = 0.0;
    network.delayReqQueueFloorNs = 200000.0;
    Simulation sim(Master{}, network, 8.0, 5);
    sim.runUntil(120);
    CHECK(std::fabs(sim.servo.pathDelayNs() - 400000) < 10000,
          "the path delay includes the whole floor (" << sim.servo.pathDelayNs() << ")");
}

// #196: ptp.json can set each of these to either end of its range
// (PtpSettings.cpp). At each end the servo still locks and stays right
void testLocksAtTheEndsOfTheSettingRanges() {
    std::cout << "Each setting at either end of its ptp.json range: locks at 1 Sync/s" << std::endl;
    const struct {
        const char* name;
        double Servo::Config::* value;
        double lowest, highest;
    } settings[] = {
        {"window", &Servo::Config::windowSeconds, 32.0, 128.0},
        {"lock threshold", &Servo::Config::lockThresholdNs, 50000.0, 250000.0},
        {"holdover limit", &Servo::Config::holdoverLimitSeconds, 10.0, 120.0},
        {"max rate error", &Servo::Config::maxRateErrorPpm, 200.0, 800.0},
    };
    for (const auto& s : settings) {
        for (const double value : {s.lowest, s.highest}) {
            Servo::Config config;
            config.*s.value = value;
            // As ptp.json has it: the holdover limit below the window
            if (config.windowSeconds < 64.0) config.holdoverLimitSeconds = config.windowSeconds - 4.0;
            if (config.holdoverLimitSeconds > 60.0) config.windowSeconds = 128.0;
            Simulation sim(Master{}, Network{}, 1.0, 1, config);
            sim.runUntil(180);
            const Run r = sim.measure();
            std::cout << "  " << s.name << " " << value << ": phase error " << r.phaseErrorNs / 1000 << " us"
                      << std::endl;
            CHECK(r.state == Servo::State::Locked && std::fabs(r.phaseErrorNs) < 50000,
                  s.name << " " << value << ": locked within 50 us (" << r.phaseErrorNs << " ns)");
        }
    }
}

// #196: maxRateErrorPpm decides which master is too far off to be a clock,
// and at the top of its range a step at 1 Sync/s is still followed
void testMaxRateErrorSetting() {
    std::cout << "A master 750 ppm off locks only with a higher max rate error" << std::endl;
    Master fast;
    fast.skewPpm = 750.0;
    Servo::Config config;
    config.maxRateErrorPpm = 800.0;
    Simulation refused(fast, Network{}, 1.0, 1);
    Simulation followed(fast, Network{}, 1.0, 1, config);
    refused.runUntil(120);
    followed.runUntil(120);
    CHECK(refused.servo.state() == Servo::State::Acquiring, "never locked at the default 500 ppm");
    CHECK(followed.servo.state() == Servo::State::Locked, "locked at 800 ppm");
    const uint32_t generation = followed.servo.generation();
    followed.master().stepNs = 1000000000;
    followed.runUntil(130);
    CHECK(followed.servo.generation() == generation + 1, "a 1 s step starts one new timeline");
}

} // namespace

// `seconds` of unqueued Syncs from a master exactly in step with the host
// clock, `aheadNs` ahead of it. hostNs: when the next one comes
void feedSyncs(Servo& servo, uint64_t& hostNs, double hz, double seconds, uint64_t aheadNs = 0) {
    const auto count = static_cast<int>(hz * seconds);
    for (int i = 0; i < count; ++i, hostNs += static_cast<uint64_t>(1e9 / hz)) {
        servo.onSync(hostNs, kTaiEpochNs + hostNs + aheadNs, 0.0);
    }
}

// #346: the limit on the Syncs kept is above what any real master sends
void testTheLimitOnSyncsLeavesAFullWindow() {
    std::cout << "#346: a full window of Syncs is kept at the fastest rates" << std::endl;
    const std::pair<double, double> cases[] = {{32.0, 16.0}, {64.0, 16.0}, {128.0, 16.0}, {32.0, 128.0}};
    for (const auto& [window, hz] : cases) {
        Servo::Config config;
        config.windowSeconds = window;
        Servo servo(config);
        uint64_t hostNs = 1000000000;
        feedSyncs(servo, hostNs, hz, window + 2.0);
        const auto full = static_cast<size_t>(window * hz) + 1;
        CHECK(servo.syncsKept() == full, hz << " Sync/s, " << window << " s window: " << servo.syncsKept()
              << " Syncs kept, " << full << " fill it");
        CHECK(servo.state() == Servo::State::Locked, hz << " Sync/s, " << window << " s window: Locked");
    }
}

// #346: every pass over the Syncs is over those kept, so their number also
// bounds the work for each Sync
void testAFloodOfSyncsIsBounded() {
    std::cout << "#346: a flood of Syncs is bounded, and not Locked on once little history is left" << std::endl;
    for (const bool afterAStep : {false, true}) {
        const std::string name = afterAStep ? "after a small step up" : "steady";
        Servo::Config config;
        config.windowSeconds = 32.0;
        config.maxSyncsPerSecond = 40.0;
        constexpr size_t kMost = 1280;
        Servo servo(config);
        uint64_t hostNs = 1000000000;
        feedSyncs(servo, hostNs, 8.0, 60.0);
        const uint64_t aheadNs = afterAStep ? 200000 : 0;
        // Less than minSpanSeconds, so after a step the rate from before it still holds
        feedSyncs(servo, hostNs, 8.0, 7.0, aheadNs);
        CHECK(servo.state() == Servo::State::Locked && servo.generation() == 1, name << ": Locked before the flood");

        size_t most = 0;
        for (int i = 0; i < 2000; ++i) {
            feedSyncs(servo, hostNs, 1000.0, 0.001, aheadNs);
            most = std::max(most, servo.syncsKept());
        }
        CHECK(most == kMost, name << ": at most " << kMost << " Syncs kept (" << most << ")");
        CHECK(servo.state() != Servo::State::Locked, name << ": not Locked on 1.3 s of Syncs");

        feedSyncs(servo, hostNs, 8.0, 12.0, aheadNs);
        CHECK(servo.syncsKept() <= kMost, name << ": still at most that many after it (" << servo.syncsKept() << ")");
        CHECK(servo.state() == Servo::State::Locked && servo.generation() == 1,
              name << ": Locked again 12 s after it, on the same timeline");
    }
}

int main() {
    testTheLimitOnSyncsLeavesAFullWindow();
    testAFloodOfSyncsIsBounded();
    testLocksAtTheEndsOfTheSettingRanges();
    testMaxRateErrorSetting();
    testLocksAtOneSyncPerSecond();
    testFasterSyncLocksSooner();
    testEpochsAndSkews();
    testOutliersAreIgnored();
    testLockIsJudgedIndependently();
    testStaysLockedThroughBursts();
    testGrandmasterTimeStep();
    testABurstConfirmsAStepOnce();
    testRepeatedSyncsStartNoNewTimeline();
    testRepeatedSyncsCountOnceTowardLock();
    testOneSyncAndItsRepeatsConfirmNoStepOnAYoungLine();
    testSyncsSentOnceAreNotRepeats();
    testSmallGrandmasterStepIsFollowed();
    testDownStepDropsLockByNextDelayReq();
    testIsolatedPositiveExcursionIsNotAStep();
    testLoneEarlySyncWhileCongestedIsDropped();
    testStepUpDuringCongestionIsFollowed();
    testLoneEarlySyncOnAYoungLineIsDropped();
    testSmallEarlySyncsDoNotLiftTheLine();
    testSmallRiseOfTheLineIsFollowed();
    testSyncsBelowTheLineDoNotPullItDown();
    testALoneUnqueuedSyncOnASparsePathIsKept();
    testAnEarlySyncConfirmingAStepIsJudged();
    testLeavingASyncOutCorrectsThePathDelay();
    testAStepDownAfterASmallStepUpIsFollowed();
    testASmallStepUpIsFollowedSoon();
    testASmallStepUpOnALineTrustedBeforeIsFollowed();
    testASmallStepDownIsFollowed();
    testASmallStepDownIsFoundLater();
    testQueuedSyncsAreNotASmallStepDown();
    testAChangeOfRateIsNotASmallStep();
    testTwoEarlySyncsAreNotASmallStep();
    testAStepWithEveryThirdSyncHeldIsFollowed();
    testASmallStepWithEveryThirdSyncHeldIsFollowed();
    testAnEarlySyncBeforeASmallStepKeepsThePathDelay();
    testOneForgedReplyAcrossASmallStepMovesThePathDelayALittle();
    testNothingOfASmallStepIsLeftOnANewTimeline();
    testSustainedQueueBurstsAreNotSteps();
    testQueueRecoveryAfterStartupBurstIsNotAStep();
    testStepDownWithoutDelayResponsesIsFollowed();
    testStepDownAfterDelayResponsesStopIsFollowed();
    testSyncOnlyQueueingKeepsTheLineAndARealJumpIsFollowed();
    testSyncOnlyQueueingAfterASyncGapKeepsTheLine();
    testDuplicateSyncTimesKeepTheSlopeFinite();
    testStepOnAnAlternatingPathIsFollowed();
    testHoldover();
    testHoldoverStepIsNotLocked();
    testNoHoldoverBeforeLock();
    testImplausibleRateNeverLocks();
    testSyncTimeout();
    testSyncTimeoutUsesTheAdvertisedInterval();
    testSyncTimeoutCountsRepeatedSyncsOnce();
    testChangePathKeepsTheLine();
    testHoldoverEnds();
    testHoldoverReturnsToLockedOnFirstSync();
    testHoldoverFallsToAcquiringWhenLineNoLongerPredicts();
    testHoldoverOnlyFromLocked();
    testStaysLockedAndAccurate();
    testForgedDelayRespCannotPinThePathDelay();
    testOneForgedReplyMovesThePathDelayALittle();
    testConfirmedExchangeCountsOnlyWhileInTheHistory();
    testForgedReplyCannotConfirmItself();
    testForgedRampIsSlowed();
    testForgedRampIsSlowedAtAHighDelayReqRate();
    testBusyPathIsNotRaised();
    testRestartKeepsThePathDelay();
    testPathDelayDoesNotAllocatePerExchange();
    testSimulationHoldsAtTheFloorAboveJitter();

    std::cout << "\nPTP servo: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
