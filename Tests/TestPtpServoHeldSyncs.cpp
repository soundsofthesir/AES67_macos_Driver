//
// TestPtpServoHeldSyncs.cpp
// AES67 macOS Driver
// The PTP servo where the network holds most Syncs for about the same time,
// and only a few pass unqueued (#337). The held ones then lie on a line of
// their own, with the unqueued ones above it. Deterministic (fixed seeds).
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>

using namespace AES67::Ptp;
using namespace PtpServoSim;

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

constexpr double kOffLimitNs = 100000;  // the lock threshold
constexpr double kStepSeconds = 0.125;

// One Sync in `unqueuedEvery` passes unqueued, at regular places or at random,
// and the rest are held 245 to 255 us
struct Held {
    double syncHz;
    unsigned unqueuedEvery;
    bool regular;
    double seconds;
    double lockWithin;  // 0: the servo may not lock at all, as too few estimates agree
};

void testHeldAboutTheSame(const Held& h) {
    std::cout << h.syncHz << " Sync/s, 1 in " << h.unqueuedEvery << " unqueued at "
              << (h.regular ? "regular" : "random") << " places, the rest held 250 +/- 5 us" << std::endl;
    Network network;
    network.cleanFraction = 1.0 / h.unqueuedEvery;
    network.delayReqCleanFraction = 0.2;
    if (h.regular) network.syncCleanEvery = h.unqueuedEvery;
    network.syncQueueFloorNs = 245000;
    network.jitterNs = 255000;
    for (uint32_t seed = 1001; seed <= 1006; ++seed) {
        Simulation sim(Master{}, network, h.syncHz, seed);
        double firstLock = -1.0, wrongSeconds = 0.0, worstNs = 0.0;
        for (double t = kStepSeconds; t <= h.seconds; t += kStepSeconds) {
            sim.runUntil(t);
            const Run r = sim.measure();
            if (r.state != Servo::State::Locked) continue;
            if (firstLock < 0) firstLock = t;
            worstNs = std::max(worstNs, std::fabs(r.phaseErrorNs));
            if (std::fabs(r.phaseErrorNs) > kOffLimitNs) wrongSeconds += kStepSeconds;
        }
        std::cout << "  seed " << seed << ": Locked after " << firstLock << " s, " << wrongSeconds
                  << " s over 100 us off (worst " << worstNs / 1000 << " us)" << std::endl;
        if (h.lockWithin > 0) {
            CHECK(firstLock >= 0 && firstLock <= h.lockWithin,
                  "seed " << seed << ": Locked within " << h.lockWithin << " s (" << firstLock << ")");
        }
        CHECK(wrongSeconds <= 0.0, "seed " << seed << ": never Locked over 100 us off (" << wrongSeconds << " s)");
    }
}

// #339: held 1 ms, with 1 Sync in 4 unqueued, the servo can lock on the line of
// the held ones. The unqueued ones above it then show it wrong. They are
// judged only once the Syncs span half a window. Judged from the first seconds
// after the lock on, they counted as lone early ones two at a time, and on
// these seeds the servo never left the line
void testHeldOneMillisecondIsLeft() {
    std::cout << "8 Sync/s, 1 in 4 unqueued at regular places, the rest held 1000 +/- 15 us" << std::endl;
    Network network;
    network.delayReqCleanFraction = 0.2;
    network.syncCleanEvery = 4;
    network.syncQueueFloorNs = 985000;
    network.jitterNs = 1015000;
    for (const uint32_t seed : {13U, 16U}) {
        Simulation sim(Master{}, network, 8.0, seed);
        sim.runUntil(180.0);
        const Run r = sim.measure();
        std::cout << "  seed " << seed << ": " << r.phaseErrorNs / 1000 << " us off after 180 s" << std::endl;
        CHECK(std::fabs(r.phaseErrorNs) <= kOffLimitNs, "seed " << seed << ": within 100 us after 180 s ("
                                                                << r.phaseErrorNs << " ns)");
    }
}

}  // namespace

int main() {
    std::cout << "=== PTP servo, most Syncs held for about the same time ===" << std::endl;
    testHeldAboutTheSame({1.0, 4, true, 240.0, 60.0});
    testHeldAboutTheSame({1.0, 4, false, 240.0, 120.0});
    testHeldAboutTheSame({8.0, 10, true, 120.0, 0.0});
    testHeldAboutTheSame({8.0, 10, false, 120.0, 60.0});
    testHeldOneMillisecondIsLeft();
    std::cout << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
