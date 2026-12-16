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

// 1 Sync/s and 1 Delay_Req/s over a 300 us path. Every fourth of each is
// unqueued, the others are held 100 to 200 us. Every timestamp has up to 5 us
// of noise either way, the same on every platform
struct SlowMaster {
    Servo servo;
    Master master;
    uint64_t pathNs{300000};
    int copies{1};  // how often the master sends each Sync, 20 us apart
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
            for (int copy = 0; copy < copies; ++copy) {
                const uint64_t sent = t + static_cast<uint64_t>(copy) * 20000;
                servo.onSync(noisy(sent + pathNs + heldNs(second) + moreNs), master.at(sent), 0.0);
            }
            const uint64_t t3 = t + 500000000;
            servo.onDelay(t3, master.at(noisy(t3 + pathNs + heldNs(second + 2))), 0.0);
            judge(t3);
        }
    }

    void silence(int seconds) {
        for (int i = 0; i < seconds; ++i, ++second) judge(second * 1000000000 + 500000000);
    }

    double offUs(uint64_t hostNs) const {
        const auto e = servo.estimate();
        return e ? static_cast<double>(static_cast<int64_t>(e->masterAt(hostNs) - master.at(hostNs))) / 1000.0 : 1e9;
    }
    double offUs() const { return offUs(second * 1000000000); }
    bool locked() const { return servo.state() == Servo::State::Locked; }

    void clear() { lockedSeconds = lockedWrongSeconds = unlockedInARow = mostUnlockedInARow = 0; }

private:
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

// The same on 20 seeds. Some are still Locked over 100 us off for a few
// seconds, at most 3 when this was written, where they were 8 to 64 without
// the Syncs from before the gap. With 13 or more queued in a row the servo can
// be wrong for a minute: those from before the gap are dropped after 24 new
// ones, and too few of the 24 were unqueued
void testQueuedSyncsAfterAGapOnManySeeds() {
    std::cout << "The same on 20 seeds" << std::endl;
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        SlowMaster run({}, seed), off(withoutGapHandling(), seed);
        for (SlowMaster* r : {&run, &off}) {
            r->run(120);
            r->silence(55);
            r->clear();
            r->run(8, 250000);
            r->run(128);
        }
        CHECK(run.lockedWrongSeconds <= 5 && run.lockedWrongSeconds < off.lockedWrongSeconds,
              "seed " << seed << ": Locked over 100 us off for " << run.lockedWrongSeconds << " s, without "
                      << off.lockedWrongSeconds << " s");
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
                network.lossFraction = hz > 1.0 ? lost : 0.0;  // at 1 Sync/s, 4 lost in a row are a gap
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

} // namespace

int main() {
    testQueuedSyncsAfterAGapDoNotTakeTheLine();
    testQueuedSyncsAfterAGapOnManySeeds();
    testAChangeDuringALongGapIsFollowed();
    testShortGapsDoNotDelayLock();
    testWithoutGapsNothingChanges();
    testAGapBeforeTheFirstLockChangesNothing();

    std::cout << "\nPTP servo, gaps: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
