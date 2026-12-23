//
// TestRTPReceiverPackets.cpp
// AES67 macOS Driver
// RTPReceiver's packet path without a socket (#248): each test passes single
// packets and their arrival times to the receiver, on a media clock it sets
// itself, and reads the playout buffer as the IO thread would. Nothing here
// waits or depends on the machine's speed.
//

#include "../NetworkEngine/Clock/ClockSourceSetting.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "RTPReceiverTestAccess.h"
#include "RxTestSupport.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;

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

// The test's media clock: position 0 at kStartHost, then one sample every
// kTicksPerSample. A power of two, so arrival positions are exact.
constexpr uint64_t kStartHost = 1000000;
constexpr uint64_t kTicksPerSample = 1024;

// The time the receivers go by for isConnected()
constexpr int64_t kStartNs = 5000000000;
int64_t testNowNs = kStartNs;

// PTP's mapping in these tests: media position minus network time
constexpr int64_t kPtpOffset = 1000000;

constexpr uint32_t kSsrc = 0x12345678;
constexpr uint32_t kOtherSsrc = 0x0BAD0001;

SDPSession makeSdp(const std::string& encoding, uint16_t channels, double frames, uint32_t sampleRate = 48000) {
    SDPSession sdp;
    sdp.sessionName = "Packets RX";
    sdp.connectionAddress = "239.69.96.1";
    sdp.encoding = encoding;
    sdp.payloadType = kPayloadTypeL24;
    sdp.numChannels = channels;
    sdp.sampleRate = sampleRate;
    sdp.ptime = frames * 1000.0 / sampleRate;
    sdp.framecount = framesPerPacket(sdp);
    return sdp;
}

/// The L24 stream most tests use: 2 channels, 48 frames in each packet
SDPSession makeSdp() { return makeSdp("L24", 2, kFramesPerPacket); }

ChannelMapping makeMapping(const SDPSession& sdp, uint16_t deviceChannel) {
    ChannelMapping mapping;
    mapping.streamName = sdp.sessionName;
    mapping.streamChannelCount = sdp.numChannels;
    mapping.deviceChannelStart = deviceChannel;
    mapping.deviceChannelCount = sdp.numChannels;
    return mapping;
}

/// Bytes that all decode to something other than silence
std::vector<uint8_t> audioBytes(size_t size, uint8_t value = 0x10) { return std::vector<uint8_t>(size, value); }

/// The L24 sample made of three such bytes
float l24Of(uint8_t value) { return static_cast<float>(value * 0x010101) / 8388608.0f; }

/// A receiver ready for packets, on a clock and a network time mapping the
/// test controls.
class Bench {
public:
    enum class Mapping { Ptp, ByArrival };

    explicit Bench(const SDPSession& sdp, uint16_t deviceChannel = 0, Mapping mapping = Mapping::Ptp,
                   RecoveredClockSource* recovery = nullptr, const std::string& clockStream = {})
        : receiver(sdp, makeMapping(sdp, deviceChannel), contextWith(recovery, clockStream)) {
        testNowNs = kStartNs;
        RTPReceiverTestAccess::setClock(receiver, [] { return testNowNs; });
        harness.clock.reset(kStartHost, 0, 1.0 / static_cast<double>(kTicksPerSample));
        if (mapping == Mapping::Ptp) fixToPtp();
        CHECK(RTPReceiverTestAccess::prepare(receiver), "the receiver should be ready for packets");
    }
    ~Bench() { RTPReceiverTestAccess::finish(receiver); }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;

    void fixToPtp() { harness.networkTime.fix(kPtpOffset, harness.clock.snapshot().generation); }

    /// Passes the packet to the receiver as if it arrived at media position
    /// `arrival`.
    void deliver(RTP::RTPPacket packet, std::vector<uint8_t> payload, int64_t arrival) {
        deliver(packet, std::move(payload), arrival, arrival);
    }
    /// As if the receive thread was held up, and looks at it at `seenAt`.
    void deliver(RTP::RTPPacket packet, std::vector<uint8_t> payload, int64_t arrival, int64_t seenAt) {
        packet.payload = payload.data();
        packet.payloadSize = payload.size();
        RTPReceiverTestAccess::deliver(receiver, packet, hostAt(arrival), hostAt(seenAt));
    }

    static uint64_t hostAt(int64_t position) { return kStartHost + static_cast<uint64_t>(position) * kTicksPerSample; }

    struct Heard {
        size_t written{0};           // frames the receiver wrote for these positions
        std::vector<float> samples;  // silence where it wrote none
    };

    /// What the IO thread reads for one device channel.
    Heard hear(int64_t position, size_t frames, uint32_t deviceChannel = 0) {
        std::vector<float> device(frames * RxRouting::kDeviceChannels, 0.0f);
        Heard heard;
        harness.routing.read([&](const RxRouting::Route& route) {
            heard.written += route.buffer->read(position, frames, device.data(), RxRouting::kDeviceChannels,
                                                route.deviceChannelStart);
        });
        for (size_t f = 0; f < frames; ++f) {
            heard.samples.push_back(device[f * RxRouting::kDeviceChannels + deviceChannel]);
        }
        return heard;
    }

    /// All `frames` frames at `position` were written, and hold `value`.
    bool plays(int64_t position, float value, size_t frames = kFramesPerPacket) {
        const Heard heard = hear(position, frames);
        return heard.written == frames && heard.samples == std::vector<float>(frames, value);
    }

    bool isSilent(int64_t position, size_t frames = kFramesPerPacket) { return hear(position, frames).written == 0; }

    RxHarness harness;
    RTPReceiver receiver;

private:
    RxContext contextWith(RecoveredClockSource* recovery, const std::string& clockStream) {
        RxContext context = harness.context();
        context.clockRecovery = recovery;
        context.clockStream = clockStream;
        return context;
    }
};

RTP::RTPPacket header(uint16_t sequence, uint32_t timestamp, uint32_t ssrc = kSsrc) {
    RTP::RTPPacket packet;
    packet.header.payloadType = kPayloadTypeL24;
    packet.header.sequenceNumber = sequence;
    packet.header.timestamp = timestamp;
    packet.header.ssrc = ssrc;
    return packet;
}

/// Packet `n` of makeSdp()'s stream under PTP: its timestamp, and where it plays
constexpr uint32_t timestampOf(int n) { return 4800 + static_cast<uint32_t>(n) * kFramesPerPacket; }
constexpr int64_t positionOf(int n) { return kPtpOffset + timestampOf(n); }

/// Passes on packet `n`, arriving as its last frame is due on the media clock
/// (a whole link offset before that frame plays).
void deliverPacket(Bench& bench, int n, uint8_t value = 0x10, uint32_t ssrc = kSsrc, uint16_t firstSequence = 0) {
    bench.deliver(header(static_cast<uint16_t>(firstSequence + n), timestampOf(n), ssrc),
                  audioBytes(kFramesPerPacket * 2 * 3, value), positionOf(n) + kFramesPerPacket);
}

void testPayloadSizes() {
    std::cout << "A packet must hold the stream's channels for one packet time" << std::endl;
    struct Case {
        const char* what;
        SDPSession sdp;
        size_t bytes;
        size_t frames;  // written; 0 if the packet is refused
    };
    const SDPSession wide = makeSdp("L24", 8, 48);
    const SDPSession cd = makeSdp("L24", 8, 44.1, 44100);
    const Case cases[] = {
        {"8 channels x 48 frames", wide, 48 * 24, 48},
        {"one frame short", wide, 47 * 24, 0},
        {"one frame too many", wide, 49 * 24, 0},
        {"one byte short", wide, 48 * 24 - 1, 0},
        {"5 bytes too many", wide, 48 * 24 + 5, 0},
        {"4 channels x 48 frames", wide, 48 * 12, 0},
        {"no payload", wide, 0, 0},
        {"L16 payload in an L24 stream", wide, 48 * 16, 0},
        {"L16, 8 channels x 48 frames", makeSdp("L16", 8, 48), 48 * 16, 48},
        {"L24 payload in an L16 stream", makeSdp("L16", 8, 48), 48 * 24, 0},
        {"43 frames at 44.1 kHz", cd, 43 * 24, 0},
        {"44 frames at 44.1 kHz", cd, 44 * 24, 44},
        {"45 frames at 44.1 kHz", cd, 45 * 24, 45},
        {"46 frames at 44.1 kHz", cd, 46 * 24, 0},
        {"47 frames at 44.1 kHz", cd, 47 * 24, 0},
        {"48 frames at 44.1 kHz, AES67's packet (#509)", cd, 48 * 24, 48},
        {"49 frames at 44.1 kHz", cd, 49 * 24, 0},
        // The other packet times have the counts of 48 kHz too (#522)
        {"12 frames in 0.25 ms at 44.1 kHz", makeSdp("L24", 8, 11.025, 44100), 12 * 24, 12},
        {"13 frames in 0.25 ms at 44.1 kHz", makeSdp("L24", 8, 11.025, 44100), 13 * 24, 0},
        {"192 frames in 4 ms at 44.1 kHz", makeSdp("L24", 2, 176.4, 44100), 192 * 6, 192},
        {"191 frames in 4 ms at 44.1 kHz", makeSdp("L24", 2, 176.4, 44100), 191 * 6, 0},
        // The limits on any stream, on streams whose packets reach them
        {"1500 bytes", makeSdp("L24", 2, 250), 1500, 250},
        {"1506 bytes", makeSdp("L24", 2, 251), 1506, 0},
        {"512 frames", makeSdp("L16", 1, 512), 1024, 512},
        {"513 frames", makeSdp("L16", 1, 513), 1026, 0},
    };
    constexpr uint32_t kTimestamp = 4800;
    constexpr int64_t kPosition = kPtpOffset + kTimestamp;
    for (const auto& c : cases) {
        Bench bench(c.sdp);
        const auto frames = static_cast<int64_t>(framesPerPacket(c.sdp));
        bench.deliver(header(1, kTimestamp), audioBytes(c.bytes), kPosition + frames);
        const auto stats = bench.receiver.getStatistics();
        const bool accepted = c.frames > 0;
        CHECK(stats.packetsReceived == (accepted ? 1u : 0u) && stats.malformedPackets == (accepted ? 0u : 1u),
              c.what << ": should be " << (accepted ? "accepted" : "refused") << " (received " << stats.packetsReceived
                     << ", malformed " << stats.malformedPackets << ")");
        CHECK(stats.bytesReceived == (accepted ? c.bytes : 0u), c.what << ": bytes received " << stats.bytesReceived);
        CHECK(bench.receiver.isConnected() == accepted, c.what << ": only a packet of the stream connects it");
        const size_t written = bench.hear(kPosition, 1024).written;
        CHECK(written == c.frames, c.what << ": should write " << c.frames << " frames (wrote " << written << ")");
    }

    // What the log says about a refused packet
    struct Refused {
        SDPSession sdp;
        size_t bytes;
        const char* text;
    };
    const Refused refused[] = {
        {cd, 46 * 24, "1104 bytes of audio, expected 44 to 45 or 48 frames of 8 channels"},
        {makeSdp("L24", 2, 176.4, 44100), 100 * 6,
         "600 bytes of audio, expected 176 to 177 or 192 frames of 2 channels"},
        {wide, 47 * 24, "1128 bytes of audio, expected 48 to 48 frames of 8 channels"},
        // 48 frames are right for this stream, but too big (#522)
        {makeSdp("L16", 16, 44.1, 44100), 48 * 32, "1536 bytes of audio, and the driver receives at most 1500"},
    };
    for (const auto& r : refused) {
        Bench bench(r.sdp);
        bench.deliver(header(1, kTimestamp), audioBytes(r.bytes), kPosition + framesPerPacket(r.sdp));
        CHECK(bench.receiver.lastMalformedText() == r.text,
              "should say \"" << r.text << "\" (" << bench.receiver.lastMalformedText() << ")");
    }
}

void testConnected() {
    std::cout << "A stream is connected until a second has passed without a packet" << std::endl;
    constexpr int64_t kSecondNs = 1000000000;
    Bench bench(makeSdp());
    CHECK(!bench.receiver.isConnected() && bench.receiver.getTimeSinceLastPacket() == -1, "no packet has come yet");
    deliverPacket(bench, 0);
    testNowNs = kStartNs + kSecondNs - 1;
    CHECK(bench.receiver.isConnected(), "just under a second after the packet");
    testNowNs = kStartNs + kSecondNs;
    CHECK(!bench.receiver.isConnected(), "a second after the packet");
    CHECK(bench.receiver.getTimeSinceLastPacket() == 1000, "the time since the packet");
    deliverPacket(bench, 1);
    CHECK(bench.receiver.isConnected(), "connected again by the next packet");
}

// #577: the counters start over with each run, but this doesn't
void testHadPacketsOutlastsTheCounters() {
    std::cout << "#577: a receiver knows after a restart that packets had come" << std::endl;
    Bench used(makeSdp());
    CHECK(!used.receiver.hadPackets(), "none yet");
    used.receiver.resetStatistics();
    CHECK(!used.receiver.hadPackets(), "a restart alone changes nothing");
    deliverPacket(used, 0);
    CHECK(used.receiver.hadPackets(), "a packet came");
    used.receiver.resetStatistics();
    CHECK(used.receiver.getStatistics().packetsReceived == 0 && used.receiver.hadPackets(), "also after a restart");

    Bench refused(makeSdp());
    RTP::RTPPacket packet = header(0, timestampOf(0));
    packet.header.payloadType = kPayloadTypeL24 + 1;
    refused.deliver(packet, audioBytes(kFramesPerPacket * 2 * 3), positionOf(0) + kFramesPerPacket);
    CHECK(refused.receiver.hadPackets(), "one the stream can't use counts too");
}

// #554: a sender that keeps moving its timestamps
void testReanchorsAreLoggedOnceAMinute() {
    std::cout << "The first re-anchor is logged at once, the next ones at most once a minute" << std::endl;
    constexpr int64_t kSecondNs = 1000000000;
    constexpr int kMostPackets = 1000;
    SDPSession sdp = makeSdp();
    sdp.sessionName = "Packets\x1b RX";
    Bench bench(sdp);
    int n = 0;
    uint32_t moved = 0;
    const auto send = [&] {
        bench.deliver(header(static_cast<uint16_t>(n), timestampOf(n) + moved), audioBytes(kFramesPerPacket * 2 * 3),
                      positionOf(n) + kFramesPerPacket);
        ++n;
    };
    const auto reanchor = [&] {
        const uint64_t before = bench.receiver.getPlacementStatistics().reanchors;
        moved += 48000;
        for (int i = 0; i < kMostPackets && bench.receiver.getPlacementStatistics().reanchors == before; ++i) send();
        CHECK(bench.receiver.getPlacementStatistics().reanchors == before + 1, "the stream should be placed again");
    };
    const auto waiting = [&] {
        const auto line = RTPReceiverTestAccess::takeReanchorLine(bench.receiver);
        CHECK(!line || line->underPtp, "they happened under PTP");
        return std::string(line ? line->text : "");
    };
    const auto endsWith = [](const std::string& text, const std::string& end) {
        return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
    };

    for (int i = 0; i < 20; ++i) send();
    reanchor();
    testNowNs = kStartNs + 61 * kSecondNs;
    CHECK(waiting().empty(), "the first is logged with its packet, so nothing waits");

    // More than a minute after the first: logged with its packet too
    reanchor();
    for (int i = 0; i < 3; ++i) reanchor();
    testNowNs = kStartNs + 120 * kSecondNs;
    CHECK(waiting().empty(), "59 s after the last line the others still wait");
    testNowNs = kStartNs + 121 * kSecondNs;
    const std::string line = waiting();
    CHECK(line.rfind("RTPReceiver: re-anchored timeline at ssrc=12345678 ", 0) == 0 &&
              endsWith(line, "(stream=Packets? RX); 3 since the last such line, this one 60 s ago"),
          "a minute after it, one line stands for all three (got '" << line << "')");
    testNowNs = kStartNs + 600 * kSecondNs;
    CHECK(waiting().empty(), "and they are logged once");
}

void testReanchorLogText() {
    std::cout << "A re-anchor that didn't wait has the line as it is, and a long line keeps its count" << std::endl;
    const auto at = [](int seconds) { return ReanchorLog::Time(std::chrono::seconds(3600 + seconds)); };
    const auto text = [](const std::optional<ReanchorLog::Line>& line) { return std::string(line ? line->text : ""); };
    ReanchorLog log;
    CHECK(!log.take(at(0)), "nothing to log yet");
    log.add("first", false, at(0));
    CHECK(text(log.take(at(0))) == "first", "the first line is unchanged");
    log.add("second", false, at(60));
    CHECK(text(log.take(at(60))) == "second", "so is one on its own a minute later");
    const std::string longLine(1000, 'x');
    log.add("third", false, at(61));
    log.add(longLine.c_str(), false, at(62));
    CHECK(!log.take(at(119)), "less than a minute after the last line");
    CHECK(text(log.take(at(120))) == std::string(ReanchorLog::kMaxLine - 1, 'x') +
                                         "; 2 since the last such line, this one 58 s ago",
          "a long line is cut, its count isn't");

    // PTP let go while the first of these two waited
    log.add("under PTP", true, at(121));
    log.add("without PTP", false, at(122));
    const auto both = log.take(at(180));
    CHECK(both && both->underPtp, "a line that stands for one under PTP says so");
    log.add("without PTP", false, at(240));
    const auto alone = log.take(at(240));
    CHECK(alone && !alone->underPtp, "the next line doesn't");
}

void testHeaderChecks() {
    std::cout << "The RTP version and payload type must be the stream's" << std::endl;
    Bench bench(makeSdp());
    const auto arrival = positionOf(0) + kFramesPerPacket;
    const auto payload = audioBytes(kFramesPerPacket * 2 * 3);

    RTP::RTPPacket packet = header(0, timestampOf(0));
    packet.header.version = 1;
    bench.deliver(packet, payload, arrival);
    CHECK(bench.receiver.getStatistics().malformedPackets == 1, "version 1 should be refused");

    packet = header(0, timestampOf(0));
    packet.header.payloadType = kPayloadTypeL24 + 1;
    bench.deliver(packet, payload, arrival);
    CHECK(bench.receiver.getStatistics().malformedPackets == 2, "another payload type should be refused");

    CHECK(bench.receiver.getStatistics().packetsReceived == 0, "neither counts as received");
    CHECK(bench.isSilent(positionOf(0)), "neither should be written");
    deliverPacket(bench, 0);
    CHECK(bench.receiver.getStatistics().packetsReceived == 1 && bench.plays(positionOf(0), l24Of(0x10)),
          "the same packet with the right header should play");
}

// #144: the refused packet has the next sequence number and half the frames.
// Were it the reference for the next timestamp, the good packet after it
// would be refused too.
void testRefusedPacketIsNotTheReference() {
    std::cout << "A refused packet doesn't cost the next one" << std::endl;
    Bench bench(makeSdp());
    deliverPacket(bench, 0);
    bench.deliver(header(1, timestampOf(1)), audioBytes(kFramesPerPacket / 2 * 2 * 3),
                  positionOf(1) + kFramesPerPacket);
    deliverPacket(bench, 2);
    const auto stats = bench.receiver.getStatistics();
    CHECK(stats.packetsReceived == 2 && stats.malformedPackets == 1,
          "only the short packet should be refused (received " << stats.packetsReceived << ", malformed "
                                                               << stats.malformedPackets << ")");
    CHECK(stats.packetsLost == 1, "its place in the sequence is lost (got " << stats.packetsLost << ")");
    CHECK(bench.isSilent(positionOf(1)), "the short packet should leave silence");
    CHECK(bench.plays(positionOf(2), l24Of(0x10)), "the packet after it should play");
}

void testSampleFormats() {
    std::cout << "L16 and L24 samples are signed and big-endian, and go to the mapped channels" << std::endl;
    struct Case {
        const char* encoding;
        std::vector<uint8_t> payload;  // 6 frames of 2 channels
        std::vector<float> first;      // what each channel should play
        std::vector<float> second;
    };
    const Case cases[] = {
        {"L16",
         {0x7F, 0xFF, 0x20, 0x00,  //
          0x80, 0x00, 0xE0, 0x00,  //
          0x00, 0x01, 0x20, 0x00,  //
          0xFF, 0xFF, 0xE0, 0x00,  //
          0x00, 0x00, 0x20, 0x00,  //
          0x12, 0x34, 0xE0, 0x00},
         {32767 / 32768.0f, -1.0f, 1 / 32768.0f, -1 / 32768.0f, 0.0f, 0x1234 / 32768.0f},
         {0.25f, -0.25f, 0.25f, -0.25f, 0.25f, -0.25f}},
        {"L24",
         {0x7F, 0xFF, 0xFF, 0x20, 0x00, 0x00,  //
          0x80, 0x00, 0x00, 0xE0, 0x00, 0x00,  //
          0x00, 0x00, 0x01, 0x20, 0x00, 0x00,  //
          0xFF, 0xFF, 0xFF, 0xE0, 0x00, 0x00,  //
          0x00, 0x00, 0x00, 0x20, 0x00, 0x00,  //
          0x12, 0x34, 0x56, 0xE0, 0x00, 0x00},
         {8388607 / 8388608.0f, -1.0f, 1 / 8388608.0f, -1 / 8388608.0f, 0.0f, 0x123456 / 8388608.0f},
         {0.25f, -0.25f, 0.25f, -0.25f, 0.25f, -0.25f}},
    };
    constexpr size_t kFrames = 6;
    constexpr uint32_t kTimestamp = 4800;
    constexpr int64_t kPosition = kPtpOffset + kTimestamp;
    const std::vector<float> silence(kFrames, 0.0f);
    for (const auto& c : cases) {
        Bench bench(makeSdp(c.encoding, 2, kFrames), 10);
        bench.deliver(header(1, kTimestamp), c.payload, kPosition + static_cast<int64_t>(kFrames));
        CHECK(bench.hear(kPosition, kFrames, 10).samples == c.first, c.encoding << ": the first channel's samples");
        CHECK(bench.hear(kPosition, kFrames, 11).samples == c.second, c.encoding << ": the second channel's samples");
        CHECK(bench.hear(kPosition, kFrames, 9).samples == silence &&
                  bench.hear(kPosition, kFrames, 12).samples == silence,
              c.encoding << ": the device channels either side should stay silent");
    }
}

void testTrim() {
    std::cout << "#172: a trim changes its own stream's level only, and 0 dB changes nothing" << std::endl;
    // One frame: 0.25 and -1 as L24, and as L16
    const std::vector<uint8_t> l24 = {0x20, 0x00, 0x00, 0x80, 0x00, 0x00};
    const std::vector<uint8_t> l16 = {0x20, 0x00, 0x80, 0x00};
    struct Case {
        double trimDb;
        float gain;
    };
    // 10 times -1 is past full scale: it must not be clipped here
    for (const Case& c : {Case{0.0, 1.0f}, Case{20.0, 10.0f}, Case{-20.0, 0.1f}, Case{-6.0, 0.50118723f}}) {
        for (const char* encoding : {"L24", "L16"}) {
            const auto& frame = std::string(encoding) == "L24" ? l24 : l16;
            constexpr size_t kFrames = 48;
            std::vector<uint8_t> payload;
            for (size_t f = 0; f < kFrames; ++f) payload.insert(payload.end(), frame.begin(), frame.end());

            const SDPSession sdp = makeSdp(encoding, 2, kFrames);
            Bench bench(sdp, 10);  // without a trim
            RTPReceiver trimmed(sdp, makeMapping(sdp, 12), bench.harness.context(), "", c.trimDb);
            CHECK(RTPReceiverTestAccess::prepare(trimmed), "the trimmed stream should be ready");
            constexpr uint32_t kTimestamp = 4800;
            constexpr int64_t kPosition = kPtpOffset + kTimestamp;
            const int64_t arrival = kPosition + static_cast<int64_t>(kFrames);
            bench.deliver(header(1, kTimestamp), payload, arrival);
            RTP::RTPPacket packet = header(1, kTimestamp);
            packet.payload = payload.data();
            packet.payloadSize = payload.size();
            RTPReceiverTestAccess::deliver(trimmed, packet, Bench::hostAt(arrival));

            const auto all = [&](uint32_t channel, float value) {
                const auto samples = bench.hear(kPosition, kFrames, channel).samples;
                for (const float sample : samples) {
                    const bool same = c.gain == 1.0f ? sample == value : std::fabs(sample - value) < 1e-6f;
                    if (!same) return false;
                }
                return samples.size() == kFrames;
            };
            CHECK(all(12, 0.25f * c.gain) && all(13, -1.0f * c.gain),
                  encoding << ", " << c.trimDb << " dB: both channels should have the trim");
            CHECK(bench.hear(kPosition, kFrames, 10).samples == std::vector<float>(kFrames, 0.25f) &&
                      bench.hear(kPosition, kFrames, 11).samples == std::vector<float>(kFrames, -1.0f),
                  encoding << ", " << c.trimDb << " dB: the stream beside it should stay as sent");
            RTPReceiverTestAccess::finish(trimmed);
        }
    }
}

void testLossAndReordering() {
    std::cout << "Lost, swapped, repeated and late packets are counted and placed" << std::endl;
    // The sequence crosses its 16-bit wrap. 4 and 5 swap, 6 comes twice, 8
    // comes after 11, and 13 never comes
    const int order[] = {0, 1, 2, 3, 5, 4, 6, 6, 7, 9, 10, 11, 8, 12, 14, 15};
    constexpr uint16_t kFirstSequence = 65530;
    const auto valueOf = [](int n) { return static_cast<uint8_t>(n + 1); };
    Bench bench(makeSdp());
    int64_t arrival = positionOf(1);
    for (const int n : order) {
        bench.deliver(header(static_cast<uint16_t>(kFirstSequence + n), timestampOf(n)),
                      audioBytes(kFramesPerPacket * 2 * 3, valueOf(n)), arrival);
        arrival += kFramesPerPacket;
    }
    const auto stats = bench.receiver.getStatistics();
    CHECK(stats.packetsReceived == 16, "every packet counts as received (got " << stats.packetsReceived << ")");
    CHECK(stats.bytesReceived == 16 * kFramesPerPacket * 2 * 3, "with its bytes (got " << stats.bytesReceived << ")");
    CHECK(stats.malformedPackets == 0, "none is malformed (got " << stats.malformedPackets << ")");
    CHECK(stats.packetsLost == 1, "only 13 is lost (got " << stats.packetsLost << ")");
    CHECK(stats.outOfOrderPackets == 3,
          "4, the second 6 and 8 are out of order (got " << stats.outOfOrderPackets << ")");
    for (int n = 0; n < 16; ++n) {
        if (n == 13) {
            CHECK(bench.isSilent(positionOf(n)), "packet 13 should be silence of its own length");
        } else {
            CHECK(bench.plays(positionOf(n), l24Of(valueOf(n))), "packet " << n << " should play in its own place");
        }
    }
}

void testLateAndEarlyPackets() {
    std::cout << "Packets outside the playable window are counted and not written" << std::endl;
    // Margin: how far a packet's end is ahead of the read point as it
    // arrives. Playable from 1 to two link offsets
    struct Case {
        int64_t margin;
        bool plays;
    };
    const Case cases[] = {{kTestLinkOffset, true},     {1, true},  {0, false}, {kTestLinkOffset, true},
                          {2 * kTestLinkOffset, true}, {2 * kTestLinkOffset + 1, false}};
    Bench bench(makeSdp());
    int n = 0;
    for (const auto& c : cases) {
        const int64_t arrival = positionOf(n) + kFramesPerPacket + kTestLinkOffset - c.margin;
        bench.deliver(header(static_cast<uint16_t>(n), timestampOf(n)), audioBytes(kFramesPerPacket * 2 * 3), arrival);
        ++n;
    }
    for (n = 0; n < 6; ++n) {
        const size_t written = bench.hear(positionOf(n), kFramesPerPacket).written;
        CHECK(written == (cases[n].plays ? kFramesPerPacket : 0u),
              "margin " << cases[n].margin << ": wrote " << written << " frames");
    }
    const auto placement = bench.receiver.getPlacementStatistics();
    CHECK(placement.lateDrops == 1, "one packet is late (got " << placement.lateDrops << ")");
    CHECK(placement.earlyDrops == 1, "one packet is early (got " << placement.earlyDrops << ")");
    CHECK(placement.reanchors == 0, "neither moves the timeline");
    const auto stats = bench.receiver.getStatistics();
    CHECK(stats.packetsReceived == 6 && stats.packetsLost == 0, "they were received, not lost (received "
                                                                    << stats.packetsReceived << ", lost "
                                                                    << stats.packetsLost << ")");
}

void testMissedPlayout() {
    std::cout << "A packet written after the IO thread read its place is counted" << std::endl;
    Bench bench(makeSdp());
    deliverPacket(bench, 0);
    CHECK(bench.isSilent(positionOf(1)), "packet 1 has not come when the IO thread reads its place");
    deliverPacket(bench, 1);
    CHECK(bench.receiver.getPlacementStatistics().missedPlayout == 1, "it missed its playout");
    deliverPacket(bench, 2);
    CHECK(bench.receiver.getPlacementStatistics().missedPlayout == 1, "the packet after what was read didn't");
    CHECK(bench.plays(positionOf(1), l24Of(0x10)), "packet 1 is still written, for a reader further behind");
}

void testPlacedByTimestampUnderPtp() {
    std::cout << "Under PTP a packet goes where its timestamp says, whenever it arrives" << std::endl;
    constexpr uint32_t kMediaClockOffset = 1000;
    SDPSession sdp = makeSdp();
    sdp.mediaClockType = "direct=" + std::to_string(kMediaClockOffset);
    Bench bench(sdp);
    // The 32-bit timestamps wrap to 0 at the third packet
    constexpr int64_t kFirst = (int64_t{1} << 32) - kMediaClockOffset - 2 * int64_t{kFramesPerPacket};
    const int64_t jitter[] = {0, 100, -40, 7, 150, -90};
    for (int n = 0; n < 6; ++n) {
        const int64_t networkTime = kFirst + n * int64_t{kFramesPerPacket};
        bench.deliver(header(static_cast<uint16_t>(n), static_cast<uint32_t>(networkTime + kMediaClockOffset)),
                      audioBytes(kFramesPerPacket * 2 * 3, static_cast<uint8_t>(n + 1)),
                      kPtpOffset + networkTime + kFramesPerPacket + jitter[n]);
    }
    for (int n = 0; n < 6; ++n) {
        CHECK(bench.plays(kPtpOffset + kFirst + n * int64_t{kFramesPerPacket}, l24Of(static_cast<uint8_t>(n + 1))),
              "packet " << n << " should play in its own place");
    }
    CHECK(bench.isSilent(kPtpOffset + kFirst - kFramesPerPacket) &&
              bench.isSilent(kPtpOffset + kFirst + 6 * int64_t{kFramesPerPacket}),
          "nothing should be written either side");
}

void testPlacedByArrivalWithoutPtp() {
    std::cout << "Without PTP the first packet ends as it arrives, and the others follow its timestamp" << std::endl;
    Bench bench(makeSdp(), 0, Bench::Mapping::ByArrival);
    constexpr uint32_t kFirstTimestamp = 777;
    constexpr int64_t kFirstArrival = 50000;
    constexpr int64_t kFirstPosition = kFirstArrival - kFramesPerPacket;
    const int64_t jitter[] = {0, 100, -40, 7, 150, -30};
    for (int n = 0; n < 6; ++n) {
        const int64_t offset = n * int64_t{kFramesPerPacket};
        bench.deliver(header(static_cast<uint16_t>(n), static_cast<uint32_t>(kFirstTimestamp + offset)),
                      audioBytes(kFramesPerPacket * 2 * 3, static_cast<uint8_t>(n + 1)),
                      kFirstArrival + offset + jitter[n]);
    }
    for (int n = 0; n < 6; ++n) {
        CHECK(bench.plays(kFirstPosition + n * int64_t{kFramesPerPacket}, l24Of(static_cast<uint8_t>(n + 1))),
              "packet " << n << " should play in its own place");
    }
    CHECK(bench.harness.networkTime.offset() == kFirstPosition - kFirstTimestamp,
          "the shared mapping should be anchored where the first packet was");
}

void testAnotherSender() {
    std::cout << "Another sender's packets are not received or written, with or without a mapping" << std::endl;
    Bench bench(makeSdp());
    for (int n = 0; n < 5; ++n) deliverPacket(bench, n);
    deliverPacket(bench, 4, 0x20, kOtherSsrc, 20000);  // the place packet 4 has just been written to
    deliverPacket(bench, 5);
    auto stats = bench.receiver.getStatistics();
    CHECK(stats.packetsReceived == 6 && stats.packetsLost == 0 && stats.malformedPackets == 0,
          "only the stream's 6 packets count (received " << stats.packetsReceived << ", lost " << stats.packetsLost
                                                         << ", malformed " << stats.malformedPackets << ")");
    CHECK(bench.receiver.getPlacementStatistics().foreignDrops == 1, "the other sender's is counted apart");
    CHECK(bench.plays(positionOf(4), l24Of(0x10)), "packet 4 should still play");
    CHECK(bench.plays(positionOf(5), l24Of(0x10)), "the stream should go on");

    // The mapping of a timeline the clock hasn't reached: nothing can be placed
    bench.harness.networkTime.reset(bench.harness.clock.snapshot().generation + 1);
    deliverPacket(bench, 6);
    deliverPacket(bench, 6, 0x20, kOtherSsrc, 20000);
    stats = bench.receiver.getStatistics();
    CHECK(stats.packetsReceived == 7, "only the stream's packet counts (received " << stats.packetsReceived << ")");
    CHECK(bench.isSilent(positionOf(6)), "neither should be written");
    bench.fixToPtp();
    deliverPacket(bench, 7);
    CHECK(bench.plays(positionOf(7), l24Of(0x10)), "packets play again once the mapping is the clock's");
}

// #315: PTP takes the clock while the receive thread is held up. The sender is
// on the same Mac, so its timestamps move onto PTP time at that moment, and the
// packets waiting in the socket are from before it. They must not take the
// stream off PTP's mapping, however many they are. A sender that really isn't
// on PTP time still gets an anchor of its own
void testPacketsQueuedAsPtpTakesTheClock() {
    std::cout << "Packets that waited in the socket as PTP took the clock don't move the stream" << std::endl;
    constexpr uint32_t kOwnTimeline = 3000000000u;  // before PTP the sender's timestamps are this far off
    constexpr int kBefore = 100;                    // packets read as they came, before PTP
    constexpr int kAfter = 200;
    for (const bool senderFollowsPtp : {true, false}) {
        for (const int queued : {0, 49, 50, 150}) {
            const std::string what = std::to_string(queued) + " packets queued, sender " +
                                     (senderFollowsPtp ? "follows PTP" : "stays off PTP time") + ": ";
            Bench bench(makeSdp(), 0, Bench::Mapping::ByArrival);
            const int ptpAt = kBefore + queued;  // the first packet sent once PTP has the clock
            const int64_t resumedAt = positionOf(ptpAt) + 5;
            const auto send = [&](int n, bool onPtp) {
                const int64_t arrival = positionOf(n) + kFramesPerPacket;
                RTP::RTPPacket packet = header(static_cast<uint16_t>(n), timestampOf(n) + (onPtp ? 0 : kOwnTimeline));
                packet.header.marker = onPtp && n == ptpAt ? 1 : 0;
                bench.deliver(packet, audioBytes(kFramesPerPacket * 2 * 3), arrival,
                              n < kBefore ? arrival : std::max(arrival, resumedAt));
            };
            for (int n = 0; n < kBefore; ++n) send(n, false);
            bench.fixToPtp();
            for (int n = kBefore; n < ptpAt; ++n) send(n, false);
            CHECK(bench.receiver.getPlacementStatistics().reanchors == 0,
                  what << "the queued ones should not move the stream");
            for (int n = ptpAt; n < ptpAt + kAfter; ++n) send(n, senderFollowsPtp);

            const auto placement = bench.receiver.getPlacementStatistics();
            const int last = ptpAt + kAfter - 1;
            if (senderFollowsPtp) {
                CHECK(placement.reanchors == 0, what << "nothing to re-anchor (" << placement.reanchors << ")");
                CHECK(bench.plays(positionOf(ptpAt), l24Of(0x10)), what << "the first packet on PTP time should play");
                CHECK(bench.plays(positionOf(last), l24Of(0x10)), what << "and so should the last");
            } else {
                CHECK(placement.reanchors == 1,
                      what << "one re-anchor onto the sender's own timeline (" << placement.reanchors << ")");
            }
        }
    }
}

// #541: which of two streams the clock follows with each "clockSource". The
// context is set up as AES67Device sets it up
void testClockSource() {
    std::cout << "#541: clockSource decides which stream the clock follows" << std::endl;
    const SDPSession firstSdp = makeSdp();
    SDPSession secondSdp = makeSdp();
    secondSdp.connectionAddress = "239.69.96.2";
    const std::string second = ClockSourceSetting::streamKey(secondSdp.connectionAddress, secondSdp.port);
    enum Which { None, First, Second };
    const struct {
        std::string source;
        Which afterFirst, afterBoth, afterSilence;
    } cases[] = {
        {"auto", First, First, Second},  // the second takes over from the silent first
        {second, None, Second, Second},
        {"mac", None, None, None},
        {"ptp", None, None, None},
    };
    for (const auto& c : cases) {
        const auto setting = ClockSourceSetting::parse(c.source);
        CHECK(setting.has_value(), c.source << " is a clock source");
        if (!setting) continue;
        // 1024 ticks a sample at 48 kHz is 49,152,000 a second
        RecoveredClockSource recovery(ClockServo::Config{}, [](uint64_t, double, double to) {
            return RateWrite{true, to};
        }, HostTimebase{15625, 768});
        RecoveredClockSource* const used = setting->usesStreams() ? &recovery : nullptr;
        Bench one(firstSdp, 0, Bench::Mapping::Ptp, used, setting->stream);
        Bench two(secondSdp, 2, Bench::Mapping::Ptp, used, setting->stream);
        const auto follows = [&](Which which) {
            const void* const expected = which == First ? &one.receiver : which == Second ? &two.receiver : nullptr;
            return recovery.reference() == expected;
        };
        deliverPacket(one, 0);
        CHECK(follows(c.afterFirst), c.source << ": after the first stream's packet");
        deliverPacket(two, 0);
        CHECK(follows(c.afterBoth), c.source << ": after the second's");
        for (int n = 1; n <= 1100; ++n) deliverPacket(two, n);  // 1.1 s without the first
        CHECK(follows(c.afterSilence), c.source << ": after a silence of the first");
        for (int n = 1101; n <= 1110; ++n) deliverPacket(one, n);
        CHECK(follows(c.afterSilence), c.source << ": the first is back");
    }
}

// #543: the stream the clock follows shares the mapping with another stream,
// and that one is placed again
void testServoWhenAnotherStreamIsPlacedAgain() {
    std::cout << "The clock's servo learns a new margin only if its stream moves with another one" << std::endl;
    constexpr int64_t kFrames = kFramesPerPacket;
    constexpr uint32_t kFirstTimestamp = 4800;
    constexpr int kSettle = 15000;  // packets of 1 ms: the servo needs a little over 10 s
    constexpr int kAfter = 400;
    struct Case {
        const char* what;
        uint32_t timestampOffset;  // of the clock's stream from the other one's
        uint32_t jump;             // of the other stream's timestamps
        int64_t delay;             // of the other stream's packets
        int64_t transit;           // how much later the clock's stream arrives than the other one
        bool goesAlong;            // it moves with the shared mapping
    };
    const Case cases[] = {
        {"own anchor, the other sender restarts", 1500000000u, 3000000000u, 0, 5, false},
        {"shared mapping, the other sender restarts", 0, 3000000000u, 0, 5, false},
        {"own anchor, the other stream is later by 1.25 link offsets", 1500000000u, 0, kTestLinkOffset * 5 / 4, 5,
         false},
        // Later in transit, so that it still fits its window after the move
        {"shared mapping, the other stream is later by 1.25 link offsets", 0, 0, kTestLinkOffset * 5 / 4, 150, true},
    };
    for (const Case& c : cases) {
        RxHarness harness;
        harness.clock.reset(kStartHost, 0, 1.0 / static_cast<double>(kTicksPerSample));
        // kTicksPerSample ticks in each sample at 48 kHz: 78125 / 3840 ns per tick
        RecoveredClockSource source(ClockServo::Config{}, {}, HostTimebase{78125, 3840});
        RxContext clockContext = harness.context();
        clockContext.clockRecovery = &source;
        const SDPSession sdp = makeSdp();
        RTPReceiver other(sdp, makeMapping(sdp, 0), harness.context());
        RTPReceiver clocked(sdp, makeMapping(sdp, 2), clockContext);
        CHECK(RTPReceiverTestAccess::prepare(other) && RTPReceiverTestAccess::prepare(clocked), "both should be ready");

        std::vector<uint8_t> payload = audioBytes(kFramesPerPacket * 2 * 3);
        const auto deliver = [&](RTPReceiver& receiver, RTP::RTPPacket packet, int64_t arrival) {
            packet.payload = payload.data();
            packet.payloadSize = payload.size();
            RTPReceiverTestAccess::deliver(receiver, packet, Bench::hostAt(arrival));
        };
        int unsettled = 0;
        int64_t offsetBefore = 0;
        for (int n = 0; n < kSettle + kAfter; ++n) {
            const bool moved = n >= kSettle;
            const int64_t arrival = 50000 + n * kFrames;
            const uint32_t timestamp = kFirstTimestamp + static_cast<uint32_t>(n) * kFramesPerPacket;
            if (n == kSettle) {
                CHECK(source.stable() && source.reference() == &clocked, c.what << ": the servo should have settled");
                offsetBefore = harness.networkTime.offset();
            }
            deliver(other, header(static_cast<uint16_t>(n), timestamp + (moved ? c.jump : 0)),
                    arrival + (moved ? c.delay : 0));
            // Another sender's packet doesn't tell where the clock's stream belongs
            if (moved) deliver(clocked, header(20000, 77, kOtherSsrc), arrival + c.transit);
            deliver(clocked, header(static_cast<uint16_t>(n), timestamp + c.timestampOffset),
                    arrival + c.transit);
            if (moved && !source.stable()) ++unsettled;
        }
        CHECK(harness.networkTime.offset() != offsetBefore && other.getPlacementStatistics().reanchors == 1,
              c.what << ": the shared mapping should move once");
        CHECK((unsettled > 0) == c.goesAlong, c.what << ": the servo should " << (c.goesAlong ? "learn a new" : "keep its")
                                                     << " margin (unsettled for " << unsettled << " packets)");
        // With the old margin, the move would pull the rate by up to 2000 ppm
        CHECK(std::fabs(source.ratio() - 1.0) < 1e-6, c.what << ": the rate should stay (" << source.ratio() << ")");
        const auto placement = clocked.getPlacementStatistics();
        CHECK(placement.lateDrops == 0 && placement.earlyDrops == 0 && placement.reanchors == 0,
              c.what << ": the clock's stream should play on (late " << placement.lateDrops << ", early "
                     << placement.earlyDrops << ", re-anchors " << placement.reanchors << ")");
        RTPReceiverTestAccess::finish(other);
        RTPReceiverTestAccess::finish(clocked);
    }
}

}  // namespace

int main() {
    testPayloadSizes();
    testConnected();
    testHadPacketsOutlastsTheCounters();
    testReanchorsAreLoggedOnceAMinute();
    testReanchorLogText();
    testHeaderChecks();
    testRefusedPacketIsNotTheReference();
    testSampleFormats();
    testTrim();
    testLossAndReordering();
    testLateAndEarlyPackets();
    testMissedPlayout();
    testPlacedByTimestampUnderPtp();
    testPlacedByArrivalWithoutPtp();
    testAnotherSender();
    testPacketsQueuedAsPtpTakesTheClock();
    testClockSource();
    testServoWhenAnotherStreamIsPlacedAgain();

    std::cout << "\nRTPReceiver packets: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
