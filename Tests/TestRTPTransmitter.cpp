//
// TestRTPTransmitter.cpp
// AES67 macOS Driver - Build #17
// Unit tests for RTP packet transmitter
//

#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../Driver/SDPParser.h"
#include "../NetworkEngine/StreamChannelMapper.h"
#include "../NetworkEngine/RTP/CriticalWait.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Clock/MediaClock.h"
#ifdef __APPLE__
#include "NoticeCount.h"
#endif
#include "SocketFaults.h"
#include "TestSkip.h"
#include "TestWait.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>
#include <cerrno>
#include <sys/resource.h>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <cassert>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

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
    TEST_ASSERT(pcm16(2) == 32767 && pcm16(3) == -32768 && pcm16(4) == 32767 && pcm16(5) == -32768,
                "L16: infinities and +/-2.0 should clip to full scale");
    TEST_ASSERT(pcm24(2) == 8388607 && pcm24(3) == -8388608 && pcm24(4) == 8388607 && pcm24(5) == -8388608,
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

#ifdef __APPLE__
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
#endif  // __APPLE__

//
// Sending Tests (#154)
//

// A UDP socket on a free loopback port, to send to
class LoopbackPort {
public:
    LoopbackPort() {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        if (bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
            port_ = ntohs(address.sin_port);
        }
    }
    ~LoopbackPort() { ::close(fd_); }
    LoopbackPort(const LoopbackPort&) = delete;
    LoopbackPort& operator=(const LoopbackPort&) = delete;
    uint16_t port() const { return port_; }
    /// The next packet waiting, without blocking: its size, or -1
    ssize_t read(uint8_t* buffer, size_t size) { return recv(fd_, buffer, size, MSG_DONTWAIT); }

private:
    int fd_{socket(AF_INET, SOCK_DGRAM, 0)};
    uint16_t port_{0};
};

bool testSendNeverBlocksAndRetriesALittle() {
    std::cout << "Test: Sending does not block, and retries EINTR and EAGAIN a few times... ";

    LoopbackPort destination;
    TEST_ASSERT(destination.port() != 0, "A loopback port should be free");
    RTPSocket sender;
    TEST_ASSERT(sender.openTransmitter("127.0.0.1", destination.port()), "The transmitter should open");
    TEST_ASSERT((fcntl(sender.getFd(), F_GETFL, 0) & O_NONBLOCK) != 0, "The send socket should be non-blocking");

    uint8_t payload[4] = {1, 2, 3, 4};
    RTPPacket packet;
    packet.payload = payload;
    packet.payloadSize = sizeof(payload);
    const auto whole = static_cast<ssize_t>(sizeof(RTPHeader) + sizeof(payload));

    for (const int error : {EINTR, EAGAIN}) {
        TestSupport::failSends(RTPSocket::kSendAttempts - 1, error);
        TEST_ASSERT(sender.send(packet) == whole, "The last attempt should send the packet (errno " << error << ")");
        TEST_ASSERT(TestSupport::sendCalls == RTPSocket::kSendAttempts, "After the failed ones");

        TestSupport::failSends(1000, error);
        const ssize_t sent = sender.send(packet);
        const int reported = errno;
        TEST_ASSERT(sent == -1 && reported == error, "It should give up (errno " << reported << ")");
        TEST_ASSERT(TestSupport::sendCalls == RTPSocket::kSendAttempts,
                    "After " << RTPSocket::kSendAttempts << " attempts, not " << TestSupport::sendCalls);
    }

    TestSupport::failSends(1000, EHOSTUNREACH);
    TEST_ASSERT(sender.send(packet) == -1 && TestSupport::sendCalls == 1, "Other errors are not retried");
    TestSupport::failSends(0, 0);

    std::cout << "PASS" << std::endl;
    return true;
}

bool testDroppedPacketsAreCounted() {
    std::cout << "Test: Packets the full send buffer drops are counted, with the reason... ";

    LoopbackPort destination;
    TEST_ASSERT(destination.port() != 0, "A loopback port should be free");
    MediaClock clock;
    clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()));
    TxRouting routing;
    SDPSession sdp;
    sdp.sessionName = "Full buffer";
    sdp.connectionAddress = "127.0.0.1";
    sdp.port = destination.port();
    sdp.encoding = "L16";
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.payloadType = PT_AES67_L16;
    sdp.ptime = 1;
    sdp.framecount = 48;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = 2;
    mapping.deviceChannelCount = 2;

    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing});
    TestSupport::failSends(1000000, EAGAIN);
    const bool started = transmitter.start();
    const bool dropped = started && TestWait::waitUntil([&] { return transmitter.getStatistics().sendErrors >= 5; });
    transmitter.stop();
    TestSupport::failSends(0, 0);

    TEST_ASSERT(started, "The transmitter should start");
    TEST_ASSERT(dropped, "Each dropped packet should count (got " << transmitter.getStatistics().sendErrors << ")");
    TEST_ASSERT(transmitter.getStatistics().packetsSent == 0, "And not as sent");
    TEST_ASSERT(transmitter.getTransmitStatistics().lastSendError == EAGAIN, "With the reason of the last one");

    std::cout << "PASS" << std::endl;
    return true;
}

// A sample tells its media position by its 16-bit code: 1 to 32767, over and
// over. Never 0, which is silence.
constexpr int64_t kCodes = 32767;
int32_t codeAt(int64_t position) { return 1 + static_cast<int32_t>(position % kCodes); }

// #536: each sample in the packets, for one format. Channel 0 has the code of
// its position, channel 1 the same below zero. A busy machine doesn't fail it: a
// sample written too late may go out as silence, a held-up transmitter may skip
// packets, and only one packet in 200 ms has to leave at its time.
// #172: with a trim the output is written that much louder or quieter, so the
// packets must hold the same codes.
bool testSentSamples(const char* encoding, uint32_t sampleRate, double ptime, double trimDb = 0.0,
                     float outputLevel = 1.0f) {
    std::cout << "Test: " << encoding << " at " << sampleRate << " Hz, " << ptime << " ms, trim " << trimDb
              << " dB: the samples sent... ";

    LoopbackPort destination;
    TEST_ASSERT(destination.port() != 0, "A loopback port should be free");
    MediaClock clock;
    clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(sampleRate, 1.0, HostTimebase::current()));
    TxRouting routing;
    SDPSession sdp;
    sdp.sessionName = "Sent samples";
    sdp.connectionAddress = "127.0.0.1";
    sdp.port = destination.port();
    sdp.encoding = encoding;
    sdp.sampleRate = sampleRate;
    sdp.numChannels = 2;
    sdp.ptime = ptime;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = 2;
    mapping.deviceChannelStart = 8;
    mapping.deviceChannelCount = 2;
    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing}, "", kDscpRtp, trimDb);
    const int64_t frames = transmitter.framesPerPacket();
    const int bytes = std::string(encoding) == "L16" ? 2 : 3;
    TEST_ASSERT(transmitter.start(), "The transmitter should start");

    const auto now = [&] { return clock.snapshot().sampleAt(hostTimeNow()); };
    constexpr int64_t kBlock = 256;
    constexpr int64_t kAhead = 8192;  // half the send buffer
    constexpr size_t kDeviceChannels = TxRouting::kDeviceChannels;
    std::vector<float> mix(kBlock * kDeviceChannels);
    int64_t written = now() + sampleRate / 100;
    bool writtenLate = false;

    constexpr int kWanted = 200;    // packets, and more if they don't last kMeasured
    constexpr int kSettling = 100;  // the packets before soonest is measured
    const int64_t kMeasured = sampleRate / 5;  // 200 ms of audio, well above a hold of the threads (64 ms seen)
    int64_t measuredFrom = 0;
    bool done = false;
    int whole = 0;    // packets with every sample in place
    int silent = 0;   // packets with silence in them, after the first whole one
    int wrong = 0;    // samples that are neither right nor silence
    int badSize = 0;
    int jumps = 0;    // timestamps that don't go on where the packet before ended
    int early = 0;    // packets sent before their last sample's time
    int64_t soonest = INT64_MAX;  // least time from there to the read, after kSettling
    uint32_t firstTimestamp = 0;
    int64_t firstCode = 0;
    uint32_t lastTimestamp = 0;
    uint16_t lastSequence = 0;
    uint8_t packet[2048];
    TestWait::waitUntil([&] {
        for (; written < now() + kAhead; written += kBlock) {
            for (int64_t f = 0; f < kBlock; ++f) {
                const float value = static_cast<float>(codeAt(written + f)) / 32768.0f * outputLevel;
                mix[static_cast<size_t>(f) * kDeviceChannels + 8] = value;
                mix[static_cast<size_t>(f) * kDeviceChannels + 9] = -value;
            }
            routing.read([&](const TxRouting::Route& route) {
                route.buffer->write(written, kBlock, mix.data(), kDeviceChannels, route.deviceChannelStart);
            });
            writtenLate = writtenLate || written < now() + frames;
        }
        for (ssize_t size; !done && (size = destination.read(packet, sizeof(packet))) >= 0;) {
            if (size != 12 + frames * 2 * bytes) {
                ++badSize;
                continue;
            }
            const auto sample = [&](int64_t frame, int channel) {
                const uint8_t* p = packet + 12 + (frame * 2 + channel) * bytes;
                const auto code = static_cast<int16_t>(static_cast<uint16_t>(p[0] << 8 | p[1]));
                return bytes == 3 && p[2] != 0 ? INT32_MAX : static_cast<int32_t>(code);  // L24 has 8 bits more, all 0
            };
            const auto sequence = static_cast<uint16_t>(packet[2] << 8 | packet[3]);
            const uint32_t timestamp = uint32_t{packet[4]} << 24 | uint32_t{packet[5]} << 16 |
                                       uint32_t{packet[6]} << 8 | uint32_t{packet[7]};
            if (whole == 0) {
                if (sample(0, 0) == 0) continue;  // from before the first write
                firstTimestamp = timestamp;
                firstCode = sample(0, 0) - 1;
            }
            if (whole > 0 && static_cast<uint16_t>(sequence - lastSequence) == 1 &&
                timestamp - lastTimestamp != static_cast<uint32_t>(frames)) {
                ++jumps;
            }
            lastSequence = sequence;
            lastTimestamp = timestamp;
            // The timestamps say where in the audio each packet is
            const int64_t at = firstCode + static_cast<int32_t>(timestamp - firstTimestamp);
            int right = 0;
            for (int64_t f = 0; f < frames; ++f) {
                const int32_t left = sample(f, 0);
                const int32_t other = sample(f, 1);
                if (left == codeAt(at + f) && other == -left) {
                    ++right;
                } else if (left != 0 || other != 0) {
                    ++wrong;
                }
            }
            if (right < frames) {
                if (whole > 0) ++silent;
                continue;
            }
            ++whole;
            // The latest position with this code: how long ago was it sent?
            const int64_t readAt = now();
            const int64_t position = readAt - ((readAt - at) % kCodes + kCodes) % kCodes;
            const int64_t since = readAt - (position + frames);
            if (since < -(static_cast<int64_t>(sampleRate) / 10000 + 1)) ++early;  // it may wake 100 us early
            if (whole == kSettling) measuredFrom = at + frames;
            if (whole > kSettling) soonest = std::min(soonest, since);
            done = whole >= kWanted && at + frames - measuredFrom >= kMeasured;
        }
        writtenLate = writtenLate || written < now() + frames;  // held up while it read
        return done || wrong > 0 || badSize > 0;
    }, std::chrono::seconds(10));
    transmitter.stop();

    TEST_ASSERT(badSize == 0, "Each packet should hold " << frames << " frames of 2 channels in " << bytes << " bytes");
    TEST_ASSERT(wrong == 0, wrong << " samples are not the ones written for their position");
    TEST_ASSERT(done, "At least " << kWanted << " packets should carry the audio, over 200 ms (got " << whole
                                  << ", and " << silent << " with silence)");
    TEST_ASSERT(silent == 0 || writtenLate, silent << " packets had silence, though all audio was written in time");
    TEST_ASSERT(jumps == 0 || transmitter.getTransmitStatistics().packetsSkipped > 0,
                jumps << " timestamps jumped, though no packet was skipped");
    TEST_ASSERT(early == 0, early << " packets left before their last sample's time");
    // The least over 200 ms of packets, so a hold-up of some of them doesn't
    // count. All of them late by 20 ms or more is the transmitter's own doing
    TEST_ASSERT(soonest < sampleRate / 50, "Packets should leave at their time (the best was " << soonest << " frames late)");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testSocketsOpenWithoutOptionalOptions() {
    std::cout << "Test: RTP sockets open without the options they can do without... ";

    for (const int option : {SO_TIMESTAMP_MONOTONIC, SO_RCVBUF, SO_RCVTIMEO}) {
        TestSupport::RefuseOption refuse(SOL_SOCKET, option);
        RTPSocket receiver;
        TEST_ASSERT(receiver.openReceiver("127.0.0.1", 0), "A receiver should open without option " << option);
    }
    TestSupport::RefuseOption refuse(SOL_SOCKET, SO_SNDBUF);
    RTPSocket sender;
    TEST_ASSERT(sender.openTransmitter("127.0.0.1", 9), "A transmitter should open without SO_SNDBUF");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testFailedOpensSayWhy() {
    std::cout << "Test: RTP sockets and transmitters say why they did not start... ";

    // A socket that doesn't share its port, as another app's
    const int other = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    socklen_t length = sizeof(address);
    const bool taken = bind(other, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                       getsockname(other, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    RTPSocket receiver;
    const bool opened = receiver.openReceiver("127.0.0.1", ntohs(address.sin_port));
    close(other);
    TEST_ASSERT(taken && !opened && !receiver.isOpen(), "A port that is not shared can't be opened");
    TEST_ASSERT(receiver.openFailure() == std::string("another app uses the port and doesn't share it. Quit that app, "
                                                      "or give the stream another port (") +
                                              std::strerror(EADDRINUSE) + ")",
                "With the reason (" << receiver.openFailure() << ")");

    SDPSession sdp;
    sdp.sessionName = "Refused";
    sdp.connectionAddress = "127.0.0.1";
    sdp.port = 9;
    sdp.numChannels = 2;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = mapping.deviceChannelCount = 2;
    MediaClock clock;
    TxRouting routing;
    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing});
    {
        TestSupport::RefuseOption refuse(IPPROTO_IP, IP_TTL);
        TEST_ASSERT(!transmitter.start(), "A transmitter needs its TTL");
    }
    TEST_ASSERT(transmitter.startFailure() == std::string("Can't send to 127.0.0.1:9 (default route): the TTL can't be "
                                                          "set (") + std::strerror(ENOPROTOOPT) + ")",
                "And says why (" << transmitter.startFailure() << ")");
    const bool started = transmitter.start();
    transmitter.stop();
    TEST_ASSERT(started && transmitter.startFailure().empty(), "A start that works has no reason");

#ifdef __APPLE__
    // #613: while every send fails, the socket is opened again for as long as that lasts
    const int before = TestSupport::noticesLogged;
    const bool reopened = transmitter.start(true);
    transmitter.stop();
    TEST_ASSERT(reopened && TestSupport::noticesLogged == before, "Opening the socket again leaves no kept line");
    const bool startedAgain = transmitter.start();
    transmitter.stop();
    TEST_ASSERT(startedAgain && TestSupport::noticesLogged == before + 1, "Any other start does");
#endif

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

    std::cout << "Sending Tests:" << std::endl;
    std::cout << "-------------" << std::endl;
    testSendNeverBlocksAndRetriesALittle();
    testDroppedPacketsAreCounted();
    testSentSamples("L16", 48000, 1.0);
    testSentSamples("L24", 48000, 0.125);
    testSentSamples("L24", 48000, 4.0);
    testSentSamples("L24", 44100, 1.0);
    testSentSamples("L24", 96000, 0.25);
    // 6.02 dB is a factor of 2. Output at twice full scale isn't clipped before the trim
    testSentSamples("L24", 48000, 1.0, -20.0 * std::log10(2.0), 2.0f);
    testSentSamples("L16", 48000, 1.0, 20.0 * std::log10(2.0), 0.5f);
    testSocketsOpenWithoutOptionalOptions();
    testFailedOpensSayWhy();
    std::cout << std::endl;

    std::cout << "Critical Wait Tests:" << std::endl;
    std::cout << "-------------------" << std::endl;
#ifdef __APPLE__
    testCriticalWaitHonoursDeadline();
    testCriticalWaitInBackgroundBand();
#else
    TestSkip::skip("they test a kqueue timer, which only macOS has");
#endif
    std::cout << std::endl;

    std::cout << "========================================" << std::endl;
    std::cout << "Test Results:" << std::endl;
    std::cout << "  Passed: " << testsPassed << std::endl;
    std::cout << "  Failed: " << testsFailed << std::endl;
    std::cout << "========================================" << std::endl;

    return TestSkip::exitCode(testsFailed);
}
