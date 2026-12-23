//
// TestIntegrationAudioPath.cpp
// AES67 macOS Driver
// Integration tests for the full audio data path
//
// Tests exercise the complete chain:
//   RTP TX -> Network -> RTP RX -> Ring Buffers -> IO Handler
// using localhost multicast and real component instances.
//

#include "LoopbackSilence.h"
#include "RxTestSupport.h"
#include "SocketFaults.h"
#include "TestPorts.h"
#include "TestWait.h"
#include "../Driver/AudioThreadPriority.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "../NetworkEngine/StreamChannelMapper.h"
#include "../Driver/SDPParser.h"
#include "../Shared/Types.h"
#include <iostream>
#include <cassert>
#include <vector>
#include <cmath>
#include <thread>
#include <chrono>
#include <array>
#include <atomic>
#include <cstring>
#include <numeric>
#include <sstream>
#include <algorithm>
#include <dlfcn.h>
#include <fcntl.h>
#include <os/log.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <unistd.h>

using namespace AES67;
using namespace AES67::RTP;

// This binary's RTP ports are 15000-15999 (the table in Tests/CMakeLists.txt). A
// second copy running at the same time takes another lane (TestPorts.h, #254).
static uint16_t testPort(int lane0Port) {
    return AES67::TestSupport::rowPort(AES67::TestSupport::kIntegrationAudioPathRtpRow, lane0Port);
}

// Counts the log calls in this binary: the log macros ask this first, then
// format the text.
static std::atomic<int> logCalls{0};
extern "C" bool os_log_type_enabled(os_log_t log, os_log_type_t type) {
    ++logCalls;
    static const auto real =
        reinterpret_cast<bool (*)(os_log_t, os_log_type_t)>(dlsym(RTLD_NEXT, "os_log_type_enabled"));
    return real(log, type);
}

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

namespace {
    constexpr size_t kNumChannels = 128;

    // Plays Core Audio's output write: puts `frames` frames of a 128-channel
    // mix (value per device channel) into every published TX buffer, starting
    // at a packet boundary `aheadFrames` ahead of now. Returns that position.
    int64_t writeOutputAhead(TxRouting& routing, const MediaClock& clock, size_t frames,
                             const std::array<float, kNumChannels>& valueByChannel, int64_t aheadFrames) {
        const int64_t now = clock.snapshot().sampleAt(hostTimeNow());
        const int64_t start = (now / 48) * 48 + aheadFrames;
        std::vector<float> mix(frames * kNumChannels);
        for (size_t f = 0; f < frames; ++f) {
            std::copy(valueByChannel.begin(), valueByChannel.end(), mix.begin() + static_cast<ptrdiff_t>(f * kNumChannels));
        }
        routing.read([&](const TxRouting::Route& route) {
            route.buffer->write(start, frames, mix.data(), kNumChannels, route.deviceChannelStart);
        });
        return start;
    }

    constexpr size_t kPacketFrames = 48;

    // What may excuse an unheard packet, read once the run's packets have been
    // received. The counts stay readable after stop().
    // Packets are judged by when they arrived, as the receiver judges them, not
    // by when they were sent (#436).
    struct Excused {
        size_t packets{0};
        size_t seen{0};       // packets in the arrival log
        std::string summary;  // for failure messages

        Excused(const RTPReceiver& receiver, const TestSupport::SendPacer& pacer,
                const TestSupport::ArrivalCheck& arrivals)
            : seen(arrivals.seen) {
            const auto stats = receiver.getPlacementStatistics();
            packets = TestSupport::excusedPackets(arrivals.late, stats);
            std::ostringstream out;
            out << "late drops " << stats.lateDrops << ", early drops " << stats.earlyDrops << ", missed playout "
                << stats.missedPlayout << ", " << pacer.lateSends() << " sent late, worst " << pacer.maxBehindMs()
                << " ms behind; " << arrivals.seen << " arrived, " << TestSupport::arrivalSummary(arrivals);
            summary = out.str();
        }
    };

    // Every packet must be in the arrival log, or its lateness is unknown
    bool playedAllBut(size_t frames, size_t packets, const Excused& excused) {
        const size_t want = packets * kPacketFrames;
        return excused.seen == packets && frames <= want && frames + excused.packets * kPacketFrames >= want;
    }

    // Every sample is `value`, but for up to one packet of silence for each
    // excused packet.
    bool carries(const std::vector<float>& region, float value, float tolerance, const Excused& excused) {
        const size_t silent = region.size() - TestSupport::countNonSilent(region);
        return silent <= excused.packets * kPacketFrames && std::all_of(region.begin(), region.end(), [&](float v) {
            return std::abs(v - value) < tolerance || v == 0.0f;
        });
    }

    void resetClock(MediaClock& clock) {
        clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()));
    }
}

// ============================================================================
// Helper: Create SDP session for testing
// ============================================================================

static SDPSession createTestSDP(
    const std::string& name,
    const std::string& multicastIP,
    uint16_t port,
    uint16_t channels,
    const std::string& encoding = "L24",
    uint32_t sampleRate = 48000,
    uint32_t framecount = 48
) {
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = multicastIP;
    sdp.port = port;
    sdp.encoding = encoding;
    sdp.sampleRate = sampleRate;
    sdp.numChannels = channels;
    sdp.payloadType = (encoding == "L16") ? PT_AES67_L16 : PT_AES67_L24;
    sdp.ptime = 1;
    sdp.framecount = framecount;
    sdp.originAddress = "127.0.0.1";
    sdp.ptpDomain = 0;
    sdp.ttl = 0;  // host-only: test streams never leave this machine
    return sdp;
}

// ============================================================================
// Helper: Create channel mapping
// ============================================================================

static ChannelMapping createTestMapping(
    const StreamID& id,
    const std::string& name,
    uint16_t streamChannels,
    uint16_t deviceStart
) {
    ChannelMapping mapping;
    mapping.streamID = id;
    mapping.streamName = name;
    mapping.streamChannelCount = streamChannels;
    mapping.deviceChannelStart = deviceStart;
    mapping.deviceChannelCount = streamChannels;
    return mapping;
}

// ============================================================================
// Helper: Send raw RTP packet via UDP to a multicast group
// Bypasses RTPTransmitter to have fine-grained control over packet content
// ============================================================================

static bool sendRawRTPPacket(
    const char* multicastIP,
    uint16_t port,
    uint16_t sequenceNumber,
    uint32_t timestamp,
    uint32_t ssrc,
    uint8_t payloadType,
    const uint8_t* payload,
    size_t payloadSize
) {
    // Create UDP socket
    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd < 0) return false;

    // Host-only multicast (TTL 0): test traffic never leaves this machine
    uint8_t ttl = 0;
    setsockopt(sockfd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    // Enable loopback so the sender's own machine receives the packet
    uint8_t loopback = 1;
    setsockopt(sockfd, IPPROTO_IP, IP_MULTICAST_LOOP, &loopback, sizeof(loopback));

    // Build destination address
    struct sockaddr_in destAddr;
    std::memset(&destAddr, 0, sizeof(destAddr));
    destAddr.sin_family = AF_INET;
    destAddr.sin_addr.s_addr = inet_addr(multicastIP);
    destAddr.sin_port = htons(port);

    // Build RTP header in network byte order
    RTPHeader header;
    header.version = 2;
    header.padding = 0;
    header.extension = 0;
    header.cc = 0;
    header.marker = 0;
    header.payloadType = payloadType;
    header.sequenceNumber = sequenceNumber;
    header.timestamp = timestamp;
    header.ssrc = ssrc;
    header.toNetworkOrder();

    // Send header + payload via scatter/gather
    struct iovec iov[2];
    iov[0].iov_base = &header;
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = const_cast<uint8_t*>(payload);
    iov[1].iov_len = payloadSize;

    struct msghdr msg;
    std::memset(&msg, 0, sizeof(msg));
    msg.msg_name = &destAddr;
    msg.msg_namelen = sizeof(destAddr);
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;

    ssize_t sent = sendmsg(sockfd, &msg, 0);
    ::close(sockfd);

    return sent > 0;
}

// ============================================================================
// Test 1: RTP Receive -> Ring Buffer
// ============================================================================

bool testRTPReceiveToRingBuffer() {
    std::cout << "Test: RTP Receive -> Playout by timestamp... ";

    // Configure a 2-channel L16 RX stream, mapped to device channels 0-1
    const uint16_t rxChannels = 2;
    const uint16_t rxPort = testPort(15004);
    const char* rxAddr = "239.69.69.1";

    SDPSession rxSDP = createTestSDP("RX Test", rxAddr, rxPort, rxChannels, "L16");
    ChannelMapping rxMapping = createTestMapping(StreamID::generate(), "RX Test", rxChannels, 0);

    TestSupport::RxHarness harness;
    RTPReceiver receiver(rxSDP, rxMapping, harness.context());
    TEST_ASSERT(!receiver.isRunning(), "Receiver should not be running before start");
    TEST_ASSERT(receiver.start(), "Receiver should start successfully");
    TEST_ASSERT(receiver.isRunning(), "Receiver should be running after start");

    TestSupport::PlayoutReader reader(harness, {0, 1, 2, 3});

    // 48 frames per packet: channel 0 = 0.5, channel 1 = -0.5
    const size_t frameCount = 48;
    std::vector<float> audioData(frameCount * rxChannels);
    for (size_t f = 0; f < frameCount; ++f) {
        audioData[f * rxChannels + 0] = 0.5f;
        audioData[f * rxChannels + 1] = -0.5f;
    }
    std::vector<uint8_t> l16Payload(audioData.size() * 2);
    L16Codec::encode(audioData.data(), audioData.size(), l16Payload.data());

    // Real-time pacing: one 1 ms packet per millisecond
    const int numPackets = 20;
    TestSupport::SendPacer pacer;
    TestSupport::ArrivalLog arrivalLog(rxAddr, rxPort);
    for (int i = 0; i < numPackets; ++i) {
        bool sent = sendRawRTPPacket(rxAddr, rxPort, static_cast<uint16_t>(i), static_cast<uint32_t>(i * 48),
                                     0x12345678, PT_AES67_L16, l16Payload.data(), l16Payload.size());
        TEST_ASSERT(sent, "RTP packet should be sent successfully");
        pacer.wait();
    }

    // Let playout pass the last packet, then see what the IO thread heard
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto heard = reader.stopAll();

    const Excused excused(receiver, pacer, TestSupport::checkArrivals(arrivalLog.read(), 0x12345678, 0, numPackets));
    const size_t played0 = TestSupport::countNonSilent(heard[0]);
    const size_t played1 = TestSupport::countNonSilent(heard[1]);
    TEST_ASSERT(playedAllBut(played0, numPackets, excused),
                "Channel 0 should play every received frame (got " << played0 << " of " << numPackets * frameCount
                                                                   << "; " << excused.summary << ")");
    TEST_ASSERT(playedAllBut(played1, numPackets, excused),
                "Channel 1 should play every received frame (got " << played1 << " of " << numPackets * frameCount
                                                                   << "; " << excused.summary << ")");

    const auto ch0 = TestSupport::heardRegion(heard[0]);
    const auto ch1 = TestSupport::heardRegion(heard[1]);
    TEST_ASSERT(carries(ch0, 0.5f, 0.01f, excused), "Channel 0 samples should be ~0.5f (" << excused.summary << ")");
    TEST_ASSERT(carries(ch1, -0.5f, 0.01f, excused), "Channel 1 samples should be ~-0.5f (" << excused.summary << ")");

    TEST_ASSERT(TestSupport::countNonSilent(heard[2]) == 0, "Unmapped channel 2 should be silent");
    TEST_ASSERT(TestSupport::countNonSilent(heard[3]) == 0, "Unmapped channel 3 should be silent");

    StatisticsSnapshot stats = receiver.getStatistics();
    TEST_ASSERT(stats.packetsReceived > 0, "Should report received packets");

    receiver.stop();
    TEST_ASSERT(!receiver.isRunning(), "Receiver should stop");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 2: RTP Transmit start, rate and stop
// TestRTPTransmitter checks the samples in L16 packets (#536)
// ============================================================================

bool testTransmitRate() {
    std::cout << "Test: RTP Transmit starts, sends at its rate and stops... ";

    MediaClock clock;
    resetClock(clock);
    TxRouting routing;

    // Configure a 2-channel L16 TX stream on 239.69.69.2 (port 15006 in lane 0), device channels 8-9
    const uint16_t txChannels = 2;
    const uint16_t txPort = testPort(15006);
    const char* txAddr = "239.69.69.2";

    SDPSession txSDP = createTestSDP("TX Test", txAddr, txPort, txChannels, "L16");
    StreamID txID = StreamID::generate();
    ChannelMapping txMapping = createTestMapping(txID, "TX Test", txChannels, 8);

    RTPTransmitter transmitter(txSDP, txMapping, TxContext{clock, routing});
    TEST_ASSERT(!transmitter.isRunning(), "Transmitter should not be running before start");
    TEST_ASSERT(transmitter.framesPerPacket() == 48, "48 kHz at 1 ms should be 48 frames per packet");

    bool started = transmitter.start();
    TEST_ASSERT(started, "Transmitter should start successfully");
    TEST_ASSERT(transmitter.isRunning(), "Transmitter should be running after start");

    // Let the transmitter send packets for a brief period
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    transmitter.stop();
    TEST_ASSERT(!transmitter.isRunning(), "Transmitter should stop");

    StatisticsSnapshot stats = transmitter.getStatistics();
    TEST_ASSERT(stats.bytesSent > 0, "Transmitter should have sent bytes");
    const auto sent = transmitter.getTransmitStatistics().packetsSent;
    // Wall-clock throughput: a loaded or instrumented (ThreadSanitizer) runner
    // sends fewer packets in the same 100 ms, and can send a burst after it is
    // descheduled. Ordering and continuity are checked elsewhere; this is only
    // a limit on timing accuracy (Tests/TestWait.h).
    const auto leastSent = TestWait::timingLimit(90u, 30u);
    const auto mostSent = TestWait::timingLimit(110u, 160u);
    TEST_ASSERT(sent >= leastSent && sent <= mostSent,
                "about 100 packets should be sent in 100 ms (got " << sent << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 3: Full Loopback (TX -> Network -> RX)
// ============================================================================

// One pattern, sent and heard. Raises `mostHeard` to the samples heard. After a
// long stall the receiver re-anchors, and the arrival times then don't say
// which packets were late: that try only has its values checked.
static bool loopOnePattern(size_t patternFrames, size_t& mostHeard) {
    // TX and RX on one media clock: TX sends by media position, RX places by timestamp
    TestSupport::RxHarness harness;
    TxRouting txRouting;

    const char* loopAddr = "239.69.69.3";
    const uint16_t loopPort = testPort(15008);
    const uint16_t channels = 2;

    SDPSession txSDP = createTestSDP("Loopback TX", loopAddr, loopPort, channels, "L24");
    ChannelMapping txMapping = createTestMapping(StreamID::generate(), "Loopback TX", channels, 0);
    SDPSession rxSDP = createTestSDP("Loopback RX", loopAddr, loopPort, channels, "L24");
    ChannelMapping rxMapping = createTestMapping(StreamID::generate(), "Loopback RX", channels, 0);

    RTPReceiver receiver(rxSDP, rxMapping, harness.context());
    TEST_ASSERT(receiver.start(), "Loopback receiver should start");
    TestSupport::PlayoutReader reader(harness, {0, 1});
    TestSupport::ArrivalLog arrivalLog(loopAddr, loopPort);

    RTPTransmitter transmitter(txSDP, txMapping, TxContext{harness.clock, txRouting});
    TEST_ASSERT(transmitter.start(), "Loopback transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // A recognisable pattern; around it the transmitter sends silence (AES67
    // requires continuous packets). Written 50 ms ahead of the transmitter. Any
    // part it had sent before the write finished (the test thread was
    // descheduled) went out as silence, and is excused below.
    std::array<float, kNumChannels> values{};
    values[0] = 0.25f;
    values[1] = -0.75f;
    const int64_t patternStart = writeOutputAhead(txRouting, harness.clock, patternFrames, values, 2400);
    const int64_t writtenBy = harness.clock.snapshot().sampleAt(hostTimeNow());
    const auto writtenLate = static_cast<size_t>(
        std::clamp<int64_t>(writtenBy - patternStart, 0, static_cast<int64_t>(patternFrames)));

    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    transmitter.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const auto heard = reader.stopAll();
    receiver.stop();

    TEST_ASSERT(transmitter.getStatistics().bytesSent > 0, "TX should have sent bytes");
    TEST_ASSERT(receiver.getStatistics().packetsReceived > 0, "RX should have received packets");

    // The pattern must arrive intact and in one piece: exactly the written
    // frames, with the transmitter's silence around them. Both ends
    // run on wall-clock threads: a transmitter descheduled past its link
    // offset skips packets or sends them too late to play, and a late receive
    // thread misses playout. Each such packet may leave up to one packet of
    // silence, as may a late write (above); with none, the check is exact.
    // Wrong samples are never excused, nor is a drop of a packet that the
    // arrival log has in time (#536).
    const auto tx = transmitter.getTransmitStatistics();
    const auto rx = receiver.getPlacementStatistics();
    const auto arrivals = arrivalLog.read();
    const auto arrived = TestSupport::checkArrivals(
        arrivals, transmitter.ssrc(), arrivals.empty() ? uint16_t{0} : arrivals.front().sequence,
        static_cast<uint16_t>(arrivals.size()));
    const size_t excusedFrames = writtenLate > 0 ? writtenLate + kPacketFrames : 0;
    std::ostringstream timing;
    timing << "skipped " << tx.packetsSkipped << ", late drops " << rx.lateDrops << ", missed playout "
           << rx.missedPlayout << ", written " << writtenLate << " frames late; " << arrived.seen << " of "
           << tx.packetsSent << " packets timed, " << TestSupport::arrivalSummary(arrived);
    const auto ch0 = TestSupport::heardRegion(heard[0]);
    const auto ch1 = TestSupport::heardRegion(heard[1]);
    const size_t heard0 = TestSupport::countNear(ch0, 0.25f);
    const size_t heard1 = TestSupport::countNear(ch1, -0.75f);
    TEST_ASSERT(heard0 == TestSupport::countNonSilent(ch0) && heard1 == TestSupport::countNonSilent(ch1),
                "Loopback should carry only the written values (" << timing.str() << ")");
    if (rx.reanchors > 0) return true;
    TEST_ASSERT(ch0.size() <= patternFrames && ch1.size() <= patternFrames,
                "Loopback should not stretch the " << patternFrames << " written frames (" << ch0.size() << ", "
                                                   << ch1.size() << ")");
    const size_t heardBoth = std::min(heard0, heard1);
    TEST_ASSERT(TestSupport::silenceExplained(patternFrames - heardBoth, excusedFrames, tx.packetsSkipped,
                                              arrived.late, rx),
                "Loopback should deliver the " << patternFrames << " written frames (heard " << heard0 << " and "
                                               << heard1 << "; " << timing.str() << ")");
    mostHeard = std::max(mostHeard, heardBoth);
    return true;
}

bool testFullLoopback() {
    std::cout << "Test: Full Loopback (TX -> Network -> RX)... ";

    constexpr size_t kPatternFrames = 960;  // 20 packets
    constexpr int kMostTries = 5;
    size_t mostHeard = 0;
    for (int i = 0; i < kMostTries && !TestSupport::heardEnough(mostHeard, kPatternFrames); ++i) {
        if (!loopOnePattern(kPatternFrames, mostHeard)) return false;
    }
    TEST_ASSERT(TestSupport::heardEnough(mostHeard, kPatternFrames),
                "Half of one pattern should be heard in " << kMostTries << " tries (most: " << mostHeard << " of "
                                                          << kPatternFrames << " frames)");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 4: Underrun Behavior
// ============================================================================

bool testUnderrunBehavior() {
    std::cout << "Test: Underrun Behavior (stream stops -> silence)... ";

    // A receiver whose sender stops: playout goes silent at exactly the point
    // the audio ends, rather than stalling or repeating
    SDPSession sdp = createTestSDP("Underrun RX", "239.69.69.4", testPort(15010), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Underrun RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "Underrun test receiver should start");
    TestSupport::PlayoutReader reader(harness, 0);

    std::vector<float> audio(48 * 2, 0.1f);
    std::vector<uint8_t> payload(audio.size() * 2);
    L16Codec::encode(audio.data(), audio.size(), payload.data());
    TestSupport::SendPacer pacer;
    TestSupport::ArrivalLog arrivalLog("239.69.69.4", testPort(15010));
    for (int i = 0; i < 3; ++i) {
        sendRawRTPPacket("239.69.69.4", testPort(15010), i, i * 48, 0xAABBCCDD, PT_AES67_L16, payload.data(), payload.size());
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto heard = reader.stop();
    const Excused excused(receiver, pacer, TestSupport::checkArrivals(arrivalLog.read(), 0xAABBCCDD, 0, 3));
    receiver.stop();

    const auto region = TestSupport::heardRegion(heard);
    const size_t played = TestSupport::countNonSilent(heard);
    TEST_ASSERT(playedAllBut(played, 3, excused) && region.size() <= 3 * 48,
                "The three packets should play as 144 frames (got " << played << " over " << region.size() << "; "
                                                                    << excused.summary << ")");
    const auto last = std::find_if(heard.rbegin(), heard.rend(), [](float v) { return v != 0.0f; });
    const size_t trailingSilence = static_cast<size_t>(last - heard.rbegin());
    TEST_ASSERT(trailingSilence > 48 * 100, "Playout should continue in silence after the sender stops");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 6: Multi-Stream Channel Isolation
// ============================================================================

bool testMultiStreamChannelIsolation() {
    std::cout << "Test: Multi-Stream Channel Isolation... ";

    // Stream A on device channels 0-1, stream B on 4-5, sharing one device context
    const uint16_t channels = 2;
    SDPSession sdpA = createTestSDP("Stream A", "239.69.69.5", testPort(15012), channels, "L16");
    ChannelMapping mappingA = createTestMapping(StreamID::generate(), "Stream A", channels, 0);
    SDPSession sdpB = createTestSDP("Stream B", "239.69.69.6", testPort(15014), channels, "L16");
    ChannelMapping mappingB = createTestMapping(StreamID::generate(), "Stream B", channels, 4);

    TestSupport::RxHarness harness;
    RTPReceiver receiverA(sdpA, mappingA, harness.context());
    RTPReceiver receiverB(sdpB, mappingB, harness.context());
    TEST_ASSERT(receiverA.start(), "Receiver A should start");
    TEST_ASSERT(receiverB.start(), "Receiver B should start");
    TestSupport::PlayoutReader reader(harness, {0, 1, 2, 3, 4, 5});

    std::vector<float> audioA(48 * channels, 0.3f);
    std::vector<float> audioB(48 * channels, -0.7f);
    std::vector<uint8_t> payloadA(audioA.size() * 2);
    std::vector<uint8_t> payloadB(audioB.size() * 2);
    L16Codec::encode(audioA.data(), audioA.size(), payloadA.data());
    L16Codec::encode(audioB.data(), audioB.size(), payloadB.data());

    const int numPackets = 20;
    // One wait paces both streams, so a stall may cost a packet on each
    TestSupport::SendPacer pacer;
    TestSupport::ArrivalLog logA("239.69.69.5", testPort(15012));
    TestSupport::ArrivalLog logB("239.69.69.6", testPort(15014));
    for (int i = 0; i < numPackets; ++i) {
        sendRawRTPPacket("239.69.69.5", testPort(15012), i, i * 48, 0x11111111, PT_AES67_L16, payloadA.data(), payloadA.size());
        sendRawRTPPacket("239.69.69.6", testPort(15014), i, i * 48, 0x22222222, PT_AES67_L16, payloadB.data(), payloadB.size());
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto heard = reader.stopAll();
    // The streams share one timeline, which A, sent first, starts
    const auto arrivalsA = logA.read();
    const auto* start = arrivalsA.empty() ? nullptr : &arrivalsA.front();
    const Excused excusedA(receiverA, pacer, TestSupport::checkArrivals(arrivalsA, 0x11111111, 0, numPackets));
    const Excused excusedB(receiverB, pacer, TestSupport::checkArrivals(logB.read(), 0x22222222, 0, numPackets, start));
    receiverA.stop();
    receiverB.stop();

    const size_t expected = numPackets * 48;
    for (uint32_t ch : {0u, 1u, 4u, 5u}) {
        const Excused& excused = ch < 2 ? excusedA : excusedB;
        const size_t played = TestSupport::countNonSilent(heard[ch]);
        TEST_ASSERT(playedAllBut(played, numPackets, excused),
                    "Stream " << (ch < 2 ? "A" : "B") << ": channel " << ch << " should play every frame (got "
                              << played << " of " << expected << "; " << excused.summary << ")");
    }
    TEST_ASSERT(TestSupport::countNonSilent(heard[2]) == 0, "Channel 2 (gap between streams) should be silent");
    TEST_ASSERT(TestSupport::countNonSilent(heard[3]) == 0, "Channel 3 (gap between streams) should be silent");

    const auto a = TestSupport::heardRegion(heard[0]);
    const auto b = TestSupport::heardRegion(heard[4]);
    TEST_ASSERT(carries(a, 0.3f, 0.02f, excusedA), "Stream A channel 0 values should be ~0.3f (" << excusedA.summary << ")");
    TEST_ASSERT(carries(b, -0.7f, 0.02f, excusedB), "Stream B channel 4 values should be ~-0.7f (" << excusedB.summary << ")");
    TEST_ASSERT(!receiverA.isRunning() && !receiverB.isRunning(), "Receivers should stop");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 7: L16 vs L24 Encoding Round-Trip
// ============================================================================

bool testEncodingRoundTrip() {
    std::cout << "Test: L16/L24 Encoding Round-Trip... ";

    // Test that encoding -> decoding preserves audio data at the expected
    // precision for each codec.

    const size_t numSamples = 256;
    std::vector<float> original(numSamples);
    for (size_t i = 0; i < numSamples; ++i) {
        original[i] = std::sin(2.0f * M_PI * i / numSamples);
    }

    // L16 round-trip via codec
    {
        std::vector<uint8_t> encoded(numSamples * 2);
        std::vector<float> decoded(numSamples);

        L16Codec::encode(original.data(), numSamples, encoded.data());
        L16Codec::decode(encoded.data(), encoded.size(), decoded.data());

        // At most one step, which only the sine's +1.0 reaches: it has no code
        double maxError = 0.0;
        for (size_t i = 0; i < numSamples; ++i) {
            maxError = std::max(maxError, static_cast<double>(std::abs(decoded[i] - original[i])));
        }
        TEST_ASSERT(maxError <= 1.0 / 32768.0, "L16 round-trip error should be at most one step");
    }

    // L24 round-trip via codec
    {
        std::vector<uint8_t> encoded(numSamples * 3);
        std::vector<float> decoded(numSamples);

        L24Codec::encode(original.data(), numSamples, encoded.data());
        L24Codec::decode(encoded.data(), encoded.size(), decoded.data());

        // At most one step, as for L16
        double maxError = 0.0;
        for (size_t i = 0; i < numSamples; ++i) {
            maxError = std::max(maxError, static_cast<double>(std::abs(decoded[i] - original[i])));
        }
        TEST_ASSERT(maxError <= 1.0 / 8388608.0, "L24 round-trip error should be at most one step");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 8: Channel Mapping Correctness Through Receiver
// ============================================================================

bool testChannelMappingThroughReceiver() {
    std::cout << "Test: Channel Mapping Correctness (offset mapping)... ";

    // A 4-channel stream mapped to device channels 16-19
    const uint16_t rxChannels = 4;
    SDPSession sdp = createTestSDP("Mapped RX", "239.69.69.7", testPort(15016), rxChannels, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Mapped RX", rxChannels, 16);

    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "Mapped receiver should start");
    std::vector<uint32_t> listen;
    for (uint32_t ch = 0; ch < 24; ++ch) listen.push_back(ch);
    TestSupport::PlayoutReader reader(harness, listen);

    // Stream channel n carries 0.1 * (n + 1)
    std::vector<float> audio(48 * rxChannels);
    for (size_t f = 0; f < 48; ++f) {
        for (size_t c = 0; c < rxChannels; ++c) audio[f * rxChannels + c] = 0.1f * (c + 1);
    }
    std::vector<uint8_t> payload(audio.size() * 2);
    L16Codec::encode(audio.data(), audio.size(), payload.data());

    TestSupport::SendPacer pacer;
    TestSupport::ArrivalLog arrivalLog("239.69.69.7", testPort(15016));
    for (int i = 0; i < 15; ++i) {
        sendRawRTPPacket("239.69.69.7", testPort(15016), i, i * 48, 0x33333333, PT_AES67_L16, payload.data(), payload.size());
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto heard = reader.stopAll();
    const Excused excused(receiver, pacer, TestSupport::checkArrivals(arrivalLog.read(), 0x33333333, 0, 15));
    receiver.stop();

    for (uint32_t ch = 0; ch < 24; ++ch) {
        const bool mapped = ch >= 16 && ch < 20;
        if (!mapped) {
            TEST_ASSERT(TestSupport::countNonSilent(heard[ch]) == 0, "Channels outside the mapping should be silent");
            continue;
        }
        const float expected = 0.1f * (ch - 16 + 1);
        const auto region = TestSupport::heardRegion(heard[ch]);
        const size_t played = TestSupport::countNonSilent(heard[ch]);
        TEST_ASSERT(playedAllBut(played, 15, excused) && region.size() <= 15 * 48,
                    "Mapped channels should play every frame (channel " << ch << " got " << played << " over "
                                                                        << region.size() << "; " << excused.summary << ")");
        TEST_ASSERT(carries(region, expected, 0.02f, excused),
                    "Device channel " << ch << " should carry stream channel " << ch - 16 << " (" << excused.summary << ")");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9: Receiver Statistics Accuracy
// ============================================================================

bool testReceiverStatistics() {
    std::cout << "Test: Receiver Statistics Accuracy... ";

    SDPSession sdp = createTestSDP("Stats RX", "239.69.69.8", testPort(15018), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Stats RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    receiver.start();

    std::vector<float> audio(48 * 2, 0.0f);
    std::vector<uint8_t> payload(audio.size() * 2);
    L16Codec::encode(audio.data(), audio.size(), payload.data());

    // Packets 0-9, then 10-14 are lost and 15 arrives on schedule
    TestSupport::SendPacer pacer;
    TestSupport::ArrivalLog arrivalLog("239.69.69.8", testPort(15018));
    for (int i = 0; i < 16; ++i) {
        if (i < 10 || i == 15) {
            sendRawRTPPacket("239.69.69.8", testPort(15018), i, i * 48, 0x44444444, PT_AES67_L16, payload.data(), payload.size());
        }
        pacer.wait();
    }
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 11), "The receiver should read all 11 packets");

    StatisticsSnapshot stats = receiver.getStatistics();
    TEST_ASSERT(stats.packetsReceived == 11, "Should receive all 11 packets sent");
    TEST_ASSERT(stats.bytesReceived == 11 * payload.size(), "Should count every payload byte");
    TEST_ASSERT(stats.malformedPackets == 0, "Should have no malformed packets");
    TEST_ASSERT(stats.packetsLost == 5, "Should count exactly the 5 lost packets");
    // Only a packet that arrived late may be dropped as late
    const auto arrivals = TestSupport::checkArrivals(arrivalLog.read(), 0x44444444, 0, 16);
    const auto placement = receiver.getPlacementStatistics();
    TEST_ASSERT(arrivals.seen == 11 && placement.lateDrops <= arrivals.late && placement.earlyDrops == 0,
                "On-time packets should not be dropped (" << Excused(receiver, pacer, arrivals).summary << ")");

    receiver.stop();
    receiver.resetStatistics();
    TEST_ASSERT(receiver.getStatistics().packetsReceived == 0, "Reset should clear statistics");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9a: Late packets are excused by when they arrived (#436)
// ============================================================================

bool testLatePacketsAreJudgedByArrival() {
    std::cout << "Test: Late packets are judged by when they arrived... ";

    // Four packets a millisecond apart, the third held back by `heldMs`
    const auto arrivals = [](double startMs, double heldMs) {
        std::vector<TestSupport::ArrivalLog::Arrival> log;
        for (uint16_t i = 0; i < 4; ++i) {
            const double ms = 1000.0 + startMs + i + (i == 2 ? heldMs : 0.0);
            const auto ticks = static_cast<uint64_t>(ms / 1000.0 * HostTimebase::current().ticksPerSecond());
            log.push_back({0x77777777, i, i * 48u, ticks});
        }
        return log;
    };
    const auto late = [&](const std::vector<TestSupport::ArrivalLog::Arrival>& log,
                          const TestSupport::ArrivalLog::Arrival* start = nullptr) {
        return TestSupport::checkArrivals(log, 0x77777777, 0, 4, start).late;
    };
    const auto first = arrivals(0.0, 0.0);
    TEST_ASSERT(late(first) == 0, "Packets on schedule are not late");
    TEST_ASSERT(late(arrivals(0.0, 6.5)) == 0, "A packet that can still be heard in full is not late");
    TEST_ASSERT(late(arrivals(0.0, 7.5)) == 1, "A packet that can't be heard in full is late");
    TEST_ASSERT(late(arrivals(3.0, 5.0)) == 0 && late(arrivals(3.0, 5.0), &first.front()) == 1,
                "A second stream is judged by the timeline the first one started");
    TEST_ASSERT(late(arrivals(20.0, 0.0), &first.front()) == 0,
                "A second stream that doesn't fit that timeline is judged by its own");

    RTPReceiver::PlacementStatistics counts;
    TEST_ASSERT(TestSupport::excusedPackets(0, counts) == 0, "With no late packet nothing is excused");
    counts.lateDrops = 2;
    TEST_ASSERT(TestSupport::excusedPackets(0, counts) == 0, "A drop is not excused if no packet arrived late");
    TEST_ASSERT(TestSupport::excusedPackets(2, counts) == 2, "A late packet that was dropped is excused once");
    counts.missedPlayout = 1;
    TEST_ASSERT(TestSupport::excusedPackets(3, counts) == 3, "A late packet that also missed playout is excused once");
    TEST_ASSERT(TestSupport::excusedPackets(2, counts) == 3,
                "A packet that arrived on time and missed playout is excused too");

    // Up to 48 silent samples for each excused packet, and none without one
    const auto carriesWith = [](size_t silentSamples, size_t excusedCount) {
        SDPSession unused = createTestSDP("Not started", "239.69.69.19", testPort(15042), 2, "L16");
        TestSupport::RxHarness context;
        const RTPReceiver idle(unused, createTestMapping(StreamID::generate(), "Not started", 2, 0), context.context());
        Excused excused(idle, TestSupport::SendPacer(), TestSupport::ArrivalCheck());
        excused.packets = excusedCount;
        std::vector<float> region(480, 0.5f);
        std::fill_n(region.begin() + 100, silentSamples, 0.0f);
        return carries(region, 0.5f, 0.01f, excused);
    };
    TEST_ASSERT(carriesWith(48, 1) && carriesWith(96, 2), "An excused packet may leave 48 silent samples");
    TEST_ASSERT(!carriesWith(49, 1) && !carriesWith(97, 2), "An excused packet may not leave more than 48");
    TEST_ASSERT(carriesWith(0, 0) && !carriesWith(1, 0), "With nothing excused no sample may be silent");

    // A stall between the first send and the pacer's first look at the clock
    // makes every later packet late, and the pacer's schedule starts after it.
    // The drop point is 8 ms behind the first packet's arrival, so with 100 ms
    // that packet may itself be 92 ms late. A longer stall can't cause a
    // re-anchor: that takes late packets holding 50 ms of audio, however long
    // they take to arrive, and these 15 hold 15 ms.
    const int numPackets = 16;
    SDPSession sdp = createTestSDP("Late RX", "239.69.69.19", testPort(15042), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Late RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");
    const std::vector<uint8_t> payload(48 * 2 * 2);
    TestSupport::ArrivalLog arrivalLog("239.69.69.19", testPort(15042));
    TestSupport::SendPacer pacer;
    for (int i = 0; i < numPackets; ++i) {
        sendRawRTPPacket("239.69.69.19", testPort(15042), i, i * 48, 0x77777777, PT_AES67_L16, payload.data(), payload.size());
        if (i == 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pacer.wait();
    }
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, numPackets), "The receiver should read every packet");
    receiver.stop();
    const auto check = TestSupport::checkArrivals(arrivalLog.read(), 0x77777777, 0, numPackets);
    const Excused excused(receiver, pacer, check);
    TEST_ASSERT(receiver.getPlacementStatistics().lateDrops == numPackets - 1,
                "Every packet after the stall should be dropped as late (" << excused.summary << ")");
    TEST_ASSERT(check.seen == numPackets && check.late == numPackets - 1 && excused.packets == numPackets - 1,
                "And each should be excused once (" << excused.summary << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9b: Loss accounting survives reordering, duplicates and wraparound (#155)
// ============================================================================

bool testReceiverLossWithReordering() {
    std::cout << "Test: Receiver loss count with reordered, duplicate and late packets... ";

    SDPSession sdp = createTestSDP("Reorder RX", "239.69.69.10", testPort(15022), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Reorder RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    receiver.start();

    std::vector<float> audio(48 * 2, 0.0f);
    std::vector<uint8_t> payload(audio.size() * 2);
    L16Codec::encode(audio.data(), audio.size(), payload.data());

    // Packet n carries sequence 65530 + n, so the run crosses the 16-bit wrap.
    // 4 and 5 swap, 6 is duplicated, 8 arrives late after 11, and 13 is the
    // only packet really lost.
    const int order[] = {0, 1, 2, 3, 5, 4, 6, 6, 7, 9, 10, 11, 8, 12, 14, 15};
    TestSupport::SendPacer pacer;
    for (const int n : order) {
        const auto seq = static_cast<uint16_t>(65530 + n);
        sendRawRTPPacket("239.69.69.10", testPort(15022), seq, static_cast<uint32_t>(n) * 48, 0x55555555, PT_AES67_L16,
                         payload.data(), payload.size());
        pacer.wait();
    }
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 16), "The receiver should read all 16 packets");
    receiver.stop();

    const StatisticsSnapshot stats = receiver.getStatistics();
    TEST_ASSERT(stats.packetsReceived == 16, "Should receive all 16 packets sent (got " << stats.packetsReceived << ")");
    TEST_ASSERT(stats.malformedPackets == 0, "Should have no malformed packets");
    TEST_ASSERT(stats.packetsLost == 1, "Only packet 13 is lost (got " << stats.packetsLost << ")");
    TEST_ASSERT(stats.outOfOrderPackets == 3,
                "The swapped, duplicate and late packets are out of order (got " << stats.outOfOrderPackets << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9c: Loss accounting resyncs after a sender restart (#155)
// ============================================================================

bool testReceiverLossAfterSenderRestart() {
    std::cout << "Test: Receiver loss count after sender sequence restarts... ";

    SDPSession sdp = createTestSDP("Restart RX", "239.69.69.11", testPort(15024), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Restart RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    receiver.start();

    std::vector<float> audio(48 * 2, 0.0f);
    std::vector<uint8_t> payload(audio.size() * 2);
    L16Codec::encode(audio.data(), audio.size(), payload.data());

    // Ten packets from 20000, then the sender restarts 10000 lower and loses
    // only 10005, then jumps 5000 forward. The timestamps stay continuous.
    std::vector<uint16_t> sequences;
    for (uint16_t s = 20000; s < 20010; ++s) sequences.push_back(s);
    for (uint16_t s = 10000; s < 10020; ++s) {
        if (s != 10005) sequences.push_back(s);
    }
    for (uint16_t s = 15020; s < 15030; ++s) sequences.push_back(s);

    TestSupport::SendPacer pacer;
    uint32_t timestamp = 0;
    for (const uint16_t seq : sequences) {
        sendRawRTPPacket("239.69.69.11", testPort(15024), seq, timestamp, 0x66666666, PT_AES67_L16, payload.data(),
                         payload.size());
        timestamp += 48;
        pacer.wait();
    }
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, sequences.size()),
                "The receiver should read all " << sequences.size() << " packets");
    receiver.stop();

    const StatisticsSnapshot stats = receiver.getStatistics();
    TEST_ASSERT(stats.packetsReceived == sequences.size(),
                "Should receive all " << sequences.size() << " packets sent (got " << stats.packetsReceived << ")");
    TEST_ASSERT(stats.malformedPackets == 0, "Should have no malformed packets");
    TEST_ASSERT(stats.packetsLost == 1, "Only 10005 is lost (got " << stats.packetsLost << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9d: Packets sent while the receiver was stopped are not lost (#115)
// ============================================================================

bool testReceiverLossAcrossRestart() {
    std::cout << "Test: Receiver counters start over when it starts again... ";

    SDPSession sdp = createTestSDP("Rejoin RX", "239.69.69.13", testPort(15028), 2, "L16");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Rejoin RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    std::vector<uint8_t> payload(48 * 2 * 2, 0);

    // The second run is 1000 packets on, a gap small enough to look like loss
    for (const uint16_t first : {uint16_t{0}, uint16_t{1000}}) {
        TEST_ASSERT(receiver.start(), "The receiver should start");
        TestSupport::SendPacer pacer;
        for (uint16_t i = 0; i < 10; ++i) {
            const auto seq = static_cast<uint16_t>(first + i);
            sendRawRTPPacket("239.69.69.13", testPort(15028), seq, seq * 48u, 0x77777777, PT_AES67_L16, payload.data(),
                             payload.size());
            pacer.wait();
        }
        TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 10), "The receiver should read all 10 packets");
        receiver.stop();
        const StatisticsSnapshot stats = receiver.getStatistics();
        TEST_ASSERT(stats.packetsReceived == 10, "The run received 10 packets (got " << stats.packetsReceived << ")");
        TEST_ASSERT(stats.packetsLost == 0, "The run lost nothing (got " << stats.packetsLost << ")");
        TEST_ASSERT(stats.lastPacketTimeNs > 0, "The last packet's time should be reported");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9e: Datagrams that are not whole RTP packets count as malformed (#115)
// ============================================================================

bool testReceiverCountsUnreadableDatagrams() {
    std::cout << "Test: Datagrams that are not whole RTP packets count as malformed... ";

    SDPSession sdp = createTestSDP("Unreadable RX", "239.69.69.14", testPort(15030), 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Unreadable RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");
    TestSupport::LoopbackSender sender("239.69.69.14", testPort(15030));

    const std::vector<uint8_t> tooShort(4, 0x80);
    sender.sendRaw(tooShort.data(), tooShort.size());

    // 3000 bytes with a header extension that leaves exactly one packet's
    // payload (288 bytes) in the 2048 the receiver reads: cut off, it looks valid
    constexpr size_t kReadSize = 2048;
    constexpr size_t kPayload = 48 * 2 * 3;
    constexpr size_t kExtensionWords = (kReadSize - kPayload - 16) / 4;
    std::vector<uint8_t> tooLong(3000, 0);
    tooLong[0] = 0x90;  // version 2, extension
    tooLong[1] = PT_AES67_L24;
    tooLong[14] = kExtensionWords >> 8;
    tooLong[15] = kExtensionWords & 0xFF;
    sender.sendRaw(tooLong.data(), tooLong.size());

    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 2), "The receiver should count both datagrams");
    receiver.stop();
    const StatisticsSnapshot stats = receiver.getStatistics();
    TEST_ASSERT(stats.malformedPackets == 2, "Both are malformed (got " << stats.malformedPackets << ")");
    TEST_ASSERT(stats.packetsReceived == 0, "Neither is received (got " << stats.packetsReceived << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9e2: Malformed packets are counted, never logged by the receive thread (#154)
// ============================================================================

bool testMalformedFloodIsNotLogged() {
    std::cout << "Test: A flood of malformed packets logs nothing from the receive thread... ";

    const uint16_t port = testPort(15120);
    SDPSession sdp = createTestSDP("Flooded RX", "239.69.69.40", port, 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Flooded RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    const int beforeStart = logCalls;
    TEST_ASSERT(receiver.start(), "The receiver should start");
    TEST_ASSERT(logCalls > beforeStart, "The start is logged, so the test sees log calls");
    TEST_ASSERT(receiver.lastMalformedText().empty(), "Nothing malformed yet");
    const auto lastWas = [&](const std::string& text) {
        return TestWait::waitUntil([&] { return receiver.lastMalformedText() == text; });
    };

    TestSupport::LoopbackSender sender("239.69.69.40", port);
    const std::vector<uint8_t> tooShort(4, 0x80);
    sender.sendRaw(tooShort.data(), tooShort.size());
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 1), "The short datagram should be counted");
    TEST_ASSERT(lastWas("not a whole RTP packet"), "Got: " << receiver.lastMalformedText());

    // In batches the socket's buffer holds, so that every packet is read
    const int beforeFlood = logCalls;
    std::vector<uint8_t> wrongType(12 + 48 * 2 * 3, 0);
    wrongType[0] = 0x80;
    wrongType[1] = 100;
    for (uint64_t batch = 1; batch <= 10; ++batch) {
        for (int i = 0; i < 100; ++i) sender.sendRaw(wrongType.data(), wrongType.size());
        TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 1 + batch * 100), "Every packet should be counted");
    }
    TEST_ASSERT(logCalls == beforeFlood, "1000 malformed packets made " << logCalls - beforeFlood << " log calls");
    const std::string expectedType =
        "RTP version 2, payload type 100, expected 2 and " + std::to_string(sdp.payloadType);
    TEST_ASSERT(lastWas(expectedType), "Got: " << receiver.lastMalformedText());

    sender.sendL24(0, 0, 2, 0.25f, 0x12345678, 24);
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 1002), "The half packet should be counted");
    TEST_ASSERT(lastWas("144 bytes of audio, expected 48 to 48 frames of 2 channels"),
                "Got: " << receiver.lastMalformedText());
    receiver.stop();
    TEST_ASSERT(receiver.getStatistics().malformedPackets == 1002, "All of them are malformed");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 9f: Only the stream's own packets are accepted (#107)
// ============================================================================

// Sends `count` L24 packets 1 ms apart
static void sendRun(TestSupport::LoopbackSender& sender, uint16_t count, uint32_t ssrc) {
    TestSupport::SendPacer pacer;
    for (uint16_t i = 0; i < count; ++i) {
        sender.sendL24(i, i * 48u, 2, 0.25f, ssrc);
        pacer.wait();
    }
}

bool testReceiverIgnoresPacketsSentToTheHost() {
    std::cout << "Test: A multicast receiver ignores packets sent to this host... ";

    const uint16_t port = testPort(15032);
    SDPSession sdp = createTestSDP("Group only RX", "239.69.69.15", port, 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Group only RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");

    TestSupport::LoopbackSender toHost("127.0.0.1", port);
    TestSupport::LoopbackSender toGroup("239.69.69.15", port);
    sendRun(toHost, 10, 0x0BAD0001);
    sendRun(toGroup, 20, 0x12345678);
    // More than the host's 10, which came first: a receiver that takes those
    // has also judged some of the group's as another sender's by then
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 20), "The receiver should read the group's packets");
    receiver.stop();
    const StatisticsSnapshot stats = receiver.getStatistics();
    const auto placement = receiver.getPlacementStatistics();
    TEST_ASSERT(stats.packetsReceived == 20 && placement.foreignDrops == 0 && stats.malformedPackets == 0,
                "Only the group's 20 packets count (received " << stats.packetsReceived << ", foreign "
                                                               << placement.foreignDrops << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testReceiverAppliesTheSourceFilter() {
    std::cout << "Test: A receiver with a source address hears only that sender... ";

    const uint16_t port = testPort(15034);
    SDPSession sdp = createTestSDP("Filtered RX", "239.69.69.16", port, 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Filtered RX", 2, 0);
    TestSupport::RxHarness harness;
    SDPSession otherSdp = sdp;
    sdp.sourceAddress = "127.0.0.1";       // what the test sends from on lo0
    otherSdp.sourceAddress = "192.0.2.1";  // TEST-NET-1: never this host
    ChannelMapping otherMapping = createTestMapping(StreamID::generate(), "Other RX", 2, 2);
    RTPReceiver receiver(sdp, mapping, harness.context(), "lo0");
    RTPReceiver other(otherSdp, otherMapping, harness.context(), "lo0");
    TEST_ASSERT(receiver.start() && other.start(), "Both receivers should start");

    TestSupport::LoopbackSender sender("239.69.69.16", port, "lo0");
    sendRun(sender, 10, 0x12345678);
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 10), "The receiver of this sender should hear it");
    receiver.stop();
    other.stop();
    TEST_ASSERT(other.getStatistics().packetsReceived == 0 && !other.isConnected(),
                "The receiver of another sender should not (got " << other.getStatistics().packetsReceived << ")");

    // Unicast has no group to join by source: the socket checks each packet
    for (const char* source : {"127.0.0.1", "192.0.2.1"}) {
        in_addr from{};
        inet_pton(AF_INET, source, &from);
        RTPSocket socket;
        const uint16_t unicastPort = testPort(15036);
        TEST_ASSERT(socket.openReceiver("127.0.0.1", unicastPort, 0, from), "A unicast socket should open");
        TestSupport::LoopbackSender unicast("127.0.0.1", unicastPort);
        unicast.sendL24(0, 0, 2, 0.25f);
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket.getFd(), &readable);
        timeval limit{5, 0};
        TEST_ASSERT(select(socket.getFd() + 1, &readable, nullptr, nullptr, &limit) == 1, "The packet should arrive");
        RTPPacket packet;
        uint8_t buffer[2048];
        const bool accepted = socket.receive(packet, buffer, sizeof(buffer)) > 0;
        TEST_ASSERT(accepted == (from.s_addr == htonl(INADDR_LOOPBACK)),
                    "A packet from 127.0.0.1 with source address " << source << (accepted ? " was" : " wasn't")
                                                                    << " accepted");
    }

    // #603: real packets to two addresses of this Mac, of which one is the stream's
    const std::string otherAddress = NetworkInterfaceDetection::resolveIPv4Address("auto");
    if (otherAddress.empty() || otherAddress == "127.0.0.1") {
        std::cout << "(no second address to send to) ";
    } else {
        RTPSocket socket;
        const uint16_t unicastPort = testPort(15036);
        TEST_ASSERT(socket.openReceiver("127.0.0.1", unicastPort), "A unicast socket should open");
        const auto takes = [&](const char* address) {
            TestSupport::LoopbackSender unicast(address, unicastPort);
            unicast.sendL24(0, 0, 2, 0.25f);
            pollfd waiting{socket.getFd(), POLLIN, 0};
            if (::poll(&waiting, 1, 5000) != 1) return -1;  // it never came
            RTPPacket packet;
            uint8_t buffer[2048];
            return socket.receive(packet, buffer, sizeof(buffer)) > 0 ? 1 : 0;
        };
        TEST_ASSERT(takes(otherAddress.c_str()) == 1, "Without the check a packet to " << otherAddress << " is taken");
        socket.setOnlyItsAddress(true);
        TEST_ASSERT(takes(otherAddress.c_str()) == 0, "With it a packet to " << otherAddress << " is not");
        TEST_ASSERT(takes("127.0.0.1") == 1, "And one to the stream's address is");
    }

    std::cout << "PASS" << std::endl;
    return true;
}

bool testForeignPacketsAreNotReceived() {
    std::cout << "Test: Another sender's packets don't count as received... ";

    const uint16_t port = testPort(15038);
    SDPSession sdp = createTestSDP("Foreign RX", "239.69.69.17", port, 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Foreign RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");

    TestSupport::LoopbackSender sender("239.69.69.17", port);
    TestSupport::SendPacer pacer;
    for (uint16_t i = 0; i < 20; ++i) {
        sender.sendL24(i, i * 48u, 2, 0.25f, 0x12345678);
        sender.sendL24(i, 700000 + i * 48u, 2, 0.9f, 0x0BAD0001);
        pacer.wait();
    }
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 40), "The receiver should judge all 40 packets");
    receiver.stop();
    const StatisticsSnapshot stats = receiver.getStatistics();
    const auto placement = receiver.getPlacementStatistics();
    TEST_ASSERT(stats.packetsReceived == 20 && placement.foreignDrops == 20,
                "20 are the stream's and 20 are not (received " << stats.packetsReceived << ", foreign "
                                                                << placement.foreignDrops << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testForeignPacketsAreNotReceivedWithoutAClock() {
    std::cout << "Test: Nor do they during a timeline restart... ";

    const uint16_t port = testPort(15040);
    SDPSession sdp = createTestSDP("Restart RX", "239.69.69.18", port, 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Restart RX", 2, 0);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");

    TestSupport::LoopbackSender sender("239.69.69.18", port);
    sendRun(sender, 10, 0x12345678);
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 10), "The receiver should hear its sender");
    // The mapping of a timeline the clock hasn't reached: nothing can be placed
    harness.networkTime.reset(harness.clock.snapshot().generation + 1);
    sendRun(sender, 10, 0x0BAD0001);
    const uint8_t last[4] = {};  // malformed, to tell when the others have been read
    sender.sendRaw(last, sizeof(last));
    TEST_ASSERT(TestWait::waitUntil([&] { return receiver.getStatistics().malformedPackets == 1; },
                                    TestWait::kDefaultTimeout),
                "The receiver should read every packet");
    receiver.stop();
    TEST_ASSERT(receiver.getStatistics().packetsReceived == 10,
                "Only its sender's packets count (received " << receiver.getStatistics().packetsReceived << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 10: Transmitter Continuous Packet Flow
// ============================================================================

bool testTransmitterContinuousFlow() {
    std::cout << "Test: Transmitter Continuous Packet Flow (silence when nothing is written)... ";

    // AES67 requires continuous packets even when Core Audio writes nothing.
    // The transmitter should send silence-filled packets in that case.
    MediaClock clock;
    resetClock(clock);
    TxRouting routing;

    SDPSession sdp = createTestSDP("Continuous TX", "239.69.69.9", testPort(15020), 2, "L16");
    StreamID id = StreamID::generate();
    ChannelMapping mapping = createTestMapping(id, "Continuous TX", 2, 0);

    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing});
    bool started = transmitter.start();
    TEST_ASSERT(started, "Transmitter should start with nothing written");

    // Nothing is written, and it should still send packets (silence)
    TEST_ASSERT(TestWait::waitUntil([&] { return transmitter.getStatistics().bytesSent > 0; }),
                "Transmitter should send silence packets when nothing is written");

    transmitter.stop();

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 11: A failed send is not counted as sent (#115)
// ============================================================================

bool testTransmitterCountsFailedSends() {
    std::cout << "Test: Failed sends count as errors, not as packets sent... ";

    MediaClock clock;
    resetClock(clock);
    TxRouting routing;

    // 4 ms of 128 L24 channels is 73728 bytes a packet, more than a UDP
    // datagram can hold (65507), so every send fails
    SDPSession sdp = createTestSDP("Failing TX", "239.69.69.12", testPort(15026), 128, "L24", 48000, 192);
    sdp.ptime = 4;
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Failing TX", 128, 0);
    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing});
    TEST_ASSERT(transmitter.start(), "Transmitter should start");
    const bool failed = TestWait::waitUntil([&] { return transmitter.getStatistics().sendErrors >= 10; });
    TEST_ASSERT(failed, "Each failed send should count as an error (got "
                            << transmitter.getStatistics().sendErrors << " errors, "
                            << transmitter.getStatistics().packetsSent << " sent, "
                            << transmitter.getTransmitStatistics().packetsSkipped << " skipped)");
    transmitter.stop();

    const StatisticsSnapshot stats = transmitter.getStatistics();
    TEST_ASSERT(stats.packetsSent == 0 && stats.bytesSent == 0,
                "Nothing was sent (got " << stats.packetsSent << " packets, " << stats.bytesSent << " bytes)");
    TEST_ASSERT(transmitter.getTransmitStatistics().packetsSent == 0, "Nor by the transmit statistics");
    TEST_ASSERT(stats.malformedPackets == 0, "A failed send is not a malformed packet");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Test 12: Each receive stream reports its packets' margins (#320)
// ============================================================================

bool testReceiverReportsMargins() {
    std::cout << "Test: Receiver reports the margins its packets arrived with... ";

    SDPSession sdp = createTestSDP("Margin RX", "239.69.69.30", testPort(15060), 2, "L24");
    ChannelMapping mapping = createTestMapping(StreamID::generate(), "Margin RX", 2, 0);
    TestSupport::RxHarness harness;
    // The media clock stands still and network time is fixed to it, so a
    // packet's margin depends only on its timestamp, not on when it arrives
    constexpr int64_t kNow = 100000;
    harness.clock.reset(hostTimeNow(), kNow, 0.0);
    harness.networkTime.fix(0, harness.clock.snapshot().generation);
    RTPReceiver receiver(sdp, mapping, harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");

    TestSupport::LoopbackSender sender("239.69.69.30", testPort(15060));
    uint16_t sequence = 0;
    const auto send = [&](int64_t marginMs, uint32_t ssrc) {
        const int64_t end = kNow - TestSupport::kTestLinkOffset + marginMs * 48;
        // Every second sequence number: packets in a row must have timestamps in a row
        sender.sendL24(sequence, static_cast<uint32_t>(end - 48), 2, 0.25f, ssrc);
        sequence = static_cast<uint16_t>(sequence + 2);
    };
    const bool reported = TestWait::waitUntil([&] {
        send(2, 0x12345678);
        send(-1, 0x12345678);  // too late to play
        send(5, 0x12345678);
        send(12, 0x0BAD0001);  // another sender's
        const auto second = receiver.getMarginsLastSecond();
        return second && second->range.smallest == -1.0f && second->range.largest == 5.0f;
    });
    receiver.stop();
    const TimingRange all = receiver.takeMargins();
    TEST_ASSERT(reported, "A second's margins should be -1 to 5 ms (over the run " << all.smallest << " to "
                                                                                   << all.largest << ")");
    TEST_ASSERT(all.smallest == -1.0f && all.largest == 5.0f,
                "So should the whole run's (got " << all.smallest << " to " << all.largest << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

// ============================================================================
// Main Test Runner
// ============================================================================

// ============================================================================
// Test 13: The receive socket (#154)
// ============================================================================

bool testReceiverWorksWithAHighDescriptor() {
    std::cout << "Test: A receiver works with a descriptor select() has no room for... ";

    rlimit before{};
    TEST_ASSERT(getrlimit(RLIMIT_NOFILE, &before) == 0, "The descriptor limit should be readable");
    rlimit raised = before;
    raised.rlim_cur = std::max<rlim_t>(before.rlim_cur, FD_SETSIZE + 256);
    TEST_ASSERT(setrlimit(RLIMIT_NOFILE, &raised) == 0, "The descriptor limit should rise");
    std::vector<int> fillers;
    int last = 0;
    while (last >= 0 && last < FD_SETSIZE) {
        last = open("/dev/null", O_RDONLY);
        if (last >= 0) fillers.push_back(last);
    }

    const uint16_t port = testPort(15122);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(createTestSDP("High RX", "239.69.69.41", port, 2, "L24"),
                         createTestMapping(StreamID::generate(), "High RX", 2, 0), harness.context());
    const bool started = receiver.start();
    const int fd = receiver.socket().getFd();
    TestSupport::LoopbackSender sender("239.69.69.41", port);
    sendRun(sender, 10, 0x12345678);
    const bool heard = TestSupport::waitForDatagrams(receiver, 10);
    receiver.stop();
    for (const int filler : fillers) close(filler);
    setrlimit(RLIMIT_NOFILE, &before);

    TEST_ASSERT(started && fd >= FD_SETSIZE, "The receiver should start with a high descriptor (got " << fd << ")");
    TEST_ASSERT(heard, "It should receive (got " << receiver.getStatistics().packetsReceived << " packets)");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testReceiverDoesNotSpinOnErrors() {
    std::cout << "Test: A socket error does not make the receive loop spin... ";

    const uint16_t port = testPort(15124);
    TestSupport::RxHarness harness;
    RTPReceiver receiver(createTestSDP("Failing RX", "239.69.69.42", port, 2, "L24"),
                         createTestMapping(StreamID::generate(), "Failing RX", 2, 0), harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");
    for (const short events : {short{0}, short{POLLERR}, short{POLLHUP}, short{POLLNVAL}}) {
        const auto start = std::chrono::steady_clock::now();
        TestSupport::FailPolls fail(events);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const int calls = TestSupport::pollCalls;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        // At least 1 ms apart, and one call may have begun before
        TEST_ASSERT(calls > 0 && calls <= ms.count() + 2,
                    calls << " calls of poll() in " << ms.count() << " ms with events " << events);
    }

    TestSupport::LoopbackSender sender("239.69.69.42", port);
    sendRun(sender, 10, 0x12345678);
    TEST_ASSERT(TestSupport::waitForDatagrams(receiver, 10), "It should receive again once the errors are over");
    receiver.stop();

    std::cout << "PASS" << std::endl;
    return true;
}

SDPSession bufferTestSDP(uint16_t port, uint16_t channels, double ptime) {
    SDPSession sdp = createTestSDP("Buffer RX", "239.69.69.43", port, channels, "L24");
    sdp.ptime = ptime;
    sdp.framecount = framesPerPacket(sdp);
    return sdp;
}

bool testReceiveBufferFitsTheStream() {
    std::cout << "Test: The receive buffer is sized for the stream... ";

    const uint16_t port = testPort(15126);
    const auto bytes = [&](uint16_t channels, double ptime) {
        return RTPReceiver::receiveBufferBytes(bufferTestSDP(port, channels, ptime));
    };
    // 0.25 s x (audio bytes + 640 for each packet) per second
    TEST_ASSERT(bytes(8, 1.0) == 448000, "8 channels at 1 ms: got " << bytes(8, 1.0));
    TEST_ASSERT(bytes(8, 0.125) == 1568000, "8 channels at 125 us: got " << bytes(8, 0.125));
    TEST_ASSERT(bytes(2, 1.0) == RTPReceiver::kMinReceiveBufferBytes, "2 channels: got " << bytes(2, 1.0));
    TEST_ASSERT(bytes(83, 0.125) == RTPSocket::kMaxReceiveBufferBytes, "83 channels: got " << bytes(83, 0.125));

    TestSupport::RxHarness harness;
    RTPReceiver receiver(bufferTestSDP(port, 8, 1.0), createTestMapping(StreamID::generate(), "Buffer RX", 8, 0),
                         harness.context());
    TEST_ASSERT(receiver.start(), "The receiver should start");
    int actual = 0;
    socklen_t length = sizeof(actual);
    const int result = getsockopt(receiver.socket().getFd(), SOL_SOCKET, SO_RCVBUF, &actual, &length);
    receiver.stop();
    TEST_ASSERT(result == 0 && actual == 448000, "The socket should have that size (got " << actual << ")");

    std::cout << "PASS" << std::endl;
    return true;
}

bool testReceiveBufferHoldsPacketsWhileTheThreadIsLate() {
    std::cout << "Test: The receive buffer holds the packets of 250 ms... ";

    struct Case {
        uint16_t channels;
        double ptime;
        int packets;
    };
    for (const Case& c : {Case{1, 1.0, 250}, Case{8, 1.0, 250}, Case{1, 0.125, 2000}, Case{8, 0.125, 2000}}) {
        const uint16_t port = testPort(15128);
        const SDPSession sdp = bufferTestSDP(port, c.channels, c.ptime);
        RTPSocket socket;
        TEST_ASSERT(socket.openReceiver("127.0.0.1", port, 0, {}, RTPReceiver::receiveBufferBytes(sdp)),
                    "The socket should open");
        // All sent before the first is read
        TestSupport::LoopbackSender sender("127.0.0.1", port);
        for (int i = 0; i < c.packets; ++i) {
            sender.sendL24(static_cast<uint16_t>(i), static_cast<uint32_t>(i) * sdp.framecount, c.channels, 0.25f,
                           0x12345678, sdp.framecount);
        }
        int held = 0;
        RTPPacket packet;
        uint8_t buffer[2048];
        TestWait::waitUntil([&] {
            while (socket.receive(packet, buffer, sizeof(buffer)) > 0) ++held;
            return held >= c.packets;
        });
        TEST_ASSERT(held == c.packets, c.channels << " channels at " << c.ptime << " ms: held " << held << " of "
                                                  << c.packets);
    }

    std::cout << "PASS" << std::endl;
    return true;
}

int main() {
    // Send test packets like a hardware sender: a starved test thread would
    // send them after their timestamps, which the receiver rightly drops as late
    AudioThreadPriority::configureForRealTime();

    std::cout << "========================================" << std::endl;
    std::cout << "AES67 Integration Tests: Full Audio Path" << std::endl;
    std::cout << "========================================" << std::endl;
    std::cout << std::endl;

    std::cout << "RTP Receive Path Tests:" << std::endl;
    std::cout << "----------------------" << std::endl;
    testRTPReceiveToRingBuffer();
    std::cout << std::endl;

    std::cout << "RTP Transmit Path Tests:" << std::endl;
    std::cout << "-----------------------" << std::endl;
    testTransmitRate();
    std::cout << std::endl;

    std::cout << "Full Loopback Tests:" << std::endl;
    std::cout << "-------------------" << std::endl;
    testFullLoopback();
    std::cout << std::endl;

    std::cout << "Buffer Edge Case Tests:" << std::endl;
    std::cout << "----------------------" << std::endl;
    testUnderrunBehavior();
    std::cout << std::endl;

    std::cout << "Channel Isolation Tests:" << std::endl;
    std::cout << "-----------------------" << std::endl;
    testMultiStreamChannelIsolation();
    std::cout << std::endl;

    std::cout << "Encoding Round-Trip Tests:" << std::endl;
    std::cout << "-------------------------" << std::endl;
    testEncodingRoundTrip();
    std::cout << std::endl;

    std::cout << "Channel Mapping Tests:" << std::endl;
    std::cout << "---------------------" << std::endl;
    testChannelMappingThroughReceiver();
    std::cout << std::endl;

    std::cout << "Statistics Tests:" << std::endl;
    std::cout << "----------------" << std::endl;
    testReceiverStatistics();
    testLatePacketsAreJudgedByArrival();
    testReceiverLossWithReordering();
    testReceiverLossAfterSenderRestart();
    testReceiverLossAcrossRestart();
    testReceiverCountsUnreadableDatagrams();
    testMalformedFloodIsNotLogged();
    testReceiverIgnoresPacketsSentToTheHost();
    testReceiverAppliesTheSourceFilter();
    testForeignPacketsAreNotReceived();
    testForeignPacketsAreNotReceivedWithoutAClock();
    std::cout << std::endl;

    std::cout << "Continuous Flow Tests:" << std::endl;
    std::cout << "---------------------" << std::endl;
    testTransmitterContinuousFlow();
    testTransmitterCountsFailedSends();
    std::cout << std::endl;

    std::cout << "Receive Socket Tests:" << std::endl;
    std::cout << "--------------------" << std::endl;
    testReceiverWorksWithAHighDescriptor();
    testReceiverDoesNotSpinOnErrors();
    testReceiveBufferFitsTheStream();
    testReceiveBufferHoldsPacketsWhileTheThreadIsLate();
    std::cout << std::endl;

    std::cout << "Packet Margin Tests:" << std::endl;
    std::cout << "-------------------" << std::endl;
    testReceiverReportsMargins();
    std::cout << std::endl;

    std::cout << "========================================" << std::endl;
    std::cout << "Test Results:" << std::endl;
    std::cout << "  Passed: " << testsPassed << std::endl;
    std::cout << "  Failed: " << testsFailed << std::endl;
    std::cout << "========================================" << std::endl;

    return testsFailed == 0 ? 0 : 1;
}
