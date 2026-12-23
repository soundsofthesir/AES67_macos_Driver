//
// TestRTPReceiver.cpp
// AES67 macOS Driver - Build #17
// Unit tests for RTP packet receiver
//

#include "FakeInterfaces.h"
#include "RxTestSupport.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../NetworkEngine/RTP/RtpSequenceTracker.h"
#include "../NetworkEngine/RTP/TimingStats.h"
#include "../NetworkEngine/TroubleLog.h"
#include "../Driver/SDPParser.h"
#include "../NetworkEngine/StreamChannelMapper.h"
#include <iostream>
#include <cassert>
#include <vector>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>

// Takes the place of the system's: each call reads one RTP packet that was
// sent to this address. Linux has no IP_RECVDSTADDR to tell it.
static in_addr sentTo{};
extern "C" ssize_t recvmsg(int /*fd*/, struct msghdr* message, int /*flags*/) {
    const uint8_t packet[16] = {0x80, 97};
    std::memcpy(message->msg_iov[0].iov_base, packet, sizeof(packet));
    auto* control = reinterpret_cast<cmsghdr*>(message->msg_control);
    control->cmsg_level = IPPROTO_IP;
    control->cmsg_type = IP_RECVDSTADDR;
    control->cmsg_len = CMSG_LEN(sizeof(sentTo));
    std::memcpy(CMSG_DATA(control), &sentTo, sizeof(sentTo));
    message->msg_controllen = CMSG_SPACE(sizeof(sentTo));
    message->msg_flags = 0;
    return sizeof(packet);
}

using namespace AES67;
using namespace AES67::RTP;

// Test result counter
static int testsPassed = 0;
static int testsFailed = 0;

#define TEST_ASSERT(condition, message) \
    if (!(condition)) { \
        std::cerr << "FAIL: " << message << std::endl; \
        testsFailed++; \
        return false; \
    } else { \
        testsPassed++; \
    }

//
// Basic RTP Packet Tests
//

bool testRTPPacketStructure() {
    std::cout << "Test: RTP packet structure... ";

    RTPPacket packet;

    // Default values
    TEST_ASSERT(packet.header.version == 2, "RTP version should be 2");
    TEST_ASSERT(packet.header.padding == 0, "Padding should be disabled");
    TEST_ASSERT(packet.header.extension == 0, "Extension should be disabled");
    TEST_ASSERT(packet.header.cc == 0, "CSRC count should be 0");
    TEST_ASSERT(packet.header.marker == 0, "Marker should be 0");
    TEST_ASSERT(packet.header.payloadType == PT_AES67_L16, "Default payload should be L16");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testRTPHeaderSize() {
    std::cout << "Test: RTP header size... ";

    TEST_ASSERT(sizeof(RTPHeader) == 12, "RTP header must be exactly 12 bytes");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Destination Address Tests (#603)
//

/// Whether the socket takes a packet that was sent to `address`
static bool takes(RTPSocket& socket, const char* address) {
    inet_pton(AF_INET, address, &sentTo);
    RTPPacket packet;
    uint8_t buffer[64];
    return socket.receive(packet, buffer, sizeof(buffer)) > 0;
}

bool testUnicastSocketChecksTheDestination() {
    std::cout << "Test: a unicast socket can take only packets sent to its address... ";

    RTPSocket socket;
    TEST_ASSERT(socket.openReceiver("192.168.1.5", 0), "The socket should open");
    TEST_ASSERT(takes(socket, "192.168.1.5") && takes(socket, "10.0.0.5"), "At first it takes both");
    socket.setOnlyItsAddress(true);
    TEST_ASSERT(takes(socket, "192.168.1.5"), "Its own address still works");
    TEST_ASSERT(socket.sentElsewhere() == 0, "Nothing was dropped yet");
    TEST_ASSERT(!takes(socket, "10.0.0.5"), "A packet to another address of the Mac is not for it");
    TEST_ASSERT(socket.sentElsewhere() == 1, "It is counted");
    TEST_ASSERT(!takes(socket, "239.69.1.1"), "One to a group is dropped too");
    TEST_ASSERT(socket.sentElsewhere() == 1, "But not counted");
    socket.setOnlyItsAddress(false);
    TEST_ASSERT(takes(socket, "10.0.0.5"), "And it can take any again");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testUnicastStreamFollowsTheMacsAddresses() {
    std::cout << "Test: a unicast stream takes any address only while the Mac doesn't have its own... ";

    TestSupport::RxHarness harness;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = mapping.deviceChannelCount = 2;
    const auto receiverFor = [&](const char* address) {
        SDPSession sdp;
        sdp.sessionName = "Unicast";
        sdp.connectionAddress = address;
        sdp.port = 5004;
        sdp.numChannels = 2;
        return std::make_unique<RTPReceiver>(sdp, mapping, harness.context());
    };
    const auto receiver = receiverFor("192.168.1.5");
    const auto isStrict = [&](const std::vector<std::string>& macHas) {
        const TestSupport::FakeAddresses fake(macHas);
        receiver->checkAddress();
        return receiver->socket().onlyItsAddress();
    };
    TEST_ASSERT(isStrict({"10.0.0.5", "192.168.1.5"}), "Its address is there, though not the first");
    TEST_ASSERT(!isStrict({"10.0.0.5"}), "The cable is out: its address is gone");
    TEST_ASSERT(isStrict({"10.0.0.5", "192.168.1.5"}), "And back");
    TEST_ASSERT(!isStrict({"10.0.0.5", "192.168.1.9"}), "DHCP gave the Mac another");
    {
        const TestSupport::FailAddressLookup fails;
        TEST_ASSERT(!isStrict({"192.168.1.5"}), "A lookup that fails changes nothing while the address is away");
    }
    TEST_ASSERT(isStrict({"192.168.1.5"}), "The address is back once more");
    {
        const TestSupport::FailAddressLookup fails;
        TEST_ASSERT(isStrict({}), "Nor does it mean that the address is gone");
    }
    TEST_ASSERT(!isStrict({}), "No address at all");
    {
        const TestSupport::FakeAddresses fake({"192.168.1.5"}, "192.168.1.255");
        const auto broadcast = receiverFor("192.168.1.255");
        broadcast->checkAddress();
        TEST_ASSERT(broadcast->socket().onlyItsAddress(), "The network's broadcast address is not a missing one");
    }

    const TestSupport::FakeAddresses fake({"127.0.0.1"});
    const auto loopback = receiverFor("127.0.0.1");
    loopback->checkAddress();
    TEST_ASSERT(loopback->socket().onlyItsAddress(), "Loopback is an address as any other");
    const auto any = receiverFor("0.0.0.0");
    any->checkAddress();
    TEST_ASSERT(!any->socket().onlyItsAddress(), "0.0.0.0 takes any");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Audio Codec Tests
//

bool testL16Encoding() {
    std::cout << "Test: L16 audio encoding/decoding... ";

    // Create test audio: 4 samples
    float audio[4] = {0.5f, -0.5f, 1.0f, -1.0f};

    // Encode to L16
    uint8_t encoded[8];  // 4 samples * 2 bytes
    L16Codec::encode(audio, 4, encoded);

    // Decode back
    float decoded[4];
    L16Codec::decode(encoded, 8, decoded);

    // At most one step, which only +1.0 reaches: it has no code (#136)
    for (int i = 0; i < 4; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff <= 1.0f / 32768.0f, "L16 round-trip should be within one step");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

bool testL24Encoding() {
    std::cout << "Test: L24 audio encoding/decoding... ";

    // Create test audio: 4 samples
    float audio[4] = {0.5f, -0.5f, 1.0f, -1.0f};

    // Encode to L24
    uint8_t encoded[12];  // 4 samples * 3 bytes
    L24Codec::encode(audio, 4, encoded);

    // Decode back
    float decoded[4];
    L24Codec::decode(encoded, 12, decoded);

    // At most one step, as for L16
    for (int i = 0; i < 4; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff <= 1.0f / 8388608.0f, "L24 round-trip should be within one step");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

//
// SDP Session Tests
//

bool testSDPSessionValidation() {
    std::cout << "Test: SDP session validation... ";

    // Create valid SDP
    SDPSession validSDP;
    validSDP.sessionName = "Valid Stream";
    validSDP.port = 5004;
    validSDP.encoding = "L24";
    validSDP.sampleRate = 48000;
    validSDP.numChannels = 8;
    validSDP.connectionAddress = "239.1.1.1";

    bool isValid = validSDP.isValid();
    TEST_ASSERT(isValid, "Valid SDP should pass validation");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Channel Mapping Tests
//

bool testChannelMappingValidation() {
    std::cout << "Test: Channel mapping validation... ";

    ChannelMapping validMapping;
    validMapping.streamID = StreamID::generate();
    validMapping.streamName = "Valid Mapping";
    validMapping.streamChannelCount = 4;
    validMapping.deviceChannelStart = 0;
    validMapping.deviceChannelCount = 4;

    bool isValid = validMapping.isValid();
    TEST_ASSERT(isValid, "Valid mapping should pass validation");

    // Invalid mapping (device channels out of range)
    ChannelMapping invalidMapping;
    invalidMapping.streamID = StreamID::generate();
    invalidMapping.streamName = "Invalid Mapping";
    invalidMapping.streamChannelCount = 4;
    invalidMapping.deviceChannelStart = 126;  // Would go to channel 130 (out of range)
    invalidMapping.deviceChannelCount = 4;

    bool isInvalid = !invalidMapping.isValid();
    TEST_ASSERT(isInvalid, "Out-of-range mapping should fail validation");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Packet Parsing Tests (#46)
//

// Fixed header with the given first byte, seq 0x1234, ts 0x01020304,
// SSRC 0xAABBCCDD, PT 97 with the marker set
static std::vector<uint8_t> rtpHeader(uint8_t firstByte) {
    return {firstByte, 0x80 | 97, 0x12, 0x34, 0x01, 0x02, 0x03, 0x04, 0xAA, 0xBB, 0xCC, 0xDD};
}

static const std::vector<uint8_t> kPayload = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};

static bool payloadIs(const RTPPacket& packet, const std::vector<uint8_t>& expected) {
    return packet.payloadSize == expected.size() &&
           std::equal(expected.begin(), expected.end(), packet.payload);
}

bool testParsePlainPacket() {
    std::cout << "Test: parse plain packet... ";

    auto data = rtpHeader(0x80);
    data.insert(data.end(), kPayload.begin(), kPayload.end());
    RTPPacket packet;
    TEST_ASSERT(parsePacket(data.data(), data.size(), packet), "Plain packet should parse");
    TEST_ASSERT(packet.header.version == 2, "Version should be 2");
    TEST_ASSERT(packet.header.marker == 1, "Marker should be set");
    TEST_ASSERT(packet.header.payloadType == 97, "Payload type should be 97");
    TEST_ASSERT(packet.header.sequenceNumber == 0x1234, "Sequence number in host order");
    TEST_ASSERT(packet.header.timestamp == 0x01020304, "Timestamp in host order");
    TEST_ASSERT(packet.header.ssrc == 0xAABBCCDD, "SSRC in host order");
    TEST_ASSERT(payloadIs(packet, kPayload), "Payload should start at byte 12");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testParseCsrcs() {
    std::cout << "Test: parse packet with CSRCs... ";

    auto data = rtpHeader(0x82);  // CC = 2
    data.insert(data.end(), 8, 0xEE);
    data.insert(data.end(), kPayload.begin(), kPayload.end());
    RTPPacket packet;
    TEST_ASSERT(parsePacket(data.data(), data.size(), packet), "Packet with CSRCs should parse");
    TEST_ASSERT(payloadIs(packet, kPayload), "Payload should start after the CSRCs");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testParseExtension() {
    std::cout << "Test: parse packet with header extension... ";

    auto data = rtpHeader(0x91);  // X set, CC = 1
    data.insert(data.end(), 4, 0xEE);                       // CSRC
    data.insert(data.end(), {0xBE, 0xDE, 0x00, 0x02});      // profile, 2 words
    data.insert(data.end(), 8, 0xEE);                       // extension data
    data.insert(data.end(), kPayload.begin(), kPayload.end());
    RTPPacket packet;
    TEST_ASSERT(parsePacket(data.data(), data.size(), packet), "Packet with extension should parse");
    TEST_ASSERT(payloadIs(packet, kPayload), "Payload should start after the extension");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testParsePadding() {
    std::cout << "Test: parse packet with padding... ";

    auto data = rtpHeader(0xA0);  // P set
    data.insert(data.end(), kPayload.begin(), kPayload.end());
    data.insert(data.end(), {0x00, 0x00, 0x03});  // 3 padding bytes, count last
    RTPPacket packet;
    TEST_ASSERT(parsePacket(data.data(), data.size(), packet), "Padded packet should parse");
    TEST_ASSERT(payloadIs(packet, kPayload), "Padding should be stripped");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testParseRejectsTruncated() {
    std::cout << "Test: parse rejects truncated packets... ";

    RTPPacket packet;
    auto shortHeader = rtpHeader(0x80);
    TEST_ASSERT(!parsePacket(shortHeader.data(), 11, packet), "11 bytes is not a header");

    auto csrcs = rtpHeader(0x8F);  // CC = 15 needs 60 more bytes
    csrcs.insert(csrcs.end(), 56, 0xEE);
    TEST_ASSERT(!parsePacket(csrcs.data(), csrcs.size(), packet), "Missing CSRCs should be refused");

    auto noExtHeader = rtpHeader(0x90);
    noExtHeader.insert(noExtHeader.end(), {0xBE, 0xDE});
    TEST_ASSERT(!parsePacket(noExtHeader.data(), noExtHeader.size(), packet),
                "Cut extension header should be refused");

    auto longExt = rtpHeader(0x90);
    longExt.insert(longExt.end(), {0xBE, 0xDE, 0xFF, 0xFF});
    longExt.insert(longExt.end(), kPayload.begin(), kPayload.end());
    TEST_ASSERT(!parsePacket(longExt.data(), longExt.size(), packet),
                "Extension longer than the packet should be refused");

    auto zeroPad = rtpHeader(0xA0);
    zeroPad.insert(zeroPad.end(), kPayload.begin(), kPayload.end());
    zeroPad.push_back(0x00);
    TEST_ASSERT(!parsePacket(zeroPad.data(), zeroPad.size(), packet), "Padding count 0 should be refused");

    auto bigPad = rtpHeader(0xA0);
    bigPad.insert(bigPad.end(), {0x00, 0x00, 0x09});  // 9 > 3 bytes after the header
    TEST_ASSERT(!parsePacket(bigPad.data(), bigPad.size(), packet),
                "Padding past the header should be refused");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Main Test Runner
//

//
// Sequence tracking (#155)
//

namespace {
struct LossCount {
    int64_t lost{0};
    int outOfOrder{0};
};

LossCount feed(RtpSequenceTracker& tracker, std::initializer_list<uint16_t> sequences, uint32_t ssrc = 1) {
    LossCount count;
    for (const uint16_t sequence : sequences) {
        const auto update = tracker.onPacket(ssrc, sequence);
        count.lost += update.lostDelta;
        count.outOfOrder += update.outOfOrder ? 1 : 0;
    }
    return count;
}
} // namespace

bool testSequenceTrackerReorder() {
    std::cout << "Test: Sequence tracker counts a swapped pair as no loss... ";
    RtpSequenceTracker tracker;
    auto count = feed(tracker, {10, 11, 13, 12, 14});
    TEST_ASSERT(count.lost == 0, "A swapped pair loses nothing (got " << count.lost << ")");
    TEST_ASSERT(count.outOfOrder == 1, "Only the late half of the pair is out of order");

    // One real loss next to a reorder is one loss, not three
    RtpSequenceTracker withLoss;
    count = feed(withLoss, {0, 1, 3, 2, 5, 6});
    TEST_ASSERT(count.lost == 1, "Only packet 4 is lost (got " << count.lost << ")");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceTrackerDuplicate() {
    std::cout << "Test: Sequence tracker ignores duplicates... ";
    RtpSequenceTracker tracker;
    auto count = feed(tracker, {5, 6, 6, 7, 5, 8});
    TEST_ASSERT(count.lost == 0, "Duplicates lose nothing (got " << count.lost << ")");
    TEST_ASSERT(count.outOfOrder == 2, "Both duplicates are out of order");

    // A duplicate of a lost packet's neighbour must not cancel the loss
    RtpSequenceTracker withLoss;
    count = feed(withLoss, {0, 2, 2, 0, 3});
    TEST_ASSERT(count.lost == 1, "Packet 1 is still lost (got " << count.lost << ")");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceTrackerLate() {
    std::cout << "Test: Sequence tracker takes a late packet off the loss count... ";
    RtpSequenceTracker tracker;
    auto count = feed(tracker, {0, 1, 3, 4, 5});
    TEST_ASSERT(count.lost == 1, "Packet 2 counts as lost once passed");
    count = feed(tracker, {2, 2, 6});
    TEST_ASSERT(count.lost == -1, "Packet 2 arriving late recovers it, once");

    // Beyond the 64-packet window a late packet changes nothing
    RtpSequenceTracker far;
    feed(far, {100});
    count = feed(far, {102});
    TEST_ASSERT(count.lost == 1, "Packet 101 is lost");
    for (uint16_t s = 103; s < 103 + 64; ++s) {
        feed(far, {s});
    }
    count = feed(far, {101});
    TEST_ASSERT(count.lost == 0 && count.outOfOrder == 1, "A packet older than the window stays lost");

    // Packets from before the first one received were never expected
    RtpSequenceTracker first;
    count = feed(first, {50, 48, 49, 51});
    TEST_ASSERT(count.lost == 0, "Packets before the first are not loss (got " << count.lost << ")");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceTrackerWrap() {
    std::cout << "Test: Sequence tracker across the 16-bit wrap... ";
    RtpSequenceTracker tracker;
    auto count = feed(tracker, {65533, 65534, 0, 65535, 1, 3});
    TEST_ASSERT(count.lost == 1, "Only packet 2 is lost across the wrap (got " << count.lost << ")");
    TEST_ASSERT(count.outOfOrder == 1, "65535 after 0 is out of order");

    tracker.reset();
    count = feed(tracker, {7, 9});
    TEST_ASSERT(count.lost == 1, "After a reset tracking starts again from the next packet");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceTrackerSenderRestart() {
    std::cout << "Test: Sequence tracker resyncs after a sender restart... ";
    // Back 10000: the restarted sender's own loss still counts, the jump does not
    RtpSequenceTracker backward;
    feed(backward, {20000, 20001, 20002});
    auto count = feed(backward, {10000, 10001, 10003, 10004});
    TEST_ASSERT(count.lost == 1, "Only 10002 is lost after a backward restart (got " << count.lost << ")");
    TEST_ASSERT(count.outOfOrder == 0, "The restarted sequence is in order (got " << count.outOfOrder << ")");

    // Forward 5000: no phantom loss for the skipped range
    RtpSequenceTracker forward;
    feed(forward, {0, 1, 2});
    count = feed(forward, {5000, 5001, 5002, 5004});
    TEST_ASSERT(count.lost == 1, "Only 5003 is lost after a forward jump (got " << count.lost << ")");

    // A single stray packet far away neither restarts tracking nor counts as loss
    RtpSequenceTracker stray;
    count = feed(stray, {0, 1, 30000, 2, 3, 31000, 4});
    TEST_ASSERT(count.lost == 0, "A stray packet is not loss (got " << count.lost << ")");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceTrackerSourceChange() {
    std::cout << "Test: Sequence tracker counts one source at a time... ";
    // A new source whose sequence starts close enough ahead to look like loss
    RtpSequenceTracker replaced;
    feed(replaced, {0, 1, 2}, 1);
    auto count = feed(replaced, {500, 501, 502, 504}, 2);
    TEST_ASSERT(count.lost == 1, "Only the new source's own 503 is lost (got " << count.lost << ")");

    // A second sender on the group: its packets neither add loss nor hide it
    RtpSequenceTracker shared;
    count = {};
    for (uint16_t s = 0; s < 10; ++s) {
        if (s != 5) count.lost += feed(shared, {s}, 1).lost;
        if (s != 5) count.lost += feed(shared, {static_cast<uint16_t>(700 + 2 * s)}, 2).lost;
    }
    TEST_ASSERT(count.lost == 1, "Only the stream's own packet 5 is lost (got " << count.lost << ")");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testTimingStatsSeconds() {
    std::cout << "Test: Packet timing is reported for each second... ";
    const uint64_t second = HostTimebase::current().nanosToTicks(1000000000);
    TimingStats timing;
    timing.begin(1000);
    timing.add(2.0);
    timing.add(-1.0);
    timing.add(5.0);
    timing.advance(1000 + second - 1);
    TEST_ASSERT(!timing.lastSecond(), "Nothing is reported before the second is over");
    timing.advance(1000 + second);
    const auto first = timing.lastSecond();
    TEST_ASSERT(first && first->range.smallest == -1.0f && first->range.largest == 5.0f && first->mean == 2.0f,
                "The first second is -1 to 5 ms, mean 2");
    timing.add(3.0);
    TEST_ASSERT(timing.lastSecond()->range.largest == 5.0f, "It stands until the next one is over");
    timing.advance(1000 + 2 * second);
    const auto next = timing.lastSecond();
    TEST_ASSERT(next && next->range.smallest == 3.0f && next->range.largest == 3.0f && next->mean == 3.0f,
                "The next second has only its own packet");
    timing.advance(1000 + 3 * second);
    TEST_ASSERT(!timing.lastSecond(), "A second without packets has nothing to report");

    const TimingRange taken = timing.take();
    TEST_ASSERT(taken.smallest == -1.0f && taken.largest == 5.0f, "The log gets everything since it last asked");
    TEST_ASSERT(timing.take().empty(), "and only once");
    timing.add(4.0);
    timing.begin(1000 + 4 * second);
    TEST_ASSERT(timing.take().empty() && !timing.lastSecond(), "A restart forgets the last run");
    std::cout << "PASS" << std::endl;
    return true;
}

bool testTroubleLogTiming() {
    std::cout << "Test: Trouble is logged at once, then at most once a minute... ";
    TroubleLog<2> log;
    const std::chrono::steady_clock::time_point start{std::chrono::hours(1)};
    const auto at = [&](int seconds) { return start + std::chrono::seconds(seconds); };

    TEST_ASSERT(!log.isDue({0, 0}, at(0)), "A stream without trouble logs nothing");
    TEST_ASSERT(log.isDue({0, 1}, at(1)), "The first trouble is logged at once");
    TEST_ASSERT(!log.isDue({5, 1}, at(2)), "More of it within a minute waits");
    TEST_ASSERT(log.isDue({5, 1}, at(61)), "and is logged once the minute is over");
    TEST_ASSERT(!log.isDue({5, 1}, at(200)), "Counters that stand still are not logged again");
    TEST_ASSERT(!log.isDue({4, 1}, at(201)), "nor one that goes down");
    TEST_ASSERT(log.isDue({4, 2}, at(202)), "but new trouble is");
    TEST_ASSERT(!log.isDue({0, 0}, at(300)), "A restarted stream has no trouble yet");
    TEST_ASSERT(log.isDue({1, 0}, at(301)), "and its first is logged, however little it is");
    std::cout << "PASS" << std::endl;
    return true;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "AES67 RTP Receiver Unit Tests" << std::endl;
    std::cout << "========================================" << std::endl;
    std::cout << std::endl;

    std::cout << "RTP Packet Tests:" << std::endl;
    std::cout << "----------------" << std::endl;
    testRTPPacketStructure();
    testRTPHeaderSize();
    testParsePlainPacket();
    testParseCsrcs();
    testParseExtension();
    testParsePadding();
    testParseRejectsTruncated();
    std::cout << std::endl;

    std::cout << "Destination Address Tests:" << std::endl;
    std::cout << "-------------------------" << std::endl;
    testUnicastSocketChecksTheDestination();
    testUnicastStreamFollowsTheMacsAddresses();
    std::cout << std::endl;

    std::cout << "Audio Codec Tests:" << std::endl;
    std::cout << "-----------------" << std::endl;
    testL16Encoding();
    testL24Encoding();
    std::cout << std::endl;

    std::cout << "SDP Session Tests:" << std::endl;
    std::cout << "-----------------" << std::endl;
    testSDPSessionValidation();
    std::cout << std::endl;

    std::cout << "Channel Mapping Tests:" << std::endl;
    std::cout << "---------------------" << std::endl;
    testChannelMappingValidation();
    std::cout << std::endl;

    std::cout << "Sequence Tracking Tests:" << std::endl;
    std::cout << "-----------------------" << std::endl;
    testSequenceTrackerReorder();
    testSequenceTrackerDuplicate();
    testSequenceTrackerLate();
    testSequenceTrackerWrap();
    testSequenceTrackerSenderRestart();
    testSequenceTrackerSourceChange();
    std::cout << std::endl;

    std::cout << "Packet Timing Tests:" << std::endl;
    std::cout << "-------------------" << std::endl;
    testTimingStatsSeconds();
    std::cout << std::endl;

    std::cout << "Trouble Log Tests:" << std::endl;
    std::cout << "-----------------" << std::endl;
    testTroubleLogTiming();
    std::cout << std::endl;

    std::cout << "========================================" << std::endl;
    std::cout << "Test Results:" << std::endl;
    std::cout << "  Passed: " << testsPassed << std::endl;
    std::cout << "  Failed: " << testsFailed << std::endl;
    std::cout << "========================================" << std::endl;

    return testsFailed == 0 ? 0 : 1;
}
