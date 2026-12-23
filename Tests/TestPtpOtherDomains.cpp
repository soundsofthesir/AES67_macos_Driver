//
// TestPtpOtherDomains.cpp
// AES67 macOS Driver
// Naming another PTP domain that has a master when ours has none, and when
// that is logged (#321), in simulated time with the receiver's default times.
//

#include "../NetworkEngine/PTP/PtpOtherDomains.h"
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

ClockIdentity clockOf(uint32_t n) {
    return ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, static_cast<uint8_t>(n >> 24), static_cast<uint8_t>(n >> 16),
                          static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(n)}};
}

// Runs the watch a second at a time. `announce` is called each second, with
// the number of seconds since the run began, and feeds what comes in it
struct Run {
    OtherDomains others{10 * kSecond};
    uint64_t nowNs{100 * kSecond};
    int lines{0};

    Run() { others.begin(nowNs); }

    template <typename Announce>
    void run(uint64_t seconds, bool hasMaster, Announce announce) {
        for (uint64_t second = 0; second < seconds; ++second) {
            nowNs += kSecond;
            announce(second);
            if (others.update(nowNs, hasMaster)) ++lines;
        }
    }
    void quiet(uint64_t seconds, bool hasMaster = false) {
        run(seconds, hasMaster, [](uint64_t) {});
    }
    // A master on `domain` that announces every second
    void master(uint8_t domain, uint32_t grandmaster, uint64_t seconds, bool hasMaster = false) {
        run(seconds, hasMaster, [&](uint64_t) { others.heard(domain, clockOf(grandmaster), 0, nowNs); });
    }
    bool shows(uint8_t domain, uint32_t grandmaster) const {
        return others.hint() && others.hint()->domain == domain && others.hint()->grandmaster == clockOf(grandmaster);
    }
};

void testNamedOnce() {
    std::cout << "A master on domain 1 and none on ours: named after 10 s, one line" << std::endl;
    Run r;
    r.master(1, 7, 9);
    CHECK(!r.others.hint() && r.lines == 0, "nothing after 9 s");
    r.master(1, 7, 1);
    CHECK(r.shows(1, 7) && r.lines == 1, "named after 10 s (" << r.lines << " lines)");
    r.master(1, 7, 3600);
    CHECK(r.shows(1, 7) && r.lines == 1, "and not logged again in an hour (" << r.lines << " lines)");
}

void testNothingWithAMaster() {
    std::cout << "A master on our domain: nothing; gone and back: cleared" << std::endl;
    Run r;
    r.master(1, 7, 3600, true);
    CHECK(!r.others.hint() && r.lines == 0, "nothing while ours has a master");
    r.master(1, 7, 9);
    CHECK(!r.others.hint(), "nor 9 s after it went");
    r.master(1, 7, 2);
    CHECK(r.shows(1, 7) && r.lines == 1, "named after 11 s");
    r.master(1, 7, 1, true);
    CHECK(!r.others.hint(), "cleared at once when ours has a master again");
    r.master(1, 7, 100, true);
    r.master(1, 7, 20);
    CHECK(r.shows(1, 7) && r.lines == 2, "and logged again when it goes again (" << r.lines << " lines)");
}

void testNothingHeard() {
    std::cout << "No Announces, or one stray one: nothing" << std::endl;
    Run r;
    r.quiet(60);
    CHECK(!r.others.hint() && r.lines == 0, "nothing heard, nothing named");
    r.master(1, 7, 1);
    r.quiet(30);
    r.master(1, 7, 1);
    CHECK(!r.others.hint() && r.lines == 0, "one Announce now and then does not count");
}

void testRecent() {
    std::cout << "How long a domain is named after its last Announce" << std::endl;
    Run r;
    r.master(1, 7, 20);
    r.quiet(10);
    CHECK(r.shows(1, 7), "10 s for one that announces every second");
    r.quiet(1);
    CHECK(!r.others.hint(), "and no longer");
    r.master(1, 7, 100);
    CHECK(r.shows(1, 7) && r.lines == 1, "named again when it returns, but not logged again (" << r.lines << ")");

    Run slow;
    const auto every16s = [&](uint64_t second) {
        if (second % 16 == 0) slow.others.heard(1, clockOf(7), 4, slow.nowNs);
    };
    slow.run(17, false, every16s);
    CHECK(slow.shows(1, 7) && slow.lines == 1, "one that announces every 16 s counts from its second");
    slow.quiet(48);
    CHECK(slow.shows(1, 7), "and for three intervals after the last");
    slow.quiet(1);
    CHECK(!slow.others.hint(), "but no longer");
}

void testGrandmasterChange() {
    std::cout << "Another grandmaster on the same domain" << std::endl;
    Run r;
    r.master(1, 7, 100);
    r.master(1, 8, 10);
    CHECK(r.shows(1, 7), "the old one is shown while its Announces are recent");
    r.master(1, 8, 2);
    CHECK(r.shows(1, 8) && r.lines == 2, "then the new one, logged (" << r.lines << " lines)");

    Run two;
    two.run(3600, false, [&](uint64_t) {
        two.others.heard(1, clockOf(7), 0, two.nowNs);
        two.others.heard(1, clockOf(8), 0, two.nowNs);
    });
    CHECK(two.shows(1, 7) && two.lines == 1, "two at once do not alternate (" << two.lines << " lines)");
}

void testBeforeOneCounts() {
    std::cout << "Grandmasters named once do not hide one that is named again" << std::endl;
    Run forged;
    forged.others.heard(1, clockOf(99), 4, forged.nowNs);  // recent for 48 s
    forged.master(1, 7, 10);
    CHECK(forged.shows(1, 7) && forged.lines == 1, "one Announce at a 16 s interval does not hide a real master");
    forged.others.heard(1, clockOf(99), 4, forged.nowNs);
    forged.others.heard(1, clockOf(99), 4, forged.nowNs);
    forged.master(1, 7, 100);
    CHECK(forged.shows(1, 7) && forged.lines == 1, "nor displaces it once it counts");

    // Two, then four, that take turns from the start, one Announce a second
    for (const uint32_t masters : {2U, 4U}) {
        Run turns;
        turns.run(600, false, [&](uint64_t second) {
            turns.others.heard(1, clockOf(7 + static_cast<uint32_t>(second) % masters), 0, turns.nowNs);
        });
        CHECK(turns.shows(1, 7) && turns.lines == 1, masters << " that take turns: the first (" << turns.lines << " lines)");
    }

    // The limit: a new grandmaster between any two Announces of the real one
    Run flood;
    uint32_t next = 1000;
    flood.others.heard(1, clockOf(99), 4, flood.nowNs);
    flood.run(40, false, [&](uint64_t) {
        flood.others.heard(1, clockOf(7), 0, flood.nowNs);
        flood.others.heard(1, clockOf(next++), 0, flood.nowNs);
    });
    CHECK(!flood.others.hint() && flood.lines == 0, "a flood of new ones can hide it");
}

void testTheOtherOneIsKept() {
    std::cout << "The first one named is no longer recent: the other one takes its place" << std::endl;
    // Domain 2 is heard from 4 s or from 6 s: the hint is the domain heard
    // longest, so it shows that domain 1 counts from 5 s
    for (const uint64_t rivalFrom : {4ULL, 6ULL}) {
        Run r;
        r.others.heard(1, clockOf(7), 0, r.nowNs);  // recent until 10 s
        r.run(21, false, [&](uint64_t second) {
            const uint64_t at = second + 1;
            if (at == 5 || at == 21) r.others.heard(1, clockOf(8), 4, r.nowNs);
            if (at == 11) r.others.heard(1, clockOf(9), 0, r.nowNs);
            if (at == 12) r.others.heard(1, clockOf(10), 0, r.nowNs);
            if (at >= rivalFrom) r.others.heard(2, clockOf(11), 0, r.nowNs);
            if (at == 20) CHECK(r.shows(2, 11) && r.others.hint()->moreDomains == 0, "domain 1 does not count yet");
        });
        CHECK(r.others.hint() && r.others.hint()->moreDomains == 1, "domain 1 counts at 21 s");
        CHECK(rivalFrom == 4 ? r.shows(2, 11) : r.shows(1, 8), "heard since 5 s (domain 2 since " << rivalFrom << " s)");
    }
}

void testSeveralDomains() {
    std::cout << "Several domains: the one heard longest, and how many more" << std::endl;
    Run r;
    r.master(20, 7, 5);
    r.run(20, false, [&](uint64_t) {
        for (const int domain : {3, 20, 127}) {
            r.others.heard(static_cast<uint8_t>(domain), clockOf(domain == 20 ? 7 : 8), 0, r.nowNs);
        }
    });
    CHECK(r.shows(20, 7) && r.others.hint()->moreDomains == 2, "the first one heard, and two more");
    CHECK(r.lines == 1, "one line (" << r.lines << ")");
    r.run(20, false, [&](uint64_t) {
        for (const int domain : {3, 127}) r.others.heard(static_cast<uint8_t>(domain), clockOf(8), 0, r.nowNs);
    });
    CHECK(r.shows(3, 8) && r.others.hint()->moreDomains == 1, "when it stops, the lowest of two heard equally long");
}

void testFloods() {
    std::cout << "A flood over all domains: lines at least 60 s apart, the first domain still named" << std::endl;
    // Every domain at once, and each stays just long enough to count before the grandmasters change
    Run r;
    uint32_t grandmaster = 1000;
    uint64_t lastLineNs = 0;
    uint64_t shortestGapNs = UINT64_MAX;
    for (int i = 0; i < 3600; ++i) {
        const int before = r.lines;
        if (i % 13 == 0) ++grandmaster;
        r.run(1, false, [&](uint64_t) {
            for (int domain = 1; domain < 256; ++domain) {
                r.others.heard(static_cast<uint8_t>(domain), clockOf(grandmaster), -3, r.nowNs);
            }
        });
        if (r.lines == before) continue;
        if (lastLineNs != 0 && r.nowNs - lastLineNs < shortestGapNs) shortestGapNs = r.nowNs - lastLineNs;
        lastLineNs = r.nowNs;
    }
    CHECK(r.lines > 1 && r.lines <= 60, "at most a line a minute in an hour (" << r.lines << ")");
    CHECK(shortestGapNs >= 60 * kSecond, "never sooner (" << shortestGapNs << " ns)");

    Run real;
    real.master(1, 7, 20);
    real.run(3600, false, [&](uint64_t second) {
        real.others.heard(1, clockOf(7), 0, real.nowNs);
        for (int domain = 1; domain < 256; ++domain) {
            real.others.heard(static_cast<uint8_t>(domain), clockOf(static_cast<uint32_t>(1000 + second / 13)), -3,
                              real.nowNs);
        }
    });
    CHECK(real.shows(1, 7) && real.lines == 1, "a real master heard first stays the one named (" << real.lines << ")");

    Run flapping;  // forged Announces can give our domain a master now and then too
    for (int i = 0; i < 300; ++i) {
        flapping.master(1, 7, 11);
        flapping.master(1, 7, 1, true);
    }
    CHECK(flapping.lines <= 60, "a master that comes and goes for an hour (" << flapping.lines << " lines)");
}

void testBeginAgain() {
    std::cout << "The sockets opened again: start afresh, but keep the time of the last line" << std::endl;
    Run r;
    r.master(1, 7, 20);
    CHECK(r.lines == 1, "logged");
    r.others.begin(r.nowNs);
    CHECK(!r.others.hint(), "nothing is named");
    r.quiet(11);
    CHECK(!r.others.hint(), "what was heard before is forgotten");
    r.master(1, 7, 10);
    CHECK(r.shows(1, 7) && r.lines == 1, "named, but a line is not due yet");
    r.master(1, 7, 60);
    CHECK(r.lines == 2, "logged once it is (" << r.lines << " lines)");
}

void testOwnClockElsewhere() {
    std::cout << "#602: this Mac's own clock on another domain is no other master" << std::endl;
    Run r;
    r.others.begin(r.nowNs, clockOf(7));
    r.master(1, 7, 60);
    CHECK(!r.others.hint() && r.lines == 0, "a device that passes our time on there gives no hint");
    r.master(1, 8, 20);
    CHECK(r.shows(1, 8) && r.lines == 1, "another clock there does");
}

void testEnd() {
    std::cout << "#602: the end of the hint is logged once, a minute after the last line at the earliest" << std::endl;
    Run r;
    r.master(1, 7, 100);
    CHECK(r.lines == 1, "the hint");
    r.quiet(11);
    CHECK(!r.others.hint() && r.lines == 2, "its end, when it stops (" << r.lines << " lines)");
    r.quiet(3600);
    CHECK(r.lines == 2, "once (" << r.lines << " lines)");
    r.master(1, 7, 20);
    CHECK(r.shows(1, 7) && r.lines == 3, "and the hint again if it comes back");

    Run soon;
    soon.master(1, 7, 10);
    soon.quiet(59);
    CHECK(!soon.others.hint() && soon.lines == 1, "not within a minute of the hint");
    soon.quiet(1);
    CHECK(soon.lines == 2, "but then (" << soon.lines << " lines)");

    Run opened;
    opened.master(1, 7, 10);
    opened.others.begin(opened.nowNs);
    opened.quiet(60);
    CHECK(opened.lines == 2, "also if the sockets were opened again meanwhile (" << opened.lines << " lines)");

    Run ours;
    ours.master(1, 7, 100);
    ours.quiet(1, true);
    CHECK(ours.lines == 1, "not while our domain has a master (" << ours.lines << " lines)");
    ours.quiet(100);
    CHECK(!ours.others.hint() && ours.lines == 2, "but after it has gone (" << ours.lines << " lines)");
}

void testOwnMaster() {
    std::cout << "#623: with peerDelay a master on our domain ends the hint, once" << std::endl;
    Run r;
    r.master(1, 7, 5);
    r.master(1, 7, 1, true);
    CHECK(!r.others.ownMasterToLog(), "nothing to end before a hint was logged");
    r.master(1, 7, 20);
    CHECK(r.lines == 1, "the hint (" << r.lines << " lines)");
    r.master(1, 7, 1, true);
    CHECK(r.others.ownMasterToLog() && !r.others.ownMasterToLog(), "its end is logged once");
    r.master(1, 7, 100);
    CHECK(r.shows(1, 7) && r.lines == 2, "the hint comes again when the master goes (" << r.lines << " lines)");
    r.quiet(100);
    CHECK(r.lines == 3, "and ends with the other domain (" << r.lines << " lines)");
    r.quiet(1, true);
    CHECK(!r.others.ownMasterToLog(), "then a master has nothing to end");

    Run ended;
    ended.master(1, 7, 20);
    ended.quiet(1, true);
    CHECK(ended.others.ownMasterToLog(), "ended by our master");
    ended.quiet(200);
    CHECK(ended.lines == 1, "so there is no second end when both are gone (" << ended.lines << " lines)");
}

void testText() {
    std::cout << "The log line" << std::endl;
    OtherDomain other{1, ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0xD1, 0x7B, 0xF3}}, 0};
    const std::string one = "no master on domain 0; Announces on domain 1 from grandmaster 00-1D-C1-FF-FE-D1-7B-F3";
    CHECK(describe(other, 0) == one, describe(other, 0));
    const std::string ours = describe(other, 0, true);
    CHECK(ours == "no master on domain 0 but this Mac; Announces on domain 1 from grandmaster 00-1D-C1-FF-FE-D1-7B-F3",
          "while this Mac is the grandmaster: " << ours);
    CHECK(describe(std::nullopt, 0) == "no master on domain 0; no more Announces on other domains", "the end");
    CHECK(describeOwnMaster(3) == "domain 3 has a master", "our own master: " << describeOwnMaster(3));
    other.moreDomains = 1;
    CHECK(describe(other, 0) == one + ", and on 1 more domain", describe(other, 0));
    other.moreDomains = 3;
    CHECK(describe(other, 0) == one + ", and on 3 more domains", describe(other, 0));
}

} // namespace

int main() {
    testNamedOnce();
    testNothingWithAMaster();
    testNothingHeard();
    testRecent();
    testGrandmasterChange();
    testBeforeOneCounts();
    testTheOtherOneIsKept();
    testSeveralDomains();
    testFloods();
    testBeginAgain();
    testOwnClockElsewhere();
    testEnd();
    testOwnMaster();
    testText();

    std::cout << "\nPTP other domains: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
