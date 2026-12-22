//
// TestRtcp.cpp
// AES67 macOS Driver
// RTCP (RFC 3550 section 6) without sockets: packets, when reports are sent,
// and what a session learns from its receivers. The golden packets are written
// byte by byte from the RFC's layout, not produced by our own builder, so a
// mistake in the code cannot be mirrored in the test.
//

#include "../NetworkEngine/RTP/RtcpPacket.h"
#include "../NetworkEngine/RTP/RtcpSchedule.h"
#include "../NetworkEngine/RTP/RtcpSession.h"
#include "../NetworkEngine/RTP/RtpReception.h"
#include "../NetworkEngine/RTP/RtpSequenceTracker.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace AES67;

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

using Bytes = std::vector<uint8_t>;

Bytes operator+(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Parses from a buffer of exactly the packet's size, so that AddressSanitizer
// sees a read past the end
std::optional<Rtcp::Compound> parse(const Bytes& packet) {
    const auto exact = std::make_unique<uint8_t[]>(packet.size());
    std::copy(packet.begin(), packet.end(), exact.get());
    return Rtcp::parse(exact.get(), packet.size());
}

const Bytes kSenderReport = {0x80, 0xC8, 0x00, 0x06, 0x11, 0x22, 0x33, 0x44,   // V=2, SR, 6 words, SSRC
                             0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,   // NTP time
                             0xA0, 0xB0, 0xC0, 0xD0, 0x00, 0x00, 0x00, 0x05,   // RTP time, 5 packets
                             0x00, 0x00, 0x05, 0xA0};                          // 1440 octets
const Bytes kName = {0x81, 0xCA, 0x00, 0x03, 0x11, 0x22, 0x33, 0x44,           // V=2, one chunk, SDES, SSRC
                     0x01, 0x04, 'a', 'b', 'c', 'd', 0x00, 0x00};              // CNAME "abcd", end
const Bytes kBye = {0x81, 0xCB, 0x00, 0x01, 0x11, 0x22, 0x33, 0x44};
const Bytes kReceiverReport = {0x81, 0xC9, 0x00, 0x07, 0x55, 0x66, 0x77, 0x88,  // V=2, one block, RR, SSRC
                               0x11, 0x22, 0x33, 0x44, 0x40, 0xFF, 0xFF, 0xFE,  // about, 64/256 lost, -2 in all
                               0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x07,  // highest sequence, jitter
                               0x03, 0x04, 0x05, 0x06, 0x00, 0x01, 0x00, 0x00}; // last SR, 1 s since

Rtcp::Report senderReport() {
    Rtcp::Report report;
    report.ssrc = 0x11223344;
    report.sender = Rtcp::SenderInfo{0x0102030405060708u, 0xA0B0C0D0u, 5, 1440};
    return report;
}

void testBuild() {
    std::cout << "Reports are built as RFC 3550 lays them out" << std::endl;
    CHECK(Rtcp::build(senderReport(), "abcd") == kSenderReport + kName, "sender report with a CNAME");
    CHECK(Rtcp::build(senderReport(), "abcd", true) == kSenderReport + kName + kBye, "and a BYE");

    Rtcp::Report receiver;
    receiver.ssrc = 0x55667788;
    receiver.blocks.push_back({0x11223344, 64, -2, 0x00010002, 7, 0x03040506, 0x00010000});
    const Bytes built = Rtcp::build(receiver, "x");
    CHECK(Bytes(built.begin(), built.begin() + 32) == kReceiverReport, "receiver report");

    // The list of a CNAME's chunk always ends in a zero, whatever the length
    for (size_t length = 0; length <= 300; ++length) {
        const std::string cname(length, 'n');
        const auto parsed = parse(Rtcp::build(senderReport(), cname, true));
        CHECK(parsed && parsed->names.size() == 1 && parsed->byes.size() == 1 &&
                  parsed->names[0].cname == cname.substr(0, Rtcp::kMaxCnameBytes),
              "a CNAME of " << length << " bytes");
    }
    receiver.blocks.assign(40, Rtcp::ReportBlock{});
    const auto many = parse(Rtcp::build(receiver, "x"));
    CHECK(many && many->reports[0].blocks.size() == Rtcp::kMaxReportBlocks, "at most 31 blocks fit the count");
}

void testParse() {
    std::cout << "Compound packets are parsed" << std::endl;
    const auto sender = parse(kSenderReport + kName + kBye);
    CHECK(sender && sender->reports.size() == 1 && sender->names.size() == 1 && sender->byes.size() == 1, "all parts");
    if (sender) {
        const auto& info = sender->reports[0].sender;
        CHECK(sender->reports[0].ssrc == 0x11223344 && info && info->ntpTimestamp == 0x0102030405060708u &&
                  info->rtpTimestamp == 0xA0B0C0D0u && info->packets == 5 && info->octets == 1440,
              "the sender's part");
        CHECK(sender->names[0].ssrc == 0x11223344 && sender->names[0].cname == "abcd", "its name");
        CHECK(sender->byes[0] == 0x11223344, "its goodbye");
    }

    const auto receiver = parse(kReceiverReport);
    CHECK(receiver && !receiver->reports[0].sender && receiver->reports[0].blocks.size() == 1, "a receiver report");
    if (receiver) {
        const auto& block = receiver->reports[0].blocks[0];
        CHECK(block.ssrc == 0x11223344 && block.fractionLost == 64 && block.cumulativeLost == -2 &&
                  block.highestSequence == 0x00010002 && block.jitter == 7 && block.lastSenderReport == 0x03040506 &&
                  block.delaySinceLastSenderReport == 0x00010000,
              "its block");
    }

    const Bytes extension = {1, 2, 3, 4};
    Bytes extended = kReceiverReport + extension;
    extended[3] = 8;
    CHECK(parse(extended) && parse(extended)->reports[0].blocks.size() == 1, "a profile's extension is skipped");
    const Bytes application = {0x80, 0xCC, 0x00, 0x02, 1, 2, 3, 4, 'n', 'a', 'm', 'e'};
    CHECK(parse(kSenderReport + application + kName) && parse(kSenderReport + application + kName)->names.size() == 1,
          "an unknown packet type is skipped");
    // Two chunks, and an item that isn't a CNAME
    const Bytes twoNames = {0x82, 0xCA, 0x00, 0x05, 0, 0, 0, 1, 2, 1, 'z', 1, 1, 'p', 0, 0,
                            0,    0,    0,    2,    1, 1, 'q', 0};
    const auto names = parse(kSenderReport + twoNames);
    CHECK(names && names->names.size() == 2 && names->names[0].cname == "p" && names->names[1].ssrc == 2 &&
              names->names[1].cname == "q",
          "each chunk's CNAME is found");
    Bytes padded = kBye + Bytes{0, 0, 0, 4};
    padded[0] |= 0x20;
    padded[3] = 2;
    CHECK(parse(kSenderReport + padded) && parse(kSenderReport + padded)->byes.size() == 1, "padding at the end");
}

void testRefusesBadPackets() {
    std::cout << "Packets that don't add up are refused" << std::endl;
    CHECK(!Rtcp::parse(nullptr, 0), "nothing");
    const Bytes whole = kSenderReport + kName + kBye;
    for (size_t size = 0; size < whole.size(); ++size) {
        const bool endsBetweenPackets = size == kSenderReport.size() || size == kSenderReport.size() + kName.size();
        CHECK(parse(Bytes(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size))).has_value() ==
                  endsBetweenPackets,
              "cut off at " << size << " bytes");
    }

    const auto with = [](Bytes packet, size_t at, uint8_t value) {
        packet[at] = value;
        return packet;
    };
    CHECK(!parse(kName + kSenderReport), "not starting with a report");
    CHECK(!parse(with(kSenderReport, 0, 0x40)), "version 1");
    CHECK(!parse(kSenderReport + with(kName, 0, 0x01)), "version 0 further on");
    CHECK(!parse(with(kSenderReport, 0, 0x81)), "a block that isn't there");
    CHECK(!parse(with(kReceiverReport, 0, 0x9F)), "31 blocks that aren't there");
    CHECK(!parse(with(kSenderReport, 3, 0xFF)), "a length past the end");
    CHECK(!parse(with(with(kSenderReport, 2, 0xFF), 3, 0xFF)), "the longest length");
    CHECK(!parse(with(kSenderReport, 3, 5) + kName), "a sender report too short for its fields");
    CHECK(!parse(kSenderReport + with(kName, 9, 200)), "a name longer than its packet");
    CHECK(!parse(kSenderReport + with(kName, 9, 6)), "a name with no end after it");
    CHECK(!parse(kSenderReport + with(kName, 0, 0x82)), "a chunk that isn't there");
    CHECK(!parse(kSenderReport + with(kBye, 0, 0x82)), "a BYE that isn't there");
    for (const int padding : {0, 1, 3, 12, 255}) {
        Bytes padded = kBye + Bytes{0, 0, 0, static_cast<uint8_t>(padding)};
        padded[0] |= 0x20;
        padded[3] = 2;
        CHECK(!parse(kSenderReport + padded), "a padding length of " << padding);
    }
    CHECK(!parse(with(kSenderReport, 0, 0xA0) + kName), "padding in the first packet");

    // Whatever arrives, the parser stays inside it (checked by the sanitizers)
    std::mt19937 random(174);
    for (int i = 0; i < 200000; ++i) {
        Bytes packet = whole;
        for (int change = 0; change < 3; ++change) packet[random() % packet.size()] = static_cast<uint8_t>(random());
        packet.resize(random() % (packet.size() + 1));
        parse(packet);
    }
}

void testNtpTimestamp() {
    std::cout << "NTP timestamps count from 1900" << std::endl;
    CHECK(Rtcp::ntpTimestamp(0, 0) == (2208988800ull << 32), "1970");
    CHECK(Rtcp::ntpTimestamp(0, 500000000) == ((2208988800ull << 32) | 0x80000000u), "half a second");
    CHECK((Rtcp::ntpTimestamp(1, 999999999) >> 32) == 2208988801ull, "a fraction never reaches the next second");
}

constexpr double kStereoRate = 328000.0;  // bytes per second: 48 kHz L24 stereo in 1 ms packets
constexpr double kCompensation = 2.71828 - 1.5;
const auto kMiddle = [] { return 0.5; };

bool near(double a, double b) { return std::abs(a - b) < 1e-6; }

void testInterval() {
    std::cout << "The interval grows with the group (RFC 3550 6.3.1)" << std::endl;
    using Group = RtcpSchedule::Group;
    const RtcpSchedule schedule(20000.0, 100.0, 0.0, Group{1, 1, true}, kMiddle);  // 1000 bytes/s for RTCP
    CHECK(near(schedule.due(), 2.5 / kCompensation), "the first report comes after half the shortest interval");
    CHECK(schedule.interval(Group{1, 1, true}) == 5.0, "alone: 5 s");
    CHECK(near(schedule.interval(Group{751, 1, false}), 100.0), "750 receivers share three quarters");
    CHECK(near(schedule.interval(Group{1000, 100, true}), 40.0), "100 senders share a quarter");
    CHECK(near(schedule.interval(Group{100, 60, true}), 10.0), "over a quarter senders: all share all");
}

void testReconsideration() {
    std::cout << "Reports move when members join or leave (RFC 3550 6.3.3, 6.3.4)" << std::endl;
    using Group = RtcpSchedule::Group;
    const Group alone{1, 1, true};
    RtcpSchedule schedule(20000.0, 100.0, 0.0, alone, kMiddle);
    const Group many{1000, 500, true};  // 100 s
    const double first = schedule.due();
    CHECK(!schedule.expired(first, many), "with 1000 members the first report waits");
    CHECK(near(schedule.due(), 100.0 / kCompensation), "until their interval is over");
    const double due = schedule.due();
    schedule.membersLeft(10.0, 100);
    CHECK(near(schedule.due(), 10.0 + 0.1 * (due - 10.0)), "and comes sooner when nine in ten leave");
    schedule.membersLeft(10.0, 200);
    CHECK(near(schedule.due(), 10.0 + 0.1 * (due - 10.0)), "but not later when some join");
}

RtcpSession makeSession(std::function<double()> random = kMiddle) {
    return RtcpSession(0x11223344, "abcd", kStereoRate, 0.0, std::move(random));
}

RtcpSession::SenderState stateAt(double now) {
    RtcpSession::SenderState state;
    state.packets = static_cast<uint64_t>(now * 1000.0);
    state.octets = state.packets * 288;
    state.ntpTimestamp = Rtcp::ntpTimestamp(static_cast<uint64_t>(now), 0);
    state.rtpTimestamp = static_cast<uint32_t>(now * 48000.0);
    return state;
}

// Runs the timer until `end`; the times reports were sent at
std::vector<double> runUntil(RtcpSession& session, double end) {
    std::vector<double> sent;
    while (session.due() <= end) {
        const double now = session.due();
        if (session.onTimer(now, stateAt(now))) sent.push_back(now);
    }
    return sent;
}

void receive(RtcpSession& session, const Bytes& packet, double now, uint32_t address = 1) {
    session.onPacket(packet.data(), packet.size(), address, now);
}

// A receiver's report on `about`
Bytes reportFrom(uint32_t receiver, uint32_t about, uint8_t fractionLost = 0, bool bye = false) {
    Rtcp::Report report;
    report.ssrc = receiver;
    report.blocks.push_back({about, fractionLost, fractionLost, 1000, 2, 0, 0});
    return Rtcp::build(report, "receiver", bye);
}

void testSenderReports() {
    std::cout << "A sending stream sends sender reports, at random intervals" << std::endl;
    auto generator = std::make_shared<std::mt19937>(174);
    RtcpSession session =
        makeSession([generator] { return std::uniform_real_distribution<double>(0.0, 1.0)(*generator); });
    const auto sent = runUntil(session, 5000.0);
    CHECK(sent.size() > 800 && sent.size() < 1300, "about one every 5 s (got " << sent.size() << " in 5000 s)");
    CHECK(sent.front() >= 1.25 / kCompensation && sent.front() <= 3.75 / kCompensation, "the first after 1 to 3 s");
    double shortest = 1e9;
    double longest = 0.0;
    for (size_t i = 1; i < sent.size(); ++i) {
        shortest = std::min(shortest, sent[i] - sent[i - 1]);
        longest = std::max(longest, sent[i] - sent[i - 1]);
    }
    CHECK(shortest >= 2.5 / kCompensation - 1e-6 && longest <= 7.5 / kCompensation + 1e-6,
          "each after 2 to 6.2 s (got " << shortest << " to " << longest << ")");

    RtcpSession one = makeSession();
    const double due = one.due();
    CHECK(!one.leave(stateAt(1.0)), "no goodbye before the first report");
    const auto packet = one.onTimer(due, stateAt(due));
    const auto parsed = packet ? parse(*packet) : std::nullopt;
    CHECK(parsed && parsed->reports[0].sender && parsed->reports[0].ssrc == 0x11223344 &&
              parsed->reports[0].sender->packets == stateAt(due).packets &&
              parsed->reports[0].sender->octets == stateAt(due).octets &&
              parsed->reports[0].sender->rtpTimestamp == *stateAt(due).rtpTimestamp &&
              parsed->reports[0].sender->ntpTimestamp == stateAt(due).ntpTimestamp,
          "the report has the stream's counts and times");
    CHECK(parsed && parsed->names.size() == 1 && parsed->names[0].cname == "abcd", "and its CNAME");
    const auto bye = one.leave(stateAt(due));
    CHECK(bye && parse(*bye) && parse(*bye)->byes == std::vector<uint32_t>{0x11223344}, "it says goodbye");
}

void testReportWithoutRtp() {
    std::cout << "A stream that sends nothing, or whose RTP time isn't known, makes no sender report" << std::endl;
    RtcpSession session = makeSession();
    const auto sentAt = [&](const RtcpSession::SenderState& state) {
        for (;;) {
            if (const auto packet = session.onTimer(session.due(), state)) return parse(*packet);
        }
    };
    auto state = stateAt(1.0);
    state.rtpTimestamp.reset();
    const auto unknown = sentAt(state);
    CHECK(unknown && !unknown->reports[0].sender && unknown->names.size() == 1, "RTP time not known");
    state = stateAt(10.0);
    CHECK(sentAt(state)->reports[0].sender.has_value(), "sending");
    CHECK(sentAt(state)->reports[0].sender.has_value(), "sent since the report before last");
    CHECK(!sentAt(state)->reports[0].sender, "sent nothing for two reports");
    CHECK(sentAt(stateAt(20.0))->reports[0].sender.has_value(), "sending again");
}

void testReceiversAreHeard() {
    std::cout << "Receivers' reports on the stream are kept" << std::endl;
    RtcpSession session = makeSession();
    receive(session, reportFrom(1, 0x11223344), 1.0, 7);
    receive(session, reportFrom(2, 0x11223344, 64), 1.0, 8);
    receive(session, reportFrom(3, 0x99999999, 64), 1.0);  // about another stream
    auto status = session.status();
    CHECK(status.members == 4 && status.receivers.size() == 2 && status.receiversHeard == 2,
          "two of three report on us");
    CHECK(status.lossReports == 1, "one of them lost packets");
    CHECK(status.receivers.size() == 2 && status.receivers[1].ssrc == 2 && status.receivers[1].address == 8 &&
              status.receivers[1].report.fractionLost == 64,
          "its report and address are kept");

    receive(session, reportFrom(2, 0x11223344), 2.0, 8);
    CHECK(session.status().receiversHeard == 2, "the same receiver counts once");
    receive(session, reportFrom(2, 0x11223344, 0, true), 3.0, 8);
    status = session.status();
    CHECK(status.members == 3 && status.receivers.size() == 1 && status.receiversLeft == 1, "one says goodbye");

    runUntil(session, 20.0);
    CHECK(session.status().receivers.size() == 1, "a receiver silent for 19 s is kept");
    runUntil(session, 40.0);
    status = session.status();
    CHECK(status.members == 1 && status.receivers.empty() && status.receiversLeft == 2, "one silent for 39 s is not");
}

void testNetworkInputIsLimited() {
    std::cout << "Our own, damaged and made-up packets do no harm" << std::endl;
    RtcpSession session = makeSession();
    const double due = session.due();
    const auto own = session.onTimer(due, stateAt(due));
    if (own) receive(session, *own, due);
    receive(session, reportFrom(0x11223344, 0x11223344, 64), due);
    receive(session, {0x80, 0xC9, 0x00}, due);
    CHECK(session.status().members == 1 && session.status().lossReports == 0, "own and damaged packets are ignored");

    for (uint32_t ssrc = 1; ssrc <= 5000; ++ssrc) receive(session, reportFrom(ssrc, 0x11223344), due);
    CHECK(session.status().members == RtcpSession::kMaxMembers, "the number of members is limited");
    CHECK(!session.leave(stateAt(due)), "a large session is left without a goodbye");
    CHECK(!runUntil(session, due + 60.0).empty(), "and reports still go out");
}

// A receive stream's packets, 1 ms and 48 frames each unless told otherwise
struct Reception {
    RtpSequenceTracker tracker;
    RtpReceptionStats stats;
    void packet(uint16_t sequence, uint32_t timestamp, double arrivalMs, uint32_t ssrc = 1,
                uint32_t address = 9) {
        RTP::RTPPacket packet;
        packet.header.ssrc = ssrc;
        packet.header.sequenceNumber = sequence;
        packet.header.timestamp = timestamp;
        packet.source.s_addr = address;
        stats.onPacket(tracker.onPacket(ssrc, sequence), packet, static_cast<uint64_t>(arrivalMs * 1e6), 48000);
    }
};

void testReception() {
    std::cout << "Received packets are counted as RFC 3550 A.3 and A.8 have it" << std::endl;
    Reception counts;
    CHECK(!counts.stats.snapshot(), "nothing before the first packet");
    counts.packet(65534, 0, 10);
    counts.packet(65535, 48, 11);
    counts.packet(1, 144, 13);  // 0 is missing
    counts.packet(2, 192, 14);
    auto now = counts.stats.snapshot();
    CHECK(now && now->ssrc == 1 && now->firstSequence == 65534 && now->highestSequence == 65538 && now->received == 4,
          "a wrap is counted in the highest sequence number");
    CHECK(now && now->jitter == 0, "packets on time have no jitter");
    counts.packet(2, 192, 14);
    CHECK(counts.stats.snapshot()->received == 5 && counts.stats.snapshot()->highestSequence == 65538,
          "a duplicate counts as received");
    counts.packet(0, 96, 14);
    CHECK(counts.stats.snapshot()->received == 6 && counts.stats.snapshot()->highestSequence == 65538,
          "and so does a late packet");

    Reception jitter;
    jitter.packet(1, 0xFFFFFFD0u, 10);
    jitter.packet(2, 0, 12);  // 1 ms late, over the timestamps' wrap
    CHECK(jitter.stats.snapshot()->jitter == 3, "48 samples late: a sixteenth of it");
    jitter.packet(3, 48, 12);  // back on time: 3 + (48 - 3) / 16
    CHECK(jitter.stats.snapshot()->jitter == 5, "and the way back counts too");
    jitter.packet(4, 500000000, 13);
    jitter.packet(5, 500000048, 14);
    CHECK(jitter.stats.snapshot()->jitter <= 5, "a jump in the timestamps is not jitter");

    const uint32_t before = jitter.stats.snapshot()->restarts;
    jitter.packet(900, 0, 15, 2);
    CHECK(jitter.stats.snapshot()->ssrc == 1, "one packet of another sender changes nothing");
    jitter.packet(901, 48, 16, 2);
    now = jitter.stats.snapshot();
    CHECK(now->ssrc == 2 && now->restarts != before && now->firstSequence == 901 && now->received == 1,
          "a new sender's counts start over");

    CHECK(now->address == 9, "the sender's address is kept");
    jitter.packet(902, 96, 17, 2, 7);
    CHECK(jitter.stats.snapshot()->address == 9, "and a packet from another address doesn't change it");

    jitter.stats.reset(1000);
    CHECK(!jitter.stats.snapshot(), "nothing is left after a reset");
    jitter.tracker.reset();
    jitter.packet(903, 144, 18, 2, 7);
    CHECK(jitter.stats.snapshot()->restarts != now->restarts && jitter.stats.snapshot()->received == 1 &&
              jitter.stats.snapshot()->address == 7,
          "the counts after it start over");
}

RtcpSession makeReceiverSession() {
    return RtcpSession(0x55667788, "abcd", kStereoRate, 0.0, kMiddle, RtcpSession::Role::Receiver);
}

// The session's next report, and when it was sent
std::pair<std::optional<Rtcp::Compound>, double> nextReport(RtcpSession& session,
                                                            const std::optional<RtpReception>& reception) {
    RtcpSession::SenderState state;
    state.reception = reception;
    for (;;) {
        const double now = session.due();
        if (const auto packet = session.onTimer(now, state)) return {parse(*packet), now};
    }
}

void testReceiverReports() {
    std::cout << "A receiving stream reports on its sender (RFC 3550 6.4.1)" << std::endl;
    RtcpSession session = makeReceiverSession();
    const auto [empty, first] = nextReport(session, std::nullopt);
    CHECK(empty && !empty->reports[0].sender && empty->reports[0].blocks.empty() &&
              empty->reports[0].ssrc == 0x55667788 && empty->names.size() == 1,
          "an empty report with its name while nothing is received");

    // 100 packets expected, 75 received. Then a sender report
    RtpReception reception{0x11223344, 1, 65500, 65599, 75, 7};
    const auto [noSr, second] = nextReport(session, reception);
    CHECK(noSr && noSr->reports[0].blocks.size() == 1, "a block once something is received");
    if (noSr && noSr->reports[0].blocks.size() == 1) {
        const auto& block = noSr->reports[0].blocks[0];
        CHECK(block.ssrc == 0x11223344 && block.fractionLost == 64 && block.cumulativeLost == 25 &&
                  block.highestSequence == 65599 && block.jitter == 7,
              "with the loss, the highest sequence number and the jitter");
        CHECK(block.lastSenderReport == 0 && block.delaySinceLastSenderReport == 0, "and no sender report yet");
    }
    session.onPacket(kSenderReport.data(), kSenderReport.size(), 9, second + 1.0, reception);
    reception.highestSequence += 100;
    reception.received += 100;
    const auto [withSr, third] = nextReport(session, reception);
    CHECK(withSr && withSr->reports[0].blocks.size() == 1, "a block again");
    if (withSr && withSr->reports[0].blocks.size() == 1) {
        const auto& block = withSr->reports[0].blocks[0];
        CHECK(block.fractionLost == 0 && block.cumulativeLost == 25, "nothing was lost since, and 25 in all");
        const double delay = block.delaySinceLastSenderReport / 65536.0;
        CHECK(block.lastSenderReport == 0x03040506 && std::abs(delay - (third - second - 1.0)) < 0.001,
              "the sender's report and how long ago it came");
    }
    const auto status = session.status();
    CHECK(status.sender && status.sender->ssrc == 0x11223344 && status.sender->address == 9 &&
              status.sender->packets == 5 && status.members == 2,
          "its status has the sender");

    CHECK(nextReport(session, reception).first->reports[0].blocks.empty(), "no block if nothing came since");
    reception.received += 3;  // duplicates only
    const auto duplicates = nextReport(session, reception).first->reports[0].blocks;
    CHECK(duplicates.size() == 1 && duplicates[0].fractionLost == 0 && duplicates[0].cumulativeLost == 22,
          "duplicates lower the loss, and never make the fraction negative");
    const auto restarted = nextReport(session, RtpReception{0x11223344, 2, 10, 19, 5, 0}).first->reports[0].blocks;
    CHECK(restarted.size() == 1 && restarted[0].fractionLost == 128 && restarted[0].cumulativeLost == 5,
          "a restarted sender's loss starts over");
    const auto goneWrong =
        nextReport(session, RtpReception{0x11223344, 3, 0, 0xFFFFFFFFFFu, 1, 0}).first->reports[0].blocks;
    CHECK(goneWrong.size() == 1 && goneWrong[0].fractionLost == 255 && goneWrong[0].cumulativeLost == 0x7FFFFF,
          "a loss too large for its field stays at the most it holds");
}

void testAnswerAddress() {
    std::cout << "A unicast stream's reports go only to the host that sends its RTP" << std::endl;
    RtcpSession session = makeReceiverSession();
    const RtpReception reception{0x11223344, 1, 0, 99, 100, 0, 9};
    const auto hear = [&](const Bytes& packet, uint32_t address, double now) {
        session.onPacket(packet.data(), packet.size(), address, now, reception, 5005);
    };
    const auto goesTo = [&](double now, uint32_t address) {
        const auto to = session.answerTo(now, reception);
        return to && to->address == address && to->port == 5005;
    };
    CHECK(!session.answerTo(0.0, reception), "to nobody before a report of the sender");
    hear(kSenderReport, 8, 1.0);
    CHECK(!session.answerTo(1.0, reception), "a report from another address is not followed");
    hear(kSenderReport, 9, 2.0);
    CHECK(goesTo(2.0, 9), "one from the RTP's address is");
    hear(kSenderReport, 8, 3.0);
    CHECK(goesTo(3.0, 9), "and another address doesn't replace it");
    CHECK(!session.answerTo(3.0, std::nullopt), "nobody while nothing is received");
    auto moved = reception;
    moved.address = 8;
    CHECK(!session.answerTo(3.0, moved), "nor once the RTP comes from elsewhere");

    hear(kSenderReport + kName + kBye, 9, 4.0);
    CHECK(!session.answerTo(4.0, reception), "nobody after the sender's goodbye");
    hear(kSenderReport, 9, 5.0);
    CHECK(goesTo(29.0, 9), "24 s after its last report it is still answered");
    CHECK(!session.answerTo(31.0, reception), "after 26 s it is not");
}

void testSenderMoves() {
    std::cout << "A sender that goes on from a new address is followed, made-up packets are not" << std::endl;
    constexpr uint32_t kSsrc = 0x11223344;
    constexpr uint32_t kPerSecond = 250;  // 4 ms packets
    Reception stream;
    stream.stats.reset(kPerSecond);
    uint16_t sequence = 0;
    const auto send = [&](uint32_t address, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i, ++sequence) {
            stream.packet(sequence, sequence * 192u, sequence * 4.0, kSsrc, address);
        }
    };
    const auto address = [&] { return stream.stats.snapshot()->address; };
    RtcpSession session = makeReceiverSession();
    const auto isAnswered = [&](uint32_t from) {
        session.onPacket(kSenderReport.data(), kSenderReport.size(), from, 1.0, stream.stats.snapshot(), 5005);
        const auto to = session.answerTo(1.0, stream.stats.snapshot());
        return to && to->address == from;
    };

    send(9, 10);
    CHECK(address() == 9 && isAnswered(9), "the first address is used at once");
    send(7, 3);
    send(9, 1);
    CHECK(address() == 9, "a few packets from another address change nothing");
    for (uint32_t i = 0; i < 2 * kPerSecond; ++i) {
        send(7, 1);
        send(9, 1);
    }
    CHECK(address() == 9, "nor do many, mixed with the sender's own");
    send(7, kPerSecond - 1);
    send(8, kPerSecond - 1);
    CHECK(address() == 9, "nor two other addresses, each for less than a second");
    CHECK(!isAnswered(8), "whose reports are not followed");
    send(9, 1);

    const uint32_t restarts = stream.stats.snapshot()->restarts;
    send(7, kPerSecond - 1);
    CHECK(address() == 9, "just under a second from a new address is not enough");
    send(7, 1);
    CHECK(address() == 7 && stream.stats.snapshot()->restarts == restarts, "a second is, and the counts go on");
    CHECK(isAnswered(7), "and the reports follow");

    Reception forged;
    forged.stats.reset(kPerSecond);
    forged.packet(0, 0, 0, kSsrc, 66);
    forged.packet(1, 192, 4, kSsrc, 66);
    CHECK(forged.stats.snapshot()->address == 66, "made-up packets came first");
    for (uint16_t i = 2; i < 2 + kPerSecond; ++i) forged.packet(i, i * 192u, i * 4.0, kSsrc, 9);
    CHECK(forged.stats.snapshot()->address == 9, "the real sender replaces them after a second");
}

void testReportsNotSent() {
    std::cout << "A report that could not be sent doesn't count" << std::endl;
    RtcpSession session = makeReceiverSession();
    CHECK(nextReport(session, RtpReception{0x11223344, 1, 0, 99, 50, 0}).first->reports[0].blocks.size() == 1,
          "a report is made");
    session.notSent();
    CHECK(session.status().reportsSent == 0 && !session.leave({}), "it isn't counted, and there is no goodbye");
    const auto blocks = nextReport(session, RtpReception{0x11223344, 1, 0, 199, 150, 0}).first->reports[0].blocks;
    CHECK(blocks.size() == 1 && blocks[0].fractionLost == 64, "the next one covers the loss of both");
    CHECK(session.status().reportsSent == 1 && session.leave({}).has_value(), "and counts");
}

void testUnheardSender() {
    std::cout << "A sender that reports packets which never arrive is noticed" << std::endl;
    RtcpSession session = makeReceiverSession();
    const auto senderSays = [&](uint32_t packets, double now, const std::optional<RtpReception>& reception,
                                uint32_t ssrc = 0x11223344) {
        Rtcp::Report report = senderReport();
        report.ssrc = ssrc;
        report.sender->packets = packets;
        const Bytes packet = Rtcp::build(report, "abcd");
        session.onPacket(packet.data(), packet.size(), 9, now, reception);
    };
    senderSays(100, 1.0, std::nullopt);
    CHECK(session.status().unheardReports == 0 && !session.status().sender, "one report says nothing yet");
    senderSays(100, 2.0, std::nullopt);
    CHECK(session.status().unheardReports == 0, "nor does a sender that is paused");
    senderSays(5100, 7.0, std::nullopt);
    CHECK(session.status().unheardReports == 1 && session.status().sender, "it sent, and nothing came");
    RtpReception reception{0x11223344, 1, 0, 99, 100, 0};
    senderSays(10100, 12.0, reception);
    CHECK(session.status().unheardReports == 1, "something came");
    senderSays(1, 13.0, reception, 0x99);
    CHECK(session.status().sender->ssrc == 0x11223344, "another sender's report doesn't replace it");

    receive(session, reportFrom(3, 0x55667788, 64), 13.0);
    CHECK(session.status().receivers.empty() && session.status().lossReports == 0,
          "a receiver has no receivers of its own, whatever a packet says");
}

} // namespace

int main() {
    testBuild();
    testParse();
    testRefusesBadPackets();
    testNtpTimestamp();
    testInterval();
    testReconsideration();
    testSenderReports();
    testReportWithoutRtp();
    testReceiversAreHeard();
    testNetworkInputIsLimited();
    testReception();
    testReceiverReports();
    testAnswerAddress();
    testSenderMoves();
    testReportsNotSent();
    testUnheardSender();

    std::cout << "\nRTCP: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
