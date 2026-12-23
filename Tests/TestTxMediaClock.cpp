//
// TestTxMediaClock.cpp
// AES67 macOS Driver
// Transmit on the media clock: the IO thread writes the output mix into each
// TX stream's buffer at its media position, and the transmitter sends each
// packet when the media clock reaches its end, whether or not anything was
// written. Samples here carry their own media position (as a 24-bit value),
// so every captured packet shows exactly which positions it held.
//

#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "../NetworkEngine/RTP/TxTimeline.h"
#include "../NetworkEngine/Clock/TimelineRestart.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "LoopbackSilence.h"
#include "RxTestSupport.h"
#include "TestPorts.h"
#include "TestSkip.h"
#include "TestWait.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;

// This binary's RTP ports are 24000-24999 (the table in Tests/CMakeLists.txt). A
// second copy running at the same time takes another lane (TestPorts.h, #254).
static uint16_t testPort(int lane0Port) {
    return AES67::TestSupport::rowPort(AES67::TestSupport::kTxMediaClockRtpRow, lane0Port);
}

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

constexpr double kRate = 48000.0;
constexpr uint32_t kChannels = 2;
constexpr int64_t kFramesPerPacket = 48;
constexpr size_t kDeviceChannels = 128;

// How far ahead of now the test writers keep the TX buffers written, like the
// HAL with a 2048-frame IO buffer. Well inside the TX ring (16384 frames), and
// long enough that a writer descheduled for tens of milliseconds (a CI runner)
// is still ahead of the transmitter.
constexpr int64_t kWriteAhead = 2048;

// A sample whose 24-bit PCM value is exactly its media position, for
// positions below 2^23
float positionValue(int64_t position) {
    return static_cast<float>(static_cast<double>(position) / 8388608.0);
}

SDPSession txSdp(const char* group, uint16_t port) {
    SDPSession sdp;
    sdp.sessionName = "TX media clock";
    sdp.connectionAddress = group;
    sdp.port = port;
    sdp.numChannels = kChannels;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadTypeL24;
    sdp.ptime = 1;
    sdp.framecount = kFramesPerPacket;
    sdp.direction = "sendonly";
    sdp.ttl = 0;  // host-only: test streams never leave this machine
    return sdp;
}

ChannelMapping txMapping(uint32_t deviceStart) {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = "TX media clock";
    mapping.streamChannelCount = kChannels;
    mapping.deviceChannelStart = deviceStart;
    mapping.deviceChannelCount = kChannels;
    return mapping;
}

// Positions a test writer wrote after their time had come: a writer thread
// descheduled for longer than kWriteAhead (a loaded CI runner) catches up with
// positions the transmitter may already have sent as silence. Packets that
// overlap one are not the transmitter's doing, so the checks leave them out.
class LateWrites {
public:
    // Call after writing [position, position + frames), with the media clock
    // read once the write finished: only then is it known to have been in time
    void note(int64_t position, int64_t frames, int64_t now) {
        if (position >= now + kFramesPerPacket) return;  // still ahead of the transmitter
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ranges_.empty() && ranges_.back().second == position) {
            ranges_.back().second = position + frames;
        } else {
            ranges_.emplace_back(position, position + frames);
        }
    }
    // Positions the writer never wrote: before the point where it started on a
    // new timeline, which it only notices on its next turn, or while no
    // stream had published a buffer
    void skipped(int64_t from, int64_t to) {
        std::lock_guard<std::mutex> lock(mutex_);
        ranges_.emplace_back(from, to);
    }
    bool overlaps(int64_t position, int64_t frames) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [from, to] : ranges_) {
            if (position < to && from < position + frames) return true;
        }
        return false;
    }
    size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ranges_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::pair<int64_t, int64_t>> ranges_;
};

// Plays the Core Audio IO thread: keeps every published TX buffer written a
// little ahead of now, from a 128-channel mix whose every channel carries the
// sample's media position. Follows timeline restarts as the HAL would.
class PositionWriter {
public:
    PositionWriter(const MediaClock& clock, TxRouting& routing)
        : clock_(clock), routing_(routing), thread_([this] { run(); }) {}
    ~PositionWriter() { stop(); }

    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

    /// Whether any of [position, position + frames) was written late
    bool late(int64_t position, int64_t frames = kFramesPerPacket) const { return late_.overlaps(position, frames); }
    size_t lateWrites() const { return late_.count(); }

private:
    void run() {
        AudioThreadPriority::configureForRealTime();
        std::vector<float> mix(512 * kDeviceChannels);
        uint32_t generation = 0;
        int64_t next = 0;
        while (running_) {
            const MediaClock::Snapshot snapshot = clock_.snapshot();
            const int64_t now = snapshot.sampleAt(hostTimeNow());
            if (snapshot.generation != generation) {
                if (generation != 0) late_.skipped(now - (int64_t{1} << 20), now);
                generation = snapshot.generation;
                next = now;
            }
            const int64_t target = now + kWriteAhead;  // output is written ahead of its time
            while (next < target) {
                const auto frames = static_cast<size_t>(std::min<int64_t>(target - next, 512));
                for (size_t f = 0; f < frames; ++f) {
                    std::fill_n(mix.begin() + static_cast<ptrdiff_t>(f * kDeviceChannels), kDeviceChannels,
                                positionValue(next + static_cast<int64_t>(f)));
                }
                bool routed = false;
                routing_.read([&](const TxRouting::Route& route) {
                    route.buffer->write(next, frames, mix.data(), kDeviceChannels, route.deviceChannelStart);
                    routed = true;
                });
                if (routed) {
                    late_.note(next, static_cast<int64_t>(frames), clock_.snapshot().sampleAt(hostTimeNow()));
                } else {
                    late_.skipped(next, next + static_cast<int64_t>(frames));  // before the stream published its buffer
                }
                next += static_cast<int64_t>(frames);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    const MediaClock& clock_;
    TxRouting& routing_;
    LateWrites late_;
    std::atomic<bool> running_{true};
    std::thread thread_;
};

struct CapturedPacket {
    uint64_t arrivalHost;
    uint16_t sequence;
    uint32_t timestamp;
    bool marker;
    std::vector<int32_t> channel0;  // PCM of the first channel, per frame
    std::vector<int32_t> channel1;
};

int32_t decodeL24(const uint8_t* p) {
    const uint32_t raw = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                         (static_cast<uint32_t>(p[2]) << 8);
    return static_cast<int32_t>(raw) >> 8;
}

// Receives the group with kernel arrival timestamps
class PacketCapture {
public:
    PacketCapture(const char* group, uint16_t port) {
        CHECK(socket_.openReceiver(group, port), "capture socket should open");
        thread_ = std::thread([this] { run(); });
    }
    ~PacketCapture() { stop(); }

    std::vector<CapturedPacket> stop() {
        // Read what is still queued: a descheduled capture thread can be well
        // behind the sender. Done once nothing new has arrived for 50 ms.
        size_t seen = count();
        auto quietSince = std::chrono::steady_clock::now();
        TestWait::waitUntil([&] {
            const size_t now = count();
            if (now != seen) {
                seen = now;
                quietSince = std::chrono::steady_clock::now();
            }
            return std::chrono::steady_clock::now() - quietSince > std::chrono::milliseconds(50);
        });
        running_ = false;
        if (thread_.joinable()) thread_.join();
        socket_.close();
        std::lock_guard<std::mutex> lock(mutex_);
        return packets_;
    }

private:
    size_t count() {
        std::lock_guard<std::mutex> lock(mutex_);
        return packets_.size();
    }

    void run() {
        AudioThreadPriority::configureForRealTime();
        std::vector<uint8_t> buffer(2048);
        while (running_) {
            RTP::RTPPacket packet;
            uint64_t arrival = 0;
            if (socket_.receive(packet, buffer.data(), buffer.size(), &arrival) <= 0 || !packet.payload) continue;
            CapturedPacket captured{arrival != 0 ? arrival : hostTimeNow(), packet.header.sequenceNumber,
                                    packet.header.timestamp, packet.header.marker != 0, {}, {}};
            const size_t frames = packet.payloadSize / (3 * kChannels);
            for (size_t f = 0; f < frames; ++f) {
                captured.channel0.push_back(decodeL24(packet.payload + (f * kChannels) * 3));
                captured.channel1.push_back(decodeL24(packet.payload + (f * kChannels + 1) * 3));
            }
            std::lock_guard<std::mutex> lock(mutex_);
            packets_.push_back(std::move(captured));
        }
    }

    RTP::RTPSocket socket_;
    std::atomic<bool> running_{true};
    std::thread thread_;
    std::mutex mutex_;
    std::vector<CapturedPacket> packets_;
};

struct TxHarness {
    MediaClock clock;
    TxRouting routing;
    NetworkTimeMapping networkTime;  // fixed at PTP's offset while PTP has the clock
    TxHarness() { clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(kRate, 1.0, HostTimebase::current())); }
    TxContext context() { return TxContext{clock, routing, &networkTime}; }
};

// Packets after the first `skip`, which may predate the writer's first write
std::vector<CapturedPacket> settled(std::vector<CapturedPacket> packets, size_t skip = 20) {
    if (packets.size() <= skip) return {};
    return std::vector<CapturedPacket>(packets.begin() + static_cast<ptrdiff_t>(skip), packets.end());
}

// Sequence numbers advance by one and timestamps by one packet. A transmitter
// that fell more than kMaxLatePackets behind (a descheduled thread) skips to
// the packet in progress, so its timestamps jump by whole packets while the
// sequence carries on: such jumps are allowed up to the packets it counted as
// skipped, and nothing else.
bool consecutive(const std::vector<CapturedPacket>& packets, uint64_t skipped = 0) {
    uint64_t skippedSeen = 0;
    for (size_t i = 1; i < packets.size(); ++i) {
        if (static_cast<uint16_t>(packets[i].sequence - packets[i - 1].sequence) != 1) return false;
        const uint32_t step = packets[i].timestamp - packets[i - 1].timestamp;
        if (step == static_cast<uint32_t>(kFramesPerPacket)) continue;
        if (step % kFramesPerPacket != 0 || step > 1000 * kFramesPerPacket) return false;
        skippedSeen += step / kFramesPerPacket - 1;
    }
    return skippedSeen <= skipped;
}

uint64_t skippedPackets(const RTPTransmitter& tx) { return tx.getTransmitStatistics().packetsSkipped; }

// A packet whose every frame carries the next media position
bool audible(const CapturedPacket& p) {
    if (p.channel0.empty() || p.channel0.front() == 0) return false;
    for (size_t f = 1; f < p.channel0.size(); ++f) {
        if (p.channel0[f] != p.channel0.front() + static_cast<int32_t>(f)) return false;
    }
    return true;
}

// Each packet's media position. Audible packets carry it; for a silent one it
// follows from the timestamp, when the audible packets either side have the
// same timestamp-to-position offset (no jump in between). -1 when unknown.
std::vector<int64_t> positionsOf(const std::vector<CapturedPacket>& packets) {
    std::vector<int64_t> positions(packets.size(), -1);
    auto offset = [&](size_t i) { return static_cast<int64_t>(packets[i].timestamp) - packets[i].channel0.front(); };
    size_t previous = packets.size();
    for (size_t i = 0; i < packets.size(); ++i) {
        if (!audible(packets[i])) continue;
        positions[i] = packets[i].channel0.front();
        if (previous < packets.size() && offset(previous) == offset(i)) {
            for (size_t j = previous + 1; j < i; ++j) positions[j] = static_cast<int64_t>(packets[j].timestamp) - offset(i);
        }
        previous = i;
    }
    // Silent packets just before a jump (a timeline restart): the transmitter
    // was already on the next audible packet's timeline
    size_t following = packets.size();
    for (size_t i = packets.size(); i-- > 0;) {
        if (audible(packets[i])) {
            following = i;
        } else if (positions[i] < 0 && following < packets.size()) {
            positions[i] = static_cast<int64_t>(packets[i].timestamp) - offset(following);
        }
    }
    return positions;
}

// Silent packets the writer can't explain: not written late, or of unknown position
size_t unexplainedSilence(const std::vector<CapturedPacket>& packets, const PositionWriter& writer) {
    const auto positions = positionsOf(packets);
    size_t unexplained = 0;
    for (size_t i = 0; i < packets.size(); ++i) {
        if (audible(packets[i])) continue;
        if (positions[i] < 0 || !writer.late(positions[i])) ++unexplained;
    }
    return unexplained;
}

double percentile(std::vector<double> values, double p) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>(p * static_cast<double>(values.size() - 1))];
}

struct RatePoint {
    double seconds;  // arrival, from the first packet
    double packets;  // packet times, from the first packet's RTP timestamp
};

// Packet times per second, measured between the earliest arrivals in the
// first and last quarters of the run. A descheduled capture thread only ever
// makes an arrival later, so the earliest ones track when packets left; a
// least-squares fit through every arrival is pulled off by a burst of late
// ones on a loaded runner. Iterates because which arrival counts as earliest
// depends on the slope.
double earliestArrivalRate(const std::vector<RatePoint>& points) {
    if (points.size() < 8) return 0.0;
    const double n = static_cast<double>(points.size());
    double sumX = 0, sumY = 0, sumXX = 0, sumXY = 0;
    for (const auto& p : points) {
        sumX += p.seconds; sumY += p.packets; sumXX += p.seconds * p.seconds; sumXY += p.seconds * p.packets;
    }
    double rate = (n * sumXY - sumX * sumY) / (n * sumXX - sumX * sumX);
    const size_t quarter = points.size() / 4;
    const auto earliest = [&](size_t begin, size_t end) {
        // Earliest relative to the current slope: the largest packets - rate * seconds
        return *std::max_element(points.begin() + static_cast<std::ptrdiff_t>(begin),
                                 points.begin() + static_cast<std::ptrdiff_t>(end),
                                 [&](const RatePoint& a, const RatePoint& b) {
                                     return a.packets - rate * a.seconds < b.packets - rate * b.seconds;
                                 });
    };
    for (int i = 0; i < 4; ++i) {
        const RatePoint a = earliest(0, quarter);
        const RatePoint b = earliest(points.size() - quarter, points.size());
        rate = (b.packets - a.packets) / (b.seconds - a.seconds);
    }
    return rate;
}

void testPacketsCarryTheirMediaPositions() {
    std::cout << "TX packets carry the media positions they are stamped with, and leave on time" << std::endl;
    TxHarness h;
    PositionWriter writer(h.clock, h.routing);
    PacketCapture capture("239.69.98.40", testPort(24070));
    RTPTransmitter tx(txSdp("239.69.98.40", testPort(24070)), txMapping(4), h.context());
    CHECK(tx.framesPerPacket() == kFramesPerPacket, "48 kHz at 1 ms should be 48 frames per packet");
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    tx.stop();
    writer.stop();
    const auto packets = settled(capture.stop());
    const uint64_t skipped = skippedPackets(tx);

    CHECK(packets.size() > 1300, "about 1500 packets should arrive (got " << packets.size() << ")");
    CHECK(consecutive(packets, skipped), "sequence numbers and timestamps should advance by one packet each");

    bool contiguous = true;
    bool sameOffset = true;
    bool channelsMatch = true;
    std::vector<double> lateness;
    const auto clock = h.clock.snapshot();
    const double ticksPerSecond = HostTimebase::current().ticksPerSecond();
    // Packets the writer filled late are silent and left out; any other silent
    // packet fails the test below
    const size_t unexplained = unexplainedSilence(packets, writer);
    const CapturedPacket* previous = nullptr;
    int64_t offset = 0;
    for (const auto& p : packets) {
        if (!audible(p)) continue;
        const int64_t position = p.channel0.front();
        if (!previous) offset = static_cast<int64_t>(p.timestamp) - position;
        channelsMatch = channelsMatch && p.channel0 == p.channel1;
        sameOffset = sameOffset && static_cast<int64_t>(p.timestamp) - position == offset;
        // A skip moves the position on by exactly as much as the timestamp
        if (previous) {
            contiguous = contiguous &&
                         position - previous->channel0.front() == static_cast<int64_t>(p.timestamp - previous->timestamp);
        }
        previous = &p;
        const uint64_t due = clock.hostAt(position + kFramesPerPacket);
        lateness.push_back((static_cast<double>(p.arrivalHost) - static_cast<double>(due)) / ticksPerSecond * 1e6);
    }
    CHECK(unexplained == 0, "every packet should carry its positions, unless the writer wrote them late ("
                                << unexplained << " silent, " << writer.lateWrites() << " late writes)");
    CHECK(contiguous, "each packet should hold the next 48 media positions, in order");
    CHECK(channelsMatch, "both stream channels should carry their mapped device channels");
    CHECK(sameOffset, "the RTP timestamp should stay a fixed offset from the media position");

    const double median = percentile(lateness, 0.5);
    const double p99 = percentile(lateness, 0.99);
    const double earliest = percentile(lateness, 0.0);
    std::cout << "  departure after the packet's last sample: median " << median << " us, p99 " << p99
              << " us, earliest " << earliest << " us" << std::endl;
    CHECK(earliest > -100.0, "no packet should leave before its last sample's media time");
    // Arrival is measured by the capture thread, which a loaded runner also
    // deschedules: departure accuracy only means something on a quiet machine
    CHECK(median < TestWait::timingLimit(500.0, 20000.0),
          "packets should leave within half a packet of their media time (median " << median << " us)");
    CHECK(p99 < TestWait::timingLimit(2000.0, 250000.0), "almost no packet should be more than 2 ms late (p99 " << p99 << " us)");
}

void testSilenceFlowsWithoutTheIOThread() {
    std::cout << "TX sends silence, continuously, when nothing writes the buffer" << std::endl;
    TxHarness h;
    PacketCapture capture("239.69.98.41", testPort(24072));
    RTPTransmitter tx(txSdp("239.69.98.41", testPort(24072)), txMapping(0), h.context());
    const int64_t startPosition = h.clock.snapshot().sampleAt(hostTimeNow());
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    tx.stop();
    const int64_t stopPosition = h.clock.snapshot().sampleAt(hostTimeNow());
    const auto all = capture.stop();
    const auto packets = settled(all, 2);
    const uint64_t skipped = skippedPackets(tx);

    // One packet per packet time of media clock that ran, not per wall-clock
    // second asked for: a slow machine oversleeps. Never more (a burst or a
    // duplicate); fewer only by however late the transmit thread got going,
    // since it starts at the packet then in progress.
    const int64_t expected = (stopPosition - startPosition) / kFramesPerPacket - static_cast<int64_t>(skipped);
    const auto got = static_cast<int64_t>(all.size());
    CHECK(got * 2 >= expected && got <= expected + 2,
          "one packet per packet time (got " << got << ", " << expected << " packet times ran, " << skipped << " skipped)");
    CHECK(consecutive(packets, skipped), "silent packets should still advance one packet at a time");
    bool silent = true;
    for (const auto& p : packets) {
        silent = silent && std::all_of(p.channel0.begin(), p.channel0.end(), [](int32_t v) { return v == 0; });
    }
    CHECK(silent, "unwritten media positions should be sent as silence");
}

void testFollowsTheMediaClockRate() {
    std::cout << "TX follows the media clock's rate (e.g. a recovered clock)" << std::endl;
    TxHarness h;
    h.clock.setRate(hostTimeNow(), MediaClock::samplesPerTick(kRate, 1.0 + 1000e-6, HostTimebase::current()));
    PacketCapture capture("239.69.98.42", testPort(24074));
    RTPTransmitter tx(txSdp("239.69.98.42", testPort(24074)), txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    tx.stop();
    const auto packets = settled(capture.stop());

    // Packet times per host second, against the nominal 1000. Packet times
    // come from the RTP timestamps, not from counting packets: a transmitter
    // that falls behind on a loaded machine skips packets.
    const double ticksPerSecond = HostTimebase::current().ticksPerSecond();
    std::vector<RatePoint> points;
    for (const auto& p : packets) {
        points.push_back({static_cast<double>(p.arrivalHost - packets.front().arrivalHost) / ticksPerSecond,
                          static_cast<double>(static_cast<uint32_t>(p.timestamp - packets.front().timestamp)) /
                              kFramesPerPacket});
    }
    const double packetsPerSecond = earliestArrivalRate(points);
    const double ppm = (packetsPerSecond / 1000.0 - 1.0) * 1e6;
    std::cout << "  packet rate " << ppm << " ppm against nominal (clock at +1000 ppm)" << std::endl;
    CHECK(std::fabs(ppm - 1000.0) < 100.0, "the packet rate should follow the media clock (" << ppm << " ppm)");
}

void testTimelineRestartKeepsRtpContinuous() {
    std::cout << "A timeline restart keeps the RTP stream continuous" << std::endl;
    TxHarness h;
    PositionWriter writer(h.clock, h.routing);
    PacketCapture capture("239.69.98.43", testPort(24076));
    RTPTransmitter tx(txSdp("239.69.98.43", testPort(24076)), txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    // IO restart, as the device does it: a new timeline (generation) whose
    // media positions continue beyond any the old one used
    const uint64_t restartHost = hostTimeNow();
    h.clock.reset(restartHost, h.clock.snapshot().sampleAt(restartHost) + 65536,
                  MediaClock::samplesPerTick(kRate, 1.0, HostTimebase::current()));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    tx.stop();
    writer.stop();
    const auto packets = settled(capture.stop());
    const uint64_t skipped = skippedPackets(tx);

    CHECK(consecutive(packets, skipped), "RTP timestamps and sequence numbers must not jump at a timeline restart");
    // The writer (like the HAL) starts on the new timeline within a packet or
    // two, mid-packet, so a packet or two around the restart is wholly or
    // partly silent. A packet's position comes from its first audible frame.
    // Between audible packets the carried position moves with the RTP
    // timestamp (a transmitter skip moves both), except once: at the restart.
    struct Carried { int64_t position; uint32_t timestamp; };
    std::vector<Carried> carried;
    size_t silentPackets = 0;
    for (const auto& p : packets) {
        const auto audible = std::find_if(p.channel0.begin(), p.channel0.end(), [](int32_t v) { return v != 0; });
        if (audible != p.channel0.begin()) ++silentPackets;
        if (audible != p.channel0.end()) carried.push_back({*audible - (audible - p.channel0.begin()), p.timestamp});
    }
    size_t positionJumps = 0;
    for (size_t i = 1; i < carried.size(); ++i) {
        if (carried[i].position - carried[i - 1].position !=
            static_cast<int64_t>(carried[i].timestamp - carried[i - 1].timestamp)) {
            ++positionJumps;
        }
    }
    CHECK(positionJumps == 1, "the carried media positions should jump once, at the restart (got " << positionJumps << ")");
    // Late writes are silent packets the writer caused, not the transmitter
    const auto positions = positionsOf(packets);
    size_t lateSilent = 0;
    for (size_t i = 0; i < packets.size(); ++i) {
        if (!audible(packets[i]) && positions[i] >= 0 && writer.late(positions[i])) ++lateSilent;
    }
    CHECK(silentPackets <= 3 + lateSilent,
          "at most a few packets around the restart should be silent (got " << silentPackets << ", " << lateSilent
                                                                             << " written late)");
    CHECK(tx.getTransmitStatistics().timelineRestarts == 1, "the transmitter should count the restart");
}

void testLoopbackThroughOurReceiverIsSampleExact() {
    std::cout << "TX to RX loopback on one media clock is sample-exact" << std::endl;
    RxHarness rx;
    TxRouting txRouting;
    PositionWriter writer(rx.clock, txRouting);
    RTPTransmitter tx(txSdp("239.69.98.44", testPort(24078)), txMapping(0), TxContext{rx.clock, txRouting});
    SDPSession rxSdp = txSdp("239.69.98.44", testPort(24078));
    rxSdp.direction = "recvonly";
    ChannelMapping rxMapping = txMapping(0);
    RTPReceiver receiver(rxSdp, rxMapping, rx.context());
    CHECK(receiver.start(), "receiver should start");
    PlayoutReader reader(rx, 0);
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    tx.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto heard = heardRegion(reader.stop());
    receiver.stop();
    writer.stop();

    // Every heard sample should be the next media position: decoded L24 is
    // pcm / 2^23, so consecutive positions differ by exactly 2^-23. A gap of
    // silence is only allowed when a thread on this machine fell behind and
    // the transmitter skipped or the receiver dropped late packets; a sample
    // that is the wrong position never is.
    size_t misplaced = 0;
    size_t gaps = 0;
    for (size_t i = 1; i < heard.size(); ++i) {
        if (heard[i] == 0.0f) {
            if (heard[i - 1] != 0.0f) ++gaps;
            continue;
        }
        if (heard[i - 1] == 0.0f) continue;  // after a gap: the next check is the sample after
        if (heard[i] - heard[i - 1] != 1.0f / 8388608.0f) ++misplaced;
    }
    // After a gap the audio must carry on at its own later positions
    size_t backwards = 0;
    float last = 0.0f;
    for (float sample : heard) {
        if (sample == 0.0f) continue;
        if (last != 0.0f && sample <= last) ++backwards;
        last = sample;
    }
    const uint64_t skipped = skippedPackets(tx);
    const uint64_t late = receiver.getPlacementStatistics().lateDrops;
    std::cout << "  heard " << heard.size() << " samples, " << misplaced + backwards << " misplaced, " << gaps
              << " gap(s) (transmitter skipped " << skipped << ", receiver dropped " << late << " late, "
              << writer.lateWrites() << " late write(s))" << std::endl;
    CHECK(heard.size() > 48000, "over a second of audio should be heard (got " << heard.size() << ")");
    CHECK(misplaced == 0 && backwards == 0, "the received audio should be exactly the transmitted positions, in order");
    CHECK(gaps == 0 || skipped > 0 || late > 0 || writer.lateWrites() > 0,
          "no gaps, unless a packet was skipped, arrived late or was written late (" << gaps << ")");
    CHECK(receiver.getPlacementStatistics().reanchors == 0, "the receiver should never need to re-anchor");
}

// With PTP, RTP timestamps are PTP time plus the SDP's mediaclk offset; the
// device's fixed mapping (media position minus PTP time) converts
void testPtpTimestamps(bool skipAsPtpLetsGo = false, bool skipAsPtpTakesOver = false) {
    std::cout << "PTP: RTP = media position - PTP offset + mediaclk; continuous again after PTP"
              << (skipAsPtpLetsGo ? ", with packets skipped as PTP lets go" : "")
              << (skipAsPtpTakesOver ? ", with packets skipped as PTP takes the clock" : "") << std::endl;
    TxHarness h;
    PositionWriter writer(h.clock, h.routing);
    PacketCapture capture("239.69.98.47", testPort(24084));
    SDPSession sdp = txSdp("239.69.98.47", testPort(24084));
    const uint32_t mediaclk = 4000000000u;
    sdp.mediaClockType = "direct=" + std::to_string(mediaclk);
    RTPTransmitter tx(sdp, txMapping(0), h.context());
    // The clock moves 10 packets on, on the same timeline: the transmitter
    // finds itself that far behind, as after a stall, and skips
    const auto moveClockOn = [&h] {
        const auto s = h.clock.snapshot();
        const uint64_t at = hostTimeNow();
        const auto p = s.positionAt(at);
        h.clock.reset(at, p.sample + 10 * kFramesPerPacket, s.samplesPerTick, p.fraction, s.generation);
    };
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const int64_t k = 7777777;
    // Positions just before and just after PTP takes the clock: the main
    // thread can be descheduled between them on a loaded machine
    const uint64_t skippedBeforeFix = skippedPackets(tx);
    const int64_t beforeFix = h.clock.snapshot().sampleAt(hostTimeNow());
    h.networkTime.fix(k, NetworkTimeMapping::kAnyTimeline);  // PTP takes the clock
    const int64_t afterFix = h.clock.snapshot().sampleAt(hostTimeNow());
    // As when the transmit thread is held up just after PTP takes the clock
    if (skipAsPtpTakesOver) moveClockOn();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const uint64_t skippedOnPtp = skippedPackets(tx) - skippedBeforeFix;
    if (skipAsPtpLetsGo) {
        // The skip must move the timestamps though PTP has let go
        moveClockOn();
    }
    h.networkTime.reset(NetworkTimeMapping::kAnyTimeline);  // PTP lets go (a timeline restart without it)
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    tx.stop();
    writer.stop();
    const auto packets = settled(capture.stop());
    const uint64_t skipped = skippedPackets(tx);

    // Before PTP: an RTP timeline of the transmitter's own. From PTP taking
    // over: PTP-stamped, with one jump onto it. When PTP lets go the
    // timestamps carry on unbroken, which leaves them on the same line.
    // Judged on audible packets: one the writer filled late carries no
    // position. Those are counted and printed.
    std::vector<const CapturedPacket*> heard;
    size_t sequenceBreaks = 0;
    for (size_t i = 0; i < packets.size(); ++i) {
        if (audible(packets[i])) heard.push_back(&packets[i]);
        if (i > 0 && static_cast<uint16_t>(packets[i].sequence - packets[i - 1].sequence) != 1) ++sequenceBreaks;
    }
    size_t firstStamped = heard.size();
    size_t stamped = 0;
    size_t jumps = 0;
    for (size_t i = 0; i < heard.size(); ++i) {
        const auto& p = *heard[i];
        if (p.timestamp == static_cast<uint32_t>(p.channel0.front() - k) + mediaclk) {
            ++stamped;
            firstStamped = std::min(firstStamped, i);
        }
        if (i == 0) continue;
        // A transmitter skip moves the timestamp with the position; only a
        // move onto (or off) PTP time changes their difference
        const auto& q = *heard[i - 1];
        if (static_cast<int64_t>(p.timestamp - q.timestamp) != p.channel0.front() - q.channel0.front()) ++jumps;
    }
    std::cout << "  " << stamped << " of " << heard.size() << " audible packets (" << packets.size()
              << " sent) on PTP time from packet " << firstStamped << ", " << jumps << " timestamp jump(s), "
              << writer.lateWrites() << " late write(s)" << std::endl;
    // Stamping starts with the packets sent once PTP has the clock. Every
    // packet on the old timeline left before then, so it ended by afterFix
    // (plus the transmitter's ~100 us early wake). The first stamped packet is
    // at most the one then in progress, and no earlier than a transmitter
    // running kMaxLatePackets late would send. A transmit thread held up just
    // then wakes too far behind and skips to the packet in progress, so the
    // first stamped packet may be one packet later for each skipped (#343).
    // Positions, not packet counts: a slow machine oversleeps the 400 ms.
    const bool haveBoth = firstStamped > 0 && firstStamped < heard.size();
    const int64_t lastUnstampedEnd = haveBoth ? heard[firstStamped - 1]->channel0.front() + kFramesPerPacket : 0;
    const int64_t firstStampedStart = haveBoth ? heard[firstStamped]->channel0.front() : 0;
    std::cout << "  PTP took the clock at positions " << beforeFix << "-" << afterFix << ": last own-timeline packet ends at "
              << lastUnstampedEnd << ", first PTP packet starts at " << firstStampedStart << ", " << skippedOnPtp
              << " packet(s) skipped while PTP had the clock" << std::endl;
    CHECK(heard.size() * 10 >= packets.size() * 9, "nearly every packet is audible (" << heard.size() << " of "
                                                                                     << packets.size() << ")");
    CHECK(haveBoth, "packets both before and after PTP took the clock (first stamped " << firstStamped << " of "
                                                                                      << heard.size() << ")");
    CHECK(lastUnstampedEnd <= afterFix + 5, "no packet sent after PTP took the clock is on the old timeline");
    CHECK(firstStampedStart <= afterFix + (1 + static_cast<int64_t>(skippedOnPtp)) * kFramesPerPacket,
          "PTP stamping starts when PTP takes the clock (" << skippedOnPtp << " skipped)");
    CHECK(firstStampedStart >= beforeFix - (RTPTransmitter::kMaxLatePackets + 2) * kFramesPerPacket,
          "and not with packets sent before it");
    // The 10 packets the clock moved past, or 9 if one ended just as it moved
    if (skipAsPtpTakesOver) CHECK(skippedOnPtp >= 9, "the transmitter skipped as PTP took the clock (" << skippedOnPtp << ")");
    CHECK(stamped == heard.size() - firstStamped, "every packet from then on is on that line");
    CHECK(jumps == 1, "one jump, onto PTP time; none on leaving it (" << jumps << ", " << skipped << " skipped)");
    CHECK(sequenceBreaks == 0, "sequence numbers never break");
    if (skipAsPtpLetsGo) CHECK(skipped >= 10, "the transmitter skipped the packets the clock moved past (" << skipped << ")");
}

// Where PTP took the clock, and how a timeline restart moved positions and
// PTP's offset on
struct PtpTimeline {
    int64_t from{0};    // the position when PTP took the clock
    int64_t offset{0};  // PTP's offset then
    int64_t restartedAt{std::numeric_limits<int64_t>::max()};  // the new timeline's first position
    int64_t gap{0};     // what the restart added to positions, and to PTP's offset
};

// What made each re-anchor (#315): when, from PTP taking the clock; the
// margins of the packet that confirmed it by the mapping before and after
// (how far its end landed ahead of the read point: at most 0 is late, above
// two link offsets early); and the offset placed by before and after, from
// PTP's
std::string describeReanchors(const std::vector<RtpPlacement::Reanchor>& reanchors, const PtpTimeline& ptp) {
    std::ostringstream out;
    for (const auto& r : reanchors) {
        const int64_t moved = r.arrival >= ptp.restartedAt ? ptp.gap : 0;
        const int64_t offset = ptp.offset + moved;
        out << "\n    at " << std::showpos << (r.arrival - moved - ptp.from) / 48 << std::noshowpos << " ms, margin "
            << r.margin << " then " << r.marginAfter << " after a run of " << r.runPackets << " from "
            << r.firstMargin << " (playable 1 to " << 2 * kTestLinkOffset << "), offset from PTP's " << std::showpos
            << r.offsetBefore - offset << " then " << r.offsetAfter - offset << std::noshowpos
            << (r.backToPtp     ? ", back on PTP's mapping"
                : !r.ptpFixed   ? ", before PTP"
                : r.movedShared ? ", shared"
                                : ", this stream only")
            << (moved != 0 ? ", after the restart" : "");
    }
    return out.str();
}

// Our TX into our RX, both on PTP's fixed mapping: the receiver places each
// packet by its timestamp at exactly the media position it was sent from
void testPtpLoopbackIsSampleExact(bool restartTimelineMidway = false) {
    std::cout << "PTP: TX to RX loopback through the fixed mapping lands each sample where it was sent from"
              << (restartTimelineMidway ? ", across a timeline restart (#103)" : "") << std::endl;
    RxHarness rx;
    int64_t k = -31415926;
    // Before PTP: another stream anchored the shared mapping somewhere this
    // one does not fit, so it anchors on its own
    rx.networkTime.anchorIfUnset(123456);
    TxRouting txRouting;
    PositionWriter writer(rx.clock, txRouting);
    SDPSession sdp = txSdp("239.69.98.48", testPort(24086));
    const uint32_t mediaclk = 2718281828u;
    sdp.mediaClockType = "direct=" + std::to_string(mediaclk);
    RTPTransmitter tx(sdp, txMapping(0), TxContext{rx.clock, txRouting, &rx.networkTime});
    SDPSession rxSdp = sdp;
    rxSdp.direction = "recvonly";
    ChannelMapping rxMapping = txMapping(0);
    RTPReceiver receiver(rxSdp, rxMapping, rx.context());
    ArrivalLog arrivalLog("239.69.98.48", testPort(24086));
    CHECK(receiver.start(), "receiver should start");
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    rx.networkTime.fix(k, NetworkTimeMapping::kAnyTimeline);  // PTP takes the clock: both sides move onto PTP time
    PtpTimeline ptp;
    ptp.from = rx.clock.snapshot().sampleAt(hostTimeNow());
    ptp.offset = k;
    if (restartTimelineMidway) {
        // As StartIO does: PTP's offset moves with the timeline, and both
        // threads pick up the new clock and the new offset together
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const int64_t gap = (int64_t{1} << 20) + 7;
        const uint64_t restartHost = hostTimeNow();
        ptp.restartedAt = rx.clock.snapshot().sampleAt(restartHost) + gap;
        ptp.gap = gap;
        restartTimeline(rx.clock, rx.networkTime, restartHost,
                        MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()), gap, true);
        k += gap;
    }
    const uint64_t malformedBefore = receiver.getStatistics().malformedPackets;
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    // One stretch is enough, unless a stall silenced most of it
    constexpr int64_t kStretch = 2000;
    constexpr int kMostStretches = 10;
    std::vector<ArrivalLog::Arrival> arrivals;
    size_t mostHeard = 0;
    for (int stretch = 0; stretch < kMostStretches && !heardEnough(mostHeard, kStretch); ++stretch) {
        // Skips and misses from here on cover the positions read back below
        const uint64_t skippedBefore = skippedPackets(tx);
        const RTPReceiver::PlacementStatistics before = receiver.getPlacementStatistics();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // Read back recent positions straight from the receive buffer: each must
        // hold the sample written at that position on the TX side
        const int64_t end = rx.readPositionNow();
        std::vector<float> frame(128);
        size_t wrong = 0;
        size_t missing = 0;      // not (yet) received
        size_t lateWritten = 0;  // silent because the writer missed its time, as a stalled IO thread would
        int64_t firstWrongBy = 0;  // the position the first wrong sample was sent from, less its own
        for (int64_t position = end - kStretch; position < end; ++position) {
            std::fill(frame.begin(), frame.end(), 0.0f);
            rx.routing.read([&](const RxRouting::Route& route) {
                route.buffer->read(position, 1, frame.data(), 128, route.deviceChannelStart);
            });
            if (frame[0] == 0.0f) {
                ++(writer.late(position, 1) ? lateWritten : missing);
            } else {
                const double by = static_cast<double>(frame[0]) * 8388608.0 - static_cast<double>(position);
                if (std::fabs(by) > 1.5 && wrong++ == 0) firstWrongBy = std::llround(by);
            }
        }
        // A stalled machine can make TX skip packets or deliver them past their
        // playout point. Packets still on their way at the read-back (#256: a TX
        // or receive thread held off the CPU for tens of ms) come in after it:
        // late by their arrival time, or on time but after the read (missed
        // playout). Give them time to arrive, so they are counted, not lost.
        // Late is what this test's own log says is late (#536).
        uint64_t skipped = 0;
        size_t arrivedLate = 0;
        RTPReceiver::PlacementStatistics since;
        const auto accountedFor = [&] {
            const std::vector<ArrivalLog::Arrival> more = arrivalLog.read();
            arrivals.insert(arrivals.end(), more.begin(), more.end());
            arrivedLate = lateOnPtp(arrivals, tx.ssrc(), rx.clock.snapshot(), k, mediaclk, end - kStretch, end);
            skipped = skippedPackets(tx) - skippedBefore;
            const RTPReceiver::PlacementStatistics now = receiver.getPlacementStatistics();
            since.lateDrops = now.lateDrops - before.lateDrops;
            since.missedPlayout = now.missedPlayout - before.missedPlayout;
            return silenceExplained(missing, 2 * kFramesPerPacket, skipped, arrivedLate, since);
        };
        const bool explained = TestWait::waitUntil(accountedFor, std::chrono::milliseconds(2000));
        const size_t heard = static_cast<size_t>(kStretch) - missing - lateWritten - wrong;
        mostHeard = std::max(mostHeard, heard);
        std::cout << "  " << kStretch << " positions read back: " << wrong << " wrong, " << missing << " missing, "
                  << lateWritten << " written late, for " << arrivedLate << " packets that arrived late; since 100 ms before "
                  << skipped << " packets skipped, " << since.lateDrops << " dropped late, " << since.missedPlayout
                  << " placed after the read-back" << std::endl;
        CHECK(wrong == 0, wrong << " of " << kStretch << " positions hold another position's sample "
                                << "(the first is off by " << firstWrongBy << ")");
        CHECK(explained, "and at most a couple of packets not yet arrived (" << missing << ")");
        if (wrong > 0 || !explained) break;
    }
    tx.stop();
    receiver.stop();
    writer.stop();
    CHECK(heardEnough(mostHeard, kStretch), "half of one stretch should be heard (most: " << mostHeard << " of "
                                                                                          << kStretch << ")");
    const uint64_t reanchors = receiver.getPlacementStatistics().reanchors;
    CHECK(reanchors == 0, "no re-anchors: it starts over on PTP's mapping ("
                              << reanchors << ":" << describeReanchors(receiver.reanchorsAfterStop(), ptp)
                              << ")");
    CHECK(rx.networkTime.offset() == k, "PTP's mapping was never moved");
    if (restartTimelineMidway) {
        // The restart is not a timestamp step, so the receiver has nothing to reject
        CHECK(receiver.getStatistics().malformedPackets == malformedBefore, "no packet rejected at the restart");
        CHECK(tx.getTransmitStatistics().timestampSteps <= 1 + skippedPackets(tx),
              "the only timestamp step is the one onto PTP time (" << tx.getTransmitStatistics().timestampSteps << ")");
    }
}

// #536: what the two loopback tests accept, with given counts
void testSilenceChecks() {
    std::cout << "#536: late packets explain silence only if they did arrive late" << std::endl;
    constexpr size_t kStretch = 2000;
    constexpr size_t kSpare = 2 * kFramesPerPacket;
    RTPReceiver::PlacementStatistics none;
    CHECK(silenceExplained(0, 0, 0, 0, none), "a clean run passes");
    CHECK(!silenceExplained(1, 0, 0, 0, none), "silence that nothing explains fails");

    RTPReceiver::PlacementStatistics allLate;  // the receiver calls each packet late, though all came in time
    allLate.lateDrops = 100;
    CHECK(!silenceExplained(kStretch, kSpare, 0, 0, allLate), "a receiver that drops good packets fails");
    CHECK(silenceExplained(kStretch, kSpare, 0, 40, allLate), "a machine that held 40 packets up passes");
    CHECK(!silenceExplained(kStretch, kSpare, 0, 39, allLate), "and each of them excuses one packet");

    RTPReceiver::PlacementStatistics allMissed;  // or it writes each one too late
    allMissed.missedPlayout = 100;
    CHECK(silenceExplained(kStretch, kSpare, 0, 0, allMissed) && !heardEnough(0, kStretch),
          "a receiver that writes every packet too late hears nothing, which fails");
    CHECK(!heardEnough(kStretch / 2 - 1, kStretch) && heardEnough(kStretch / 2, kStretch), "half must be heard");

    // One packet, for the positions from 96000, on a clock at 0 at host time 0
    MediaClock clock;
    clock.reset(0, 0, MediaClock::samplesPerTick(kRate, 1.0, HostTimebase::current()));
    const auto now = clock.snapshot();
    const int64_t position = 96000;
    const int64_t offset = -31415926;
    const uint32_t mediaclk = 2718281828u;
    const auto late = [&](int64_t arrivedAt, int64_t from) {
        ArrivalLog::Arrival arrival;
        arrival.ssrc = 7;
        arrival.timestamp = static_cast<uint32_t>(position - offset) + mediaclk;
        arrival.hostTime = now.hostAt(arrivedAt);
        return lateOnPtp({arrival}, 7, now, offset, mediaclk, from, from + 480);
    };
    CHECK(late(position + kFramesPerPacket, position) == 0, "a packet that arrives when it is sent is in time");
    CHECK(late(position + kTestLinkOffset, position) == 0, "as is one that arrives just before it plays");
    CHECK(late(position + kTestLinkOffset + 1, position) == 1, "after that it is late");
    CHECK(late(position + 48000, position + kFramesPerPacket) == 0, "but not for positions it doesn't hold");
}

// #103: StartIO restarts the device timeline. With PTP holding the clock the
// device carries PTP's offset over, so the transmitter must stay on PTP time
// through the restart: no step in the timestamps, and nothing to mark
void testPtpTimelineRestartStaysOnPtpTime() {
    std::cout << "PTP: a timeline restart leaves RTP timestamps on PTP time, unbroken" << std::endl;
    TxHarness h;
    const int64_t k = 7777777;
    // Not a multiple of the packet size, like the device's 2^20: each new
    // timeline's packet grid is out of phase with the last, by a different
    // amount each time, so the next packet falls both sides of the grid
    const int64_t gap = 65536 + 7;
    const int restarts = 12;
    h.networkTime.fix(k, h.clock.snapshot().generation);
    PositionWriter writer(h.clock, h.routing);
    PacketCapture capture("239.69.98.52", testPort(24094));
    RTPTransmitter tx(txSdp("239.69.98.52", testPort(24094)), txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    const double rate = MediaClock::samplesPerTick(kRate, 1.0, HostTimebase::current());
    for (int restart = 0; restart < restarts; ++restart) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100 + 3 * restart));
        restartTimeline(h.clock, h.networkTime, hostTimeNow(), rate, gap, true);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // The clock runs away from the transmitter for a moment, as it does from
    // a descheduled thread: it has to skip. On these timelines its packets
    // are off the timeline's own grid, and a skip must still be whole packets
    // Both rate changes are given their host times up front, so the clock
    // gains the same 400 ms (about 400 packets) however long this thread is
    // kept waiting. Sleeping between them gained 13 minutes on a slow runner
    const uint64_t runAwayAt = hostTimeNow();
    const auto runAwayTicks = static_cast<uint64_t>(HostTimebase::current().ticksPerSecond() * 0.001);
    h.clock.setRate(runAwayAt, rate * 400);
    h.clock.setRate(runAwayAt + runAwayTicks, rate);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    tx.stop();
    writer.stop();
    const auto packets = settled(capture.stop());
    const uint64_t skipped = skippedPackets(tx);

    CHECK(h.networkTime.fixedOffsetFor(h.clock.snapshot().generation) == k + restarts * gap,
          "the device carried PTP's offset over every restart");
    CHECK(consecutive(packets, skipped), "timestamps step by one packet through every restart, and by whole packets "
                                         "where the transmitter skipped");
    CHECK(skipped > 0, "the transmitter skipped when the clock ran away from it");
    // Every audible packet is on PTP time for the timeline its position is on
    size_t heard = 0, onPtp = 0, marked = 0, timelines = 0;
    int64_t lastOffset = -1;
    for (const auto& p : packets) {
        if (p.marker) ++marked;
        if (!audible(p)) continue;
        ++heard;
        for (int n = 0; n <= restarts; ++n) {
            const int64_t offset = k + n * gap;
            if (p.timestamp != static_cast<uint32_t>(p.channel0.front() - offset)) continue;
            ++onPtp;
            if (offset != lastOffset) ++timelines;
            lastOffset = offset;
        }
    }
    std::cout << "  " << onPtp << " of " << heard << " audible packets on PTP time over " << timelines
              << " timelines, " << marked << " marked, " << skipped << " skipped" << std::endl;
    // The writer can't fill the packets sent while the clock ran away
    CHECK(heard * 10 >= packets.size() * 8, "most packets are audible (" << heard << " of " << packets.size() << ")");
    CHECK(onPtp == heard, "every audible packet is on PTP time (" << onPtp << " of " << heard << ")");
    CHECK(timelines >= static_cast<size_t>(restarts) - 1, "packets from nearly every timeline (" << timelines << ")");
    CHECK(marked <= skipped, "no packet is marked as a timestamp step (" << marked << ", " << skipped << " skipped)");
    CHECK(tx.getTransmitStatistics().timestampSteps <= skipped, "and the transmitter counted none");
    CHECK(tx.getTransmitStatistics().timelineRestarts == static_cast<uint64_t>(restarts),
          "the transmitter followed every restart");
}

// #103: when the timestamps do move (onto PTP time, or PTP picks a new
// offset) the packet that moves them carries the marker, and our receiver
// follows it instead of dropping it as malformed, once the stream has
// stepped correctly (#301)
void testTimestampStepsAreMarkedAndFollowed() {
    std::cout << "PTP: a timestamp step is sent with the marker, and our receiver follows it" << std::endl;
    RxHarness rx;
    const int64_t k = -31415926;
    TxRouting txRouting;
    PositionWriter writer(rx.clock, txRouting);
    SDPSession sdp = txSdp("239.69.98.53", testPort(24096));
    PacketCapture capture("239.69.98.53", testPort(24096));
    RTPTransmitter tx(sdp, txMapping(0), TxContext{rx.clock, txRouting, &rx.networkTime});
    SDPSession rxSdp = sdp;
    rxSdp.direction = "recvonly";
    ChannelMapping rxMapping = txMapping(0);
    RTPReceiver receiver(rxSdp, rxMapping, rx.context());
    CHECK(receiver.start(), "receiver should start");
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    rx.networkTime.fix(k, NetworkTimeMapping::kAnyTimeline);  // PTP takes the clock: the timestamps move onto PTP time
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    rx.networkTime.fix(k + 5, NetworkTimeMapping::kAnyTimeline);  // PTP picks a new offset: they move by 5 samples
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    tx.stop();
    // Stopping the receiver leaves what is still in its socket unread, and
    // under load its thread runs behind: let it read every packet sent, so
    // it judges every step the capture sees
    const uint64_t packetsSent = tx.getTransmitStatistics().packetsSent;
    const bool readAll = waitForDatagrams(receiver, packetsSent);
    const auto readBeforeStop = receiver.getStatistics();
    receiver.stop();
    writer.stop();
    const auto packets = capture.stop();

    // Each step, with what the receiver's rule makes of it (#301). It counts
    // the correct steps in a row from the packets it reads, as here: a lost
    // packet adds none and resets none. It follows an unmarked step after
    // kProvenSteps of them, a marked one after one; it drops any other step
    // as malformed and starts counting again. Under load the transmitter can
    // skip before the stream's first correct step, and that one is dropped
    uint32_t correctInARow = 0;
    size_t steps = 0, unmarkedSteps = 0, markedWithoutStep = 0, predictedFollowed = 0, predictedDropped = 0;
    std::ostringstream stepList;
    for (size_t i = 1; i < packets.size(); ++i) {
        if (static_cast<uint16_t>(packets[i].sequence - packets[i - 1].sequence) != 1) continue;
        const auto delta = static_cast<int32_t>(packets[i].timestamp - packets[i - 1].timestamp);
        const bool step = delta != kFramesPerPacket;
        if (step && !packets[i].marker) ++unmarkedSteps;
        if (!step && packets[i].marker) ++markedWithoutStep;
        if (!step) {
            ++correctInARow;
            continue;
        }
        ++steps;
        const bool followed = correctInARow >= RTPReceiver::kProvenSteps || (packets[i].marker && correctInARow > 0);
        stepList << "; seq " << packets[i].sequence << " ts " << packets[i].timestamp << " step " << delta
                 << (packets[i].marker ? " marked" : " unmarked") << " after " << correctInARow << " correct steps: "
                 << (followed ? "followed" : "dropped (no correct step yet, or unmarked before " +
                                                 std::to_string(RTPReceiver::kProvenSteps) + ")");
        if (followed) {
            ++predictedFollowed;
        } else {
            ++predictedDropped;
            correctInARow = 0;
        }
    }
    const uint64_t sent = tx.getTransmitStatistics().timestampSteps;
    const auto placement = receiver.getPlacementStatistics();
    const auto received = receiver.getStatistics();
    const uint64_t resyncs = placement.timestampResyncs;
    const uint64_t malformed = received.malformedPackets;
    std::cout << "  " << steps << " timestamp steps seen, " << sent << " counted by the transmitter, " << resyncs
              << " followed by the receiver, " << malformed << " packets rejected" << std::endl;
    std::ostringstream detail;
    detail << malformed << " rejected: " << placement.timestampStepDrops << " for a timestamp step, "
           << malformed - placement.timestampStepDrops << " unusable; " << resyncs << " followed; the rule says "
           << predictedFollowed << " followed and " << predictedDropped << " dropped; the receiver lost "
           << received.packetsLost << stepList.str();
    CHECK(steps >= 2, "the timestamps moved onto PTP time and then to the new offset (" << steps << ")");
    CHECK(unmarkedSteps == 0, "every step carries the marker (" << unmarkedSteps << " did not)");
    CHECK(markedWithoutStep == 0, "and nothing else does (" << markedWithoutStep << ")");
    CHECK(sent >= steps, "the transmitter counts its steps (" << sent << ")");
    CHECK(readAll || received.packetsLost > 0,
          "the receiver reads every packet sent before it stops ("
              << readBeforeStop.packetsReceived + readBeforeStop.malformedPackets << " of " << packetsSent << ")");
    CHECK(malformed == placement.timestampStepDrops, "and rejects none as unusable (" << detail.str() << ")");
    if (readAll && received.packetsLost == 0) {
        CHECK(placement.timestampStepDrops == predictedDropped,
              "it drops only the steps the rule drops (" << detail.str() << ")");
        CHECK(predictedFollowed >= 2 && resyncs == predictedFollowed,
              "and follows every other one (" << detail.str() << ")");
    } else if (received.packetsLost > 0) {
        // A packet the receiver lost leaves the step after it unjudged, and
        // the correct steps it would have counted uncounted: the rule's
        // verdicts no longer apply one by one
        std::cout << "  the receiver lost " << received.packetsLost
                  << " packets, so its verdicts are checked only for totals" << std::endl;
        CHECK(resyncs + placement.timestampStepDrops <= steps,
              "it judges no more steps than were sent (" << detail.str() << ")");
    }
}

// A stream's TTL comes from its SDP: tests use 0 so nothing leaves the host
// The marker means the timestamps moved mid-stream. A transmitter started
// again is a new stream start: its first packet is not a step, though PTP
// time has moved on since the last packet of the earlier run
void testARestartedTransmitterDoesNotMarkItsFirstPacket() {
    std::cout << "A transmitter stopped and started on PTP time does not mark its first packet" << std::endl;
    TxHarness h;
    SDPSession sdp = txSdp("239.69.98.151", testPort(24192));
    sdp.mediaClockType = "direct=0";
    h.networkTime.fix(1000000, NetworkTimeMapping::kAnyTimeline);
    RTPTransmitter tx(sdp, txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    CHECK(TestWait::waitUntil([&] { return tx.getTransmitStatistics().packetsSent > 50; }),
          "packets go out after the first start");
    tx.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto first = tx.getTransmitStatistics();
    CHECK(tx.start(), "transmitter should start again");
    CHECK(TestWait::waitUntil([&] { return tx.getTransmitStatistics().packetsSent > first.packetsSent + 50; }),
          "packets go out after the second start");
    tx.stop();
    const auto second = tx.getTransmitStatistics();
    // A stalled machine skips packets, and marks the packet after each skip
    CHECK(second.timestampSteps == first.timestampSteps || second.packetsSkipped > first.packetsSkipped,
          "no packet of the second run is marked (" << second.timestampSteps - first.timestampSteps << " were)");
}

// The RTP timeline on a simulated clock: a transmitter stopped and started
// again carries on along the same line, so the first packet after the outage
// is stamped T + F + N, where T is the last packet's timestamp, F frames per
// packet and N the frames the outage lasted (#146). The simulated clock runs
// one sample per host tick, so host time and media position are the same
void testTimelineKeepsTheOutageAcrossAThreadRestart() {
    std::cout << "TX timeline: a thread restart keeps the outage in the RTP timestamps" << std::endl;
    const auto noPtp = [](uint32_t) { return std::optional<int64_t>{}; };
    const uint32_t mediaClockOffset = 0x1234;
    TxTimeline timeline(kFramesPerPacket, mediaClockOffset, RTPTransmitter::kMaxLatePackets);
    uint32_t nextTimestamp = 0x7fffff00u;  // crosses 2^31 during the test
    uint32_t last = 0;
    timeline.threadStarted();
    CHECK(!timeline.follow(1, 100000, 100000, 1.0, nextTimestamp, noPtp).timelineRestart,
          "the first start is not a restart");
    for (int i = 0; i < 10; ++i) {
        const int64_t now = 100000 + i * kFramesPerPacket;
        timeline.follow(1, static_cast<uint64_t>(now), now, 1.0, nextTimestamp, noPtp);
        last = timeline.timestampFor(std::nullopt);
        nextTimestamp = last + kFramesPerPacket;
        timeline.advance(1);
    }
    const int64_t nextPosition = timeline.position();

    // Stopped for 300 ms; started again part-way through a packet
    const int64_t outage = 300 * kFramesPerPacket;
    timeline.threadStarted();
    const int64_t restartedAt = nextPosition + outage + 17;
    const auto followed =
        timeline.follow(1, static_cast<uint64_t>(restartedAt), restartedAt, 1.0, nextTimestamp, noPtp);
    CHECK(!followed.timelineRestart && followed.packetsPassedOver == 0,
          "a thread restart on the same clock is not a timeline restart");
    CHECK(timeline.position() == nextPosition + outage, "it carries on from the packet now in progress");
    const uint32_t first = timeline.timestampFor(std::nullopt);
    CHECK(first == last + static_cast<uint32_t>(kFramesPerPacket + outage),
          "the first packet after the restart is stamped T + F + N (got " << first - last << " on from T)");

    // A restart shorter than a packet sends the packet that was next
    timeline.advance(1);
    nextTimestamp = first + kFramesPerPacket;
    const int64_t next = timeline.position();
    timeline.threadStarted();
    timeline.follow(1, static_cast<uint64_t>(next + 5), next + 5, 1.0, nextTimestamp, noPtp);
    CHECK(timeline.timestampFor(std::nullopt) == nextTimestamp, "a sub-packet outage loses no packet");

    // On PTP time the timestamps follow PTP whatever the restart did
    const int64_t ptp = 123456;
    timeline.threadStarted();
    timeline.follow(1, static_cast<uint64_t>(next + outage), next + outage, 1.0, nextTimestamp, noPtp);
    CHECK(timeline.timestampFor(ptp) == static_cast<uint32_t>(timeline.position() - ptp) + mediaClockOffset,
          "on PTP the timestamp is PTP time plus the mediaclk offset");
}

// A new clock generation is a new timeline: its positions say nothing about
// the old one's, so the offset is derived again and the timestamps carry on
// from the last packet, as #103 needs, whether or not the thread restarted
void testTimelineDerivesANewOffsetOnANewClockGeneration() {
    std::cout << "TX timeline: a new clock generation derives a new offset" << std::endl;
    const auto noPtp = [](uint32_t) { return std::optional<int64_t>{}; };
    TxTimeline timeline(kFramesPerPacket, 0, RTPTransmitter::kMaxLatePackets);
    timeline.threadStarted();
    timeline.follow(1, 5000, 5000, 1.0, 1000, noPtp);
    const uint32_t before = timeline.timestampFor(std::nullopt);
    timeline.advance(1);
    const uint32_t next = before + kFramesPerPacket;

    const auto running = timeline.follow(2, 5001, 1 << 22, 1.0, next, noPtp);
    CHECK(running.timelineRestart, "a running thread follows a new generation");
    CHECK(timeline.position() == ((1 << 22) / kFramesPerPacket) * kFramesPerPacket,
          "it starts at the new timeline's packet in progress");
    CHECK(timeline.timestampFor(std::nullopt) == next, "the timestamps carry on from the last packet");

    // Started again at once, before the next packet was due
    timeline.advance(1);
    const uint32_t afterRunning = next + kFramesPerPacket;
    timeline.threadStarted();
    const auto restarted = timeline.follow(3, 5002, 1 << 23, 1.0, afterRunning, noPtp);
    CHECK(restarted.timelineRestart, "a thread started again on a new generation follows it too");
    CHECK(timeline.timestampFor(std::nullopt) == afterRunning, "and carries on from the last packet");
}

// A thread stopped, then started again after the media clock restarted (an
// app started audio while the stream was down): the new generation's
// positions say nothing about how long the outage was, but host time does.
// Off PTP the first packet is still stamped T + F + N; on PTP the outage is
// not counted as skipped packets, since the thread was stopped, not late (#292)
void testTimelineKeepsTheOutageAcrossAClockRestart(bool onPtp) {
    std::cout << "TX timeline: a thread restart across a clock restart keeps the outage"
              << (onPtp ? " (PTP)" : "") << std::endl;
    // PTP time = position - offset; the new generation's positions are elsewhere
    const int64_t ptpBefore = 1000;
    const int64_t ptpAfter = -777777;
    const auto ptpOffsetFor = [onPtp, ptpBefore, ptpAfter](uint32_t generation) {
        return onPtp ? std::optional<int64_t>{generation == 1 ? ptpBefore : ptpAfter} : std::nullopt;
    };
    const auto timestampOn = [&](TxTimeline& timeline, uint32_t generation) {
        return timeline.timestampFor(ptpOffsetFor(generation));
    };
    TxTimeline timeline(kFramesPerPacket, 0, RTPTransmitter::kMaxLatePackets);
    uint32_t nextTimestamp = 0x12345678u;
    uint32_t last = 0;
    timeline.threadStarted();
    for (int i = 0; i < 10; ++i) {
        const int64_t now = 100000 + i * kFramesPerPacket;
        timeline.follow(1, static_cast<uint64_t>(now), now, 1.0, nextTimestamp, ptpOffsetFor);
        last = timestampOn(timeline, 1);
        nextTimestamp = last + kFramesPerPacket;
        timeline.advance(1);
    }
    const int64_t nextPosition = timeline.position();

    // Stopped for 300 ms. The clock restarts meanwhile at an unrelated
    // position (on PTP, one on the same PTP time) and the thread starts again
    // part-way through a packet
    const int64_t outage = 300 * kFramesPerPacket;
    const int64_t restartedAt = nextPosition + outage + 17;
    const int64_t newPosition = onPtp ? restartedAt - ptpBefore + ptpAfter : (1 << 22) + 5;
    timeline.threadStarted();
    const auto followed =
        timeline.follow(2, static_cast<uint64_t>(restartedAt), newPosition, 1.0, nextTimestamp, ptpOffsetFor);
    CHECK(followed.timelineRestart, "it follows the new generation");
    CHECK(followed.packetsPassedOver == 0,
          "the outage is not counted as skipped packets (" << followed.packetsPassedOver << " were)");
    const uint32_t first = timestampOn(timeline, 2);
    CHECK(first == last + static_cast<uint32_t>(kFramesPerPacket + outage),
          "the first packet after the restart is stamped T + F + N (got " << first - last << " on from T)");
    if (onPtp) {
        CHECK(first == static_cast<uint32_t>(timeline.position() - ptpAfter), "the timestamp is on the PTP line");
    }
}

// The clock restarts on PTP time before the transmitter has sent anything:
// the next timestamp is still the random start, not on PTP's line, so it
// says nothing about packets passed over
void testTimelineCountsNoSkipsBeforeTheFirstPacket(bool threadRestarted) {
    std::cout << "TX timeline: a clock restart before the first packet skips none"
              << (threadRestarted ? " (thread restarted)" : "") << std::endl;
    const int64_t ptpOffset = 4321;
    const auto ptp = [ptpOffset](uint32_t) { return std::optional<int64_t>{ptpOffset}; };
    TxTimeline timeline(kFramesPerPacket, 0, RTPTransmitter::kMaxLatePackets);
    const uint32_t randomStart = 0x9abcdef0u;
    timeline.threadStarted();
    timeline.follow(1, 5000, 5000, 1.0, randomStart, ptp);
    if (threadRestarted) timeline.threadStarted();
    const auto followed = timeline.follow(2, 5010, (1 << 22) + 5, 1.0, randomStart, ptp);
    CHECK(followed.timelineRestart, "it follows the new generation");
    CHECK(followed.packetsPassedOver == 0,
          "no packets are counted as skipped (" << followed.packetsPassedOver << " were)");
    CHECK(timeline.timestampFor(ptpOffset) == static_cast<uint32_t>(timeline.position() - ptpOffset),
          "the first packet is on the PTP line");
}

// How late a packet may go out (#540). Packets of 1 ms or longer keep the
// limit of 4; shorter ones get the same 4 ms, up to 16 packets
void testLateLimitFollowsThePacketTime() {
    std::cout << "#540: the limit for late packets follows the packet time" << std::endl;
    struct Case { uint32_t frames; uint32_t rate; int64_t most; };
    const Case cases[] = {{48, 48000, 4},  {44, 44100, 4},   {45, 44100, 4},   {48, 44100, 4},   {96, 96000, 4},
                          {192, 48000, 4}, {16, 48000, 12},  {12, 48000, 16},  {48, 192000, 16}, {6, 48000, 16},
                          {24, 192000, 16}, {12, 44100, 14}, {6, 44100, 16},   {1, 48000, 16}};
    for (const auto& c : cases) {
        const int64_t most = RTPTransmitter::maxLatePackets(c.frames, c.rate);
        CHECK(most == c.most, c.frames << " frames at " << c.rate << " Hz: " << c.most << " packets (got " << most << ")");
    }

    // The clock restarts on PTP time while the thread is 10 packets of 125 us
    // late: within the limit, so the packet that was next still goes out
    constexpr int64_t kShort = 6;
    const auto ptp = [](uint32_t generation) { return std::optional<int64_t>{generation == 1 ? 1000 : 7777}; };
    TxTimeline timeline(kShort, 0, RTPTransmitter::maxLatePackets(kShort, 48000));
    timeline.threadStarted();
    timeline.follow(1, 6000, 6000, 1.0, 0, ptp);
    const uint32_t next = timeline.timestampFor(ptp(1)) + kShort;
    timeline.advance(1);
    const int64_t now = timeline.position() + 10 * kShort;
    const auto followed = timeline.follow(2, static_cast<uint64_t>(now), now - 1000 + 7777, 1.0, next, ptp);
    CHECK(followed.timelineRestart && followed.packetsPassedOver == 0,
          "a clock restart passes over none of them (" << followed.packetsPassedOver << " were)");
    CHECK(timeline.timestampFor(ptp(2)) == next, "and the timestamps carry on");
}

// The same in the send loop: the clock moves on under a stream of 125 us
// packets, as if its thread had been held up for that long
void testShortPacketsAreSentAfterAShortStall() {
    std::cout << "#540: 125 us packets that are 1.25 ms late are sent, not skipped" << std::endl;
    TxHarness h;
    SDPSession sdp = txSdp("239.69.98.154", testPort(24198));
    sdp.ptime = 0.125;
    sdp.framecount = 6;
    RTPTransmitter tx(sdp, txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    // The packets skipped once the clock has moved on by `packets`
    const auto skippedAfterMoving = [&](int64_t packets) {
        const auto before = tx.getTransmitStatistics();
        const auto s = h.clock.snapshot();
        const uint64_t at = hostTimeNow();
        const auto p = s.positionAt(at);
        h.clock.reset(at, p.sample + packets * sdp.framecount, s.samplesPerTick, p.fraction, s.generation);
        CHECK(TestWait::waitUntil([&] { return tx.getTransmitStatistics().packetsSent >= before.packetsSent + 40; }),
              "packets keep going out");
        return tx.getTransmitStatistics().packetsSkipped - before.packetsSkipped;
    };
    CHECK(TestWait::waitUntil([&] { return tx.getTransmitStatistics().packetsSent > 0; }), "a packet should go out");
    // A busy machine can hold the thread up as well, past the limit, so one
    // try without a skip is enough. With a limit of 4 every try skips
    uint64_t skipped = 0;
    int tries = 0;
    do {
        skipped = skippedAfterMoving(10);
    } while (skipped > 0 && ++tries < 50);
    CHECK(skipped == 0, "10 packets behind, none is skipped (" << skipped << " were, in each of " << tries << " tries)");
    const uint64_t farBehind = skippedAfterMoving(20);
    // Or 19, if one ended just as the clock moved
    CHECK(farBehind >= 19, "20 packets behind, the thread still skips them (" << farBehind << " skipped)");
    tx.stop();
}

// The transmitter end to end: stopped and started again (as an interface
// change or a new channel mapping does), its sequence numbers carry on and
// its timestamps keep the same offset from the media positions they carry,
// so they jump by the outage (#146)
void testStopAndStartKeepsTheOutageInTheRtpTimeline() {
    std::cout << "A transmitter stopped and started again keeps the outage in its RTP timestamps" << std::endl;
    TxHarness h;
    PositionWriter writer(h.clock, h.routing);
    PacketCapture capture("239.69.98.152", testPort(24194));
    RTPTransmitter tx(txSdp("239.69.98.152", testPort(24194)), txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    tx.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(tx.start(), "transmitter should start again");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    tx.stop();
    writer.stop();
    const auto packets = settled(capture.stop());
    const uint64_t skipped = skippedPackets(tx);

    // The largest timestamp step is the outage. Any other is a late skip
    // (a descheduled thread), by whole packets the transmitter counted
    bool sequential = true;
    size_t outage = 0;
    for (size_t i = 1; i < packets.size(); ++i) {
        sequential = sequential && static_cast<uint16_t>(packets[i].sequence - packets[i - 1].sequence) == 1;
        if (outage == 0 || packets[i].timestamp - packets[i - 1].timestamp >
                               packets[outage].timestamp - packets[outage - 1].timestamp) {
            outage = i;
        }
    }
    bool wholePackets = true;
    uint64_t otherSkips = 0;
    for (size_t i = 1; i < packets.size(); ++i) {
        const uint32_t step = packets[i].timestamp - packets[i - 1].timestamp;
        wholePackets = wholePackets && step % kFramesPerPacket == 0;
        if (i != outage) otherSkips += step / kFramesPerPacket - 1;
    }
    const uint32_t outageStep = outage > 0 ? packets[outage].timestamp - packets[outage - 1].timestamp : 0;
    CHECK(sequential, "sequence numbers carry on from the last one sent");
    // The stop lasted at least 300 ms
    CHECK(outageStep >= 250 * kFramesPerPacket && outageStep < 100000 * kFramesPerPacket,
          "the timestamps jump by the outage (" << outageStep << " frames)");
    CHECK(wholePackets, "the timestamps move by whole packets");
    CHECK(otherSkips <= skipped, "any other jump is a counted skip (" << otherSkips << " of " << skipped << ")");

    bool sameOffset = true;
    size_t audiblePackets = 0;
    int64_t offset = 0;
    for (const auto& p : packets) {
        if (!audible(p)) continue;
        const int64_t here = static_cast<int64_t>(p.timestamp) - p.channel0.front();
        if (audiblePackets++ == 0) offset = here;
        sameOffset = sameOffset && static_cast<uint32_t>(here - offset) == 0;
    }
    CHECK(audiblePackets > 100, "packets on both sides of the restart carry media positions (" << audiblePackets << ")");
    CHECK(sameOffset, "the RTP timestamp stays the same offset from the media position across the restart");
    CHECK(tx.getTransmitStatistics().timelineRestarts == 0, "a stop and start on one clock is not a timeline restart");
}

// RFC 3550 section 5.1: the first sequence number should be unpredictable
// (#124). Four random ones are all the same once in 2^48 runs
void testFirstSequenceNumberIsRandom() {
    std::cout << "Each new transmitter starts at its own sequence number" << std::endl;
    std::vector<uint16_t> firsts;
    for (int i = 0; i < 4; ++i) {
        TxHarness h;
        PacketCapture capture("239.69.98.153", testPort(24196));
        RTPTransmitter tx(txSdp("239.69.98.153", testPort(24196)), txMapping(0), h.context());
        CHECK(tx.start(), "transmitter should start");
        CHECK(TestWait::waitUntil([&] { return tx.getStatistics().packetsSent > 0; }), "a packet should go out");
        tx.stop();
        const auto packets = capture.stop();
        CHECK(!packets.empty(), "a packet should arrive");
        if (!packets.empty()) firsts.push_back(packets.front().sequence);
    }
    bool differ = false;
    for (const uint16_t first : firsts) differ = differ || first != firsts.front();
    CHECK(differ, "new transmitters should not all start at the same sequence number");
}

void testMulticastTtlFollowsTheSdp() {
    std::cout << "TX multicast TTL follows the stream's SDP" << std::endl;
    TxHarness h;
    RTPTransmitter hostOnly(txSdp("239.69.98.45", testPort(24080)), txMapping(0), h.context());
    CHECK(hostOnly.start(), "transmitter should start");
    CHECK(hostOnly.multicastTtl() == 0, "a TTL 0 stream should stay on this host (TTL " << int(hostOnly.multicastTtl()) << ")");
    hostOnly.stop();

    SDPSession routed = txSdp("239.69.98.45", testPort(24080));
    routed.ttl = 16;
    RTPTransmitter network(routed, txMapping(2), h.context(), "127.0.0.1");  // loopback interface only
    CHECK(network.start(), "transmitter should start");
    CHECK(network.multicastTtl() == 16, "the socket should use the SDP's TTL (TTL " << int(network.multicastTtl()) << ")");
    network.stop();
}

// #48: RTP packets carry DSCP AF41 (34) unless the stream sets its own
void testMarksPacketsWithDscp() {
    std::cout << "TX packets carry DSCP AF41, or the stream's value" << std::endl;
    TxHarness h;
    RTPTransmitter standard(txSdp("239.69.98.45", testPort(24080)), txMapping(0), h.context());
    CHECK(standard.start(), "transmitter should start");
    CHECK(standard.dscp() == 34, "the socket marks AF41 (DSCP " << standard.dscp() << ")");
    standard.stop();

    RTPTransmitter custom(txSdp("239.69.98.45", testPort(24080)), txMapping(2), h.context(), "", 10);
    CHECK(custom.start(), "transmitter should start");
    CHECK(custom.dscp() == 10, "the socket uses the stream's value (DSCP " << custom.dscp() << ")");
    custom.stop();
}

// Streams bind to an interface by name, joining and sending by its index, so
// a new address (DHCP) cannot break them. Uses lo0, which carries multicast.
void testStreamsBindByInterfaceName() {
    std::cout << "TX and RX bind to an interface by name" << std::endl;
    RxHarness rx;
    TxRouting txRouting;
    PositionWriter writer(rx.clock, txRouting);
    SDPSession rxSdp = txSdp("239.69.98.46", testPort(24082));
    rxSdp.direction = "recvonly";

    {
        RTPReceiver receiver(rxSdp, txMapping(0), rx.context(), "lo0");
        CHECK(receiver.start(), "a receiver on lo0 should start");
        PlayoutReader reader(rx, 0);
        RTPTransmitter tx(txSdp("239.69.98.46", testPort(24082)), txMapping(0), TxContext{rx.clock, txRouting}, "lo0");
        CHECK(tx.start(), "a transmitter on lo0 (by name) should start");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        tx.stop();
        const auto heard = heardRegion(reader.stop());
        receiver.stop();
        CHECK(heard.size() > 9600, "a receiver on lo0 hears a transmitter on lo0 (heard " << heard.size() << " samples)");
    }
    {
        RTPReceiver receiver(rxSdp, txMapping(0), rx.context(), "lo0");
        CHECK(receiver.start(), "a receiver on lo0 should start");
        RTPTransmitter tx(txSdp("239.69.98.46", testPort(24082)), txMapping(0), TxContext{rx.clock, txRouting});
        CHECK(tx.start(), "a transmitter on the default interface should start");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        tx.stop();
        receiver.stop();
        CHECK(receiver.getStatistics().packetsReceived == 0,
              "a receiver on lo0 hears nothing sent on another interface (got "
                  << receiver.getStatistics().packetsReceived << " packets)");
    }
    writer.stop();
}

// Frames per packet follow the packet time and rate, including AES67's
// fractional packet times (#22): 333 us at 48 kHz is 16 frames
void testFramesPerPacketFollowsPtime() {
    std::cout << "TX frames per packet follow ptime and the sample rate" << std::endl;
    TxHarness h;
    struct Case { double ptime; uint32_t rate; uint32_t frames; };
    const Case cases[] = {{0.125, 48000, 6}, {0.25, 48000, 12}, {0.333, 48000, 16}, {1.0, 48000, 48},
                          {4.0, 48000, 192}, {0.25, 96000, 24}, {1.0, 44100, 44}, {1.09, 44100, 48}};
    for (const auto& c : cases) {
        SDPSession sdp = txSdp("239.69.98.47", testPort(24084));
        sdp.ptime = c.ptime;
        sdp.sampleRate = c.rate;
        RTPTransmitter tx(sdp, txMapping(0), h.context());
        CHECK(tx.framesPerPacket() == c.frames,
              c.ptime << " ms at " << c.rate << " Hz should be " << c.frames << " frames (got " << tx.framesPerPacket() << ")");
    }
}

// An app's NaN sample used to leave as positive full scale: the clamp's
// comparisons are false for NaN (#60). It goes out as silence; infinities
// and samples past full scale are clipped.
void testNaNSamplesGoOutAsSilence() {
    std::cout << "#60: NaN samples go out as silence, infinities as full scale" << std::endl;
    TxHarness h;
    PacketCapture capture("239.69.98.150", testPort(24190));
    // On a fixed PTP mapping each packet's timestamp gives its media position,
    // so only packets whose positions were written are judged: a NaN sends 0,
    // which can't be told apart from a position nothing wrote
    const int64_t k = 1000000;
    SDPSession sdp = txSdp("239.69.98.150", testPort(24190));
    sdp.mediaClockType = "direct=0";
    h.networkTime.fix(k, NetworkTimeMapping::kAnyTimeline);
    RTPTransmitter tx(sdp, txMapping(0), h.context());
    CHECK(tx.start(), "transmitter should start");

    // Keep the stream's buffer written ahead of now: channel 0 alternates NaN
    // and -NaN, channel 1 alternates +infinity and 2.0
    std::vector<float> frames(128 * kChannels);
    for (size_t f = 0; f < 128; ++f) {
        frames[f * kChannels] = (f % 2) ? -std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::quiet_NaN();
        frames[f * kChannels + 1] = (f % 2) ? 2.0f : std::numeric_limits<float>::infinity();
    }
    AudioThreadPriority::configureForRealTime();  // as the HAL's IO thread
    LateWrites late;
    const int64_t firstWritten = h.clock.snapshot().sampleAt(hostTimeNow());
    int64_t next = firstWritten;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < until) {
        const int64_t now = h.clock.snapshot().sampleAt(hostTimeNow());
        const int64_t target = now + kWriteAhead;
        while (next < target) {
            h.routing.read([&](const TxRouting::Route& route) {
                route.buffer->write(next, 128, frames.data(), kChannels, 0);
            });
            late.note(next, 128, h.clock.snapshot().sampleAt(hostTimeNow()));
            next += 128;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    AudioThreadPriority::restoreNormalPriority();
    tx.stop();
    const auto packets = capture.stop();

    size_t judged = 0;
    bool silent = true;
    bool fullScale = true;
    for (const auto& p : packets) {
        const auto position = static_cast<int64_t>(static_cast<uint32_t>(p.timestamp + static_cast<uint32_t>(k)));
        if (position < firstWritten || position + kFramesPerPacket > next || late.overlaps(position, kFramesPerPacket)) {
            continue;
        }
        ++judged;
        for (int32_t sample : p.channel0) silent = silent && sample == 0;
        for (int32_t sample : p.channel1) fullScale = fullScale && sample == 8388607;
    }
    CHECK(judged > 250, "about 400 written packets should arrive (got " << judged << " of " << packets.size() << ")");
    CHECK(silent, "NaN and -NaN should be sent as 0");
    CHECK(fullScale, "+infinity and 2.0 should be sent as positive full scale");
}

// #320: moving the media clock on without a new timeline puts the send thread
// behind by that much, as being kept off the CPU would
void testReportsSendLateness() {
    std::cout << "A send thread held up by a known time reports that lateness" << std::endl;
    constexpr double kHeldMs = 20.0;
    TxHarness h;
    RTPTransmitter tx(txSdp("239.69.98.54", testPort(24088)), txMapping(0), h.context());
    const uint64_t started = hostTimeNow();
    CHECK(tx.start(), "transmitter should start");
    CHECK(TestWait::waitUntil([&] { return tx.getStatistics().packetsSent >= 5; }), "packets should go out");

    const MediaClock::Snapshot before = h.clock.snapshot();
    const uint64_t now = hostTimeNow();
    h.clock.reset(now, before.sampleAt(now) + static_cast<int64_t>(kHeldMs * kRate / 1000.0), before.samplesPerTick,
                  0.0, before.generation);

    // The packet it was waiting for was due at most one packet time (1 ms) later
    constexpr double kLeast = kHeldMs - 1.1;
    std::optional<TimingStats::Second> second;
    const bool reported = TestWait::waitUntil([&] {
        second = tx.getLatenessLastSecond();
        return second && second->range.largest >= kLeast;
    });
    tx.stop();
    const TimingRange all = tx.takeLateness();
    // This machine can hold the thread up as well, but not for longer than the test ran
    const double most = kHeldMs + static_cast<double>(HostTimebase::current().ticksToNanos(hostTimeNow() - started)) / 1e6;
    CHECK(reported, "one second's worst lateness should be about 20 ms (over the run " << all.largest << ")");
    CHECK(all.largest >= kLeast && all.largest <= most,
          "so should the whole run's (got " << all.largest << ", at most " << most << ")");
    CHECK(all.smallest >= 0.0f, "no packet goes out early (got " << all.smallest << ")");
    CHECK(!reported || (second->mean >= second->range.smallest && second->mean < second->range.largest),
          "the mean lies between the least and the worst");
}

} // namespace

// Everything that sends or receives, in real time
static void testOnSockets() {
    testReportsSendLateness();
    testShortPacketsAreSentAfterAShortStall();
    testNaNSamplesGoOutAsSilence();
    testPtpTimestamps();
    testPtpTimestamps(true);
    testPtpTimestamps(false, true);
    testPtpLoopbackIsSampleExact();
    testPtpLoopbackIsSampleExact(true);
    testPtpTimelineRestartStaysOnPtpTime();
    testTimestampStepsAreMarkedAndFollowed();
    testARestartedTransmitterDoesNotMarkItsFirstPacket();
    testStopAndStartKeepsTheOutageInTheRtpTimeline();
    testFirstSequenceNumberIsRandom();
    testPacketsCarryTheirMediaPositions();
    testSilenceFlowsWithoutTheIOThread();
    testFollowsTheMediaClockRate();
    testTimelineRestartKeepsRtpContinuous();
    testLoopbackThroughOurReceiverIsSampleExact();
    testMulticastTtlFollowsTheSdp();
    testMarksPacketsWithDscp();
    testStreamsBindByInterfaceName();
}

int main() {
#ifdef __APPLE__
    constexpr bool kHasMacSockets = true;
#else
    constexpr bool kHasMacSockets = false;
#endif
    if (kHasMacSockets) {
        testOnSockets();
    } else {
        TestSkip::skip("the tests that send or receive need macOS's sockets and real-time threads");
    }
    testTimelineKeepsTheOutageAcrossAThreadRestart();
    testTimelineDerivesANewOffsetOnANewClockGeneration();
    testTimelineKeepsTheOutageAcrossAClockRestart(false);
    testTimelineKeepsTheOutageAcrossAClockRestart(true);
    testTimelineCountsNoSkipsBeforeTheFirstPacket(false);
    testTimelineCountsNoSkipsBeforeTheFirstPacket(true);
    testFramesPerPacketFollowsPtime();
    testLateLimitFollowsThePacketTime();
    testSilenceChecks();

    std::cout << "\nTX media clock: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
