//
// TestPtpServoPathDelay.cpp
// AES67 macOS Driver
// The path delay after the PTP servo's line was wrong for a while and came right
// only because the window moved on (#339, #367). Each Delay_Req is measured once,
// and those measured against the wrong line read low. Deterministic (fixed seeds).
//

#include "PtpServoSimulation.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>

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

constexpr double kWrongNs = 100000.0;  // the lock threshold
constexpr double kJumpNs = 75000.0;    // the least step that streams call one
constexpr double kChangeSeconds = 120.0;
constexpr double kLateSeconds = kChangeSeconds + 35.0;  // the window's middle is past the change by then
constexpr uint32_t kFirstSeed = 12800001;

/// Of all runs together, from 60 s on
struct Sum {
    double wrongSeconds{0.0};      // Locked, and more than kWrongNs off
    double wrongLateSeconds{0.0};  // of them, those after kLateSeconds
    int jumps{0};                  // the servo's time moved by kJumpNs or more from one Sync to the next
};

/// A servo on a Mac whose timestamps are like the recorded ones: 8 Syncs and a
/// Delay_Req a second for 300 s. The master's time steps by stepNs
void addMac(Sum& sum, uint32_t seed, double busyNs, int64_t stepNs) {
    RecordedStamps stamps{std::mt19937(seed)};
    Master master;
    Servo servo;
    double lastOffNs = 0.0;
    bool wasLocked = false;
    for (int slot = 1; slot <= 300 * 8; ++slot) {
        const double seconds = slot / 8.0;
        const uint64_t nowNs = 1000000000ULL + static_cast<uint64_t>(slot) * 125000000ULL;
        if (seconds == kChangeSeconds) master.stepNs = stepNs;
        const double heldNs = stamps.queueingNs(busyNs);
        servo.onSync(nowNs + wholeNs(RecordedStamps::kPathNs + heldNs + stamps.lateNs()), master.at(nowNs), 0.0);
        if (slot % 8 == 5) {
            const uint64_t arrivesNs = nowNs + wholeNs(RecordedStamps::kPathNs + stamps.queueingNs(busyNs));
            servo.onDelay(nowNs - wholeNs(stamps.lateNs()), master.at(arrivesNs), 0.0);
        }
        const uint64_t readNs = nowNs + 1000000;
        servo.tick(readNs);
        if (servo.state() != Servo::State::Locked) {
            wasLocked = false;
            continue;
        }
        const double offNs = static_cast<double>(static_cast<int64_t>(servo.estimate()->masterAt(readNs) - master.at(readNs)));
        if (seconds > 60.0) {
            if (std::fabs(offNs) > kWrongNs) {
                sum.wrongSeconds += 0.125;
                if (seconds > kLateSeconds) sum.wrongLateSeconds += 0.125;
            }
            if (wasLocked && std::fabs(offNs - lastOffNs) >= kJumpNs) ++sum.jumps;
        }
        wasLocked = true;
        lastOffNs = offNs;
    }
}

constexpr uint32_t kMacs = 60;

/// Every other one on a network that holds packets for up to 0.3 ms
Sum macs(int64_t stepNs) {
    Sum sum;
    for (uint32_t i = 0; i < kMacs; ++i) addMac(sum, kFirstSeed + i, i % 2 == 0 ? 0.0 : 300000.0, stepNs);
    std::cout << "  " << sum.wrongSeconds / kMacs << " s wrong a run, " << sum.wrongLateSeconds / kMacs
              << " s of them more than 35 s after the step; " << sum.jumps << " jumps in " << kMacs << " runs" << std::endl;
    return sum;
}

// A missed step down leaves the line too high until its Syncs have left half
// the window. The exchanges measured until then read low, and used to keep the
// servo Locked and wrong for 22 to 35 s a run after the line had come right.
// The line often comes down in two pieces. While only the larger one counted,
// 0.3 s a run were left after a step of 300 us, and 1.1 s after one of 450
void testAfterAStepDown() {
    for (const int64_t us : {200, 300, 450}) {
        std::cout << "Test: the master's time steps down by " << us << " us" << std::endl;
        const Sum sum = macs(-us * 1000);
        CHECK(sum.wrongLateSeconds <= 0.15 * kMacs,
              "not wrong again once the line is right (" << sum.wrongLateSeconds / kMacs << " s a run)");
        CHECK(sum.wrongSeconds <= 12.0 * kMacs, "wrong for no more than 12 s a run (" << sum.wrongSeconds / kMacs << " s)");
    }
}

void testAfterAStepUp() {
    std::cout << "Test: the master's time steps up by 300 us" << std::endl;
    const Sum sum = macs(300000);
    CHECK(sum.wrongLateSeconds <= 0.5 * kMacs,
          "not wrong again once the line is right (" << sum.wrongLateSeconds / kMacs << " s a run)");
}

// Without a fault the line also comes down now and then, to a Sync that waited
// less than all before it. That must not make the time jump more often: 16 jumps
// before the exchanges were raised with it
void testNormalRunning() {
    std::cout << "Test: nothing changes" << std::endl;
    const Sum sum = macs(0);
    CHECK(sum.jumps <= 4, "the time seldom jumps (" << sum.jumps << " times)");
    CHECK(sum.wrongSeconds <= 0.05 * kMacs, "and is right (" << sum.wrongSeconds / kMacs << " s wrong a run)");
}

// Each time the queue begins, the line comes down, and it rises again when the
// queue goes. When those falls were added up without a limit, the path delay came
// out up to 50 us too high and the servo was wrong for 19 s a run
void testEveryPacketHeldForHalfOfEachMinute() {
    std::cout << "Test: a queue holds every packet, both ways, for 30 of every 60 s" << std::endl;
    constexpr uint32_t kRuns = 60;
    constexpr double kHeldNs = 300000.0;
    double wrongSeconds = 0.0;
    double highestNs = 0.0;
    for (uint32_t i = 0; i < kRuns; ++i) {
        RecordedStamps stamps{std::mt19937(kFirstSeed + i)};
        const Master master;
        Servo servo;
        for (int slot = 1; slot <= 300 * 8; ++slot) {
            const double seconds = slot / 8.0;
            const uint64_t nowNs = 1000000000ULL + static_cast<uint64_t>(slot) * 125000000ULL;
            const double waitsNs = RecordedStamps::kPathNs + (std::fmod(seconds, 60.0) < 30.0 ? kHeldNs : 0.0);
            servo.onSync(nowNs + wholeNs(waitsNs + stamps.lateNs()), master.at(nowNs), 0.0);
            if (slot % 8 == 5) servo.onDelay(nowNs - wholeNs(stamps.lateNs()), master.at(nowNs + wholeNs(waitsNs)), 0.0);
            const uint64_t readNs = nowNs + 1000000;
            servo.tick(readNs);
            if (seconds <= 60.0) continue;
            highestNs = std::max(highestNs, servo.pathDelayNs());
            if (servo.state() != Servo::State::Locked) continue;
            const auto offNs = static_cast<double>(static_cast<int64_t>(servo.estimate()->masterAt(readNs) - master.at(readNs)));
            if (std::fabs(offNs) > kWrongNs) wrongSeconds += 0.125;
        }
    }
    std::cout << "  " << wrongSeconds / kRuns << " s wrong a run, path delay up to " << highestNs / 1000.0 << " us" << std::endl;
    CHECK(wrongSeconds <= 12.0 * kRuns, "wrong for no more than 12 s a run (" << wrongSeconds / kRuns << " s)");
    // With the queue it is really 530 us and about 60 for the timestamps
    CHECK(highestNs <= 600000.0, "the path delay is never above the real one (" << highestNs / 1000.0 << " us)");
}

// The master's rate changes, and minutes later its time steps down a little. The
// line from before that change runs far off by then, so it must not count any more
void testAnOldFallIsOver() {
    std::cout << "Test: a small step down long after the line last came down" << std::endl;
    double highestNs = 0.0;
    for (uint32_t i = 0; i < 10; ++i) {
        Simulation sim(Master{}, Network{}, 8.0, kFirstSeed + i);
        for (double t = 0.125; t <= 480.0; t += 0.125) {
            if (t == kChangeSeconds) {
                sim.master().epochNs += wholeNs(10e-6 * static_cast<double>(sim.nowNs()));
                sim.master().skewPpm -= 10.0;
            }
            if (t == 400.0) sim.master().stepNs -= 60000;
            sim.runUntil(t);
            if (t > 400.0) highestNs = std::max(highestNs, sim.measure().pathDelayNs);
        }
    }
    std::cout << "  path delay up to " << highestNs / 1000.0 << " us" << std::endl;
    CHECK(highestNs <= 310000.0, "the path delay stays at 300 us (" << highestNs / 1000.0 << " us)");
}

/// Seconds Locked and wrong a run when the master's rate changes by ppm
double wrongAfterRateChange(double ppm, double syncsPerSecond) {
    constexpr uint32_t kRuns = 16;
    double wrongSeconds = 0.0;
    for (uint32_t i = 0; i < kRuns; ++i) {
        Simulation sim(Master{}, Network{}, syncsPerSecond, kFirstSeed + i);
        for (double t = 0.125; t <= 360.0; t += 0.125) {
            if (t == kChangeSeconds) {
                // From here on, not since the host's clock started
                sim.master().epochNs -= wholeNs(ppm * 1e-6 * static_cast<double>(sim.nowNs()));
                sim.master().skewPpm += ppm;
            }
            sim.runUntil(t);
            const Run run = sim.measure();
            if (t > 60.0 && run.state == Servo::State::Locked && std::fabs(run.phaseErrorNs) > kWrongNs) wrongSeconds += 0.125;
        }
    }
    std::cout << "  " << ppm << " ppm, " << syncsPerSecond << " Sync/s: " << wrongSeconds / kRuns << " s wrong a run" << std::endl;
    return wrongSeconds / kRuns;
}

// A line that bends down comes right a little with each Sync that leaves
void testASlowerMaster() {
    std::cout << "Test: the master's rate changes" << std::endl;
    for (const double syncsPerSecond : {8.0, 1.0}) {
        const double slower = wrongAfterRateChange(-10.0, syncsPerSecond);
        CHECK(slower <= 20.0, "10 ppm slower: wrong for no more than 20 s a run (" << slower << " s)");
        const double faster = wrongAfterRateChange(10.0, syncsPerSecond);
        CHECK(faster <= 2.0, "10 ppm faster: as good as before (" << faster << " s)");
    }
}

}  // namespace

int main() {
    testAfterAStepDown();
    testAfterAStepUp();
    testNormalRunning();
    testEveryPacketHeldForHalfOfEachMinute();
    testAnOldFallIsOver();
    testASlowerMaster();

    std::cout << "\nPTP servo, path delay after a wrong line: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
