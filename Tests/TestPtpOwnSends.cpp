//
// TestPtpOwnSends.cpp
// AES67 macOS Driver
// What this Mac sends as the PTP grandmaster: which Syncs get a Follow_Up, and
// when failed sends are logged (#602), in simulated time.
//

#include "../NetworkEngine/PTP/PtpOwnSends.h"
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>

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
constexpr uint64_t kSyncInterval = kSecond / 8;
constexpr uint64_t kMicrosecond = 1000ULL;

void testSyncSendTime() {
    std::cout << "A Sync whose sendto() took too long gets no Follow_Up" << std::endl;
    SyncSendTime rule;
    int sent = 0;
    for (uint64_t i = 0; i < 800; ++i) {
        const uint64_t before = 100 * kSecond + i * kSyncInterval;
        if (rule.isGoodEnough(before, before + (10 + i % 200) * kMicrosecond)) ++sent;
    }
    CHECK(sent == 800, "calls of 10 to 209 us: every one does (" << sent << ")");
    CHECK(rule.isGoodEnough(kSecond, kSecond + SyncSendTime::kLongestNs), "at the limit");
    CHECK(!rule.isGoodEnough(kSecond, kSecond + SyncSendTime::kLongestNs + 1), "not over it");
    CHECK(rule.isGoodEnough(kSecond, kSecond + 50 * kMicrosecond), "the next good one does");
    CHECK(!rule.isGoodEnough(kSecond, kSecond + 30000 * kMicrosecond), "nor one held up for 30 ms");
}

void testSlowMac() {
    std::cout << "Where every sendto() is slow, some Syncs still get one" << std::endl;
    SyncSendTime rule;
    int sent = 0;
    int skippedInARow = 0;
    int mostSkipped = 0;
    for (int i = 0; i < 300; ++i) {
        const bool isSent = rule.isGoodEnough(kSecond, kSecond + 2000 * kMicrosecond);
        sent += isSent ? 1 : 0;
        skippedInARow = isSent ? 0 : skippedInARow + 1;
        if (skippedInARow > mostSkipped) mostSkipped = skippedInARow;
    }
    CHECK(sent == 150 && mostSkipped == 1, "every second one (" << sent << " of 300, " << mostSkipped << " in a row without)");
}

// Sends 8 times a second and counts the lines
struct Run {
    using Change = SendFailures::Change;
    SendFailures failures;
    uint64_t nowNs{100 * kSecond};
    int fails{0};
    int worksAgain{0};

    void count(std::optional<Change> change) {
        if (change == Change::Fails) ++fails;
        if (change == Change::WorksAgain) ++worksAgain;
    }
    void send(double seconds, bool works) {
        for (int i = 0; i < static_cast<int>(seconds * 8); ++i) {
            nowNs += kSyncInterval;
            count(failures.sent(SendFailures::Kind::Other, works, nowNs));
        }
    }
    void announce(bool works) { count(failures.sent(SendFailures::Kind::Announce, works, nowNs)); }
    bool logged(int failed, int worked) const { return fails == failed && worksAgain == worked; }
};

void testStartAndEnd() {
    std::cout << "The start and the end of failed sends, a line each" << std::endl;
    Run r;
    r.send(60, true);
    CHECK(r.logged(0, 0), "nothing while all is well");
    r.send(1.5, false);
    CHECK(r.logged(0, 0), "nor in the first 1.5 s");
    r.send(1, false);
    CHECK(r.logged(1, 0), "logged once it has lasted 2 s");
    r.send(3600, false);
    CHECK(r.logged(1, 0), "and not again in an hour (" << r.fails << ")");
    r.send(0.5, true);
    CHECK(r.logged(1, 0), "not over at once");
    r.send(1, true);
    CHECK(r.logged(1, 1), "the end, after a second without a failure");
    r.send(60, true);
    CHECK(r.logged(1, 1), "once");
    r.send(3, false);
    CHECK(r.logged(2, 1), "a second failure is logged too");
}

void testShortFailures() {
    std::cout << "Single failed sends give no line, failures between good sends do" << std::endl;
    Run r;
    for (int i = 0; i < 600; ++i) {
        r.send(0.125, false);
        r.send(2, true);
    }
    CHECK(r.logged(0, 0), "one every 2 s (" << r.fails << " lines)");
    for (int i = 0; i < 40; ++i) {
        r.send(0.125, false);
        r.send(0.125, true);
    }
    CHECK(r.logged(1, 0), "every second one, for 10 s: one failure (" << r.fails << " lines)");
}

void testAnnouncesAlone() {
    std::cout << "Only the Announces fail, one every 2 s, and the Syncs between them work" << std::endl;
    Run r;
    r.announce(false);
    r.send(2, true);
    r.announce(true);
    r.send(2, true);
    CHECK(r.logged(0, 0), "a single one gives no line");
    for (int i = 0; i < 10; ++i) {
        r.announce(false);
        r.send(2, true);
    }
    CHECK(r.logged(1, 0), "a failure that lasts is logged (" << r.fails << " and " << r.worksAgain << " lines)");
    r.announce(true);
    r.send(2, true);
    CHECK(r.logged(1, 1), "and its end, once one was sent");
}

void testLogLimit() {
    std::cout << "Failures that come and go for an hour" << std::endl;
    Run r;
    for (int i = 0; i < 600; ++i) {
        r.send(3, false);
        r.send(3, true);
    }
    CHECK(r.fails > 1 && r.fails <= 61, "at most one a minute (" << r.fails << ")");
    CHECK(r.worksAgain == r.fails, "each with its end (" << r.worksAgain << ")");

    Run again;
    again.send(3, false);
    again.send(3, true);
    again.send(30, false);
    CHECK(again.logged(1, 1), "a second one within the minute waits");
    again.send(30, false);
    CHECK(again.logged(2, 1), "and is logged after it, if it still goes on");
}

void testNewTerm() {
    std::cout << "Another time as the grandmaster starts afresh" << std::endl;
    Run r;
    r.send(3, false);
    r.failures.begin();
    r.send(60, true);
    CHECK(r.logged(1, 0), "no end of a failure from the time before");
    r.send(3, false);
    CHECK(r.logged(2, 0), "a new failure is logged");
    r.failures.begin();
    r.send(3, false);
    CHECK(r.logged(2, 0), "but the limit on lines stays");
}

void testText() {
    std::cout << "The log lines" << std::endl;
    const std::string fails = describe(SendFailures::Change::Fails, "en9", "No route to host");
    CHECK(fails == "sending as the grandmaster fails on 'en9' (No route to host), still trying", fails);
    const std::string works = describe(SendFailures::Change::WorksAgain, "en9", "");
    CHECK(works == "sending as the grandmaster works again on 'en9'", works);
}

} // namespace

int main() {
    testSyncSendTime();
    testSlowMac();
    testStartAndEnd();
    testShortFailures();
    testAnnouncesAlone();
    testLogLimit();
    testNewTerm();
    testText();

    std::cout << "\nPTP own sends: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
