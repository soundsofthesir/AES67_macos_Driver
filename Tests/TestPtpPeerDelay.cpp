//
// TestPtpPeerDelay.cpp
// AES67 macOS Driver
// Peer-to-peer delay (#349), without a network: the link delay from the four
// times and the correction fields, which answers count, and how far a forged
// one can move the delay.
//

#include "../NetworkEngine/PTP/PtpPeerDelay.h"
#include <algorithm>
#include <cmath>
#include <iostream>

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

using Outcome = PeerDelay::Outcome;
using State = PeerDelay::State;

constexpr uint64_t kSecond = 1000000000ULL;
// When the neighbour gets a request: just before a second begins, on a clock far from ours
constexpr uint64_t kT2 = 1790000000ULL * kSecond - 2000;
constexpr uint32_t kAddress = 0x0A01A8C0;
constexpr uint32_t kOtherAddress = 0x0B01A8C0;
const PortIdentity kSelf{ClockIdentity{{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0, 0, 0x01}}, 1};
const PortIdentity kSwitch{ClockIdentity{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0, 0, 0x07}}, 12};
const PortIdentity kOther{ClockIdentity{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0, 0, 0x08}}, 3};

/// A correction field: nanoseconds x 2^16
int64_t scaled(double ns) { return static_cast<int64_t>(ns * 65536.0); }

Timestamp timestampOf(uint64_t ns) { return Timestamp{ns / kSecond, static_cast<uint32_t>(ns % kSecond)}; }

Message response(uint16_t sequence, bool twoStep, uint64_t t2, double correctionNs, const PortIdentity& from = kSwitch,
                 const PortIdentity& to = kSelf) {
    const auto bytes = buildPdelayResp(from, 0, sequence, twoStep, timestampOf(t2), to, scaled(correctionNs));
    return *parse(bytes.data(), bytes.size());
}

Message followUp(uint16_t sequence, uint64_t t3, double correctionNs, const PortIdentity& from = kSwitch,
                 const PortIdentity& to = kSelf) {
    const auto bytes = buildPdelayRespFollowUp(from, 0, sequence, timestampOf(t3), to, scaled(correctionNs));
    return *parse(bytes.data(), bytes.size());
}

/// One request a second, answered one-step
struct Link {
    PeerDelay peer;
    uint16_t sequence{0};
    uint64_t nowNs{1000 * kSecond};

    void ask() {
        nowNs += kSecond;
        ++sequence;
        peer.nextRequestDue(nowNs);
        peer.sent(sequence, nowNs, nowNs);
    }
    Outcome answer(double delayNs, const PortIdentity& from = kSwitch, uint32_t address = kAddress) {
        constexpr uint64_t kTurnaround = 5000;
        const uint64_t t4 = nowNs + static_cast<uint64_t>(2.0 * delayNs) + kTurnaround;
        return peer.onResponse(response(sequence, false, 0, kTurnaround, from), kSelf, address, t4);
    }
    void exchanges(int count, double delayNs) {
        for (int i = 0; i < count; ++i) {
            ask();
            answer(delayNs);
        }
    }
    double delay() const { return peer.delayNs().value_or(-1.0); }
};

/// The delay after two exchanges with these answers. t4 - t1 is 7468 ns
template <typename Answer>
double delayFrom(Answer answer) {
    PeerDelay peer;
    for (uint16_t sequence = 1; sequence <= 2; ++sequence) {
        const uint64_t t1 = sequence * kSecond;
        peer.sent(sequence, t1, t1);
        answer(peer, sequence, t1 + 7468);
    }
    return peer.delayNs().value_or(-1.0);
}

void testDelayFromTheFourTimes() {
    std::cout << "The delay is half the round trip less the turnaround, with every correction field" << std::endl;
    const double oneStep = delayFrom([](PeerDelay& peer, uint16_t sequence, uint64_t t4) {
        CHECK(peer.onResponse(response(sequence, false, 0, 5000.5), kSelf, kAddress, t4) == Outcome::Used, "used");
    });
    CHECK(oneStep == 1233.75, "one-step: (7468 - 5000.5) / 2, got " << oneStep);

    const double twoStep = delayFrom([](PeerDelay& peer, uint16_t sequence, uint64_t t4) {
        CHECK(peer.onResponse(response(sequence, true, kT2, -0.25), kSelf, kAddress, t4) == Outcome::Incomplete,
              "a two-step answer waits for its Follow_Up");
        CHECK(peer.onFollowUp(followUp(sequence, kT2 + 5000, 0.75), kSelf, kAddress) == Outcome::Used, "used");
    });
    CHECK(twoStep == 1233.75, "two-step: (7468 - 5000 + 0.25 - 0.75) / 2, got " << twoStep);

    const double allInCorrection = delayFrom([](PeerDelay& peer, uint16_t sequence, uint64_t t4) {
        peer.onResponse(response(sequence, true, 0, 0), kSelf, kAddress, t4);
        peer.onFollowUp(followUp(sequence, 0, 5000.5), kSelf, kAddress);
    });
    CHECK(allInCorrection == 1233.75, "two-step with no times, only a correction, got " << allInCorrection);

    const double followUpFirst = delayFrom([](PeerDelay& peer, uint16_t sequence, uint64_t t4) {
        CHECK(peer.onFollowUp(followUp(sequence, kT2 + 5000, 0), kSelf, kAddress) == Outcome::Incomplete, "waits");
        CHECK(peer.onResponse(response(sequence, true, kT2, 0), kSelf, kAddress, t4) == Outcome::Used, "used");
    });
    CHECK(followUpFirst == 1234.0, "the Follow_Up may come first, got " << followUpFirst);
}

void testKernelSendTime() {
    std::cout << "A kernel stamp taken during sendto() gives t1" << std::endl;
    PeerDelay peer;
    for (uint16_t sequence = 1; sequence <= 2; ++sequence) {
        const uint64_t before = sequence * kSecond;
        peer.sent(sequence, before, before + 1000);
        peer.onLoopback(static_cast<uint16_t>(sequence + 1), before + 500);  // of another request
        peer.onLoopback(sequence, before + 400);
        peer.onResponse(response(sequence, false, 0, 0), kSelf, kAddress, before + 2400);
    }
    CHECK(peer.delayNs() == 1000.0, "(2400 - 400) / 2, got " << peer.delayNs().value_or(-1.0));
}

void testAnswersThatDoNotCount() {
    std::cout << "Only our neighbour's answer to our latest request counts, once" << std::endl;
    Link link;
    CHECK(link.answer(1000) == Outcome::NotOurs, "nothing was asked");
    link.exchanges(4, 1000);
    CHECK(link.delay() == 1000.0 && link.peer.state() == State::Measured, "measured");
    CHECK(link.answer(10) == Outcome::NotOurs, "the same request answered again");
    CHECK(link.answer(10, kOther) == Outcome::OtherPort, "by another port: seen, not used");

    link.ask();
    const uint64_t t4 = link.nowNs + 20;
    const uint16_t stale = static_cast<uint16_t>(link.sequence - 1);
    CHECK(link.peer.onResponse(response(stale, false, 0, 0), kSelf, kAddress, t4) == Outcome::NotOurs, "a stale one");
    CHECK(link.peer.onResponse(response(link.sequence, false, 0, 0, kSwitch, kOther), kSelf, kAddress, t4) ==
              Outcome::NotOurs,
          "one to another port");
    CHECK(link.answer(10, kOther) == Outcome::OtherPort, "another port's");
    CHECK(link.answer(10, kSwitch, kOtherAddress) == Outcome::OtherPort, "the neighbour's identity from elsewhere");
    CHECK(link.peer.onFollowUp(followUp(link.sequence, 0, 0), kSelf, kOtherAddress) == Outcome::OtherPort,
          "a Follow_Up too");
    CHECK(link.answer(1000) == Outcome::Used && link.delay() == 1000.0, "the real answer still counts");
}

void testImplausibleAnswers() {
    std::cout << "Times that can't be right are not used" << std::endl;
    Link link;
    link.exchanges(4, 1000);
    link.ask();
    const auto turnaround = [&](double ns, uint64_t roundTrip) {
        return link.peer.onResponse(response(link.sequence, false, 0, ns), kSelf, kAddress, link.nowNs + roundTrip);
    };
    CHECK(turnaround(-1, 2000) == Outcome::Implausible, "a turnaround below zero");
    CHECK(turnaround(2000, 2000) == Outcome::Implausible, "a delay of zero");
    CHECK(turnaround(3000, 2000) == Outcome::Implausible, "a delay below zero");
    CHECK(turnaround(200e6, 300000000) == Outcome::Implausible, "a turnaround of 200 ms");
    CHECK(turnaround(0, 1000002) == Outcome::TooLong, "a delay over 0.5 ms");
    CHECK(turnaround(0, static_cast<uint64_t>(-5)) == Outcome::Implausible, "an answer from before the request");
    // The furthest apart two times can be
    const uint64_t latest = (1ULL << 34) * kSecond;
    link.peer.onResponse(response(link.sequence, true, latest, 0), kSelf, kAddress, link.nowNs + 2000);
    CHECK(link.peer.onFollowUp(followUp(link.sequence, 0, 0), kSelf, kAddress) == Outcome::Implausible,
          "times 500 years apart");
    CHECK(link.delay() == 1000.0, "none changes the delay");
    CHECK(link.answer(1000) == Outcome::Used, "and the right answer still counts");
}

void testAPortWithoutFollowUps() {
    std::cout << "A port that answers first but sends no Follow_Up does not keep the neighbour out" << std::endl;
    PeerDelay peer;
    peer.sent(1, kSecond, kSecond);
    const auto two = [&](const PortIdentity& from) {
        return peer.onResponse(response(1, true, kT2, 0, from), kSelf, kAddress, kSecond + 7000);
    };
    // More of them than are held at once
    for (uint16_t port = 1; port <= 10; ++port) {
        CHECK(two(PortIdentity{kOther.clock, port}) == Outcome::Incomplete, "waits for a Follow_Up");
    }
    CHECK(two(kSwitch) == Outcome::Incomplete, "so does the real one");
    for (uint16_t port = 11; port <= 13; ++port) two(PortIdentity{kOther.clock, port});
    CHECK(two(kSwitch) == Outcome::NotOurs, "whose answer is still held");
    CHECK(peer.onFollowUp(followUp(1, kT2 + 5000, 0), kSelf, kAddress) == Outcome::Used, "and its Follow_Up counts");
    CHECK(peer.isNeighbour(kSwitch, kAddress) && !peer.isNeighbour(kSwitch, kOtherAddress), "it is the neighbour");
    CHECK(two(kOther) == Outcome::OtherPort, "and the only one from then on");
}

void testForgedAnswersMoveTheDelayLittle() {
    std::cout << "One forged answer does not lower the delay, and more do so slowly" << std::endl;
    Link first;
    first.exchanges(1, 10);
    CHECK(!first.peer.delayNs(), "one exchange alone gives no delay");

    constexpr double kReal = 300000;
    Link link;
    link.exchanges(40, kReal);
    link.exchanges(1, 1000);
    CHECK(link.delay() == kReal, "one low answer, got " << link.delay());
    link.exchanges(10, kReal);
    CHECK(link.delay() == kReal, "nor later");
    link.exchanges(1, 1000);
    CHECK(link.delay() == kReal - (0.02 * kReal + 1000), "a second one: 2% and 1 us in a second, got " << link.delay());
}

void testFollowsALongerLink() {
    std::cout << "A longer delay is used once the old ones have left the history" << std::endl;
    Link link;
    link.exchanges(static_cast<int>(PeerDelay::kHistory), 1000);
    link.exchanges(static_cast<int>(PeerDelay::kHistory) - 2, 5000);
    CHECK(link.delay() == 1000.0, "two old ones are left, got " << link.delay());
    link.exchanges(1, 5000);
    CHECK(link.delay() == 5000.0, "one is, got " << link.delay());
}

void testNeighbourStopsAnswering() {
    std::cout << "After four requests in a row without an answer another neighbour may answer" << std::endl;
    Link link;
    link.exchanges(30, 1000);
    for (int i = 0; i < 4; ++i) link.ask();  // the fourth is still outstanding
    CHECK(link.peer.state() == State::Measured && link.answer(50, kOther, kOtherAddress) == Outcome::OtherPort,
          "not after three");
    link.ask();
    CHECK(link.peer.state() == State::NotAnswering && link.delay() == 1000.0, "after four, with the delay kept");
    CHECK(link.answer(400, kOther, kOtherAddress) == Outcome::Used && link.peer.state() == State::Measured,
          "another one answers");
    CHECK(link.peer.neighbour()->port == kOther && link.delay() == 1000.0, "its first answer is not enough");
    link.ask();
    link.answer(400, kOther, kOtherAddress);
    CHECK(link.delay() == 400.0, "its second is, got " << link.delay());

    Link reopened;
    reopened.exchanges(4, 1000);
    reopened.peer.restart();
    CHECK(reopened.delay() == 1000.0, "opening the sockets again keeps the delay");
    reopened.ask();
    CHECK(reopened.answer(400, kOther, kOtherAddress) == Outcome::Used, "and takes another neighbour at once");
}

void testRequestsThatCannotBeSent() {
    std::cout << "Requests that can't be sent count as unanswered" << std::endl;
    PeerDelay peer;
    for (uint64_t i = 0; i < 4; ++i) peer.sendFailed(65, 1000 * kSecond + i * kSecond);
    CHECK(peer.state() == State::Waiting, "not yet after 3 s");
    peer.sendFailed(65, 1004 * kSecond);
    CHECK(peer.state() == State::NotAnswering && peer.sendError() == 65, "after 4 s, with the error");
}

void testAnswerLimit() {
    std::cout << "A flood of Pdelay_Req gets a limited number of answers, spread out" << std::endl;
    PdelayAnswerLimit limit;
    const auto flood = [&](uint64_t fromNs, uint64_t lengthNs) {
        uint64_t answered = 0;
        for (uint64_t at = 0; at < lengthNs; at += 10000) answered += limit.allow(fromNs + at) ? 1 : 0;
        return answered;
    };
    const uint64_t start = 1000 * kSecond;
    const uint64_t first = flood(start, PdelayAnswerLimit::kIntervalNs);
    CHECK(first == PdelayAnswerLimit::kBurst, "a burst at first, got " << first);
    const uint64_t second = flood(start + PdelayAnswerLimit::kIntervalNs, kSecond);
    CHECK(second == PdelayAnswerLimit::kPerSecond, "then a steady rate, got " << second);
    const uint64_t later = flood(start + 10 * kSecond, PdelayAnswerLimit::kIntervalNs);
    CHECK(later == PdelayAnswerLimit::kBurst, "no more than one burst after a pause, got " << later);
}

// #553: the grandmaster's answers to Delay_Req
void testDelayAnswerLimit() {
    std::cout << "A flood of Delay_Req from one address leaves the others their answers" << std::endl;
    using Limit = DelayAnswerLimit;
    const uint64_t start = 1000 * kSecond;
    constexpr uint32_t kFlooder = 0xFFFFFFFF;
    constexpr uint64_t kStepNs = 100000;  // 10,000 a second from the flooder
    constexpr uint32_t kDevices = 1800;   // each asks once a second
    constexpr uint64_t kSteps = 3 * kSecond / kStepNs;
    Limit limit;
    uint64_t asked = 0, answered = 0, flooded = 0;
    std::size_t mostShares = 0;
    for (uint64_t i = 0; i < kSteps; ++i) {
        const uint64_t now = start + i * kStepNs;
        flooded += limit.allow(kFlooder, now, now) ? 1 : 0;
        if (i % 5 == 0 && (i / 5) % 2000 < kDevices) {
            ++asked;
            answered += limit.allow(static_cast<uint32_t>((i / 5) % 2000), now, now) ? 1 : 0;
        }
        mostShares = std::max(mostShares, limit.shares());
    }
    CHECK(asked == 3 * kDevices && answered == asked, "all others are answered: " << answered << " of " << asked);
    CHECK(flooded <= Limit::Share::kBurst + 3 * Limit::Share::kPerSecond,
          "the flooder gets its share only, " << flooded);
    CHECK(mostShares <= Limit::kMaxShares, "the table stays bounded, at " << mostShares);

    std::cout << "Many addresses together get a limited number of answers" << std::endl;
    Limit common;
    uint64_t together = 0;
    mostShares = 0;
    constexpr uint32_t kRequests = 100000;
    for (uint32_t i = 0; i < kRequests; ++i) {
        const uint64_t now = start + i * (kSecond / kRequests);
        together += common.allow(i, now, now) ? 1 : 0;
        mostShares = std::max(mostShares, common.shares());
    }
    CHECK(together >= Limit::Total::kPerSecond && together <= Limit::Total::kBurst + Limit::Total::kPerSecond,
          "the common limit holds, " << together << " in a second");
    CHECK(mostShares <= Limit::kMaxShares, "and the table stays bounded, at " << mostShares);
}

void testDelayAnswerLimitGoesByReceiveTime() {
    std::cout << "Delay_Req that waited are answered, and a wrong receive time does no harm" << std::endl;
    using Limit = DelayAnswerLimit;
    const uint64_t start = 1000 * kSecond;
    constexpr uint32_t kDevice = 1;
    // The answers to `requests` of them, all handled at nowNs, that came from firstNs on
    const auto answers = [](Limit& limit, uint64_t requests, uint64_t firstNs, uint64_t apartNs, uint64_t nowNs) {
        uint64_t answered = 0;
        for (uint64_t i = 0; i < requests; ++i) answered += limit.allow(kDevice, firstNs + i * apartNs, nowNs) ? 1 : 0;
        return answered;
    };
    Limit stalled;
    const uint64_t waited = answers(stalled, 64, start, kSecond / 128, start + kSecond / 2);
    CHECK(waited == 64, "all that a device sent in half a second at 128 a second, got " << waited);

    const uint64_t wrongTimes[] = {0, start - 3600 * kSecond, start + 3600 * kSecond};
    for (const uint64_t wrong : wrongTimes) {
        Limit limit;
        answers(limit, 1, start, 0, start);
        const uint64_t atOnce = answers(limit, 1000, wrong, 0, start);
        CHECK(atOnce <= Limit::Share::kBurst, "a wrong time lets no more through, got " << atOnce);
        CHECK(answers(limit, 1, start + kSecond, 0, start + kSecond) == 1, "nor blocks a later request");
    }
    Limit stuck;  // every receive time is the same
    uint64_t answered = 0;
    for (uint64_t i = 0; i < 100; ++i) answered += answers(stuck, 1, start, 0, start + i * kSecond);
    CHECK(answered == 100, "nor do receive times that stand still, got " << answered);
}

void testDroppedDelayReqAreLogged() {
    std::cout << "Unanswered Delay_Req are logged at once, then at most once a minute" << std::endl;
    using Limit = DelayAnswerLimit;
    const uint64_t start = 1000 * kSecond;
    Limit limit;
    CHECK(limit.allow(1, start, start) && !limit.droppedToLog(start), "nothing to log when all are answered");
    for (uint64_t i = 1; i < Limit::Share::kBurst + 3; ++i) limit.allow(1, start, start);
    auto dropped = limit.droppedToLog(start);
    CHECK(dropped && dropped->overShare == 3 && dropped->overTotal == 0, "three over one address's share, at once");
    // The common limit has the rest of its burst left, one for each other address
    for (uint64_t i = 0; i < Limit::Total::kBurst - Limit::Share::kBurst + 5; ++i) {
        limit.allow(static_cast<uint32_t>(100 + i), start, start);
    }
    CHECK(!limit.droppedToLog(start + Limit::kLogEveryNs - 1), "no second line within a minute");
    dropped = limit.droppedToLog(start + Limit::kLogEveryNs);
    CHECK(dropped && dropped->overShare == 0 && dropped->overTotal == 5, "then the five over the common limit");
    CHECK(!limit.droppedToLog(start + 3 * Limit::kLogEveryNs), "and nothing without new ones");
}

} // namespace

int main() {
    testDelayFromTheFourTimes();
    testKernelSendTime();
    testAnswersThatDoNotCount();
    testImplausibleAnswers();
    testAPortWithoutFollowUps();
    testForgedAnswersMoveTheDelayLittle();
    testFollowsALongerLink();
    testNeighbourStopsAnswering();
    testRequestsThatCannotBeSent();
    testAnswerLimit();
    testDelayAnswerLimit();
    testDelayAnswerLimitGoesByReceiveTime();
    testDroppedDelayReqAreLogged();

    std::cout << "\nPTP peer delay: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
