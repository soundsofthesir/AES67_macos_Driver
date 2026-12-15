//
// TestPtpSilence.cpp
// AES67 macOS Driver
// When the PTP group is joined again after a silence, and when that is
// logged (#197), in simulated time with the receiver's default times.
//

#include "../NetworkEngine/PTP/PtpSilence.h"
#include <cstdint>
#include <iostream>
#include <optional>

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

constexpr uint64_t kSecond = 1000000000ULL;

// Runs the watch in steps of a tenth of a second, as the receive thread does
// every 20 ms, with a packet every `packetEvery` seconds (0: none). As in the
// receiver, the group is joined a second after it is left, and 30 s run from then
struct Run {
    SilenceWatch watch{10 * kSecond, 30 * kSecond};
    uint64_t nowNs{100 * kSecond};
    std::optional<uint64_t> joinDueNs;
    uint64_t lastRejoinNs{0};  // when the group was left
    uint64_t shortestGapNs{UINT64_MAX};
    int rejoins{0};
    int lines{0};

    Run() { watch.begin(nowNs); }

    void run(uint64_t seconds, uint64_t packetEvery = 0, std::optional<int8_t> logInterval = std::nullopt,
             bool fromTheMaster = false) {
        const uint64_t startNs = nowNs;
        while (nowNs < startNs + seconds * kSecond) {
            nowNs += kSecond / 10;
            if (packetEvery != 0 && (nowNs - startNs) % (packetEvery * kSecond) == 0) {
                watch.heard(nowNs, logInterval);
                if (fromTheMaster) watch.masterHeard();
            }
            if (joinDueNs) {
                if (nowNs < *joinDueNs) continue;
                joinDueNs.reset();
                watch.rejoined(nowNs);
            }
            if (!watch.rejoinDue(nowNs)) continue;
            joinDueNs = nowNs + kSecond;
            if (rejoins > 0 && nowNs - lastRejoinNs < shortestGapNs) shortestGapNs = nowNs - lastRejoinNs;
            lastRejoinNs = nowNs;
            ++rejoins;
            if (watch.rejoining(nowNs)) ++lines;
        }
    }
};

void testNothingWhilePtpFlows() {
    std::cout << "No rejoin while PTP flows" << std::endl;
    Run r;
    r.run(3600, 1, 0, true);
    CHECK(r.rejoins == 0 && r.lines == 0, r.rejoins << " rejoins, " << r.lines << " lines in an hour");
}

void testOneSilence() {
    std::cout << "A silence: after 10 s, then 30 s after each join, one line" << std::endl;
    Run r;
    r.run(20, 1, 0, true);
    r.run(9);
    CHECK(r.rejoins == 0, "none after 9 s");
    r.run(2);
    CHECK(r.rejoins == 1 && r.lines == 1, "one after 11 s (" << r.rejoins << ")");
    r.run(28);
    CHECK(r.rejoins == 1, "no other before 30 s more (" << r.rejoins << ")");
    r.run(3);
    CHECK(r.rejoins == 2 && r.lines == 1, "then a second, not logged (" << r.rejoins << ", " << r.lines << " lines)");

    r.run(60, 1, 0, true);
    CHECK(r.rejoins == 2, "none once the master is back");
    r.run(11);
    CHECK(r.rejoins == 3 && r.lines == 2, "the next silence is logged again (" << r.lines << " lines)");
}

void testNoPtpAtAll() {
    std::cout << "A network without PTP: one line, and a rejoin every 31 s" << std::endl;
    Run r;
    r.run(3600);
    CHECK(r.lines == 1, "one line in an hour (" << r.lines << ")");
    CHECK(r.rejoins == 116, "a rejoin every 31 s (" << r.rejoins << ")");
    CHECK(r.shortestGapNs == 31 * kSecond, "never sooner (" << r.shortestGapNs << " ns)");
}

void testPacketsNowAndThen() {
    std::cout << "A host that sends a packet every 11 s adds no lines and no rejoins" << std::endl;
    Run r;
    r.run(3600, 11);
    CHECK(r.lines == 1, "one line in an hour (" << r.lines << ")");
    CHECK(r.rejoins > 0 && r.shortestGapNs >= 31 * kSecond, "at least 31 s apart (" << r.shortestGapNs << " ns)");

    Run often;
    often.run(3600, 9);
    CHECK(often.rejoins == 0, "every 9 s: it hides the silence");
}

void testSlowMasters() {
    std::cout << "A master that sends every 16 s is not a silence" << std::endl;
    Run r;
    r.watch.heard(r.nowNs, 4);
    r.run(3600, 16, 4, true);
    CHECK(r.rejoins == 0, "no rejoin in an hour (" << r.rejoins << ")");
    r.run(47);
    CHECK(r.rejoins == 0, "nor 47 s after it stops");
    r.run(2);
    CHECK(r.rejoins == 1, "but after three intervals (" << r.rejoins << ")");

    Run started;  // heard for the first time 16 s after the start
    started.run(3600, 16, 4, true);
    CHECK(started.rejoins == 1 && started.lines == 1, "one rejoin before its first packet (" << started.rejoins << ")");
}

void testTheFasterSenderCounts() {
    std::cout << "The shortest interval heard counts, until a rejoin" << std::endl;
    Run r;
    r.watch.heard(r.nowNs, 0);
    r.watch.heard(r.nowNs, 4);
    r.run(11);
    CHECK(r.rejoins == 1, "a fast and a slow sender stop: 10 s (" << r.rejoins << ")");
    r.run(3600, 16, 4);
    CHECK(r.rejoins <= 2, "only the slow one goes on: no more silences (" << r.rejoins << ")");
}

void testOddIntervals() {
    std::cout << "Intervals from the wire cannot put a rejoin off for long" << std::endl;
    Run unspecified;
    unspecified.watch.heard(unspecified.nowNs, 0x7F);
    unspecified.run(11);
    CHECK(unspecified.rejoins == 1, "unspecified: 10 s");
    Run huge;
    huge.watch.heard(huge.nowNs, 100);
    huge.run(49);
    CHECK(huge.rejoins == 1, "2^100 s counts as 16 s");
    Run tiny;
    tiny.watch.heard(tiny.nowNs, -128);
    tiny.run(9);
    CHECK(tiny.rejoins == 0, "2^-128 s: still 10 s");
    tiny.run(2);
    CHECK(tiny.rejoins == 1, "and no longer");
}

void testReopened() {
    std::cout << "Opening the sockets again starts the silence again, not the 30 s" << std::endl;
    Run r;
    r.run(11);
    r.watch.begin(r.nowNs);
    r.run(28);
    CHECK(r.rejoins == 1, "no rejoin before 30 s (" << r.rejoins << ")");
    r.run(3);
    CHECK(r.rejoins == 2 && r.lines == 1, "then one, in the same silence (" << r.lines << " lines)");

    Run slow;
    slow.watch.heard(slow.nowNs, 4);
    slow.watch.begin(slow.nowNs);
    slow.run(11);
    CHECK(slow.rejoins == 1, "and 10 s again, also after a slow master (" << slow.rejoins << ")");
}

void testReset() {
    std::cout << "A new start forgets the last rejoin and that the silence was logged" << std::endl;
    Run r;
    r.run(11);
    r.watch.reset();
    r.watch.begin(r.nowNs);
    r.run(11);
    CHECK(r.rejoins == 2 && r.lines == 2, "a rejoin and a line after 10 s (" << r.rejoins << ", " << r.lines << ")");
}

void testJoinedLate() {
    std::cout << "A join that worked late counts as the rejoin" << std::endl;
    Run r;
    r.run(11);
    r.run(20);
    r.watch.rejoined(r.nowNs);
    r.run(29);
    CHECK(r.rejoins == 1, "30 s run from it (" << r.rejoins << ")");
    r.run(2);
    CHECK(r.rejoins == 2, "then the next (" << r.rejoins << ")");
}

} // namespace

int main() {
    testNothingWhilePtpFlows();
    testOneSilence();
    testNoPtpAtAll();
    testPacketsNowAndThen();
    testSlowMasters();
    testTheFasterSenderCounts();
    testOddIntervals();
    testReopened();
    testReset();
    testJoinedLate();

    std::cout << "\nPTP silence: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
