//
// TestPtpServoEarlySyncs.cpp
// AES67 macOS Driver
// The PTP servo with Syncs whose timestamps are 0.2 to 1 ms too early now and
// then (#337). They land above the line the servo fits, where queueing never
// puts a Sync. Deterministic (fixed seeds).
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <random>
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

constexpr double kOffLimitNs = 100000;  // the lock threshold

// 1 Sync in 40 with a timestamp 0.2 to 1 ms early
Network withEarlySyncs() {
    Network network;
    network.spikeFraction = 1.0 / 40;
    network.spikeMinNs = 0.2e6;
    network.spikeMaxNs = 1e6;
    return network;
}

// Runs the simulation to `seconds` in steps of `stepSeconds`, and keeps what
// the servo reported
struct Watch {
    double firstLock{-1.0};
    double lockedSeconds{0.0};
    double wrongSeconds{0.0};  // Locked, over kOffLimitNs off
    double worstLockedNs{0.0};
    double lowestPathNs{1e18};

    void run(Simulation& sim, double from, double to, double stepSeconds) {
        for (double t = from + stepSeconds; t <= to; t += stepSeconds) {
            sim.runUntil(t);
            const Run r = sim.measure();
            lowestPathNs = std::min(lowestPathNs, r.pathDelayNs);
            if (r.state != Servo::State::Locked) continue;
            if (firstLock < 0) firstLock = t;
            lockedSeconds += stepSeconds;
            worstLockedNs = std::max(worstLockedNs, std::fabs(r.phaseErrorNs));
            if (std::fabs(r.phaseErrorNs) > kOffLimitNs) wrongSeconds += stepSeconds;
        }
    }
};

// A window of 64 Syncs at 1 Sync/s, the line at height 0 and rate 1. Every
// `every`th is on it, the rest are leastNs to mostNs below
std::vector<UnqueuedLine::Sync> windowOfSyncs(size_t every, double mostNs, uint32_t seed, double leastNs = 20000) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> held(leastNs, mostNs);
    std::normal_distribution<double> noise(0.0, 3000);
    std::vector<UnqueuedLine::Sync> syncs;
    for (size_t i = 0; i < 64; ++i) {
        const double host = static_cast<double>(i) * 1e9;
        syncs.push_back({host, host + noise(rng) - (i % every == 0 ? 0.0 : held(rng)), false});
    }
    return syncs;
}

const UnqueuedLine::Config kLineConfig;

// What finds the line, for a window that holds Syncs from since the first lock only
UnqueuedLine finderFor(const std::vector<UnqueuedLine::Sync>& syncs, double burstNs = 0.0) {
    return UnqueuedLine(kLineConfig, syncs, burstNs, 200.0, false);
}

// The line starts out lifted by 300 us, as the servo's own is by early Syncs
std::optional<UnqueuedLine::Line> findLine(const std::vector<UnqueuedLine::Sync>& syncs, double startNs = 300000) {
    return finderFor(syncs).find({UnqueuedLine::Line{1.0, startNs}}, true);
}

// How far the line is off at either end of the window
double offAtEnds(const UnqueuedLine::Line& line) {
    return std::max(std::fabs(line.intercept), std::fabs(line.intercept + (line.slope - 1.0) * 63e9));
}

bool contains(const std::vector<size_t>& syncs, size_t index) {
    return std::find(syncs.begin(), syncs.end(), index) != syncs.end();
}

void testUnqueuedLine() {
    std::cout << "The line of the unqueued Syncs" << std::endl;
    size_t found = 0;
    for (uint32_t seed = 1; seed <= 40; ++seed) {
        std::vector<UnqueuedLine::Sync> syncs = windowOfSyncs(4, 2e6, seed);
        syncs[9].master = syncs[9].host + 900000;
        syncs[31].master = syncs[31].host + 250000;
        syncs[32].master = syncs[32].host + 400000;
        syncs[55].master = syncs[55].host + 60000;
        const std::optional<UnqueuedLine::Line> line = findLine(syncs);
        if (!line) continue;
        ++found;
        const double off = offAtEnds(*line);
        CHECK(off <= 10000, "seed " << seed << ": found within 10 us at both ends (" << off << " ns)");
        const UnqueuedLine::Early early = finderFor(syncs).early(*line);
        for (const size_t i : {size_t{9}, size_t{31}, size_t{32}}) {
            CHECK(contains(early.syncs, i), "seed " << seed << ": Sync " << i << " came early");
        }
        CHECK(early.syncs.size() == 3, "seed " << seed << ": and no other, nor the one 60 us above");
        CHECK(early.waiting == 0, "seed " << seed << ": the Syncs above the line are over");

        // Two at the newest end may be a step up: nothing is said of them
        std::vector<UnqueuedLine::Sync> step = syncs;
        step[61].master = step[61].host + 300000;
        step[62].master = step[62].host + 300000;
        step[63].master = step[63].host - 500000;
        const UnqueuedLine::Early after = finderFor(step).early(*line);
        CHECK(after.waiting == 2 && after.syncs == early.syncs,
              "seed " << seed << ": two Syncs above the line at the newest end are not called early");
        // One alone is called early
        step[62].master = step[62].host - 500000;
        const UnqueuedLine::Early lone = finderFor(step).early(*line);
        CHECK(contains(lone.syncs, 61), "seed " << seed << ": one Sync above it there is");
    }
    CHECK(found >= 38, "found on at least 38 of 40 seeds with 1 Sync in 4 unqueued (" << found << ")");

    // No unqueued Syncs, so no line, though queued ones gather by chance
    size_t wrong = 0;
    for (uint32_t seed = 1; seed <= 40; ++seed) wrong += findLine(windowOfSyncs(100, 2e6, seed)).has_value();
    CHECK(wrong == 0, "no line where every Sync is queued (" << wrong << " of 40 seeds)");
}

// 1 Sync in 4 unqueued and the rest held 245 to 255 us, with the search
// starting on the line of those: that one must not pass for the unqueued one
void testHeldSyncsAreNotTheLine() {
    std::cout << "Syncs all held for about the same time are not the line" << std::endl;
    size_t found = 0;
    for (uint32_t seed = 1; seed <= 40; ++seed) {
        const std::optional<UnqueuedLine::Line> line = findLine(windowOfSyncs(4, 255000, seed, 245000), -250000);
        if (!line) continue;
        ++found;
        CHECK(offAtEnds(*line) <= 10000, "seed " << seed << ": the line is the unqueued one (" << offAtEnds(*line) << " ns off)");
    }
    CHECK(found >= 38, "found on at least 38 of 40 seeds (" << found << ")");
}

// Two early Syncs delivered together, and an early Sync sent twice: each is
// one Sync above the line, so it is called early, also at the newest end
void testEarlyInOneDelivery() {
    std::cout << "Early Syncs delivered together count once" << std::endl;
    constexpr double kBurstNs = 250e6;  // a quarter of the interval
    const UnqueuedLine::Line line{1.0, 0.0};
    for (const bool repeated : {false, true}) {
        std::vector<UnqueuedLine::Sync> syncs = windowOfSyncs(4, 2e6, 1);
        const auto after = [&syncs, repeated](size_t index, double afterNs) {
            syncs[index + 1].host = syncs[index].host + afterNs;
            syncs[index + 1].repeated = repeated;
            for (const size_t i : {index, index + 1}) syncs[i].master = syncs[i].host + 400000;
        };
        after(33, 1e6);
        after(61, 1e6);
        syncs[63].master = syncs[63].host - 500000;
        const UnqueuedLine::Early early = finderFor(syncs, kBurstNs).early(line);
        const char* what = repeated ? "a Sync sent twice" : "two Syncs in one burst";
        CHECK(early.waiting == 1, what << ": one Sync above the line at the newest end (" << early.waiting << ")");
        CHECK((early.syncs == std::vector<size_t>{33, 34, 61, 62}), what << ": all " << early.syncs.size() << " of 4 called early");
    }
}

// Early timestamps from the first second on. The seeds are ones on which the
// servo did not lock for a minute or more, or locked on the wrong line, when
// nothing was judged before the first lock
void testEarlySyncsFromTheStart() {
    std::cout << "1 Sync in 40 timestamped 0.2-1 ms early from the start" << std::endl;
    struct Case {
        double syncHz;
        uint32_t seed;
        double lockWithin;
    };
    for (const Case& c : {Case{8.0, 1003, 30.0}, Case{8.0, 1031, 30.0}, Case{8.0, 3031, 30.0}, Case{1.0, 50156, 90.0}}) {
        Simulation sim(Master{}, withEarlySyncs(), c.syncHz, c.seed);
        Watch w;
        w.run(sim, 0.0, 180.0, 0.125);
        std::cout << "  " << c.syncHz << " Sync/s, seed " << c.seed << ": Locked after " << w.firstLock << " s, for "
                  << w.lockedSeconds << " s, " << w.wrongSeconds << " s of it over 100 us off (worst "
                  << w.worstLockedNs / 1000 << " us)" << std::endl;
        CHECK(w.firstLock >= 0 && w.firstLock <= c.lockWithin,
              c.syncHz << " Sync/s, seed " << c.seed << ": Locked within " << c.lockWithin << " s (" << w.firstLock << ")");
        CHECK(w.wrongSeconds <= 0.0, c.syncHz << " Sync/s, seed " << c.seed << ": never Locked over 100 us off ("
                                              << w.wrongSeconds << " s)");
        CHECK(w.lockedSeconds >= 0.9 * (180.0 - w.firstLock),
              c.syncHz << " Sync/s, seed " << c.seed << ": stays Locked (" << w.lockedSeconds << " s)");
    }
}

// #339: with 1 Sync in 40 early, one of them is nearly always left out of the
// window, and then the servo's own line is never trusted. A small step up was
// missed for that reason, and hidden for up to a minute or more
void checkSmallStepUp(const Network& network, double stepUs, uint32_t seed, const char* early) {
    Simulation sim(Master{}, network, 8.0, seed);
    sim.runUntil(120.0);
    const uint32_t timeline = sim.measure().generation;
    sim.master().stepNs = static_cast<int64_t>(stepUs * 1000);
    Watch w;
    w.run(sim, 120.0, 220.0, 0.125);
    const std::string name = std::to_string(static_cast<int>(stepUs)) + " us, Syncs " + early + " ms early, seed " + std::to_string(seed);
    std::cout << "  " << name << ": Locked for " << w.lockedSeconds << " of 100 s, " << w.wrongSeconds
              << " s of it over 100 us off" << std::endl;
    CHECK(w.wrongSeconds <= 3.0, name << ": Locked over 100 us off for at most 3 s (" << w.wrongSeconds << " s)");
    CHECK(w.lockedSeconds >= 90.0, name << ": Locked for at least 90 of 100 s (" << w.lockedSeconds << " s)");
    CHECK(sim.measure().generation == timeline, name << ": no new timeline");
}

void testSmallStepUpAmongEarlySyncs() {
    std::cout << "A step up of 0.2 to 0.4 ms is followed with 1 Sync in 40 early" << std::endl;
    for (const double stepUs : {200.0, 300.0, 400.0}) {
        for (uint32_t seed = 1; seed <= 4; ++seed) checkSmallStepUp(withEarlySyncs(), stepUs, seed, "0.2-1");
    }
    // All about as early as each other, and as the step is high. On these
    // seeds they lifted the line again after the step, when the line of the
    // unqueued Syncs was not looked for while the rate was held
    Network alike = withEarlySyncs();
    alike.spikeMinNs = 0.28e6;
    alike.spikeMaxNs = 0.32e6;
    for (const uint32_t seed : {14U, 24U, 46U}) checkSmallStepUp(alike, 300.0, seed, "0.28-0.32");
}

// Early Syncs that gather are not a step up. The seeds are ones on which they
// were taken for one, and the servo then Locked on them, without upStepShare
// in the first case, and without counting those left out in the second
void testEarlySyncsAreNotASmallStepUp() {
    std::cout << "Early Syncs are not taken for a small step up" << std::endl;
    const auto check = [](Simulation& sim, double from, const std::string& name) {
        Watch w;
        w.run(sim, from, 360.0, 0.125);
        std::cout << "  " << name << ": " << w.wrongSeconds << " s Locked over 100 us off" << std::endl;
        CHECK(w.wrongSeconds <= 10.0, name << ": Locked over 100 us off for at most 10 s (" << w.wrongSeconds << " s)");
    };
    // After a small step down no Sync reaches the old line, so none speaks
    // against a step up
    for (const uint32_t seed : {150012U, 150050U, 150083U}) {
        Simulation sim(Master{}, withEarlySyncs(), 8.0, seed);
        sim.runUntil(120.0);
        sim.master().stepNs = -100000;
        check(sim, 120.0, "after a step 0.1 ms down, seed " + std::to_string(seed));
    }
    // 1 Sync in 16 unqueued and the rest held for about the same time: few
    // reach the line, and just after the first lock none has come above it yet
    for (const uint32_t seed : {150015U, 150022U}) {
        Network network = withEarlySyncs();
        network.cleanFraction = 1.0 / 16;
        network.delayReqCleanFraction = 0.2;
        network.syncCleanEvery = 16;
        network.syncQueueFloorNs = 115000;
        network.jitterNs = 125000;
        Simulation sim(Master{}, network, 8.0, seed);
        check(sim, 0.0, "15 Syncs in 16 held 115 to 125 us, seed " + std::to_string(seed));
    }
}

// #469: a Sync and its repeats are all early by the same amount. They must not
// support each other: the servo was then Locked on the line they lift for a
// minute or more
struct RepeatedRun {
    const char* name;
    double syncHz;
    std::vector<uint32_t> seeds;
    double wrongSeconds;  // at most, on average
    std::optional<int8_t> logInterval{};
    double stepUs{0.0};       // at 120 s
    double ratePpm{0.0};      // likewise
};

void checkRepeated(const RepeatedRun& c, const Network& network) {
    double wrong = 0.0, worst = 0.0;
    for (const uint32_t seed : c.seeds) {
        Simulation sim(Master{}, network, c.syncHz, seed);
        sim.logSyncInterval = c.logInterval;
        sim.runUntil(60.0);
        Watch w;
        w.run(sim, 60.0, 120.0, 0.125);
        const uint64_t before = sim.master().at(sim.nowNs());
        sim.master().skewPpm += c.ratePpm;  // from now on
        sim.master().epochNs += before - sim.master().at(sim.nowNs());
        sim.master().stepNs = static_cast<int64_t>(c.stepUs * 1000);
        w.run(sim, 120.0, c.syncHz < 8.0 ? 360.0 : 200.0, 0.125);
        wrong += w.wrongSeconds / static_cast<double>(c.seeds.size());
        worst = std::max(worst, w.wrongSeconds);
    }
    std::cout << "  " << c.name << ", " << c.syncHz << " Sync/s: Locked over 100 us off for " << wrong
              << " s on average, " << worst << " s at worst" << std::endl;
    CHECK(wrong <= c.wrongSeconds, c.name << ", " << c.syncHz << " Sync/s: Locked over 100 us off for at most "
                                          << c.wrongSeconds << " s on average (" << wrong << " s)");
}

std::vector<uint32_t> seedsFrom(uint32_t first, uint32_t count) {
    std::vector<uint32_t> seeds;
    for (uint32_t i = 0; i < count; ++i) seeds.push_back(first + i);
    return seeds;
}

void testRepeatsCountOnce() {
    std::cout << "#469: each Sync arrives 4 times" << std::endl;
    Network early = withEarlySyncs();
    early.copies = 4;
    checkRepeated({"1 in 40 early", 1.0, seedsFrom(1, 20), 0.5, int8_t{0}}, early);
    checkRepeated({"1 in 40 early", 8.0, seedsFrom(1, 3), 0.5, int8_t{-3}}, early);
    // A small step down needs three unqueued Delay_Reqs. With the repeats in
    // it, the list of Syncs since the step was full before they came
    Network quiet;
    quiet.copies = 4;
    checkRepeated({"a step 0.3 ms down", 8.0, seedsFrom(1, 6), 3.0, int8_t{-3}, -300.0}, quiet);
    // The last repeat is 60 us below the line when all carry one send time.
    // The step was not looked for unless a Sync was on it
    quiet.sameSendTime = true;
    checkRepeated({"a step 0.3 ms down, one send time", 8.0, seedsFrom(1, 6), 3.0, int8_t{-3}, -300.0}, quiet);
}

// #469: a Sync 95 us early lifts the line, as it may be the first of a small
// step up. Its repeats then come on the lifted line. They are left out with it
// once it is 8 Sync intervals old, and don't hold the line up
void testRepeatsOfAnEarlySyncDoNotStay() {
    std::cout << "#469: one early Sync and its repeats do not hold the line up" << std::endl;
    Simulation warm(Master{}, Network{}, 8.0, 5);
    warm.runUntil(120);
    for (const uint64_t sentAfterNs : {uint64_t{20000}, uint64_t{0}}) {  // each repeat; 0: one send time for all
        Simulation sim = warm;
        const double at = static_cast<double>(sim.nowNs()) / 1e9 + 0.06;  // between two Syncs
        sim.runUntil(at);
        const auto host = static_cast<uint64_t>(std::llround(at * 1e9));
        for (uint64_t copy = 0; copy < 4; ++copy) {
            sim.servo.onSync(host + copy * 20000 + 300000 - 95000, sim.master().at(host + copy * sentAfterNs), 0.0);
        }
        sim.runUntil(at + 12.0);
        const Run r = sim.measure();
        CHECK(r.state == Servo::State::Locked && std::fabs(r.phaseErrorNs) <= 30000,
              "sent again " << sentAfterNs << " ns apart: within 30 us after 12 s (" << r.phaseErrorNs << " ns)");
    }
}

// #469: without an interval in the Syncs, the reach of a Sync's neighbours
// comes from the gaps between them. Those to repeats left it none, and
// unqueued Syncs were left out as alone. 127 means that no interval is given
void testRepeatsWithoutAnInterval() {
    std::cout << "#469: each Sync arrives 4 times and carries no interval" << std::endl;
    for (const std::optional<int8_t> log : {std::optional<int8_t>{}, std::optional<int8_t>{int8_t{127}}}) {
        const bool given = log.has_value();
        Network network;
        network.copies = 4;
        checkRepeated({given ? "rate +5 ppm, 127" : "rate +5 ppm", 1.0, seedsFrom(1, 20), 0.5, log, 0.0, 5.0}, network);
        network.lossFraction = 0.3;
        checkRepeated({given ? "30% lost, 127" : "30% lost", 1.0, seedsFrom(1, 20), 1.5, log}, network);
    }
}

// The first of two early Syncs may lift the line by up to 100 us: it may be a
// small step up. The second then comes on the lifted line. Once Syncs come on
// the old line again, neither may hold the line up
void testSecondEarlySyncDoesNotStay() {
    std::cout << "Two early Syncs after each other do not hold the line up" << std::endl;
    Simulation warm(Master{}, Network{}, 8.0, 5);
    warm.runUntil(120);
    constexpr double kFirstUs = 95.0;
    for (const double secondUs : {110.0, 120.0, 200.0}) {
        for (const double apart : {0.25, 0.5, 1.0}) {
            Simulation sim = warm;
            const double firstAt = static_cast<double>(sim.nowNs()) / 1e9 + 0.06;  // between two Syncs
            for (const bool second : {false, true}) {
                const double t = firstAt + (second ? apart : 0.0);
                sim.runUntil(t);
                const auto host = static_cast<uint64_t>(std::llround(t * 1e9));
                const auto early = static_cast<uint64_t>((second ? secondUs : kFirstUs) * 1000);
                sim.servo.onSync(host + 300000 - early, sim.master().at(host), 0.0);
            }
            sim.runUntil(firstAt + 12.0);
            const Run r = sim.measure();
            CHECK(r.state == Servo::State::Locked && std::fabs(r.phaseErrorNs) <= 30000,
                  kFirstUs << " and " << secondUs << " us early, " << apart << " s apart: within 30 us after 12 s ("
                          << r.phaseErrorNs << " ns)");
        }
    }
}

// One Sync 100 to 120 us early on a servo that is Locked: it may be the first
// of a small step up. Checks how far the estimate moves and for how long, with
// more Syncs after it, and when none comes any more
void testSyncHardlyOverTheThreshold() {
    std::cout << "One Sync 100 to 120 us early while Locked" << std::endl;
    Simulation warm(Master{}, Network{}, 8.0, 5);
    warm.runUntil(120);
    constexpr double kTickSeconds = 0.02;
    struct Case {
        double earlyUs;
        bool thenSilence;
        double mayMoveNs;
        double maySeconds;
    };
    // At 100 us it is not over the threshold with the noise, so the line rests
    // on it until it is 8 Sync intervals old and judged
    for (const Case& c : {Case{100, false, kOffLimitNs, 1.2}, Case{105, false, 10000, 0}, Case{110, false, 10000, 0},
                          Case{115, false, 10000, 0}, Case{120, false, 10000, 0}, Case{105, true, 10000, 0},
                          Case{110, true, 10000, 0}, Case{115, true, 10000, 0}, Case{120, true, 10000, 0}}) {
        Simulation sim = warm;
        const double start = static_cast<double>(sim.nowNs()) / 1e9 + 0.06;  // between two Syncs
        sim.runUntil(start);
        const double before = sim.measure().phaseErrorNs;
        const auto host = static_cast<uint64_t>(std::llround(start * 1e9));
        sim.servo.onSync(host + 300000 - static_cast<uint64_t>(c.earlyUs * 1000), sim.master().at(host), 0.0);
        double furthest = 0.0, movedSeconds = 0.0;
        for (int tick = 1; tick <= 500; ++tick) {  // 10 s
            const double t = start + tick * kTickSeconds;
            if (c.thenSilence) sim.skipTo(t);
            else sim.runUntil(t);
            const double moved = std::fabs(sim.measure().phaseErrorNs - before);
            furthest = std::max(furthest, moved);
            if (moved > 10000) movedSeconds += kTickSeconds;
        }
        const char* then = c.thenSilence ? ", then no Syncs" : "";
        std::cout << "  " << c.earlyUs << " us early" << then << ": moved by at most " << furthest / 1000
                  << " us, over 10 us for " << movedSeconds << " s" << std::endl;
        CHECK(furthest <= c.mayMoveNs && movedSeconds <= c.maySeconds,
              c.earlyUs << " us early" << then << ": the estimate moves by at most " << c.mayMoveNs << " ns, over 10 us for "
                        << c.maySeconds << " s (" << furthest << " ns, " << movedSeconds << " s)");
    }
}

// How far the path delay falls below where it was before, and how far off the
// servo is while Locked, when a Sync is `earlyNs` early (and `copies` - 1 more
// at 1 s apart, about as early) and a forged Delay_Resp claims `claimNs` of
// path delay `afterSeconds` later, or before if negative. `warm` is a servo
// Locked on 300 us of path delay
struct Moved {
    double pathNs{0.0};
    double worstLockedNs{0.0};
    bool stayedLocked{true};
};

Moved forgedReplyWithEarlySync(Simulation sim, double claimNs, double earlyNs, int copies, double afterSeconds) {
    sim.delayReqHz = 0;  // the exchanges are fed below, at 300 us
    const double start = static_cast<double>(sim.nowNs()) / 1e9;
    const double steady = sim.servo.pathDelayNs();
    const double firstEarly = start + 2.06;  // between two Syncs
    const double forgedAt = firstEarly + afterSeconds;
    Moved m;
    double lowest = steady;
    int sent = 0;
    bool forged = false;
    for (int tick = 1; tick <= 80 * 50; ++tick) {  // 80 s: past the 64 exchanges in the history
        const double t = start + tick * 0.02;
        sim.runUntil(t);
        const auto host = static_cast<uint64_t>(std::llround(t * 1e9));
        if (sent < copies && t >= firstEarly + sent) {
            const double more = 10000.0 * sent;
            sim.servo.onSync(host + 300000 - static_cast<uint64_t>(earlyNs + more), sim.master().at(host), 0.0);
            ++sent;
        }
        if (!forged && t >= forgedAt) {
            sim.servo.onDelay(host, sim.master().at(host) - 300000 + static_cast<uint64_t>(2.0 * claimNs), 0.0);
            forged = true;
        } else if (tick % 50 == 25) {
            sim.servo.onDelay(host, sim.master().at(host + 300000), 0.0);
        }
        lowest = std::min(lowest, sim.servo.pathDelayNs());
        const Run r = sim.measure();
        if (r.state == Servo::State::Locked) m.worstLockedNs = std::max(m.worstLockedNs, std::fabs(r.phaseErrorNs));
        else m.stayedLocked = false;
    }
    m.pathNs = steady - lowest;
    return m;
}

// #314 and #331: one forged reply moves the path delay by at most 50 us plus
// noise. A Delay_Resp is measured against the line as it stands, so an early
// Sync that lifts the line at that moment could add to what the reply moves
void testForgedReplyWithEarlySyncStaysBounded() {
    std::cout << "A forged Delay_Resp next to early Syncs moves the path delay no further than one alone" << std::endl;
    const Servo::Config config;
    const double margin = (config.delayIsolationFraction * 600000 + config.delayIsolationNs) / 2.0;
    const double bound = std::max(config.delayLonePullNs, margin) + 5000;
    Simulation warm(Master{}, Network{}, 8.0, 5);
    warm.runUntil(120);
    CHECK(warm.servo.state() == Servo::State::Locked, "Locked to begin with");
    double furthest = 0.0, worst = 0.0;
    for (const double claimUs : {30.0, 150.0, 222.5, 280.0}) {
        for (const double earlyUs : {200.0, 450.0, 950.0}) {
            for (const int copies : {1, 3}) {
                for (const double afterSeconds : {-0.5, 0.02, 2.1}) {
                    const Moved m = forgedReplyWithEarlySync(warm, claimUs * 1000, earlyUs * 1000, copies, afterSeconds);
                    furthest = std::max(furthest, m.pathNs);
                    worst = std::max(worst, m.worstLockedNs);
                    CHECK(m.pathNs <= bound, "claiming " << claimUs << " us, " << copies << " Syncs " << earlyUs
                                                         << " us early, " << afterSeconds << " s apart: the path delay moves at most "
                                                         << bound << " ns (" << m.pathNs << ")");
                    CHECK(m.worstLockedNs <= kOffLimitNs,
                          "claiming " << claimUs << " us, " << copies << " Syncs " << earlyUs << " us early, " << afterSeconds
                                      << " s apart: never Locked over 100 us off (" << m.worstLockedNs << " ns)");
                }
            }
        }
    }
    std::cout << "  the path delay moved at most " << furthest / 1000 << " us, Locked at worst " << worst / 1000 << " us off"
              << std::endl;
}

// #362: one low Delay_Resp soon after a small step up that is followed. The
// Syncs above the old line can lift it first, and exchanges measured against
// the lifted line read low, near what the reply claims. That must not keep the
// reply in use once the line is right. Compares with the same packets without
// the reply, so what an early Sync alone does to the path delay is not counted
struct LowReply {
    double syncHz;
    uint32_t seed;
    double stepUs;
    double lowUs;         // t4 is this much too early
    double afterSeconds;  // the step
};

void testLowReplyAfterASmallStepUpStaysBounded() {
    std::cout << "A low Delay_Resp just after a small step up stays bounded in these runs" << std::endl;
    // Plus 5 us for noise. These are single runs: with early Syncs the bound
    // does not hold on every seed, see Servo::Config::delayLonePullNs
    const double bound = Servo::Config{}.delayLonePullNs + 5000;
    const auto check = [bound](const LowReply& c, bool early) {
        Simulation sim(Master{}, early ? withEarlySyncs() : Network{}, c.syncHz, c.seed);
        sim.runUntil(119.875);
        const uint32_t timeline = sim.measure().generation;
        sim.master().stepNs = static_cast<int64_t>(c.stepUs * 1000);
        Simulation without = sim;
        sim.noisyDelayResps = {120.0 + c.afterSeconds, 1e9, 1, -c.lowUs * 1000, -c.lowUs * 1000};
        double moved = 0.0;
        double wrongSeconds = 0.0;  // without the reply
        for (double t = 120.0; t <= 200.0; t += 0.125) {  // past the 64 exchanges in the history
            sim.runUntil(t);
            without.runUntil(t);
            const Run w = without.measure();
            if (w.state == Servo::State::Locked && std::fabs(w.phaseErrorNs) > kOffLimitNs) wrongSeconds += 0.125;
            if (sim.servo.state() != Servo::State::Locked) continue;
            moved = std::max(moved, std::min(without.servo.pathDelayNs(), sim.network().delayNs) - sim.servo.pathDelayNs());
        }
        std::cout << "  " << c.syncHz << " Sync/s, " << (early ? "1 Sync in 40 early, " : "") << "seed " << c.seed << ", "
                  << c.stepUs << " us up, " << c.lowUs << " us low after " << c.afterSeconds << " s: moved by at most "
                  << moved / 1000 << " us" << std::endl;
        CHECK(sim.servo.generation() == timeline, "seed " << c.seed << ": the step starts no new timeline");
        CHECK(moved <= bound, "seed " << c.seed << ": the reply moves the path delay by at most " << bound << " ns ("
                                      << moved << ")");
        // The line that the step tilts makes earlier exchanges read low too
        CHECK(c.syncHz < 8.0 || wrongSeconds <= 3.0, "seed " << c.seed << ": without the reply, Locked over 100 us off for at most 3 s ("
                                                             << wrongSeconds << " s)");
    };
    for (const double syncHz : {1.0, 8.0}) {
        for (const double lowUs : {400.0, 600.0}) check({syncHz, 1, 300, lowUs, 0.25}, false);
    }
    // Seeds on which the reply moved it further before #362. On the last four
    // the path delay had already come down on exchanges that read low against
    // a line that was too high, and the reply was then used because it was
    // near the path delay
    for (const LowReply& c : {LowReply{8.0, 230047, 450, 400, 2.25}, LowReply{8.0, 230038, 450, 800, 0.25},
                              LowReply{8.0, 230040, 450, 800, 0.25}, LowReply{8.0, 230061, 450, 600, 0.25},
                              LowReply{1.0, 230064, 300, 800, 0.25}, LowReply{1.0, 230010, 200, 400, 2.25},
                              LowReply{1.0, 230050, 300, 600, 0.25},
                              LowReply{8.0, 363083, 450, 400, 2.25}, LowReply{8.0, 363083, 450, 800, 0.25},
                              LowReply{8.0, 363136, 200, 400, 1.25}, LowReply{1.0, 363311, 450, 600, 0.25}}) {
        check(c, true);
    }
}

}  // namespace

int main() {
    std::cout << "=== PTP servo, early Syncs ===" << std::endl;
    testUnqueuedLine();
    testHeldSyncsAreNotTheLine();
    testEarlyInOneDelivery();
    testEarlySyncsFromTheStart();
    testSmallStepUpAmongEarlySyncs();
    testEarlySyncsAreNotASmallStepUp();
    testRepeatsCountOnce();
    testRepeatsOfAnEarlySyncDoNotStay();
    testRepeatsWithoutAnInterval();
    testSecondEarlySyncDoesNotStay();
    testSyncHardlyOverTheThreshold();
    testForgedReplyWithEarlySyncStaysBounded();
    testLowReplyAfterASmallStepUpStaysBounded();
    std::cout << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
