//
// TestRTPTransmitter.cpp
// AES67 macOS Driver - Build #17
// Unit tests for RTP packet transmitter
//

#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../Driver/SDPParser.h"
#include "../NetworkEngine/StreamChannelMapper.h"
#include "../NetworkEngine/RTP/CriticalWait.h"
#include "TestWait.h"
#include <sys/resource.h>
#include <iostream>
#include <cassert>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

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
// RTP Header Tests
//

bool testRTPHeaderInitialization() {
    std::cout << "Test: RTP header initialization... ";

    RTPPacket packet;

    // Default values
    TEST_ASSERT(packet.header.version == 2, "RTP version should be 2");
    TEST_ASSERT(packet.header.padding == 0, "Padding should be disabled by default");
    TEST_ASSERT(packet.header.extension == 0, "Extension should be disabled by default");
    TEST_ASSERT(packet.header.cc == 0, "CSRC count should be 0");
    TEST_ASSERT(packet.header.marker == 0, "Marker should be 0 by default");
    TEST_ASSERT(packet.header.payloadType == PT_AES67_L16, "Default payload should be L16");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testRTPHeaderNetworkByteOrder() {
    std::cout << "Test: RTP header network byte order conversion... ";

    RTPPacket packet;
    packet.header.sequenceNumber = 0x1234;
    packet.header.timestamp = 0x12345678;
    packet.header.ssrc = 0xABCDEF01;

    // Store original values
    uint16_t origSeq = packet.header.sequenceNumber;
    uint32_t origTs = packet.header.timestamp;
    uint32_t origSsrc = packet.header.ssrc;

    // Convert to network order
    packet.header.toNetworkOrder();

    // Most significant byte first in memory, whatever this machine's order
    uint8_t wire[sizeof(RTPHeader)];
    std::memcpy(wire, &packet.header, sizeof(wire));
    const uint8_t expected[10] = {0x12, 0x34, 0x12, 0x34, 0x56, 0x78, 0xAB, 0xCD, 0xEF, 0x01};
    TEST_ASSERT(std::memcmp(wire + 2, expected, sizeof(expected)) == 0, "Fields should be big-endian on the wire");

    packet.header.toHostOrder();

    TEST_ASSERT(packet.header.sequenceNumber == origSeq, "Sequence number round-trip");
    TEST_ASSERT(packet.header.timestamp == origTs, "Timestamp round-trip");
    TEST_ASSERT(packet.header.ssrc == origSsrc, "SSRC round-trip");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Audio Encoding Tests
//

bool testL16EncodingPrecision() {
    std::cout << "Test: L16 encoding precision... ";

    // Create test audio with various amplitudes
    float audio[8] = {
        0.0f, 0.25f, 0.5f, 0.75f,
        -0.25f, -0.5f, -0.75f, -1.0f
    };

    // Encode to L16
    uint8_t encoded[16];  // 8 samples * 2 bytes
    L16Codec::encode(audio, 8, encoded);

    // Decode back
    float decoded[8];
    L16Codec::decode(encoded, 16, decoded);

    // Verify round-trip
    for (int i = 0; i < 8; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff < 0.01f, "L16 round-trip precision");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

bool testL24EncodingPrecision() {
    std::cout << "Test: L24 encoding precision... ";

    // Create test audio with various amplitudes
    float audio[8] = {
        0.0f, 0.25f, 0.5f, 0.75f,
        -0.25f, -0.5f, -0.75f, -1.0f
    };

    // Encode to L24
    uint8_t encoded[24];  // 8 samples * 3 bytes
    L24Codec::encode(audio, 8, encoded);

    // Decode back
    float decoded[8];
    L24Codec::decode(encoded, 24, decoded);

    // Verify round-trip (L24 should have better precision than L16)
    for (int i = 0; i < 8; ++i) {
        float diff = std::abs(decoded[i] - audio[i]);
        TEST_ASSERT(diff < 0.001f, "L24 round-trip high precision");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

bool testNonFiniteSamples() {
    std::cout << "Test: NaN encodes as silence, infinities as full scale (#60)... ";

    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const float audio[6] = {nan, -nan, inf, -inf, 2.0f, -2.0f};
    uint8_t l16[12];
    uint8_t l24[18];
    L16Codec::encode(audio, 6, l16);
    L24Codec::encode(audio, 6, l24);

    const auto pcm16 = [&](int i) { return static_cast<int16_t>((l16[i * 2] << 8) | l16[i * 2 + 1]); };
    const auto pcm24 = [&](int i) {
        const uint32_t raw = (uint32_t(l24[i * 3]) << 24) | (uint32_t(l24[i * 3 + 1]) << 16) | (uint32_t(l24[i * 3 + 2]) << 8);
        return static_cast<int32_t>(raw) >> 8;
    };
    TEST_ASSERT(pcm16(0) == 0 && pcm16(1) == 0, "L16: NaN and -NaN should encode as 0");
    TEST_ASSERT(pcm24(0) == 0 && pcm24(1) == 0, "L24: NaN and -NaN should encode as 0");
    TEST_ASSERT(pcm16(2) == 32767 && pcm16(3) == -32767 && pcm16(4) == 32767 && pcm16(5) == -32767,
                "L16: infinities and +/-2.0 should clip to full scale");
    TEST_ASSERT(pcm24(2) == 8388607 && pcm24(3) == -8388607 && pcm24(4) == 8388607 && pcm24(5) == -8388607,
                "L24: infinities and +/-2.0 should clip to full scale");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// SDP Generation Tests
//

bool testSDPForTransmit() {
    std::cout << "Test: SDP session for transmission... ";

    // Create transmit SDP
    SDPSession sdp = SDPParser::createDefaultTxSession(
        "Test TX Stream",
        "192.168.1.100",    // Source IP
        "239.1.2.1",        // Multicast IP
        5004,               // Port
        8,                  // Channels
        48000,              // Sample rate
        "L24"               // Encoding
    );

    TEST_ASSERT(sdp.sessionName == "Test TX Stream", "Session name should be set");
    TEST_ASSERT(sdp.port == 5004, "Port should be set");
    TEST_ASSERT(sdp.encoding == "L24", "Encoding should be set");
    TEST_ASSERT(sdp.sampleRate == 48000, "Sample rate should be set");
    TEST_ASSERT(sdp.numChannels == 8, "Channel count should be set");
    TEST_ASSERT(sdp.connectionAddress == "239.1.2.1", "Multicast address should be set");
    TEST_ASSERT(sdp.originAddress == "192.168.1.100", "Source address should be set");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testSDPStringGeneration() {
    std::cout << "Test: SDP string generation... ";

    SDPSession sdp;
    sdp.sessionName = "Test Stream";
    sdp.port = 5004;
    sdp.encoding = "L16";
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.connectionAddress = "239.1.1.1";
    sdp.originAddress = "192.168.1.100";

    std::string sdpString = SDPParser::generate(sdp);

    TEST_ASSERT(!sdpString.empty(), "SDP string should not be empty");
    TEST_ASSERT(sdpString.find("v=0") == 0, "Should start with version");
    TEST_ASSERT(sdpString.find("s=Test Stream") != std::string::npos, "Should contain session name");
    TEST_ASSERT(sdpString.find("m=audio 5004") != std::string::npos, "Should contain media line");
    TEST_ASSERT(sdpString.find("c=IN IP4 239.1.1.1") != std::string::npos, "Should contain connection");

    std::cout << "PASS" << std::endl;
    return true;
}

//
// Critical wait (#201)
//

static uint64_t ticksFromNanos(uint64_t ns) {
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    return ns * tb.denom / tb.numer;
}

bool testCriticalWaitHonoursDeadline() {
    std::cout << "Test: critical wait returns at, not before, its deadline... ";
    CriticalWait wait;
    TEST_ASSERT(wait.usesKqueue(), "kqueue should be available");

    const uint64_t past = mach_absolute_time();
    wait.until(past - ticksFromNanos(1000000));
    TEST_ASSERT(mach_absolute_time() - past < ticksFromNanos(TestWait::timingLimit<uint64_t>(1000000, 20000000)),
                "A deadline already passed should return at once");

    for (int i = 0; i < 20; ++i) {
        const uint64_t deadline = mach_absolute_time() + ticksFromNanos(2000000);
        wait.until(deadline);
        TEST_ASSERT(mach_absolute_time() >= deadline, "Should not return before the deadline");
    }
    std::cout << "PASS" << std::endl;
    return true;
}

// Core Audio puts the driver's process in the background band while no
// client is running IO. There mach_wait_until was late by more than 2 ms on
// about 19 of 20 1 ms waits; the critical timer must stay close to on time.
bool testCriticalWaitInBackgroundBand() {
    std::cout << "Test: critical wait stays on time in the background band... ";
    TEST_ASSERT(setpriority(PRIO_DARWIN_THREAD, 0, PRIO_DARWIN_BG) == 0, "Should enter the background band");

    CriticalWait wait;
    constexpr int kWaits = 500;
    int late = 0;
    uint64_t deadline = mach_absolute_time();
    for (int i = 0; i < kWaits; ++i) {
        deadline += ticksFromNanos(1000000);
        wait.until(deadline);
        const uint64_t woke = mach_absolute_time();
        if (woke > deadline + ticksFromNanos(2000000)) {
            ++late;
            deadline = woke;  // a late wake starts a new schedule, like the transmitter
        }
    }
    setpriority(PRIO_DARWIN_THREAD, 0, 0);
    std::cout << "(" << late << "/" << kWaits << " late) ";
    TEST_ASSERT(late <= kWaits * TestWait::timingLimit(10, 30) / 100, "At most 10% of waits should be more than 2 ms late");
    std::cout << "PASS" << std::endl;
    return true;
}

//
// Main Test Runner
//

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "AES67 RTP Transmitter Unit Tests" << std::endl;
    std::cout << "========================================" << std::endl;
    std::cout << std::endl;

    std::cout << "RTP Header Tests:" << std::endl;
    std::cout << "----------------" << std::endl;
    testRTPHeaderInitialization();
    testRTPHeaderNetworkByteOrder();
    std::cout << std::endl;

    std::cout << "Audio Encoding Tests:" << std::endl;
    std::cout << "--------------------" << std::endl;
    testL16EncodingPrecision();
    testL24EncodingPrecision();
    testNonFiniteSamples();
    std::cout << std::endl;

    std::cout << "SDP Generation Tests:" << std::endl;
    std::cout << "--------------------" << std::endl;
    testSDPForTransmit();
    testSDPStringGeneration();
    std::cout << std::endl;

    std::cout << "Critical Wait Tests:" << std::endl;
    std::cout << "-------------------" << std::endl;
    testCriticalWaitHonoursDeadline();
    testCriticalWaitInBackgroundBand();
    std::cout << std::endl;

    std::cout << "========================================" << std::endl;
    std::cout << "Test Results:" << std::endl;
    std::cout << "  Passed: " << testsPassed << std::endl;
    std::cout << "  Failed: " << testsFailed << std::endl;
    std::cout << "========================================" << std::endl;

    return testsFailed == 0 ? 0 : 1;
}
