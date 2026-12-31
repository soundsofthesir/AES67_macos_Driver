//
// TestPtpServoGaps.cpp
// AES67 macOS Driver
// The PTP servo after a gap in the Syncs (#342). Few Syncs are then left in
// the window, and a line through few Syncs is easily tilted. Deterministic
// (fixed seeds).
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>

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

Servo::Config withoutGapHandling() {
    Servo::Config config;
    config.gapKeepSyncs = 0;
    return config;
}

// 1 Sync/s, unless `every` says otherwise, and 1 Delay_Req/s over a 300 us path. Every fourth of each is
// unqueued, the others are held 100 to 200 us. Every timestamp has up to 5 us
// of noise either way, the same on every platform
struct SlowMaster {
    Servo servo;
    Master master;
    uint64_t pathNs{300000};
    uint64_t lowReplyAt{0};  // the reply to the Delay_Req of this second is lowReplyNs too low
    uint64_t lowReplyNs{0};
    int copies{1};      // how often the master sends each Sync, 20 us apart
    uint64_t every{1};  // seconds from one Sync to the next
    uint64_t second{1};
    int lockedSeconds{0};       // since clear()
    int lockedWrongSeconds{0};  // of them, over 100 us off
    int unlockedInARow{0};
    int mostUnlockedInARow{0};
    std::mt19937 rng;

    explicit SlowMaster(Servo::Config config = {}, uint32_t seed = 342) : servo(config), rng(seed) {}

    static uint64_t heldNs(uint64_t n) { return n % 4 == 0 ? 0 : 50000 + (n % 4) * 50000; }

    // With moreNs, every Sync is held that much longer, so none is unqueued
    void run(int seconds, uint64_t moreNs = 0) {
        for (int i = 0; i < seconds; ++i, ++second) {
            const uint64_t t = second * 1000000000;
            for (int copy = 0; second % every == 0 && copy < copies; ++copy) {
                const uint64_t sent = t + static_cast<uint64_t>(copy) * 20000;
                servo.onSync(noisy(sent + pathNs + heldNs(second / every) + moreNs), master.at(sent), 0.0);
            }
            exchangeDelay();
            judge(t + 500000000);
        }
    }

    // The same, and how far the line was off at most while Locked
    double furthestWhile(int seconds, uint64_t moreNs = 0) {
        double furthestUs = 0.0;
        for (int i = 0; i < seconds; ++i) {
            run(1, moreNs);
            if (locked()) furthestUs = std::max(furthestUs, std::fabs(offUs()));
        }
        return furthestUs;
    }

    // No Syncs. With `answered`, the master still answers Delay_Reqs
    void silence(int seconds, bool answered = false) {
        for (int i = 0; i < seconds; ++i, ++second) {
            if (answered) exchangeDelay();
            judge(second * 1000000000 + 500000000);
        }
    }

    // The master's rate changes now, and its time doesn't jump
    void changeRate(double ppm) {
        const uint64_t nowNs = second * 1000000000;
        const uint64_t before = master.at(nowNs);
        master.skewPpm += ppm;
        master.stepNs += static_cast<int64_t>(before - master.at(nowNs));
    }

    double offUs(uint64_t hostNs) const {
        const auto e = servo.estimate();
        return e ? static_cast<double>(static_cast<int64_t>(e->masterAt(hostNs) - master.at(hostNs))) / 1000.0 : 1e9;
    }
    double offUs() const { return offUs(second * 1000000000); }
    double rateOffPpm() const { return (offUs((second + 100) * 1000000000) - offUs()) / 100.0; }
    bool locked() const { return servo.state() == Servo::State::Locked; }

    void clear() { lockedSeconds = lockedWrongSeconds = unlockedInARow = mostUnlockedInARow = 0; }

private:
    void exchangeDelay() {
        const uint64_t t3 = second * 1000000000 + 500000000;
        const uint64_t t4 = master.at(noisy(t3 + pathNs + heldNs(second + 2)));
        servo.onDelay(t3, second == lowReplyAt ? t4 - lowReplyNs : t4, 0.0);
    }

    uint64_t noisy(uint64_t atNs) { return atNs - 5000 + rng() % 10001; }

    void judge(uint64_t hostNs) {
        servo.tick(hostNs);
        if (locked()) {
            ++lockedSeconds;
            if (std::fabs(offUs(hostNs)) > 100.0) ++lockedWrongSeconds;
            unlockedInARow = 0;
        } else {
            mostUnlockedInARow = std::max(mostUnlockedInARow, ++unlockedInARow);
        }
    }
};

// 55 s of the 64 s window without Syncs, then 8 that are all queued. The
// Syncs from before the gap are older than the window from 9 s after it
void testQueuedSyncsAfterAGapDoNotTakeTheLine() {
    for (const int copies : {1, 4}) {
        std::cout << "55 s without Syncs, then 8 queued ones, each sent " << copies << " times" << std::endl;
        SlowMaster run, off(withoutGapHandling());
        for (SlowMaster* r : {&run, &off}) {
            r->copies = copies;
            r->run(120);
            CHECK(r->locked(), "locked before the gap");
            r->silence(55);
            CHECK(r->servo.state() == Servo::State::Holdover, "held over through the gap");
            r->clear();
        }
        run.run(3, 250000);
        CHECK(run.locked(), "back to Locked on the first Sync, as after any gap");
        run.run(1, 250000);
        CHECK(!run.locked(), "not Locked once 4 Syncs have come and none is near the line");
        run.run(4, 250000);
        CHECK(!run.locked(), "still not after 8");
        CHECK(std::fabs(run.offUs()) < 30.0, "the line stays where it was (" << run.offUs() << " us off)");
        run.run(4);
        CHECK(run.locked(), "Locked again by the first unqueued Sync");
        run.run(124);
        CHECK(run.locked() && run.lockedWrongSeconds == 0,
              "never Locked over 100 us off (" << run.lockedWrongSeconds << " s)");
        CHECK(run.servo.generation() == 1, "on the same timeline");

        off.run(8, 250000);
        off.run(128);
        CHECK(off.lockedWrongSeconds > 0, "without the Syncs from before the gap, the queued ones take the line");
    }
}

Servo::Config withoutKeepingTheRate() {
    Servo::Config config;
    config.gapKeepRateNs = 0.0;
    return config;
}

// The same on 20 seeds and with other numbers
void testQueuedSyncsAfterAGapOnManySeeds() {
    struct Case {
        int gapSeconds;
        int queued;
        int wrongSeconds;
    };
    for (const Case& c : {Case{40, 8, 0}, Case{40, 10, 0}, Case{55, 8, 0}, Case{55, 10, 1}, Case{55, 12, 1}}) {
        std::cout << c.gapSeconds << " s without Syncs, then " << c.queued << " queued ones, on 20 seeds" << std::endl;
        for (uint32_t seed = 1; seed <= 20; ++seed) {
            SlowMaster run({}, seed), off(withoutGapHandling(), seed);
            for (SlowMaster* r : {&run, &off}) {
                r->run(120);
                r->silence(c.gapSeconds);
                r->clear();
                r->run(c.queued, 250000);
                r->run(128);
            }
            CHECK(run.lockedWrongSeconds <= c.wrongSeconds && run.lockedWrongSeconds < off.lockedWrongSeconds,
                  "seed " << seed << ": Locked over 100 us off for " << run.lockedWrongSeconds << " s, without "
                          << off.lockedWrongSeconds << " s");
        }
    }
}

// The Syncs from before a gap go after 24 new ones. When 12 or more of those
// were queued, too few unqueued ones are left to give a rate. The line keeps the
// rate it had. Without that, the servo was wrong for up to a minute. After 55 s,
// 13 or more queued in a row can still show the old line wrong when it is not
void testTheRateIsKeptWhenTheOldSyncsGo() {
    struct Case {
        int gapSeconds;
        int queued;
    };
    for (const Case& c : {Case{40, 12}, Case{40, 13}}) {
        std::cout << c.gapSeconds << " s without Syncs, then " << c.queued << " queued ones, on 20 seeds" << std::endl;
        int wrong = 0, most = 0, wrongWithout = 0;
        for (uint32_t seed = 1; seed <= 20; ++seed) {
            SlowMaster run({}, seed), off(withoutKeepingTheRate(), seed);
            for (SlowMaster* r : {&run, &off}) {
                r->run(120);
                r->silence(c.gapSeconds);
                r->clear();
                r->run(c.queued, 250000);
                r->run(128);
            }
            wrong += run.lockedWrongSeconds;
            most = std::max(most, run.lockedWrongSeconds);
            wrongWithout += off.lockedWrongSeconds;
        }
        std::cout << "  Locked over 100 us off for " << wrong << " s in all, at most " << most << " s, without "
                  << wrongWithout << " s" << std::endl;
        CHECK(most <= 1, "Locked over 100 us off for at most 1 s (" << most << ")");
        CHECK(wrongWithout > 100, "without keeping the rate it is much longer (" << wrongWithout << " s)");
    }
}

// The rate is kept for most of a window at most
void testTheKeptRateIsGivenUp() {
    std::cout << "The master's rate changes 24 s after a gap of 40 s, on 20 seeds" << std::endl;
    for (const double ppm : {5.0, -5.0, -10.0}) {
        int wrong = 0, wrongWithout = 0;
        double furthestPpm = 0.0;
        for (uint32_t seed = 1; seed <= 20; ++seed) {
            SlowMaster run({}, seed), off(withoutKeepingTheRate(), seed);
            for (SlowMaster* r : {&run, &off}) {
                r->run(120);
                r->silence(40);
                r->run(24);
                r->changeRate(ppm);
                r->clear();
                r->run(76);
            }
            wrong += run.lockedWrongSeconds;
            wrongWithout += off.lockedWrongSeconds;
            furthestPpm = std::max(furthestPpm, std::fabs(run.rateOffPpm()));
        }
        std::cout << "  " << ppm << " ppm: Locked over 100 us off for " << wrong << " s in all, without "
                  << wrongWithout << " s. At most " << furthestPpm << " ppm off 100 s after the gap" << std::endl;
        CHECK(furthestPpm < 1.0, ppm << " ppm: the new rate 100 s after the gap (" << furthestPpm << " ppm off)");
        // At -10 ppm it was 381 s when this was written and 420 s without
        // keeping the rate, but 657 s if the Delay_Reqs were not measured again
        // when the rate was given up
        CHECK(wrong <= 500, ppm << " ppm: Locked over 100 us off for " << wrong << " s");
    }
}

// The rate is given up earlier once 16 Syncs in a row are well below the line.
// Without that it was 10 to 12 s on average here
void testTheKeptRateIsGivenUpEarly() {
    std::cout << "2 Syncs/s: the master's rate falls by 10 ppm 3 s after a gap of 55 s, on 20 seeds" << std::endl;
    constexpr uint32_t kSeeds = 20;
    double total = 0.0;
    for (uint32_t seed = 1; seed <= kSeeds; ++seed) {
        Network network;
        network.bursts = SyncBursts{120, 1e6, 55, SyncBursts::Cause::Dropped};
        Simulation run(Master{}, network, 2.0, seed);
        run.runUntil(178.0);
        Master& master = run.master();
        const uint64_t now = 178ull * 1000000000;
        const uint64_t before = master.at(now);
        master.skewPpm -= 10;
        master.stepNs += static_cast<int64_t>(before - master.at(now));
        for (double t = 178.25; t <= 300.0; t += 0.25) {
            run.runUntil(t);
            const Run measured = run.measure();
            if (measured.state == Servo::State::Locked && std::fabs(measured.phaseErrorNs) > 100000) total += 0.25;
        }
    }
    const double meanSeconds = total / kSeeds;
    std::cout << "  Locked over 100 us off for " << meanSeconds << " s on average" << std::endl;
    CHECK(meanSeconds < 4.0, "Locked over 100 us off for " << meanSeconds << " s on average");
}

// A kept rate has one limit, counted from the gap it was first kept after. Here
// the next gap is over, and its 24th Sync has come, before that limit. The
// change is too small to show the line wrong. If the rate was kept again after
// every gap, it would stay the old one for as long as the gaps go on
void testTheNextGapDoesNotKeepTheRateLonger() {
    std::cout << "5 s of every 30 s without Syncs, and the master's rate rises by 0.6 ppm, on 20 seeds" << std::endl;
    double sum = 0.0;
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        for (int gap = 0; gap < 10; ++gap) {
            run.silence(5);
            run.run(24);
            if (gap == 0) run.changeRate(0.6);
            run.run(1);
        }
        sum += std::fabs(run.rateOffPpm());
    }
    const double meanPpm = sum / 20;
    std::cout << "  " << meanPpm << " ppm off on average 270 s later" << std::endl;
    CHECK(meanPpm < 0.3, "the new rate 270 s later (" << meanPpm << " ppm off on average)");
}

// The master slows down while its old rate is kept. Measured against that line,
// the Delay_Reqs read low. They are measured again when the rate is released
void testDelaysAreMeasuredAgainWhenTheRateIsReleased() {
    std::cout << "The master runs 2 ppm slower from 24 s after a 55 s gap, on 20 seeds" << std::endl;
    double beforeUs = 0.0, afterUs = 0.0;
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        run.silence(55);
        run.run(24);
        run.changeRate(-2.0);
        run.run(33);
        beforeUs += run.servo.pathDelayNs() / 1000.0 / 20;
        run.run(3);
        afterUs += run.servo.pathDelayNs() / 1000.0 / 20;
    }
    std::cout << "  path delay " << beforeUs << " us on average, then " << afterUs << " us" << std::endl;
    CHECK(beforeUs < 275.0, "reads low against the kept rate (" << beforeUs << " us)");
    CHECK(afterUs > 283.0, "near 300 us once it is released (" << afterUs << " us)");
}

// The same after 40 s, with one low reply while the rate is kept. How much
// further the path delay is off than without that reply, at most, from 60 s
// after the gap until the reply has left the history
struct LowReplyWhileKept {
    double ppm;
    int afterSeconds;  // the rate change
    uint64_t lowUs;
};

double movedByLowReplyUs(const LowReplyWhileKept& c, uint32_t seed) {
    SlowMaster with({}, seed);
    with.run(120);
    with.silence(40);
    with.run(24);
    with.changeRate(c.ppm);
    SlowMaster without = with;
    with.lowReplyAt = with.second + static_cast<uint64_t>(c.afterSeconds);
    with.lowReplyNs = c.lowUs * 1000;
    with.run(35);
    without.run(35);
    double movedUs = 0.0;
    for (int i = 0; i < 64; ++i) {
        with.run(1);
        without.run(1);
        const double other = std::min(without.servo.pathDelayNs(), 300000.0);
        movedUs = std::max(movedUs, (other - with.servo.pathDelayNs()) / 1000.0);
    }
    return movedUs;
}

// The low reply is near the path delay, which reads low too. Once the rate is
// released it must not stay in use because of that (#362). It moved the path
// delay by 73 to 94 us here when raiseDelays did not look for that. Now it is 50,
// and 55 once: there the servo without the reply has already come nearer 300 us
void testALowReplyWhileTheRateIsKeptStaysBounded() {
    std::cout << "A low Delay_Resp while the kept rate is too high, on 20 seeds" << std::endl;
    const double boundUs = Servo::Config{}.delayLonePullNs / 1000.0 + 10.0;
    for (const LowReplyWhileKept& c : {LowReplyWhileKept{-10.0, 2, 300}, LowReplyWhileKept{-10.0, 6, 300},
                                       LowReplyWhileKept{-5.0, 2, 300}, LowReplyWhileKept{-5.0, 15, 300}}) {
        double furthestUs = 0.0;
        for (uint32_t seed = 1; seed <= 20; ++seed) furthestUs = std::max(furthestUs, movedByLowReplyUs(c, seed));
        std::cout << "  " << c.ppm << " ppm, " << c.lowUs << " us low " << c.afterSeconds << " s later: path delay moved by "
                  << furthestUs << " us at most" << std::endl;
        CHECK(furthestUs <= boundUs, "the path delay is moved by " << furthestUs << " us");
    }
}

// Queued Syncs on both sides of a gap. The slope comes from the Syncs near a
// quarter and three quarters of the way across the window. The gap must not
// put one of those ends on a queued Sync beside it
void testQueuedSyncsOnBothSidesOfAGapDoNotTiltTheLine() {
    struct Case {
        int before;
        int gapSeconds;
        double limitUs;
    };
    for (const Case& c : {Case{15, 20, 60.0}, Case{10, 30, 60.0}, Case{15, 30, 100.0}, Case{10, 55, 60.0}}) {
        std::cout << c.before << " queued Syncs, " << c.gapSeconds << " s without, 3 queued ones, on 20 seeds"
                  << std::endl;
        for (uint32_t seed = 1; seed <= 20; ++seed) {
            SlowMaster run({}, seed);
            run.run(120);
            run.run(c.before, 250000);
            run.silence(c.gapSeconds);
            run.clear();
            const double queuedUs = run.furthestWhile(3, 250000);
            const double furthestUs = std::max(queuedUs, run.furthestWhile(127));
            CHECK(furthestUs < c.limitUs,
                  "seed " << seed << ": the line stays where it was (" << furthestUs << " us off)");
            CHECK(run.lockedWrongSeconds == 0,
                  "seed " << seed << ": never Locked over 100 us off (" << run.lockedWrongSeconds << " s)");
        }
    }
}

// Few Syncs on both sides of the second gap: 18 or 22 before it, some of them
// queued, and 3 queued ones after it. Neither side can carry a line of its own.
// With the gap left out of the way, the slope came from a few seconds within
// the 18 or 22, and the line was 250 to 1450 us off on the other side
void testFewSyncsOnBothSidesOfAGap() {
    struct Case {
        int gapSeconds;
        int first;
        uint64_t firstLateNs;
        int second;
        uint64_t secondLateNs;
        double limitUs;
    };
    for (const Case& c : {Case{50, 9, 0, 9, 250000, 60.0}, Case{55, 11, 250000, 11, 0, 200.0}}) {
        std::cout << c.gapSeconds << " s without Syncs, " << c.first + c.second << " Syncs, " << c.gapSeconds
                  << " s without, 3 queued ones, on 20 seeds" << std::endl;
        for (uint32_t seed = 1; seed <= 20; ++seed) {
            SlowMaster run({}, seed);
            run.run(120);
            run.silence(c.gapSeconds);
            run.run(c.first, c.firstLateNs);
            run.run(c.second, c.secondLateNs);
            run.silence(c.gapSeconds);
            const double queuedUs = run.furthestWhile(3, 250000);
            const double furthestUs = std::max(queuedUs, run.furthestWhile(70));
            CHECK(furthestUs < c.limitUs, "seed " << seed << ": at most " << furthestUs << " us off while Locked");
        }
    }
}

// The gap counts again in the way across the window once there are 16 Syncs on
// each side of it. The master's time moves down 40 us in the gap, too little to
// show the line wrong. With 15 new Syncs the line keeps the rate from before
// the gap, and the 16th moves one end of the slope across it
void testTheGapCountsFromSixteenSyncsOnEachSide() {
    std::cout << "The master's time moves down 40 us in a 30 s gap" << std::endl;
    for (uint32_t seed = 1; seed <= 4; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        run.silence(30);
        run.master.stepNs = -40000;
        run.run(15);
        const double before = run.rateOffPpm();
        run.run(1);
        const double after = run.rateOffPpm();
        CHECK(std::fabs(before) < 0.3, "seed " << seed << ": the old rate with 15 Syncs (" << before << " ppm off)");
        CHECK(after < -0.4, "seed " << seed << ": a slope across the gap with 16 (" << after << " ppm off)");
    }
}

// Queued Syncs from before the gap say nothing about the time since. Together
// with the first queued ones after it they must not count as the 16 that show
// the line wrong
void testQueuedSyncsBeforeAGapDoNotCount() {
    std::cout << "15 queued Syncs, a gap, then 5 queued ones" << std::endl;
    for (const int gapSeconds : {20, 30, 55}) {
        SlowMaster run;
        run.run(120);
        run.run(15, 250000);
        run.silence(gapSeconds);
        CHECK(run.locked() || run.servo.state() == Servo::State::Holdover, gapSeconds << " s: held through the gap");
        run.clear();
        run.run(5, 250000);
        CHECK(std::fabs(run.offUs()) < 50.0,
              gapSeconds << " s: the line stays where it was (" << run.offUs() << " us off)");
        CHECK(run.lockedWrongSeconds == 0,
              gapSeconds << " s: never Locked over 100 us off (" << run.lockedWrongSeconds << " s)");
    }
}

// With a slow master the Syncs from before the gap are two windows old before
// 24 new ones have come. The servo doesn't wait any longer then: it is Locked
// again after 112 and 168 s. Without them it is after 84 and 160 s, and it was
// 140 and 200 s before the exchanges were raised with a line that comes down.
// After a gap of 40 s, with a Sync every 4 s, it took 111 s on average over 20
// seeds when this was written, and 88 s without them
void testASlowMasterEndsTheWait() {
    std::cout << "A slow master's time moves up 0.3 ms in a 55 s gap" << std::endl;
    struct Case {
        uint64_t every;
        int limitSeconds;
    };
    for (const auto& [every, limitSeconds] : {Case{4, 120}, Case{8, 176}}) {
        SlowMaster run, off(withoutGapHandling());
        for (SlowMaster* r : {&run, &off}) {
            r->every = every;
            r->run(800);
            CHECK(r->locked(), every << " s between Syncs: locked before the gap");
            r->silence(55);
            r->master.stepNs = 300000;
            r->clear();
            r->run(400);
            CHECK(r->locked() && std::fabs(r->offUs()) < 30.0, every << " s between Syncs: on the new line at the end");
        }
        std::cout << "  " << every << " s between Syncs: not Locked for " << run.mostUnlockedInARow << " s, without "
                  << off.mostUnlockedInARow << " s" << std::endl;
        CHECK(run.mostUnlockedInARow <= limitSeconds,
              every << " s between Syncs: Locked again within " << limitSeconds << " s (" << run.mostUnlockedInARow << " s)");
    }
}

// While the servo waits for a Sync near the line, a short gap doesn't end the
// wait. With fewer than 4 Syncs before the short gap it doesn't wait yet, and
// those count on
void testAShortGapDoesNotEndTheWait() {
    std::cout << "A 55 s gap, queued Syncs, a 6 s gap, queued Syncs" << std::endl;
    for (const int queued : {1, 2, 3, 4, 5, 6, 7}) {
        SlowMaster run;
        run.run(120);
        run.silence(55);
        run.run(queued, 250000);
        CHECK(run.locked() == (queued < 4), queued << " queued: waits after the long gap from the 4th on");
        run.silence(6);
        if (queued < 4) run.run(3 - queued, 250000);
        run.clear();
        run.run(5, 250000);
        CHECK(run.lockedSeconds == 0, queued << " queued: still waits after the short one (Locked for "
                                             << run.lockedSeconds << " s)");
        run.run(4);
        CHECK(run.locked(), queued << " queued: Locked again by the first unqueued Sync");
    }
}

// The same when the servo waits because the first 2 Syncs were above the line
void testAShortGapAfterSyncsAboveTheLine() {
    std::cout << "The master's time moves up 0.3 ms in a 55 s gap, 2 Syncs, a 6 s gap" << std::endl;
    for (uint32_t seed = 1; seed <= 5; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        run.silence(55);
        run.master.stepNs = 300000;
        run.run(2);
        CHECK(!run.locked(), "seed " << seed << ": waits with 2 Syncs above the line");
        run.silence(6);
        run.clear();
        run.run(60);
        CHECK(run.lockedWrongSeconds == 0,
              "seed " << seed << ": not Locked on the old line again (" << run.lockedWrongSeconds << " s)");
        CHECK(run.locked() && std::fabs(run.offUs()) < 30.0,
              "seed " << seed << ": on the new line a minute later (" << run.offUs() << " us off)");
    }
}

// A new path ends the wait and everything else a gap left behind. After
// another gap, the line is not judged as held because it once was: with 14 of
// the last 16 Syncs queued, one on the line is enough to stay Locked, but not
// to lock
void testANewPathEndsTheWait() {
    std::cout << "A 55 s gap, queued Syncs, a new path, a 6 s gap, an unqueued Sync" << std::endl;
    SlowMaster run;
    run.run(120);
    run.silence(55);
    run.run(14, 250000);
    CHECK(!run.locked(), "waits after the long gap");
    run.servo.changePath(static_cast<double>(run.pathNs));
    run.silence(6);
    CHECK(SlowMaster::heldNs(run.second) == 0, "the next Sync is unqueued");
    run.run(1);
    CHECK(!run.locked(), "not Locked again by one Sync on the line");
}

// The master slows down during the gap, by too little to show the line wrong,
// and still answers Delay_Reqs. Measured against the old line they read low.
// They are measured again once the new Syncs take over, also when a short gap
// came in between
void testDelaysFromTheGapAreMeasuredAgain() {
    std::cout << "The master runs 1.5 ppm slower from the start of a 55 s gap" << std::endl;
    for (const bool another : {false, true}) {
        SlowMaster run;
        run.run(120);
        run.changeRate(-1.5);
        run.silence(55, true);
        if (another) {
            run.run(10);
            run.silence(6, true);
        }
        run.run(23);
        const double beforeUs = run.servo.pathDelayNs() / 1000.0;
        run.run(3);
        const double afterUs = run.servo.pathDelayNs() / 1000.0;
        std::cout << "  " << (another ? "another gap: " : "") << "path delay " << beforeUs << " us, then " << afterUs
                  << " us" << std::endl;
        CHECK(std::fabs(afterUs - 300.0) < 20.0, "300 us after 24 Syncs (" << afterUs << ")");
    }
}

// The same with a slow master. Its Syncs from before the gap are two windows
// old before enough new ones have come, so the Delay_Reqs are measured again
// when the last of those goes
void testDelaysAreMeasuredAgainWhenTheOldSyncsRunOut() {
    std::cout << "The same with a slow master" << std::endl;
    for (const uint64_t every : {4, 8}) {
        for (uint32_t seed = 1; seed <= 5; ++seed) {
            SlowMaster run({}, seed);
            run.every = every;
            run.run(800);
            run.changeRate(-1.5);
            run.silence(55, true);
            run.run(56);
            const double beforeUs = run.servo.pathDelayNs() / 1000.0;
            run.run(16);
            const double afterUs = run.servo.pathDelayNs() / 1000.0;
            CHECK(beforeUs < 270.0, every << " s between Syncs, seed " << seed << ": reads low against the old line ("
                                          << beforeUs << " us)");
            CHECK(std::fabs(afterUs - 300.0) < 20.0, every << " s between Syncs, seed " << seed
                                                           << ": 300 us once the old Syncs are gone (" << afterUs
                                                           << ")");
        }
    }
}

// The master changes by enough to show the old line wrong. The Delay_Reqs from
// the gap are then moved to the new line at once, and that is only near it. They
// too are measured again once enough new Syncs have come. Without that, the path
// delay stayed up to 70 us low after the changes of rate. After the step it read
// 160 us, and the servo was Locked over 100 us off for 77 s
void testDelaysAreMeasuredAgainWhenTheOldLineWasWrong() {
    std::cout << "The master runs 10 or 20 ppm slower from the start of a 55 s gap" << std::endl;
    for (const double ppm : {-10.0, -20.0}) {
        for (uint32_t seed = 1; seed <= 5; ++seed) {
            SlowMaster run({}, seed);
            run.run(120);
            run.changeRate(ppm);
            run.silence(55, true);
            run.run(40);
            const double pathUs = run.servo.pathDelayNs() / 1000.0;
            CHECK(std::fabs(pathUs - 300.0) < 20.0,
                  ppm << " ppm, seed " << seed << ": 300 us after 40 Syncs (" << pathUs << ")");
        }
    }
    std::cout << "The master's time moves down 0.3 ms in a 10 s gap" << std::endl;
    for (uint32_t seed = 1; seed <= 5; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        run.silence(5, true);
        run.master.stepNs = -300000;
        run.silence(5, true);
        run.clear();
        run.run(40);
        const double pathUs = run.servo.pathDelayNs() / 1000.0;
        run.run(60);
        CHECK(pathUs > 250.0, "seed " << seed << ": the path delay is near 300 us after 40 Syncs (" << pathUs << ")");
        CHECK(run.lockedWrongSeconds < 30,
              "seed " << seed << ": Locked over 100 us off for " << run.lockedWrongSeconds << " s");
    }
}

// The master's time or the path changes during the gap. The new Syncs then
// don't agree with the line from before it, and the servo follows them. Not
// tried here: a longer path. The path delay is the lowest of the last 64
// Delay_Req exchanges, so it rises only once those from before have left
void testAChangeDuringALongGapIsFollowed() {
    std::cout << "The master's time or the path changes in a 55 s gap" << std::endl;
    struct Change {
        const char* name;
        int64_t stepNs;
        int64_t pathNs;
    };
    for (const Change& c : {Change{"-1 ms", -1000000, 0}, Change{"-0.3 ms", -300000, 0}, Change{"+0.3 ms", 300000, 0},
                            Change{"a 200 us shorter path", 0, -200000}}) {
        SlowMaster run;
        run.run(120);
        run.silence(55);
        run.master.stepNs = c.stepNs;
        run.pathNs = static_cast<uint64_t>(static_cast<int64_t>(run.pathNs) + c.pathNs);
        run.clear();
        run.run(60);
        std::cout << "  " << c.name << ": Locked and over 100 us off for " << run.lockedWrongSeconds
                  << " s, not Locked for " << run.mostUnlockedInARow << " s" << std::endl;
        CHECK(run.lockedWrongSeconds <= 5, c.name << ": Locked on the old line for at most 5 s ("
                                                  << run.lockedWrongSeconds << ")");
        CHECK(run.mostUnlockedInARow < 60, c.name << ": Locked again before holdover would run out ("
                                                  << run.mostUnlockedInARow << " s)");
        CHECK(run.locked() && std::fabs(run.offUs()) < 30.0, c.name << ": on the new line a minute later ("
                                                                    << run.offUs() << " us off)");
    }
}

// The path gets shorter a few seconds after a gap, so the new Syncs lie above
// the line from before it. With the gap counted in the way across the window
// the servo was Locked on the old line for 18 s on average
void testAShorterPathJustAfterAGapIsFollowed() {
    std::cout << "The path gets 200 us shorter 5 s after a gap of 30 s" << std::endl;
    constexpr uint32_t kSeeds = 20;
    int total = 0;
    for (uint32_t seed = 1; seed <= kSeeds; ++seed) {
        SlowMaster run({}, seed);
        run.run(120);
        run.silence(30);
        run.run(5);
        run.pathNs -= 200000;
        run.clear();
        run.run(100);
        total += run.lockedWrongSeconds;
    }
    const double meanSeconds = static_cast<double>(total) / kSeeds;
    std::cout << "  Locked over 100 us off for " << meanSeconds << " s on average" << std::endl;
    CHECK(meanSeconds < 16.0, "Locked over 100 us off for " << meanSeconds << " s on average");
}

// The master's rate changes in a gap with plenty of Syncs on both sides. The
// gap then counts in the way across the window. Left out of it, the Syncs from
// before the gap would hold the old rate for about a minute
void testARateChangeInAGapBetweenManySyncsIsFollowed() {
    std::cout << "The master's rate falls by 10 ppm in a gap of 30 s, 8 Syncs/s" << std::endl;
    constexpr uint32_t kSeeds = 5;
    double total = 0.0;
    for (uint32_t seed = 1; seed <= kSeeds; ++seed) {
        Network network;
        network.bursts = SyncBursts{100, 1e6, 30, SyncBursts::Cause::Dropped};
        Simulation run(Master{}, network, 8, seed);
        run.runUntil(115);
        Master& master = run.master();
        const uint64_t now = 115ull * 1000000000;
        const uint64_t before = master.at(now);
        master.skewPpm -= 10;
        master.stepNs += static_cast<int64_t>(before - master.at(now));
        for (double t = 115; t <= 260; t += 0.25) {
            run.runUntil(t);
            const Run measured = run.measure();
            if (measured.state == Servo::State::Locked && std::fabs(measured.phaseErrorNs) > 100000) total += 0.25;
        }
    }
    const double meanSeconds = total / kSeeds;
    CHECK(meanSeconds < 25.0, "Locked over 100 us off for " << meanSeconds << " s on average");
}

// After gaps shorter than half the window the servo doesn't wait for a Sync
// near the line: that would keep it from being Locked most of the time
void testShortGapsDoNotDelayLock() {
    std::cout << "10 s of every 20 s without Syncs, the next ones queued" << std::endl;
    SlowMaster run;
    run.run(120);
    run.clear();
    for (int i = 0; i < 12; ++i) {
        run.silence(10);
        run.run(5, 250000);
        CHECK(run.locked(), "gap " << i + 1 << ": Locked while the first Syncs back are queued");
        run.run(5);
    }
    CHECK(run.mostUnlockedInARow <= 10, "never unlocked for longer than a gap (" << run.mostUnlockedInARow << " s)");
    CHECK(run.lockedWrongSeconds == 0, "never Locked over 100 us off (" << run.lockedWrongSeconds << " s)");
}

bool same(const Run& a, const Run& b) {
    return a.state == b.state && a.generation == b.generation && a.phaseErrorNs == b.phaseErrorNs &&
           a.rateErrorPpm == b.rateErrorPpm && a.pathDelayNs == b.pathDelayNs;
}

// Without gaps nothing changes: first lock, a quiet network, lost packets and
// steps are as they are without any of this
void testWithoutGapsNothingChanges() {
    std::cout << "No gaps: the same with and without" << std::endl;
    for (const double hz : {1.0, 8.0}) {
        for (const double lost : {0.0, 0.1}) {
            for (const int64_t stepNs : {-1000000, 0, 300000}) {
                Network network;
                network.lossFraction = hz > 1.0 ? lost : 0.0;  // at 1 Sync/s, 3 lost in a row can be a gap
                Simulation with(Master{}, network, hz, 342), without(Master{}, network, hz, 342, withoutGapHandling());
                int differ = 0;
                for (double t = 0.5; t <= 180.0; t += 0.5) {
                    if (t == 90.0) with.master().stepNs = without.master().stepNs = stepNs;
                    with.runUntil(t);
                    without.runUntil(t);
                    if (!same(with.measure(), without.measure())) ++differ;
                }
                CHECK(differ == 0, hz << " Sync/s, " << 100 * network.lossFraction << "% lost, a step of "
                                      << stepNs / 1000 << " us: " << differ << " times");
            }
        }
    }
}

// With fast Syncs the rate is not kept: 24 of them take only a few seconds
void testFastSyncsDoNotKeepTheRate() {
    std::cout << "4 and 8 Syncs/s: a gap of 55 s, the same with and without keeping the rate" << std::endl;
    for (const double hz : {4.0, 8.0}) {
        Network network;
        network.bursts = SyncBursts{100, 1e6, 55, SyncBursts::Cause::Dropped};
        Simulation with(Master{}, network, hz, 342), without(Master{}, network, hz, 342, withoutKeepingTheRate());
        int differ = 0;
        for (double t = 0.5; t <= 240.0; t += 0.5) {
            with.runUntil(t);
            without.runUntil(t);
            if (!same(with.measure(), without.measure())) ++differ;
        }
        CHECK(differ == 0, hz << " Syncs/s: " << differ << " times");
    }
}

// A line that was never locked is not worth keeping
void testAGapBeforeTheFirstLockChangesNothing() {
    std::cout << "A gap before the first lock: the first lock is the same with and without" << std::endl;
    for (uint32_t seed = 1; seed <= 10; ++seed) {
        Network network;
        network.bursts = SyncBursts{7, 1e6, 6, SyncBursts::Cause::Dropped};
        Simulation with(Master{}, network, 1.0, seed), without(Master{}, network, 1.0, seed, withoutGapHandling());
        bool sameUntilLock = true;
        double t = 0.0;
        while (t < 120.0 && with.measure().state != Servo::State::Locked) {
            t += 0.5;
            with.runUntil(t);
            without.runUntil(t);
            sameUntilLock = sameUntilLock && same(with.measure(), without.measure());
        }
        CHECK(sameUntilLock && t < 120.0, "seed " << seed << ": locked at " << t << " s");
    }
}

// #339: a step up can be measured from a line that was trusted before. Not
// across a gap: the master's rate may have changed in it
void testARateChangeInAGapIsNotASmallStep() {
    std::cout << "A master whose rate rises by 10 ppm in a gap of 30 s is not taken for one that steps" << std::endl;
    double lockedSeconds = 0.0;
    constexpr uint32_t kSeeds = 20;
    for (uint32_t seed = 1; seed <= kSeeds; ++seed) {
        Network network;
        network.outageStartSeconds = 121;
        network.outageSeconds = 30;
        Simulation sim(Master{}, network, 1.0, seed);
        sim.runUntil(120.0);
        const uint64_t before = sim.master().at(sim.nowNs());
        sim.master().skewPpm += 10.0;
        sim.master().epochNs += before - sim.master().at(sim.nowNs());
        for (int t = 160; t <= 360; ++t) {
            sim.runUntil(t);
            if (sim.measure().state == Servo::State::Locked) lockedSeconds += 1.0;
        }
    }
    const double share = 100.0 * lockedSeconds / (201.0 * kSeeds);
    std::cout << "  Locked for " << share << "% of the time after it" << std::endl;
    CHECK(share >= 80.0, "Locked for at least 80% of the time after it (" << share << "%)");
}

} // namespace

int main() {
    testQueuedSyncsAfterAGapDoNotTakeTheLine();
    testQueuedSyncsAfterAGapOnManySeeds();
    testTheRateIsKeptWhenTheOldSyncsGo();
    testTheKeptRateIsGivenUp();
    testTheKeptRateIsGivenUpEarly();
    testTheNextGapDoesNotKeepTheRateLonger();
    testDelaysAreMeasuredAgainWhenTheRateIsReleased();
    testALowReplyWhileTheRateIsKeptStaysBounded();
    testQueuedSyncsOnBothSidesOfAGapDoNotTiltTheLine();
    testFewSyncsOnBothSidesOfAGap();
    testTheGapCountsFromSixteenSyncsOnEachSide();
    testQueuedSyncsBeforeAGapDoNotCount();
    testASlowMasterEndsTheWait();
    testAShortGapDoesNotEndTheWait();
    testAShortGapAfterSyncsAboveTheLine();
    testANewPathEndsTheWait();
    testDelaysFromTheGapAreMeasuredAgain();
    testDelaysAreMeasuredAgainWhenTheOldSyncsRunOut();
    testDelaysAreMeasuredAgainWhenTheOldLineWasWrong();
    testAChangeDuringALongGapIsFollowed();
    testAShorterPathJustAfterAGapIsFollowed();
    testARateChangeInAGapBetweenManySyncsIsFollowed();
    testARateChangeInAGapIsNotASmallStep();
    testShortGapsDoNotDelayLock();
    testWithoutGapsNothingChanges();
    testFastSyncsDoNotKeepTheRate();
    testAGapBeforeTheFirstLockChangesNothing();

    std::cout << "\nPTP servo, gaps: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
