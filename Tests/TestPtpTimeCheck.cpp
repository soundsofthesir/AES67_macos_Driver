//
// TestPtpTimeCheck.cpp
// AES67 macOS Driver
// Whether the last packets confirm the servo's time (Ptp::TimeCheck): each rule
// alone, with packets made by hand, and then beside the real servo in
// simulation (#337, #339, #342, #362, #367, #312). Deterministic (fixed seeds).
//

#include "../NetworkEngine/PTP/PtpTimeCheck.h"
#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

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
using State = Servo::State;

constexpr double kStepSeconds = 0.125;

// A servo that stands still, and packets around its line. A Sync `syncUs` and a
// Delay_Req `delayUs` later than an unqueued one, every kStepSeconds
struct ByHand {
    static constexpr double kPathNs = 60000.0;
    TimeCheck check;
    TimeCheck::Following now;
    uint64_t hostNs{1000ULL * 1000000000ULL};
    double delayEverySeconds{kStepSeconds};
    double nextDelaySeconds{0.0};

    explicit ByHand(TimeCheck::Config config = {}) : check(config) {
        now.state = State::Locked;
        now.generation = 1;
        now.time = Servo::Estimate{0, kTaiEpochNs, 1.0};
        now.pathDelayNs = kPathNs;
    }
    uint64_t after(double us) const { return now.time->masterAt(hostNs) + static_cast<uint64_t>(std::llround(us * 1000.0)); }
    void sync(double lateUs) { check.onSync(hostNs, after(-kPathNs / 1000.0 - lateUs), 0.0); }
    void delay(double lateUs) { check.onDelay(hostNs, after(kPathNs / 1000.0 + lateUs), 0.0); }

    /// How many seconds of `seconds` the time was confirmed
    double run(double seconds, double delayUs = 0.0, double syncUs = 0.0, bool answers = true) {
        double confirmed = 0.0;
        for (double t = 0.0; t < seconds; t += kStepSeconds) {
            hostNs += static_cast<uint64_t>(kStepSeconds * 1e9);
            nextDelaySeconds -= kStepSeconds;
            sync(syncUs);
            if (answers && nextDelaySeconds <= 0.0) {
                delay(delayUs);
                nextDelaySeconds = delayEverySeconds;
            }
            check.update(hostNs, now);
            if (check.isConfirmed()) confirmed += kStepSeconds;
        }
        return confirmed;
    }
    void moveLine(double us) { now.time->masterAnchorNs += static_cast<uint64_t>(std::llround(us * 1000.0)); }
};

void testAFreshLockHasToBeConfirmed() {
    std::cout << "The time is confirmed once the packets have fitted for a while" << std::endl;
    const TimeCheck::Config config;
    ByHand mac;
    CHECK(!mac.check.isConfirmed(), "not before the first packet");
    CHECK(mac.run(config.returnSeconds) == 0.0, "not at once");
    CHECK(mac.run(1.0) > 0.5 && mac.check.isConfirmed(), "but after returnSeconds");
    CHECK(mac.run(300.0) == 300.0, "and it stays so");

    ByHand slow;
    slow.delayEverySeconds = 7.0;
    slow.run(27.0);  // the first packet began the timeline, so the first that fits is the one after it
    CHECK(!slow.check.isConfirmed(), "two Delay_Reqs after the first that fits aren't enough, however long that takes");
    slow.run(3.0);
    CHECK(slow.check.isConfirmed(), "three are");
}

void testNoAnswerIsNoConfirmation() {
    std::cout << "Without a Delay_Resp the time is never confirmed" << std::endl;
    ByHand mac;
    CHECK(mac.run(120.0, 0.0, 0.0, false) == 0.0, "the master answers none");
    mac.run(20.0);
    CHECK(mac.check.isConfirmed(), "it answers");
    CHECK(mac.run(60.0, 0.0, 0.0, false) < 33.0 && !mac.check.isConfirmed(), "and stops: until the last ones are too old");

    ByHand unmeasured;
    unmeasured.now.pathDelayNs = 0.0;
    CHECK(unmeasured.run(60.0, -60.0) == 0.0, "nor while the servo has no path delay, whatever the packets say");
}

void testADoubtCountsAtOnce() {
    std::cout << "Delay_Reqs that don't fit the servo's time end the confirmation" << std::endl;
    const double limitUs = TimeCheck::Config{}.limitNs / 1000.0;
    ByHand ahead;
    ahead.run(60.0);
    ahead.run(kStepSeconds, -limitUs - 5.0);
    CHECK(!ahead.check.isConfirmed(), "one that arrived too early for the servo's time is enough");
    ByHand behind;
    behind.run(60.0);
    const double lasted = behind.run(60.0, limitUs + 5.0);
    CHECK(!behind.check.isConfirmed() && lasted <= TimeCheck::Config{}.windowSeconds + 1.0,
          "all of them too late: they may have waited, until none of the window is on time (" << lasted << " s)");

    for (const double us : {-limitUs + 5.0, limitUs - 5.0}) {
        ByHand near;
        near.run(60.0);
        CHECK(near.run(120.0, us) == 120.0, "but not within the limit: " << us << " us");
    }

    ByHand queued;
    queued.run(60.0);
    queued.delay(0.0);
    CHECK(queued.run(30.0, 2000.0) == 30.0, "nor while a few seconds hold every one up");
    for (int i = 0; i < 100; ++i) queued.delay(500.0);
    queued.delay(0.0);
    for (int i = 0; i < 100; ++i) queued.delay(500.0);
    CHECK(queued.run(30.0, 2000.0) == 30.0, "and one on time among many at the same moment still counts");
}

// The network can send any timestamp. The sanitizer builds stop on an overflow
void testATimestampThatIsFarOff() {
    std::cout << "A timestamp that is hundreds of years off is compared like any other" << std::endl;
    // From about here the master's time less the host's no longer fits 63 bits,
    // and its distance from that of a right packet doesn't fit 64
    constexpr uint64_t kFarNs = 10000000000ULL * 1000000000ULL;
    for (const bool isFirst : {false, true}) {
        ByHand mac;
        mac.run(60.0);
        const auto boundNs = mac.check.largestErrorNs();
        const auto far = [&] {
            mac.check.onSync(mac.hostNs, kFarNs, 0.0);
            mac.check.onDelay(mac.hostNs, kFarNs, 0.0);
        };
        mac.hostNs += TimeCheck::kSlotNs;
        if (isFirst) far();
        mac.sync(0.0);
        mac.delay(0.0);
        if (!isFirst) far();
        mac.check.update(mac.hostNs, mac.now);
        CHECK(mac.check.isConfirmed() && boundNs && mac.check.largestErrorNs() == boundNs,
              (isFirst ? "before" : "after") << " a right one of the same moment: nothing changes");
    }
}

void testTheWordDoesNotFlicker() {
    std::cout << "After a doubt the packets have to fit for a while again" << std::endl;
    const TimeCheck::Config config;
    ByHand mac;
    mac.run(60.0);
    // Every tenth second one Delay_Req far too early
    int changes = 0;
    bool wasConfirmed = true;
    for (int i = 0; i < 12; ++i) {
        mac.run(kStepSeconds, -500.0);
        for (int step = 0; step < 79; ++step) {
            mac.run(kStepSeconds);
            changes += mac.check.isConfirmed() != wasConfirmed;
            wasConfirmed = mac.check.isConfirmed();
        }
    }
    CHECK(changes == 1 && !wasConfirmed, "one doubt for all of them, not one each (" << changes << " changes)");
    const double doubted = 120.0 - mac.run(120.0);
    CHECK(mac.check.isConfirmed() && doubted > config.windowSeconds - 10.0 + config.returnSeconds - 1.0 &&
              doubted < config.windowSeconds + config.returnSeconds + 1.0,
          "it is back returnSeconds after the last one left the window (" << doubted << " s)");
}

void testOnlyWhileTheServoIsLocked() {
    std::cout << "The time is confirmed only while the servo is Locked" << std::endl;
    ByHand mac;
    mac.run(60.0);
    mac.now.state = State::Acquiring;
    CHECK(mac.run(20.0) == 0.0, "not while it acquires, though the packets fit");
    mac.now.state = State::Locked;
    mac.run(9.0);
    CHECK(mac.check.isConfirmed(), "locked again");
    mac.now.state = State::Holdover;
    CHECK(mac.run(20.0) == 0.0, "not in holdover");
    mac.now.time.reset();
    mac.now.state = State::Locked;
    CHECK(!mac.check.isConfirmed(), "nor without a time");
}

void testPacketsFromBeforeSayNothing() {
    std::cout << "Packets from before a gap, a new timeline or a jump don't confirm the time after it" << std::endl;
    const auto confirmed = [] {
        ByHand mac;
        mac.run(60.0);
        return mac;
    };
    ByHand gap = confirmed();
    gap.now.state = State::Holdover;
    gap.run(1.0, 0.0, 0.0, false);
    gap.now.state = State::Locked;
    CHECK(gap.run(20.0, 0.0, 0.0, false) == 0.0, "after a gap, until Delay_Reqs are answered again");
    gap.run(9.0);
    CHECK(gap.check.isConfirmed(), "then they do");

    ByHand timeline = confirmed();
    ++timeline.now.generation;
    CHECK(timeline.run(15.0, 0.0, 0.0, false) == 0.0, "on a new timeline");

    ByHand asleep = confirmed();
    asleep.check.forget();
    CHECK(!asleep.check.isConfirmed() && asleep.run(15.0, 0.0, 0.0, false) == 0.0, "when the receiver says so");

    // The servo follows a step: what came before it no longer fits, and is no sign of a fault
    for (const double us : {-300.0, 300.0}) {
        ByHand step = confirmed();
        step.moveLine(us);
        const double doubted = 60.0 - step.run(60.0);
        CHECK(doubted > 7.0 && doubted < 10.0, "a step of " << us << " us is a doubt of returnSeconds, not of the window ("
                                                            << doubted << " s)");
    }
}

void testASlowMasterGetsALongerWindow() {
    std::cout << "A master that wants few Delay_Reqs is judged over a longer time" << std::endl;
    ByHand mac;
    mac.now.logDelayReqInterval = 4;
    mac.delayEverySeconds = 16.0;
    mac.run(100.0);
    CHECK(mac.check.isConfirmed(), "one every 16 s");
    double confirmed = 0.0;
    for (int i = 0; i < 6; ++i) {
        mac.nextDelaySeconds = 0.0;
        confirmed += mac.run(80.0, 0.0) - 80.0;
        mac.nextDelaySeconds = 0.0;
        confirmed += mac.run(48.0, 200.0) - 48.0;
    }
    CHECK(confirmed == 0.0, "three in a row that wait are no fault (" << confirmed << " s)");
    CHECK(mac.run(200.0, 200.0) < 129.0, "but the window has an end");

    ByHand faster;
    faster.now.logDelayReqInterval = 2;
    faster.delayEverySeconds = 4.0;
    faster.run(60.0);
    CHECK(faster.run(60.0, 200.0) == 60.0 && faster.run(10.0, 200.0) < 10.0, "one every 4 s: 64 s of them");
}

void testPeerDelay() {
    std::cout << "With peer delay the link and the Syncs count" << std::endl;
    ByHand mac;
    mac.now.usesPeerDelay = true;
    mac.now.pathDelayNs = 0.0;
    CHECK(mac.run(30.0, 0.0, -60.0, false) == 0.0, "not before the link's delay is measured");
    mac.now.isLinkMeasured = true;
    mac.run(10.0, 0.0, -60.0, false);  // the servo has no path delay of its own, so a Sync on time is on its line
    CHECK(mac.check.isConfirmed() && !mac.check.largestErrorNs(), "confirmed without a Delay_Req, and without a bound");
    mac.run(60.0, 0.0, 40.0, false);
    CHECK(!mac.check.isConfirmed(), "Syncs that all lie off the line are a doubt");
}

void testTheLargestPossibleError() {
    std::cout << "The largest possible error, whatever the delay is each way" << std::endl;
    const double slackUs = TimeCheck::kTimestampNoiseNs / 1000.0;
    ByHand mac;
    CHECK(!mac.check.largestErrorNs(), "none before the time is confirmed");
    mac.run(60.0);
    const auto usOf = [&mac] { return mac.check.largestErrorNs().value_or(-1.0) / 1000.0; };
    CHECK(std::fabs(usOf() - (60.0 + slackUs)) < 0.01, "the path delay, if nothing waits (" << usOf() << " us)");
    mac.run(60.0, 30.0, 10.0);
    CHECK(std::fabs(usOf() - (90.0 + slackUs)) < 0.01, "more if every Delay_Req waits (" << usOf() << " us)");
    mac.run(60.0, 0.0, 250.0);
    CHECK(std::fabs(usOf() - (310.0 + slackUs)) < 0.01, "or every Sync (" << usOf() << " us)");
    mac.run(60.0, -200.0);
    CHECK(!mac.check.isConfirmed() && !mac.check.largestErrorNs(), "none while the time isn't confirmed");
}

// ---------------------------------------------------------------------------
// Beside the real servo
// ---------------------------------------------------------------------------

using Change = std::function<void(Simulation&)>;

struct Situation {
    std::string name;
    double syncHz{8.0};
    double delayReqHz{1.0};
    Network network{};
    NoisyDelayResps noisy{};
    Change at120{};  // what happens after 120 s
};

/// Seconds of all runs, from 60 s to 360 s of each
struct Seconds {
    double locked{0.0};
    double wrong{0.0};       // Locked, and more than 100 us off
    double wrongShown{0.0};  // of them, confirmed
    double right{0.0};       // Locked, and not more than 100 us off
    double rightDoubted{0.0};
    double boundTooSmall{0.0};  // confirmed, and further off than the largest possible error
    int doubts{0};              // how often a confirmed time stopped being so
};

constexpr double kEndSeconds = 360.0;

Simulation simulationOf(const Situation& s, uint32_t seed) {
    Simulation sim(Master{}, s.network, s.syncHz, seed);
    sim.delayReqHz = s.delayReqHz;
    sim.noisyDelayResps = s.noisy;
    sim.logSyncInterval = static_cast<int8_t>(std::lround(-std::log2(s.syncHz)));
    return sim;
}

TimeCheck::Following followingOf(const Servo& servo) {
    TimeCheck::Following now;
    now.state = servo.state();
    now.generation = servo.generation();
    now.time = servo.estimate();
    now.pathDelayNs = servo.pathDelayNs();
    return now;
}

void add(Seconds& sum, const Situation& s, uint32_t seed) {
    Simulation sim = simulationOf(s, seed);
    TimeCheck check;
    sim.onSync = [&check](uint64_t t2, uint64_t t1) { check.onSync(t2, t1, 0.0); };
    sim.onDelay = [&check](uint64_t t3, uint64_t t4) { check.onDelay(t3, t4, 0.0); };
    bool wasConfirmed = false;
    for (double t = kStepSeconds; t <= kEndSeconds; t += kStepSeconds) {
        if (t == 120.0 && s.at120) s.at120(sim);
        sim.runUntil(t);
        sim.servo.tick(sim.nowNs());
        check.update(sim.nowNs(), followingOf(sim.servo));
        const bool isConfirmed = check.isConfirmed();
        if (t > 60.0) {
            const Run now = sim.measure();
            const double offNs = std::fabs(now.phaseErrorNs);
            if (now.state == State::Locked) {
                sum.locked += kStepSeconds;
                (offNs > 100000.0 ? sum.wrong : sum.right) += kStepSeconds;
                if (offNs > 100000.0 && isConfirmed) sum.wrongShown += kStepSeconds;
                if (offNs <= 100000.0 && !isConfirmed) sum.rightDoubted += kStepSeconds;
            }
            if (isConfirmed && offNs > check.largestErrorNs().value_or(0.0)) sum.boundTooSmall += kStepSeconds;
            if (wasConfirmed && !isConfirmed) ++sum.doubts;
        }
        wasConfirmed = isConfirmed;
    }
}

Seconds measure(const Situation& s, uint32_t firstSeed, uint32_t runs) {
    Seconds sum;
    for (uint32_t i = 0; i < runs; ++i) add(sum, s, firstSeed + i);
    std::cout << "  " << s.name << ", " << s.syncHz << " Sync/s: " << sum.wrong << " s wrong, " << sum.wrongShown
              << " of them confirmed; " << sum.right << " s right, " << sum.rightDoubted << " of them doubted, "
              << sum.doubts << " doubts; " << sum.boundTooSmall << " s off by more than the bound" << std::endl;
    return sum;
}

Change step(double us) {
    return [us](Simulation& sim) { sim.master().stepNs += static_cast<int64_t>(us * 1000.0); };
}

constexpr uint32_t kSeed = 12400001;
constexpr uint32_t kRuns = 8;

void testAHealthyNetworkIsConfirmed() {
    std::cout << "Nothing wrong: the time is confirmed and stays so" << std::endl;
    Network lossy;
    lossy.lossFraction = 0.3;
    for (const Situation& s : {Situation{"a busy network", 8.0}, Situation{"a busy network", 1.0},
                               Situation{"a third of the packets lost", 8.0, 1.0, lossy}}) {
        const Seconds sum = measure(s, kSeed, kRuns);
        CHECK(sum.locked > 299.0 * kRuns && sum.wrong == 0.0, "the servo is right");
        CHECK(sum.rightDoubted <= 0.02 * sum.right, "it is doubted for " << sum.rightDoubted << " s");
        CHECK(sum.boundTooSmall == 0.0, "the largest possible error holds");
    }
}

void testWrongTimesAreDoubted() {
    std::cout << "A wrong time that the servo calls Locked is mostly doubted" << std::endl;
    Situation down{"300 us down (#367)", 1.0};
    down.at120 = step(-300.0);
    Situation longer{"a path 200 us longer", 8.0};
    longer.at120 = [](Simulation& sim) { sim.network().delayNs += 200000.0; };
    Situation low{"4 replies 400 us low (#312)", 8.0};
    low.noisy = NoisyDelayResps{120.25, 80.0, 4, -400000.0, -400000.0};
    for (const Situation& s : {down, longer, low}) {
        const Seconds sum = measure(s, kSeed, kRuns);
        CHECK(sum.wrong > 5.0 * kRuns, "the servo stays Locked on it");
        CHECK(sum.wrongShown < 0.3 * sum.wrong, sum.wrongShown << " s of " << sum.wrong << " s are confirmed");
    }
}

void testAMasterThatNeverAnswers() {
    std::cout << "A master that never answers is never confirmed" << std::endl;
    const Seconds sum = measure(Situation{"no Delay_Resp", 8.0, 0.0}, kSeed, 2);
    CHECK(sum.locked > 299.0 * 2 && sum.rightDoubted + sum.wrong - sum.wrongShown == sum.locked,
          "the servo is Locked and the time never confirmed");
}

// It can't: nothing that arrives differs from a path that is longer both ways
void testAPathThatIsSlowerOneWayIsNotSeen() {
    std::cout << "A path that is slower in one direction isn't seen, as the documents say" << std::endl;
    Network oneWay;
    oneWay.asymmetryNs = 300000.0;
    const Seconds sum = measure(Situation{"Syncs 300 us slower", 8.0, 1.0, oneWay}, kSeed, 2);
    CHECK(sum.wrong > 299.0 * 2 && sum.wrongShown > 0.9 * sum.wrong, "wrong, and confirmed");
    CHECK(sum.boundTooSmall == 0.0, "but the largest possible error covers it");
}

void testTheServoIsTheSameBesideTheCheck() {
    std::cout << "The check changes nothing in the servo" << std::endl;
    Situation s{"300 us up"};
    s.at120 = step(300.0);
    Simulation alone = simulationOf(s, kSeed);
    Simulation watched = simulationOf(s, kSeed);
    TimeCheck check;
    watched.onSync = [&check](uint64_t t2, uint64_t t1) { check.onSync(t2, t1, 0.0); };
    watched.onDelay = [&check](uint64_t t3, uint64_t t4) { check.onDelay(t3, t4, 0.0); };
    int differences = 0;
    int doubts = 0;
    for (double t = kStepSeconds; t <= kEndSeconds; t += kStepSeconds) {
        for (Simulation* sim : {&alone, &watched}) {
            if (t == 120.0) s.at120(*sim);
            sim->runUntil(t);
            sim->servo.tick(sim->nowNs());
        }
        check.update(watched.nowNs(), followingOf(watched.servo));
        doubts += !check.isConfirmed();
        const auto a = alone.servo.estimate();
        const auto b = watched.servo.estimate();
        const bool isSameTime = a.has_value() == b.has_value() &&
                                (!a || (a->hostAnchorNs == b->hostAnchorNs && a->masterAnchorNs == b->masterAnchorNs &&
                                        a->rate == b->rate));
        differences += !isSameTime || alone.servo.state() != watched.servo.state() ||
                       alone.servo.generation() != watched.servo.generation() ||
                       alone.servo.pathDelayNs() != watched.servo.pathDelayNs();
    }
    CHECK(differences == 0 && doubts > 0, "the same state, timeline, line and path delay (" << differences << " differ)");
}

} // namespace

int main() {
    testAFreshLockHasToBeConfirmed();
    testNoAnswerIsNoConfirmation();
    testADoubtCountsAtOnce();
    testATimestampThatIsFarOff();
    testTheWordDoesNotFlicker();
    testOnlyWhileTheServoIsLocked();
    testPacketsFromBeforeSayNothing();
    testASlowMasterGetsALongerWindow();
    testPeerDelay();
    testTheLargestPossibleError();
    testAHealthyNetworkIsConfirmed();
    testWrongTimesAreDoubted();
    testAMasterThatNeverAnswers();
    testAPathThatIsSlowerOneWayIsNotSeen();
    testTheServoIsTheSameBesideTheCheck();

    std::cout << "\nPTP time check: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
