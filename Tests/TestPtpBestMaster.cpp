//
// TestPtpBestMaster.cpp
// AES67 macOS Driver
// Choosing the PTP master to follow (IEEE 1588-2008 clause 9.3, as a
// slave-only ordinary clock). Time is passed in, in seconds, so every case is
// deterministic.
//

#include "../NetworkEngine/PTP/PtpBestMaster.h"
#include "../NetworkEngine/PTP/PtpGrandmasterWatch.h"
#include <cmath>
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

ClockIdentity clock(uint8_t last) { return ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, last}}; }
PortIdentity port(uint8_t last) { return PortIdentity{clock(last), 1}; }

struct Master {
    PortIdentity sender;
    AnnounceBody body;
    int8_t logInterval{1};  // announce every 2 s
    uint8_t domain{0};
    uint16_t sequence{0};
};

Master master(uint8_t id) {
    Master m;
    m.sender = port(id);
    m.body.grandmasterIdentity = clock(id);
    return m;
}

Message announceFrom(Master& m) {
    const auto bytes = buildAnnounce(m.sender, m.domain, m.sequence++, m.logInterval, m.body);
    return *parse(bytes.data(), bytes.size());
}

// Two announces, one interval apart: enough to qualify (threshold 2)
void qualify(BestMaster& bmc, Master& m, double& now) {
    bmc.onAnnounce(announceFrom(m), now);
    now += 2.0;
    bmc.onAnnounce(announceFrom(m), now);
}

BestMaster::Config config() {
    BestMaster::Config c;
    c.self = clock(0xEE);
    return c;
}

void testComparisonOrder() {
    std::cout << "Masters are compared in the standard's order" << std::endl;
    auto better = [](Master a, Master b) {
        return BestMaster::compare(Candidate{a.sender, a.body, a.logInterval}, Candidate{b.sender, b.body, b.logInterval}) < 0;
    };
    Master a = master(1), b = master(2);
    a.body.grandmasterPriority1 = 100;
    b.body.grandmasterClockClass = 6;  // a far better clock, but priority1 comes first
    CHECK(better(a, b), "priority1 decides before clock class");

    a = master(1); b = master(2);
    b.body.grandmasterClockClass = 6;
    CHECK(better(b, a), "then clock class");
    b = master(2);
    b.body.grandmasterClockAccuracy = 0x21;  // 100 ns
    CHECK(better(b, a), "then clock accuracy");
    b = master(2);
    b.body.grandmasterOffsetScaledLogVariance = 0x4E5D;
    CHECK(better(b, a), "then variance");
    b = master(2);
    b.body.grandmasterPriority2 = 127;
    CHECK(better(b, a), "then priority2");
    CHECK(better(master(1), master(2)), "then the lower grandmaster identity");

    // The same grandmaster reached two ways (through boundary clocks)
    Master direct = master(1), viaBoundary = master(1);
    viaBoundary.sender = port(0);  // a lower sender identity, so only steps removed can decide
    viaBoundary.body.stepsRemoved = 1;
    CHECK(better(direct, viaBoundary), "for the same grandmaster, fewer steps removed wins");
}

void testQualificationIgnoresStrays() {
    std::cout << "A master must announce twice before it is followed" << std::endl;
    BestMaster bmc(config());
    Master a = master(5);
    double now = 0;
    CHECK(!bmc.onAnnounce(announceFrom(a), now) && !bmc.selected(), "one announce is not enough");
    now += 2.0;
    CHECK(bmc.onAnnounce(announceFrom(a), now), "a second, within four intervals, selects it");
    CHECK(bmc.selected() && bmc.selected()->sender == a.sender, "the selected master");

    // A single stray announce from a better clock must not switch master
    Master better = master(1);
    better.body.grandmasterPriority1 = 1;
    now += 0.5;
    CHECK(!bmc.onAnnounce(announceFrom(better), now), "one stray announce does not switch");
    CHECK(bmc.selected()->sender == a.sender, "still on the first master");
    now += 2.0;
    bmc.onAnnounce(announceFrom(a), now);
    CHECK(bmc.onAnnounce(announceFrom(better), now), "once it announces again it qualifies and takes over");
    CHECK(bmc.selected()->sender == better.sender, "the better master is selected");

    // Announces older than four intervals do not count towards qualifying
    BestMaster fresh(config());
    Master slow = master(7);
    double t = 0;
    fresh.onAnnounce(announceFrom(slow), t);
    t += 8.5;  // more than 4 x 2 s later
    CHECK(!fresh.onAnnounce(announceFrom(slow), t) && !fresh.selected(), "announces too far apart do not qualify");
}

void testTimeoutUsesTheMastersInterval() {
    std::cout << "A silent master is dropped after three of its own announce intervals" << std::endl;
    BestMaster bmc(config());
    Master a = master(5);  // every 2 s: timeout 6 s
    double now = 0;
    qualify(bmc, a, now);
    CHECK(!bmc.tick(now + 5.9) && bmc.selected(), "still followed just inside 6 s");
    CHECK(bmc.tick(now + 6.1) && !bmc.selected(), "dropped just after 6 s");

    // A burst then silence: still qualified (three announces within the
    // window), so only the timeout, from its own interval, can drop it
    BestMaster fast(config());
    Master f = master(6);
    f.logInterval = -2;  // every 0.25 s: timeout 0.75 s
    for (double t : {0.0, 0.05, 0.1}) fast.onAnnounce(announceFrom(f), t);
    CHECK(fast.selected().has_value(), "a fast master qualifies");
    CHECK(!fast.tick(0.8) && fast.selected(), "still followed 0.7 s after its last announce");
    CHECK(fast.tick(0.9) && !fast.selected(), "dropped 0.8 s after it, not after a fixed timeout");
}

void testFallsBackToTheNextMaster() {
    std::cout << "When the master goes quiet, the next qualified master takes over" << std::endl;
    BestMaster bmc(config());
    Master best = master(1), backup = master(2);
    best.body.grandmasterPriority1 = 10;
    double now = 0;
    qualify(bmc, best, now);
    now = 0;
    qualify(bmc, backup, now);
    CHECK(bmc.selected()->sender == best.sender, "the better master is followed");
    // The backup keeps announcing; the best stops
    for (int i = 0; i < 4; ++i) {
        now += 2.0;
        bmc.onAnnounce(announceFrom(backup), now);
        bmc.tick(now);
    }
    CHECK(bmc.selected() && bmc.selected()->sender == backup.sender, "the backup takes over");
}

void testIgnoredAnnounces() {
    std::cout << "Announces that must not count are ignored" << std::endl;
    BestMaster bmc(config());
    double now = 0;

    Master otherDomain = master(3);
    otherDomain.domain = 1;
    qualify(bmc, otherDomain, now);
    CHECK(!bmc.selected(), "another PTP domain");

    Master self = master(0xEE);  // our own clock identity, looped back
    qualify(bmc, self, now);
    CHECK(!bmc.selected(), "our own announces");

    Master tooFar = master(4);
    tooFar.body.stepsRemoved = 255;
    qualify(bmc, tooFar, now);
    CHECK(!bmc.selected(), "stepsRemoved of 255 or more");

    // An interval of 127 would keep a silent master for 1.7e38 s, and -128
    // would never qualify one
    for (int8_t logInterval : {int8_t(127), int8_t(5), int8_t(-4), int8_t(-128)}) {
        BestMaster outside(config());
        Master m = master(7);
        m.logInterval = logInterval;
        double t = 0;
        for (int i = 0; i < 4; ++i, t += 0.1) outside.onAnnounce(announceFrom(m), t);
        CHECK(!outside.selected(), "log announce interval " << int(logInterval));
    }
}

void testAnnounceIntervalLimits() {
    std::cout << "Announce intervals from 1/8 s to 16 s are followed" << std::endl;
    for (int8_t logInterval : {int8_t(-3), int8_t(4)}) {
        BestMaster bmc(config());
        Master m = master(8);
        m.logInterval = logInterval;
        const double interval = std::ldexp(1.0, logInterval);
        bmc.onAnnounce(announceFrom(m), 0);
        bmc.onAnnounce(announceFrom(m), interval);
        CHECK(bmc.selected().has_value(), "log interval " << int(logInterval) << " qualifies");
        CHECK(!bmc.tick(interval * 3.9) && bmc.selected(), "log interval " << int(logInterval) << " kept inside its timeout");
        CHECK(bmc.tick(interval * 4.1) && !bmc.selected(), "log interval " << int(logInterval) << " dropped after it");
    }
}

void testAnnounceFloodIsBounded() {
    std::cout << "A flood of identities cannot grow the table or push out the master" << std::endl;
    BestMaster bmc(config());
    Master legit = master(1);
    double now = 0;
    qualify(bmc, legit, now);
    CHECK(bmc.selected() && bmc.selected()->sender == legit.sender, "the master is followed");

    // 1000 random identities, each a better clock, within one second
    std::mt19937 random(108);
    for (int i = 0; i < 1000; ++i) {
        Master m;
        for (auto& byte : m.sender.clock.bytes) byte = uint8_t(random());
        m.sender.port = uint16_t(random());
        m.body.grandmasterIdentity = m.sender.clock;
        m.body.grandmasterPriority1 = 0;
        bmc.onAnnounce(announceFrom(m), now + i * 0.001);
    }
    now += 1.0;
    CHECK(bmc.masterCount() <= 16, "at most 16 masters tracked, got " << bmc.masterCount());
    CHECK(bmc.selected() && bmc.selected()->sender == legit.sender, "the master is still followed");
    now += 1.0;
    bmc.onAnnounce(announceFrom(legit), now);
    CHECK(bmc.selected() && bmc.selected()->sender == legit.sender, "and keeps being followed");

    // Once the flood falls silent past its timeout, a new master gets in
    for (int i = 0; i < 4; ++i) {
        now += 2.0;
        bmc.onAnnounce(announceFrom(legit), now);
    }
    Master better = master(2);
    better.body.grandmasterPriority1 = 10;
    qualify(bmc, better, now);
    CHECK(bmc.selected() && bmc.selected()->sender == better.sender, "a new master enters and is selected");
    CHECK(bmc.masterCount() <= 16, "still bounded");
}

// #553: the slowest Announce interval, 16 s, and the worst priority
Master slowMaster(uint8_t id, uint8_t priority1 = 255) {
    Master m = master(id);
    m.logInterval = 4;
    m.body.grandmasterPriority1 = priority1;
    return m;
}

void testFullTableStillFindsAMaster() {
    std::cout << "With the table full of others, a new master is selected at its second Announce" << std::endl;
    for (int8_t othersInterval : {int8_t(4), int8_t(0)}) {  // with the newcomer at 16 s: still announced, or silent
        for (int8_t realInterval : {int8_t(-3), int8_t(0), int8_t(4)}) {  // 1/8 s, 1 s and 16 s
            BestMaster bmc(config());
            for (uint8_t id = 0x20; id < 0x30; ++id) {
                Master other = slowMaster(id);
                other.logInterval = othersInterval;
                bmc.onAnnounce(announceFrom(other), 0);
            }
            CHECK(bmc.masterCount() == 16 && !bmc.wasFull(), "16 fit");
            Master real = slowMaster(1, 128);
            real.logInterval = realInterval;
            CHECK(!bmc.onAnnounce(announceFrom(real), 1) && !bmc.selected(), "its first Announce is not enough");
            CHECK(bmc.wasFull(), "the table is known to be full");
            const double second = 1 + std::ldexp(1.0, realInterval);
            bmc.tick(second - 0.05);
            CHECK(bmc.onAnnounce(announceFrom(real), second) && bmc.selected() &&
                      bmc.selected()->sender == real.sender,
                  "its second is, at log interval " << int(realInterval) << " (the others at " << int(othersInterval)
                                                    << ")");
            CHECK(bmc.masterCount() <= 16, "still bounded");
        }
    }

    BestMaster bmc(config());
    for (uint8_t id = 0x20; id < 0x30; ++id) {
        Master other = slowMaster(id);
        bmc.onAnnounce(announceFrom(other), 0);
    }
    Master late = slowMaster(1, 128);
    bmc.onAnnounce(announceFrom(late), 1);
    CHECK(!bmc.onAnnounce(announceFrom(late), 65.5) && !bmc.selected(), "two Announces too far apart do not qualify");
}

void testFloodBetweenTwoAnnounces() {
    std::cout << "A flood between a master's two Announces does not delay it" << std::endl;
    for (const bool realFirst : {true, false}) {
        BestMaster bmc(config());
        Master real = slowMaster(1, 128);
        if (realFirst) bmc.onAnnounce(announceFrom(real), 0);
        for (int i = 0; i < 16000; ++i) {
            const double now = 0.001 * (i + 1);
            if (!realFirst && i == 100) bmc.onAnnounce(announceFrom(real), now);
            Master other = slowMaster(0);
            other.sender.clock.bytes = {0xEE, 0, 0, 0xFF, 0xFE, 0, uint8_t(i >> 8), uint8_t(i)};
            other.body.grandmasterIdentity = other.sender.clock;
            bmc.onAnnounce(announceFrom(other), now);
        }
        bmc.onAnnounce(announceFrom(real), 16.101);
        CHECK(bmc.selected() && bmc.selected()->sender == real.sender,
              "selected at its second Announce, first heard " << (realFirst ? "before" : "during") << " the flood");
        CHECK(bmc.masterCount() <= 16, "still bounded");
    }
}

void testWorstMakesRoomWhenAllQualified() {
    std::cout << "When all in the table have qualified, only a better one takes the worst one's place" << std::endl;
    BestMaster bmc(config());
    for (double now : {0.0, 2.0}) {
        for (uint8_t id = 1; id <= 16; ++id) {
            Master m = master(id);
            m.body.grandmasterPriority1 = uint8_t(100 + id);
            bmc.onAnnounce(announceFrom(m), now);
        }
    }
    CHECK(bmc.selected() && bmc.selected()->sender == port(1), "the best is followed");
    Master worse = master(17), better = master(18);
    worse.body.grandmasterPriority1 = 200;
    better.body.grandmasterPriority1 = 110;
    double now = 2.0;
    qualify(bmc, worse, now);
    CHECK(!bmc.tracks(worse.sender) && bmc.tracks(port(16)), "a worse one gets no place");
    now = 2.0;
    qualify(bmc, better, now);
    CHECK(bmc.tracks(better.sender) && !bmc.tracks(port(16)), "a better one takes the worst one's");
    CHECK(bmc.masterCount() == 16 && bmc.selected()->sender == port(1), "the one followed stays");
}

// The selected master can stop being qualified before the next tick notices,
// when one of its Announces was lost. It would then be the first to go
void testSelectedMasterNeverMakesRoom() {
    std::cout << "The selected master keeps its place, also when it is not the best in a full table" << std::endl;
    BestMaster bmc(config());
    Master followed = master(1);  // every 2 s: window 8 s, timeout 6 s
    followed.body.grandmasterPriority1 = 100;
    bmc.onAnnounce(announceFrom(followed), 0);
    for (double now : {0.0, 1.0}) {
        for (uint8_t id = 0x20; id < 0x2F; ++id) {
            Master other = slowMaster(id, 150);
            bmc.onAnnounce(announceFrom(other), now);
        }
    }
    bmc.onAnnounce(announceFrom(followed), 5);
    CHECK(bmc.masterCount() == 16 && bmc.selected() && bmc.selected()->sender == followed.sender, "it is followed");

    // 8.4 s after its first Announce only one is left in its window. The others are all qualified
    Master newcomer = master(2);
    newcomer.logInterval = -3;
    newcomer.body.grandmasterPriority1 = 120;
    bmc.onAnnounce(announceFrom(newcomer), 8.4);
    CHECK(bmc.selected() && bmc.selected()->sender == followed.sender, "still selected");
    bmc.onAnnounce(announceFrom(newcomer), 8.5);
    CHECK(bmc.tracks(newcomer.sender) && bmc.masterCount() == 16, "a newcomer gets a place");
    CHECK(bmc.tracks(followed.sender), "but not that of the selected master");
    bmc.onAnnounce(announceFrom(followed), 9);
    CHECK(bmc.selected() && bmc.selected()->sender == followed.sender, "which is followed at its next Announce");
}

void testFastAnnouncerQualifiesAsBefore() {
    std::cout << "A master announcing far faster than its interval qualifies as before" << std::endl;
    BestMaster::Config c = config();
    c.foreignMasterThreshold = 3;
    BestMaster bmc(c);
    Master m = master(5);  // claims every 2 s: window 8 s, timeout 6 s
    double now = 0;
    for (int i = 0; i < 2; ++i, now += 0.001) bmc.onAnnounce(announceFrom(m), now);
    CHECK(!bmc.selected(), "two announces are below a threshold of three");
    for (int i = 0; i < 100000; ++i, now += 0.0001) bmc.onAnnounce(announceFrom(m), now);
    const double last = now - 0.0001;
    CHECK(bmc.selected() && bmc.selected()->sender == m.sender, "a burst qualifies it");
    CHECK(!bmc.tick(last + 5.9) && bmc.selected(), "still followed inside its timeout");
    CHECK(bmc.tick(last + 6.1) && !bmc.selected(), "dropped after it");
}

// #150: only the grandmasters the operator names are followed
void testFollowsOnlyExpectedGrandmasters() {
    std::cout << "With expectedGrandmasters set, no other is followed" << std::endl;
    Master expected = master(5), backup = master(6), other = master(1);
    other.body.grandmasterPriority1 = 0;
    BestMaster::Config c = config();
    c.expectedGrandmasters = {expected.body.grandmasterIdentity, backup.body.grandmasterIdentity};
    BestMaster bmc(c);
    double now = 0;
    qualify(bmc, other, now);
    CHECK(!bmc.selected() && bmc.masterCount() == 0, "another one alone is not followed, or tracked");
    qualify(bmc, expected, now);
    qualify(bmc, other, now);
    CHECK(bmc.selected() && bmc.selected()->sender == expected.sender, "nor in place of an expected one");
    qualify(bmc, backup, now);
    now += 5.0;  // the first has been silent for over 6 s, the backup has not
    bmc.onAnnounce(announceFrom(backup), now);
    bmc.tick(now);
    CHECK(bmc.selected() && bmc.selected()->sender == backup.sender, "failover to another expected one works");

    // A boundary clock that now forwards one that is not expected
    backup.body.grandmasterIdentity = other.body.grandmasterIdentity;
    CHECK(bmc.onAnnounce(announceFrom(backup), now + 1.0) && !bmc.selected(), "its sender is dropped at once");

    BestMaster any(config());
    now = 0;
    qualify(any, other, now);
    CHECK(any.selected().has_value(), "without the setting any is followed");
}

// #150: the operator can see a takeover, and forged Announces can't flood the log
void testGrandmasterWatch() {
    std::cout << "A change of grandmaster is logged, at most every 10 s" << std::endl;
    constexpr uint64_t kSecond = 1000000000ULL;
    const auto candidate = [](uint8_t id) {
        Master m = master(id);
        return Candidate{m.sender, m.body, m.logInterval};
    };
    GrandmasterWatch watch;
    uint64_t now = kSecond;
    CHECK(!watch.following(candidate(1), false) && !watch.changeToLog(now), "the first is no change");
    CHECK(!watch.following(candidate(1), true) && !watch.changeToLog(now), "nor is the same again");
    Candidate forged = candidate(2);
    forged.announce.grandmasterPriority1 = 0;
    forged.announce.grandmasterClockClass = 6;
    CHECK(watch.following(forged, true), "another one is");
    auto line = watch.changeToLog(now);
    CHECK(line == "grandmaster changed from 00-1D-C1-FF-FE-00-00-01, which is still announced, to "
                  "00-1D-C1-FF-FE-00-00-02 via 00-1D-C1-FF-FE-00-00-02 (priority1 0, clockClass 6)",
          "logged at once: " << line.value_or("nothing"));
    CHECK(!watch.changeToLog(now + 60 * kSecond), "and once");
    watch.following(candidate(1), true);
    watch.following(forged, true);
    watch.following(candidate(1), false);
    CHECK(!watch.changeToLog(now + 9 * kSecond), "more within 10 s are held back");
    line = watch.changeToLog(now + 10 * kSecond);
    CHECK(line && line->find("from 00-1D-C1-FF-FE-00-00-02, which is no longer announced, to 00-1D-C1-FF-FE-00-00-01") !=
                      std::string::npos &&
              line->find("the latest of 3 changes") != std::string::npos,
          "then logged as one line: " << line.value_or("nothing"));
    watch.forget();
    CHECK(!watch.following(forged, false), "after a new start the first is no change again");

    std::cout << "An ignored grandmaster is logged once, and others at most once a minute" << std::endl;
    line = watch.ignored(forged.announce, "192.168.1.66", now);
    CHECK(line == "ignoring grandmaster 00-1D-C1-FF-FE-00-00-02 announced from 192.168.1.66 (priority1 0, clockClass 6): "
                  "not in expectedGrandmasters",
          "logged: " << line.value_or("nothing"));
    for (int i = 0; i < 200; ++i, now += kSecond) {
        CHECK(!watch.ignored(forged.announce, "192.168.1.66", now), "not again while it keeps announcing");
    }
    CHECK(watch.ignored(candidate(3).announce, "192.168.1.67", now).has_value(), "another one is logged");
    const std::string shown = "grandmaster 00-1D-C1-FF-FE-00-00-02 announced from 192.168.1.66 (priority1 0, "
                              "clockClass 6): not in expectedGrandmasters";
    CHECK(watch.ignoredNow(now) == shown, "of the two, the first is shown: " << watch.ignoredNow(now).value_or("none"));
    CHECK(watch.ignoredNow(now + 58 * kSecond) == shown && !watch.ignoredNow(now + 59 * kSecond),
          "until it hasn't announced for a minute");
    CHECK(!watch.ignored(candidate(4).announce, "192.168.1.67", now + 59 * kSecond), "but not within a minute");
    CHECK(watch.ignored(candidate(4).announce, "192.168.1.67", now + 60 * kSecond).has_value(), "only after it");
    CHECK(watch.ignored(candidate(4).announce, "192.168.1.67", now + 120 * kSecond).has_value(),
          "and one that comes back after a minute of silence is logged again");

    std::cout << "Several ignored at the same time are each logged once" << std::endl;
    constexpr int kSenders = static_cast<int>(GrandmasterWatch::kMaxIgnored) + 4;
    GrandmasterWatch several;
    int lines = 0;
    const auto announceFor = [&](int senders, uint64_t seconds) {
        lines = 0;
        for (uint64_t i = 0; i < seconds; ++i, now += kSecond) {
            for (int id = 1; id <= senders; ++id) {
                if (several.ignored(candidate(static_cast<uint8_t>(id)).announce, "192.168.1.66", now)) ++lines;
            }
        }
    };
    announceFor(2, 600);
    CHECK(lines == 2, "two that keep announcing for 10 minutes: two lines (" << lines << ")");
    announceFor(kSenders, 60 * 60);
    CHECK(lines == static_cast<int>(GrandmasterWatch::kMaxIgnored) - 2,
          "no more than " << GrandmasterWatch::kMaxIgnored << " are logged at a time (" << lines << " more)");
    now += 60 * kSecond;
    CHECK(several.ignored(candidate(kSenders).announce, "192.168.1.66", now).has_value(),
          "another is logged once those have been silent for a minute");

    std::cout << "#604: a master that sends to our address is logged too, by its address" << std::endl;
    const auto dropped = [&](uint8_t id, const char* address) {
        return watch.dropped(candidate(id).announce, address, "192.168.1.5", "224.0.1.129", now);
    };
    CHECK(watch.ignored(candidate(5).announce, "192.168.1.68", now).has_value(), "one is ignored");
    line = dropped(1, "192.168.1.66");
    CHECK(line == "dropping Announces from 192.168.1.66, grandmaster 00-1D-C1-FF-FE-00-00-01: sent to 192.168.1.5 and "
                  "not to the PTP group 224.0.1.129",
          "and another dropped at once: " << line.value_or("nothing"));
    for (int i = 0; i < 200; ++i, now += kSecond) {
        CHECK(!dropped(static_cast<uint8_t>(1 + i % 2), "192.168.1.66"), "once, whatever grandmaster it names");
    }
    CHECK(dropped(1, "192.168.1.67").has_value(), "another sender is logged");
    CHECK(!dropped(1, "192.168.1.69"), "but the next not within a minute");
}

} // namespace

int main() {
    testComparisonOrder();
    testQualificationIgnoresStrays();
    testTimeoutUsesTheMastersInterval();
    testFallsBackToTheNextMaster();
    testIgnoredAnnounces();
    testAnnounceIntervalLimits();
    testAnnounceFloodIsBounded();
    testFullTableStillFindsAMaster();
    testFloodBetweenTwoAnnounces();
    testWorstMakesRoomWhenAllQualified();
    testSelectedMasterNeverMakesRoom();
    testFastAnnouncerQualifiesAsBefore();
    testFollowsOnlyExpectedGrandmasters();
    testGrandmasterWatch();

    std::cout << "\nPTP best master: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
