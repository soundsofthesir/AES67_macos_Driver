//
// TestRTPReceiver.cpp
// AES67 macOS Driver - Build #17
// Unit tests for RTP packet receiver
//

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
#include <initializer_list>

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

    // Set values
    packet.header.sequenceNumber = 1000;
    packet.header.timestamp = 48000;
    packet.header.ssrc = 0xABCDEF12;

    TEST_ASSERT(packet.header.sequenceNumber == 1000, "Sequence number should be set");
    TEST_ASSERT(packet.header.timestamp == 48000, "Timestamp should be set");
    TEST_ASSERT(packet.header.ssrc == 0xABCDEF12, "SSRC should be set");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testRTPHeaderSize() {
    std::cout << "Test: RTP header size... ";

    TEST_ASSERT(sizeof(RTPHeader) == 12, "RTP header must be exactly 12 bytes");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testSequenceNumberHandling() {
    std::cout << "Test: Sequence number handling... ";

    uint16_t seq = 0;

    // Normal increment
    for (int i = 0; i < 100; ++i) {
        TEST_ASSERT(seq == i, "Sequence should increment normally");
        seq++;
    }

    // Wrap-around
    seq = 65534;
    seq++;
    TEST_ASSERT(seq == 65535, "Sequence at boundary");
    seq++;
    TEST_ASSERT(seq == 0, "Sequence should wrap to 0");
    seq++;
    TEST_ASSERT(seq == 1, "Sequence should continue after wrap");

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

    // Verify round-trip (allow small tolerance)
    for (int i = 0; i < 4; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff < 0.01f, "L16 round-trip should preserve audio");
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

    // Verify round-trip (L24 has better precision)
    for (int i = 0; i < 4; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff < 0.001f, "L24 round-trip should preserve audio with high precision");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

//
// SDP Session Tests
//

bool testSDPSessionCreation() {
    std::cout << "Test: SDP session creation... ";

    SDPSession sdp;
    sdp.sessionName = "Test Stream";
    sdp.port = 5004;
    sdp.encoding = "L16";
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.connectionAddress = "239.1.1.1";
    sdp.ttl = 32;
    sdp.payloadType = PT_AES67_L16;

    TEST_ASSERT(sdp.sessionName == "Test Stream", "Session name should be set");
    TEST_ASSERT(sdp.port == 5004, "Port should be set");
    TEST_ASSERT(sdp.encoding == "L16", "Encoding should be set");
    TEST_ASSERT(sdp.sampleRate == 48000, "Sample rate should be set");
    TEST_ASSERT(sdp.numChannels == 2, "Channel count should be set");

    std::cout << "PASS" << std::endl;
    return true;
}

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

bool testChannelMappingCreation() {
    std::cout << "Test: Channel mapping creation... ";

    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = "Test Stream";
    mapping.streamChannelCount = 8;
    mapping.deviceChannelStart = 16;
    mapping.deviceChannelCount = 8;

    TEST_ASSERT(mapping.streamChannelCount == 8, "Stream channel count should be set");
    TEST_ASSERT(mapping.deviceChannelStart == 16, "Device start channel should be set");
    TEST_ASSERT(mapping.deviceChannelCount == 8, "Device channel count should be set");

    std::cout << "PASS" << std::endl;
    return true;
}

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
// Payload Size Tests
//

bool testPayloadSizeCalculations() {
    std::cout << "Test: Payload size calculations... ";

    // L16: 2 channels, 48 samples = 48 * 2 * 2 = 192 bytes
    size_t l16_2ch = 48 * 2 * 2;
    TEST_ASSERT(l16_2ch == 192, "L16 2ch 48 samples = 192 bytes");

    // L24: 2 channels, 48 samples = 48 * 2 * 3 = 288 bytes
    size_t l24_2ch = 48 * 2 * 3;
    TEST_ASSERT(l24_2ch == 288, "L24 2ch 48 samples = 288 bytes");

    // L16: 8 channels, 48 samples = 48 * 8 * 2 = 768 bytes
    size_t l16_8ch = 48 * 8 * 2;
    TEST_ASSERT(l16_8ch == 768, "L16 8ch 48 samples = 768 bytes");

    // L24: 8 channels, 48 samples = 48 * 8 * 3 = 1152 bytes
    size_t l24_8ch = 48 * 8 * 3;
    TEST_ASSERT(l24_8ch == 1152, "L24 8ch 48 samples = 1152 bytes");

    // Check against MTU (1500 bytes - 20 IP - 8 UDP - 12 RTP = 1460 bytes max payload)
    constexpr size_t MAX_PAYLOAD = 1460;
    TEST_ASSERT(l16_2ch < MAX_PAYLOAD, "L16 2ch payload should fit in MTU");
    TEST_ASSERT(l24_2ch < MAX_PAYLOAD, "L24 2ch payload should fit in MTU");
    TEST_ASSERT(l16_8ch < MAX_PAYLOAD, "L16 8ch payload should fit in MTU");
    TEST_ASSERT(l24_8ch < MAX_PAYLOAD, "L24 8ch payload should fit in MTU");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Timestamp Tests
//

bool testTimestampCalculation() {
    std::cout << "Test: RTP timestamp calculation... ";

    // At 48kHz, 1ms packet = 48 samples
    uint32_t samplesPerPacket = 48;
    uint32_t timestamp = 0;

    // First packet
    TEST_ASSERT(timestamp == 0, "Initial timestamp should be 0");

    // Advance by packet interval
    timestamp += samplesPerPacket;
    TEST_ASSERT(timestamp == 48, "Should advance by samples per packet");

    // Multiple packets
    for (int i = 0; i < 1000; ++i) {
        timestamp += samplesPerPacket;
    }
    TEST_ASSERT(timestamp == 48 * 1001, "Should accumulate correctly");

    // Test timestamp wrap (32-bit)
    uint32_t nearWrap = 0xFFFFFF00;
    nearWrap += 0x200;  // Will wrap
    TEST_ASSERT(nearWrap == 0x100, "Timestamp should wrap around");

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
    testSequenceNumberHandling();
    testParsePlainPacket();
    testParseCsrcs();
    testParseExtension();
    testParsePadding();
    testParseRejectsTruncated();
    std::cout << std::endl;

    std::cout << "Audio Codec Tests:" << std::endl;
    std::cout << "-----------------" << std::endl;
    testL16Encoding();
    testL24Encoding();
    std::cout << std::endl;

    std::cout << "SDP Session Tests:" << std::endl;
    std::cout << "-----------------" << std::endl;
    testSDPSessionCreation();
    testSDPSessionValidation();
    std::cout << std::endl;

    std::cout << "Channel Mapping Tests:" << std::endl;
    std::cout << "---------------------" << std::endl;
    testChannelMappingCreation();
    testChannelMappingValidation();
    std::cout << std::endl;

    std::cout << "Payload Size Tests:" << std::endl;
    std::cout << "------------------" << std::endl;
    testPayloadSizeCalculations();
    std::cout << std::endl;

    std::cout << "Timestamp Tests:" << std::endl;
    std::cout << "---------------" << std::endl;
    testTimestampCalculation();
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
