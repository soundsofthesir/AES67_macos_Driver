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
    double lineOffNs{0.0};

    explicit ByHand(TimeCheck::Config config = {}) : check(config) {
        now.state = State::Locked;
        now.generation = 1;
        now.time = Servo::Estimate{0, kTaiEpochNs, 1.0};
        now.pathDelayNs = kPathNs;
    }
    uint64_t after(double us) const {
        return now.time->masterAt(hostNs) + static_cast<uint64_t>(std::llround(us * 1000.0 - lineOffNs));
    }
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
    /// The master steps and the servo follows: the packets from now on fit the new line
    void moveLine(double us) { now.time->masterAnchorNs += static_cast<uint64_t>(std::llround(us * 1000.0)); }
    /// Only the servo's line moves. The packets stay where they were
    void moveOnlyTheLine(double us) {
        moveLine(us);
        lineOffNs += us * 1000.0;
    }
    /// The servo takes a path delay that is `us` off, and its time with it
    void misjudgePath(double us) {
        now.pathDelayNs += us * 1000.0;
        moveOnlyTheLine(us);
    }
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
    const TimeCheck::Config config;
    // Half of what one direction is off counts, and disagreementShare of the other half
    const double aloneUs = config.limitNs / 1000.0 / (0.5 + 0.5 * config.disagreementShare);
    ByHand ahead;
    ahead.run(60.0);
    ahead.run(kStepSeconds, -aloneUs - 5.0);
    CHECK(!ahead.check.isConfirmed(), "one that arrived too early for the servo's time is enough");
    ByHand behind;
    behind.run(60.0);
    const double lasted = behind.run(60.0, aloneUs + 5.0);
    CHECK(!behind.check.isConfirmed() && lasted <= config.delayReqSeconds + 1.0,
          "all of them too late: they may have waited, until none of the window is on time (" << lasted << " s)");

    for (const double us : {-aloneUs + 5.0, aloneUs - 5.0}) {
        ByHand near;
        near.run(60.0);
        CHECK(near.run(120.0, us) == 120.0, "but not within the limit: " << us << " us");
    }

    ByHand queued;
    queued.run(60.0);
    queued.delay(0.0);
    CHECK(queued.run(15.0, 2000.0) == 15.0, "nor while a few seconds hold every one up");
    for (int i = 0; i < 100; ++i) queued.delay(500.0);
    queued.delay(0.0);
    for (int i = 0; i < 100; ++i) queued.delay(500.0);
    CHECK(queued.run(15.0, 2000.0) == 15.0, "and one on time among many at the same moment still counts");
}

void testAStepBackShowsWithTheFirstEarlyDelayReq() {
    std::cout << "Late Syncs and an early Delay_Req after the last Sync on the line are a step back" << std::endl;
    const TimeCheck::Config config;
    const double earlyUs = -config.earlyDelayReqNs / 1000.0;
    const double lateUs = config.limitNs / 1000.0 + 5.0;
    // The last Sync on the line, then `syncs` late ones, and among them one Delay_Req
    const auto isConfirmedAfter = [&](size_t syncs, double syncUs, double delayUs) {
        ByHand mac;
        mac.run(60.0);
        mac.nextDelaySeconds = kStepSeconds;
        mac.run(kStepSeconds, delayUs, syncUs);
        mac.nextDelaySeconds = 60.0;
        mac.run(static_cast<double>(syncs - 1) * kStepSeconds, 0.0, syncUs);
        return mac.check.isConfirmed();
    };
    CHECK(!isConfirmedAfter(config.fewestLateSyncs, lateUs, earlyUs - 5.0), "with the third late Sync the time is in doubt");
    CHECK(isConfirmedAfter(config.fewestLateSyncs - 1, lateUs, earlyUs - 5.0), "not with the second");
    CHECK(isConfirmedAfter(8, lateUs, earlyUs + 5.0), "nor if the Delay_Req is hardly early");
    CHECK(isConfirmedAfter(8, lateUs - 10.0, earlyUs - 5.0), "nor if the Syncs are hardly late");

    ByHand before;
    before.run(60.0);
    before.delay(earlyUs - 5.0);
    before.run(kStepSeconds);
    CHECK(before.run(5.0, 0.0, 300.0) == 5.0, "a Delay_Req from before the last Sync on the line says nothing about those since");
}

void testAnErrorCountsOnce() {
    std::cout << "The limit is for the time, whether its line or its path delay is off" << std::endl;
    const double limitUs = TimeCheck::Config{}.limitNs / 1000.0;
    for (const double sign : {-1.0, 1.0}) {
        ByHand line;
        line.run(60.0);
        line.moveOnlyTheLine(sign * (limitUs - 5.0));
        CHECK(line.run(120.0) == 120.0, "a line that is " << sign * (limitUs - 5.0) << " us off is no doubt");
        line.moveOnlyTheLine(sign * 10.0);
        line.run(20.0);
        CHECK(!line.check.isConfirmed(), "10 us more is one");

        // A Delay_Req shows an error of the path delay twice over
        ByHand path;
        path.run(60.0);
        path.misjudgePath(sign * 50.0);
        CHECK(path.run(120.0) == 120.0, "nor is a path delay that is " << sign * 50.0 << " us off");
        path.misjudgePath(sign * 20.0);
        path.run(20.0);
        CHECK(!path.check.isConfirmed(), "but 70 us is: then the two directions disagree too much");
    }
}

void testOneWayDoesNotHideTheOther() {
    std::cout << "A line and a path delay that are wrong against each other are a doubt" << std::endl;
    ByHand mac;
    mac.run(60.0);
    mac.moveOnlyTheLine(320.0);
    mac.misjudgePath(-320.0);
    mac.run(20.0);
    CHECK(!mac.check.isConfirmed(), "though the time is right by chance: it won't stay so");
}

void testFewPacketsOnTime() {
    std::cout << "Where few packets are on time, the check looks further back" << std::endl;
    ByHand mac;
    mac.run(60.0);
    double confirmed = 0.0;
    // One Delay_Req in 28 s is on time, and the others wait for different times
    for (int i = 0; i < 28 * 10; ++i) {
        mac.nextDelaySeconds = 0.0;
        confirmed += mac.run(kStepSeconds, i % 28 == 0 ? 0.0 : 200.0 + 100.0 * (i % 28));
        mac.nextDelaySeconds = 1.0;
        confirmed += mac.run(1.0 - kStepSeconds);
    }
    CHECK(confirmed == 280.0, "one Delay_Req in 28 s is enough (" << confirmed << " s of 280)");

    ByHand slow;  // 1 Sync a second, and every tenth on time
    slow.run(60.0);
    confirmed = 0.0;
    for (int i = 0; i < 200 * 8; ++i) {
        slow.hostNs += TimeCheck::kSlotNs;
        if (i % 8 == 0) slow.sync(i % 80 == 0 ? 0.0 : 200.0 + 100.0 * (i / 8 % 10));
        if (i % 8 == 4) slow.delay(0.0);
        slow.check.update(slow.hostNs, slow.now);
        confirmed += slow.check.isConfirmed() ? kStepSeconds : 0.0;
    }
    CHECK(confirmed == 200.0, "and one Sync in 10 s (" << confirmed << " s of 200)");
}

// In seconds and not from Config, so that a change of the windows shows here
void testTheWindowsAreShort() {
    std::cout << "Packets that are all late by the same time are a doubt once the last on time is too old" << std::endl;
    ByHand delays;
    delays.run(60.0);
    const double delaysLasted = delays.run(40.0, 200.0);
    CHECK(delaysLasted > 15.0 && delaysLasted < 17.0, "16 s for Delay_Reqs (" << delaysLasted << " s)");
    ByHand syncs;
    syncs.run(60.0);
    const double syncsLasted = syncs.run(40.0, 0.0, 200.0);
    CHECK(syncsLasted > 7.0 && syncsLasted < 9.0, "8 s for Syncs (" << syncsLasted << " s)");
}

void testEarlySyncs() {
    std::cout << "A few Syncs with a time that is too early are no doubt" << std::endl;
    ByHand mac;
    mac.run(60.0);
    double confirmed = 0.0;
    for (int i = 0; i < 30; ++i) {
        mac.sync(-400.0);
        confirmed += mac.run(4.0);
    }
    CHECK(confirmed == 120.0, "one every 4 s (" << confirmed << " s of 120)");
    mac.run(4.0, 0.0, -400.0);
    CHECK(!mac.check.isConfirmed(), "but half of them are: the master's time went up");

    // How early a Sync is counts from the line, which the path delay is below the time
    ByHand farAway;
    const double moreUs = 240.0;
    farAway.now.pathDelayNs += moreUs * 1000.0;
    farAway.run(60.0, moreUs, moreUs);
    confirmed = 0.0;
    for (int i = 0; i < 30; ++i) {
        farAway.sync(moreUs - 200.0);
        confirmed += farAway.run(4.0, moreUs, moreUs);
    }
    CHECK(confirmed == 120.0, "nor on a long path, where they are still behind the time (" << confirmed << " s of 120)");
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
    CHECK(mac.check.isConfirmed() && doubted > config.delayReqSeconds - 10.0 + config.returnSeconds - 1.0 &&
              doubted < config.delayReqSeconds + config.returnSeconds + 1.0,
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

    // The servo has drawn its line better, and the packets fit the new one too
    ByHand better = confirmed();
    better.moveOnlyTheLine(-50.0);
    better.run(30.0);
    better.moveOnlyTheLine(100.0);
    CHECK(better.run(30.0) == 30.0, "but a line that jumps from one side of them to the other is no reason to forget them");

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
    mac.run(60.0, 0.0, 110.0);
    CHECK(std::fabs(usOf() - (170.0 + slackUs)) < 0.01, "or every Sync (" << usOf() << " us)");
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

void testARealMacsTimestampsAreConfirmed() {
    std::cout << "Timestamps as rough as a Mac's: a right time is hardly doubted, and never for long" << std::endl;
    double right = 0.0;
    double doubted = 0.0;
    double longest = 0.0;
    double wrong = 0.0;
    constexpr uint32_t kMacs = 40;
    for (uint32_t i = 0; i < kMacs; ++i) {
        RecordedStamps stamps{std::mt19937(kSeed + i)};
        const Master master;
        Servo servo;
        TimeCheck check;
        const int syncsPerSecond = i % 2 == 0 ? 8 : 1;
        const double busyNs = i % 4 < 2 ? 0.0 : 300000.0;
        double doubtedSince = 0.0;
        for (int slot = 1; slot <= 300 * 8; ++slot) {
            const uint64_t nowNs = 1000000000ULL + static_cast<uint64_t>(slot) * TimeCheck::kSlotNs;
            const double seconds = slot * kStepSeconds;
            if (slot % (8 / syncsPerSecond) == 0) {
                const double waitsNs = stamps.queueingNs(busyNs);
                const uint64_t t2 = nowNs + static_cast<uint64_t>(RecordedStamps::kPathNs + waitsNs + stamps.lateNs());
                servo.onSync(t2, master.at(nowNs), 0.0);
                check.onSync(t2, master.at(nowNs), 0.0);
            }
            if (slot % 8 == 5) {
                const uint64_t t4 = master.at(nowNs + static_cast<uint64_t>(RecordedStamps::kPathNs + stamps.queueingNs(busyNs)));
                const uint64_t t3 = nowNs - static_cast<uint64_t>(stamps.lateNs());
                servo.onDelay(t3, t4, 0.0);
                check.onDelay(t3, t4, 0.0);
            }
            const uint64_t readNs = nowNs + 1000000;
            servo.tick(readNs);
            check.update(readNs, followingOf(servo));
            if (seconds <= 60.0 || servo.state() != State::Locked) continue;
            const double offNs = static_cast<double>(static_cast<int64_t>(servo.estimate()->masterAt(readNs) - master.at(readNs)));
            if (std::fabs(offNs) > 100000.0) {
                wrong += kStepSeconds;
                continue;
            }
            right += kStepSeconds;
            doubtedSince = check.isConfirmed() ? 0.0 : doubtedSince + kStepSeconds;
            doubted += check.isConfirmed() ? 0.0 : kStepSeconds;
            longest = std::max(longest, doubtedSince);
        }
    }
    std::cout << "  " << right << " s right, " << doubted << " of them doubted, " << longest << " s at most; " << wrong
              << " s wrong" << std::endl;
    CHECK(right > 230.0 * kMacs, "the servo is Locked and right");
    CHECK(doubted < 0.02 * right, "at most 2 % of it is doubted (" << 100.0 * doubted / right << " %)");
    CHECK(longest < 40.0, "and no doubt lasts 40 s (" << longest << " s)");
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

// 8 Syncs a second on a network that holds four of five packets for up to 0.5 ms,
// with a Mac's rough timestamps. Until the check looked at the packets since the
// last Sync on the line, 3.2 and 1.9 s a run were confirmed after these steps
void testAStepBackIsDoubtedSoon() {
    std::cout << "After a step back of the master's time, the wrong time is soon doubted" << std::endl;
    constexpr uint32_t kMacs = 60;
    for (const int64_t us : {200, 300}) {
        double shown = 0.0;
        for (uint32_t i = 0; i < kMacs; ++i) {
            RecordedStamps stamps{std::mt19937(kSeed + i)};
            const auto queueingNs = [&stamps] { return stamps.unit() < 0.2 ? 0.0 : stamps.unit() * 500000.0; };
            Master master;
            Servo servo;
            TimeCheck check;
            for (int slot = 1; slot <= 200 * 8; ++slot) {
                const uint64_t nowNs = 1000000000ULL + static_cast<uint64_t>(slot) * TimeCheck::kSlotNs;
                if (slot == 120 * 8) master.stepNs = -us * 1000;
                const uint64_t t2 = nowNs + wholeNs(RecordedStamps::kPathNs + queueingNs() + stamps.lateNs());
                servo.onSync(t2, master.at(nowNs), 0.0);
                check.onSync(t2, master.at(nowNs), 0.0);
                if (slot % 8 == 5) {
                    const uint64_t t4 = master.at(nowNs + wholeNs(RecordedStamps::kPathNs + queueingNs()));
                    const uint64_t t3 = nowNs - wholeNs(stamps.lateNs());
                    servo.onDelay(t3, t4, 0.0);
                    check.onDelay(t3, t4, 0.0);
                }
                const uint64_t readNs = nowNs + 1000000;
                servo.tick(readNs);
                check.update(readNs, followingOf(servo));
                if (slot < 120 * 8 || !check.isConfirmed()) continue;
                const auto offNs = static_cast<int64_t>(servo.estimate()->masterAt(readNs) - master.at(readNs));
                if (std::fabs(static_cast<double>(offNs)) > 100000.0) shown += kStepSeconds;
            }
        }
        std::cout << "  " << us << " us: " << shown / kMacs << " s a run confirmed and wrong" << std::endl;
        CHECK(shown <= 2.5 * kMacs, us << " us back: confirmed and wrong for " << shown / kMacs << " s a run");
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
    testAStepBackShowsWithTheFirstEarlyDelayReq();
    testAnErrorCountsOnce();
    testOneWayDoesNotHideTheOther();
    testFewPacketsOnTime();
    testTheWindowsAreShort();
    testEarlySyncs();
    testATimestampThatIsFarOff();
    testTheWordDoesNotFlicker();
    testOnlyWhileTheServoIsLocked();
    testPacketsFromBeforeSayNothing();
    testASlowMasterGetsALongerWindow();
    testPeerDelay();
    testTheLargestPossibleError();
    testAHealthyNetworkIsConfirmed();
    testARealMacsTimestampsAreConfirmed();
    testWrongTimesAreDoubted();
    testAStepBackIsDoubtedSoon();
    testAMasterThatNeverAnswers();
    testAPathThatIsSlowerOneWayIsNotSeen();
    testTheServoIsTheSameBesideTheCheck();

    std::cout << "\nPTP time check: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
