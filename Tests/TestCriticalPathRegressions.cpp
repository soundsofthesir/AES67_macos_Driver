//
// TestCriticalPathRegressions.cpp
// AES67 macOS Driver
// Regression tests for the critical-path defects found in review, kept
// current with the step 2 receive path (placement by RTP timestamp):
//   - Core Audio output never reaching the TX ring buffers (mixing mode)
//   - Device nominal sample rate defaulting to 44.1 kHz / rate changes ignored
//   - TX streams reloading as RX streams
//   - The device clock coming from the device's own MediaClock
//   - Input read by device time minus the link offset, for any buffer size,
//     identically for every client
//   - Receiver following a sender restart (ahead of or behind playout)
//   - Lost packets and outages keeping the stream's place on the timeline
//   - Late packets or a second sender on the group being ignored
//
// Uses a non-aborting CHECK so every failure is reported, and works under NDEBUG.
//

#include "LongOriginSdp.h"
#include "NoticeCount.h"
#include "RxTestSupport.h"
#include "SocketFaults.h"
#include "TestSkip.h"
#include "TestWait.h"
#include "UnprivilegedUser.h"
#include "../NetworkEngine/StreamConfig.h"
#include "SapTestSupport.h"
#include "TestPorts.h"
#include "PtpTestMaster.h"
#include "../NetworkEngine/RTP/GroupRejoin.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../NetworkEngine/Clock/PtpClockControl.h"
#include "../NetworkEngine/Discovery/SAPListener.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "../NetworkEngine/NetworkMonitor.h"
#include "../Driver/AES67Device.h"
#include "../Driver/AES67IOHandler.h"
#include "../Driver/VolumeScale.h"
#include "../NetworkEngine/StreamManager.h"
#include "../NetworkEngine/LogText.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/RtcpPacket.h"
#include "../NetworkEngine/RTP/RtcpReporter.h"
#include "../Driver/AudioThreadPriority.h"
#include "../NetworkEngine/RTSafeStreamInterface.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Clock/TimestampedAudioBuffer.h"
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <aspl/Context.hpp>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <net/if.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace AES67 {
namespace Ptp {
struct TimeReceiverTestAccess {
    /// The running servo's settings. start() makes the servo, and they never
    /// change after that, so any thread may read them once it has returned
    static const Servo::Config& servoConfig(const TimeReceiver& r) { return r.servo_->config(); }
    /// Never changes, so any thread may read it
    static const std::vector<ClockIdentity>& expectedGrandmasters(const TimeReceiver& r) {
        return r.config_.bestMaster.expectedGrandmasters;
    }
    /// Never changes either
    static const TimeReceiver::Config& config(const TimeReceiver& r) { return r.config_; }
};
}  // namespace Ptp
struct PtpClockSourceTestAccess {
    /// Only once receiving()
    static const Ptp::Servo::Config& servoConfig(const PtpClockSource& s) {
        return Ptp::TimeReceiverTestAccess::servoConfig(s.receiver_);
    }
    static const std::vector<Ptp::ClockIdentity>& expectedGrandmasters(const PtpClockSource& s) {
        return Ptp::TimeReceiverTestAccess::expectedGrandmasters(s.receiver_);
    }
    static const Ptp::TimeReceiver::Config& receiverConfig(const PtpClockSource& s) {
        return Ptp::TimeReceiverTestAccess::config(s.receiver_);
    }
    static const std::string& ownTimePath(const PtpClockSource& s) { return s.config_.ownTimePath; }
};
struct AES67DeviceTestAccess {
    /// Core Audio has been told of everything this thread changed
    static bool noticesSent(const AES67Device& d) { return d.halNotifier_.idle(); }
    /// Calls `held` on PTP's thread in OnPtpChanged(). Before Initialize()
    static void onPtpChanged(AES67Device& d, std::function<void()> held) { d.ptpChangedForTesting_ = std::move(held); }
};
}  // namespace AES67

using namespace AES67;
using namespace AES67::TestSupport;

namespace {

int checksPassed = 0;
int checksFailed = 0;

// This binary's RTP ports are 25000-26999 (the table in Tests/CMakeLists.txt).
// A second copy running at the same time takes another lane, 2000 ports up
// per lane, so the copies don't hear each other's streams (TestPorts.h, #254).
uint16_t testPort(int lane0Port) { return rowPort(kCriticalPathRtpRow, lane0Port); }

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

constexpr size_t kNumChannels = 128;
// Point the driver's config search at a fresh file containing no streams.
// Test TX streams stay on this host: TTL 0, default interface
const StreamManager::TxOptions kHostOnly{"", 0};

// Test StreamManagers announce on a test port: even TTL 0 announcements on the
// real port 9875 would reach SAP listeners on this Mac (Dante Controller)
SAPAnnouncer::Config testSap() {
    SAPAnnouncer::Config config;
    config.port = testSapPort();
    config.interval = std::chrono::milliseconds(500);
    return config;
}

std::string useEmptyConfig(const std::string& name) {
    const std::string path = laneTempPath("aes67_regression_", name + ".json");
    std::ofstream(path) << "{\n  \"version\": \"1.0\",\n  \"streams\": [\n  ]\n}\n";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    return path;
}

// Point the driver's config search at a file that doesn't exist: a device
// then starts with no streams.
std::string useNoConfig(const std::string& name) {
    const std::string path = laneTempPath("aes67_regression_", name + ".json");
    std::remove(path.c_str());
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    return path;
}

// Multicast listener used to observe what a transmitter actually sends.
class MulticastListener {
public:
    MulticastListener(const char* group, uint16_t port) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        int reuse = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(group);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
        timeval tv{0, 20000};
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    ~MulticastListener() { if (fd_ >= 0) close(fd_); }

    size_t countPackets(std::chrono::milliseconds window) {
        size_t count = 0;
        uint8_t buf[2048];
        const auto deadline = std::chrono::steady_clock::now() + window;
        while (std::chrono::steady_clock::now() < deadline) {
            if (recv(fd_, buf, sizeof(buf), 0) > 0) ++count;
        }
        return count;
    }

    /// The first sample of the next L24 packet, or 0 (silence) without one
    float firstSample() {
        uint8_t buf[2048];
        if (recv(fd_, buf, sizeof(buf), 0) < 15) return 0.0f;
        const uint32_t raw = uint32_t{buf[12]} << 24 | uint32_t{buf[13]} << 16 | uint32_t{buf[14]} << 8;
        return static_cast<float>(static_cast<int32_t>(raw) >> 8) / 8388608.0f;
    }

private:
    int fd_{-1};
};

SDPSession makeRxSDP(const char* group, uint16_t port, uint16_t channels) {
    SDPSession sdp;
    sdp.sessionName = "Regression RX";
    sdp.connectionAddress = group;
    sdp.port = port;
    sdp.numChannels = channels;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadTypeL24;
    sdp.ptime = 1;
    sdp.framecount = kFramesPerPacket;
    sdp.ttl = 0;  // host-only, even if a regression made this stream transmit
    return sdp;
}

ChannelMapping makeMapping(uint16_t channels, uint16_t deviceStart) {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = "Regression";
    mapping.streamChannelCount = channels;
    mapping.deviceChannelStart = deviceStart;
    mapping.deviceChannelCount = channels;
    return mapping;
}

std::string savedEntry(const SDPSession& sdp, const ChannelMapping& mapping, bool enabled);
void writeStreamsFile(const std::string& path, const std::vector<std::string>& entries);

// A config with one 8-channel 48 kHz RX stream on device channels 0-7, on a
// group of this binary's own so that an installed driver and this test don't
// hear each other's packets (#132).
constexpr const char* kDeviceRxGroup = "239.69.99.1";
const uint16_t kDeviceRxPort = testPort(25008);
std::string useDeviceRxConfig(const std::string& name) {
    const std::string path = useEmptyConfig(name);
    writeStreamsFile(path, {savedEntry(makeRxSDP(kDeviceRxGroup, kDeviceRxPort, 8), makeMapping(8, 0), true)});
    return path;
}

// Runs a receiver against a fresh device context, sends with `send`, and
// returns what the IO thread would have heard on device channel 0.
template<typename SendFn>
std::vector<float> receiveAndListen(const char* group, uint16_t port, SendFn send, RTPReceiver::PlacementStatistics* stats = nullptr) {
    RxHarness harness;
    RTPReceiver receiver(makeRxSDP(group, port, 2), makeMapping(2, 0), harness.context());
    CHECK(receiver.start(), "receiver should start");

    PlayoutReader reader(harness, 0);
    LoopbackSender sender(group, port);
    // Pace like a hardware sender: a starved test thread would send packets
    // after their timestamps, which the receiver rightly drops as late
    AudioThreadPriority::configureForRealTime();
    send(sender);
    AudioThreadPriority::restoreNormalPriority();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let playout pass the last packet
    auto samples = reader.stop();
    if (stats) *stats = receiver.getPlacementStatistics();
    receiver.stop();
    return samples;
}

const auto kNoSkip = [](uint16_t) { return false; };

// Sends `count` packets of `value`, paced by `pacer`, skipping indices for
// which skip(i) is true. The pacer's schedule starts after the first send, so
// a stall before it only delays the run; later stalls count as late sends.
template<typename SkipFn = decltype(kNoSkip)>
void sendRun(LoopbackSender& sender, SendPacer& pacer, uint16_t firstSeq, uint32_t firstTimestamp, uint16_t count,
             float value, uint32_t ssrc, SkipFn skip = kNoSkip) {
    for (uint16_t i = 0; i < count; ++i) {
        if (!skip(i)) {
            sender.sendL24(static_cast<uint16_t>(firstSeq + i), firstTimestamp + i * kFramesPerPacket, 2, value, ssrc);
        }
        pacer.wait();
    }
}

// Placement drops and the sends the machine delayed, for failure messages
std::string dropSummary(const RTPReceiver::PlacementStatistics& stats, const SendPacer& pacer) {
    std::ostringstream out;
    out << "late drops " << stats.lateDrops << ", early drops " << stats.earlyDrops << ", missed playout "
        << stats.missedPlayout << ", " << pacer.lateSends() << " sent late, worst " << pacer.maxBehindMs()
        << " ms behind";
    return out.str();
}

// `late` packets may each cost up to one packet of tone, which becomes silence
// inside the heard region or shortens it at either end. A packet that arrives
// while its playout passes is heard in part, so the counts need not be whole
// packets. With none late, every count is exact.
void checkHeardRun(const std::vector<float>& region, size_t tonePackets, size_t silentPackets, size_t late,
                   const std::string& why, const char* what) {
    const size_t tone = countNear(region, 0.25f);
    const size_t silence = countNear(region, 0.0f);
    const size_t want = (tonePackets + silentPackets) * kFramesPerPacket;
    CHECK(tone <= tonePackets * kFramesPerPacket && tone + late * kFramesPerPacket >= tonePackets * kFramesPerPacket,
          "every received packet should be played (got " << tone << " of " << tonePackets * kFramesPerPacket
                                                         << " samples; " << why << ")");
    CHECK(region.size() <= want && region.size() + late * kFramesPerPacket >= want,
          what << " must not add latency: the stream should keep its length (got " << region.size() << " samples, want "
               << want << "; " << why << ")");
    CHECK(region.size() == tone + silence && silence >= silentPackets * kFramesPerPacket &&
              silence <= (silentPackets + late) * kFramesPerPacket,
          what << " should be exactly its own length of silence (got " << silence << " samples, want "
               << silentPackets * kFramesPerPacket << "; " << why << ")");
}

// A receiver follows a restarted sender after a run of packets covering
// kSourceSwitchSeconds whose arrival margins agree within a quarter of the
// link offset. A sender stall longer than that breaks the run, which starts
// again: counted with this threshold, each stall may cost one more run plus
// the packets it delayed. Only what the sender did is excused. Packets the
// receive thread wrote after playout had passed them (missedPlayout, #185)
// are printed and not excused: a receiver that stalls again and again would
// excuse its own fault.
constexpr auto kSwitchStallThreshold = std::chrono::microseconds(kTestLinkOffset / 4 * 1000 / 48);
constexpr size_t kSwitchRunPackets = static_cast<size_t>(RtpPlacement::kSourceSwitchSeconds * 1000 + 0.5);  // 1 ms packets

SendPacer restartPacer() { return SendPacer(std::chrono::milliseconds(1), kSwitchStallThreshold); }

size_t restartPlayLimit(size_t quietLimit, const SendPacer& pacer) {
    const size_t excused = pacer.stalls() * kSwitchRunPackets + pacer.stalledSends();
    return quietLimit > excused ? quietLimit - excused : 1;
}

std::string stallSummary(const SendPacer& pacer) {
    std::ostringstream out;
    out << pacer.stalls() << " sender stalls over " << kSwitchStallThreshold.count() / 1000.0 << " ms ("
        << pacer.stalledSends() << " sends, worst " << pacer.maxBehindMs() << " ms behind)";
    return out.str();
}

// Sends a restart run, then carries it on while the sender stalled too
// recently: a stall resets the receiver's run of agreeing packets, so
// without a stall-free stretch of kSwitchRunPackets nothing can confirm the
// restart and a receiver that does follow restarts would play nothing.
// Returns how many packets were sent.
uint16_t sendRestartRun(LoopbackSender& sender, SendPacer& pacer, uint16_t firstSeq, uint32_t firstTimestamp,
                        uint16_t count, float value, uint32_t ssrc) {
    constexpr uint16_t kMaxExtra = 1000;
    constexpr uint32_t kCleanRun = static_cast<uint32_t>(kSwitchRunPackets) + 10;
    sendRun(sender, pacer, firstSeq, firstTimestamp, count, value, ssrc);
    uint16_t sent = count;
    while (pacer.stalls() > 0 && pacer.sendsSinceStall() < kCleanRun && sent < count + kMaxExtra) {
        sender.sendL24(static_cast<uint16_t>(firstSeq + sent), firstTimestamp + sent * kFramesPerPacket, 2, value, ssrc);
        pacer.wait();
        ++sent;
    }
    return sent;
}

// RT-safe interface over a harness's receive context plus TX ring buffers
struct IOFixture {
    RxHarness harness;
    TxRouting txRouting;
    std::atomic<uint64_t> inputUnderruns{0};
    RTSafeStreamInterface rt{harness.routing, harness.clock, harness.linkOffsetFrames, txRouting,
                             inputUnderruns};
    AES67IOHandler handler{rt, kNumChannels, sizeof(float)};
};

// ---------------------------------------------------------------------------
// C1: Core Audio output must reach the transmitters.
// With DeviceParameters::EnableMixing (the default) libASPL delivers output via
// OnWriteMixedOutput only; OnWriteClientOutput is never called. The mix is
// written into each TX stream's buffer at the samples' media positions.
// ---------------------------------------------------------------------------
void testMixedOutputReachesTxBuffers() {
    std::cout << "C1: mixed output reaches TX buffers at its media position" << std::endl;

    IOFixture io;
    TimestampedAudioBuffer tx(2, 16384);  // a 2-channel TX stream on device channels 8-9
    CHECK(io.txRouting.publish(&tx, 8), "TX route should publish");

    constexpr UInt32 kFrames = 64;
    std::vector<float> interleaved(kFrames * kNumChannels);
    for (UInt32 f = 0; f < kFrames; ++f) {
        for (size_t ch = 0; ch < kNumChannels; ++ch) {
            interleaved[f * kNumChannels + ch] = static_cast<float>(ch) * 0.001f + f * 1e-5f;
        }
    }

    aspl::IORequestHandler& base = io.handler;
    const Float64 sampleTime = 2048.0;
    base.OnWriteMixedOutput(std::shared_ptr<aspl::Stream>(), 0.0, sampleTime, interleaved.data(),
                            static_cast<UInt32>(interleaved.size() * sizeof(float)));

    const int64_t position = io.harness.clock.snapshot().origin + static_cast<int64_t>(sampleTime);
    std::vector<float> stream(kFrames * 2);
    CHECK(tx.read(position, kFrames, stream.data(), 2, 0) == kFrames,
          "every mixed frame should be in the TX buffer at origin + sample time");
    bool matches = true;
    for (UInt32 f = 0; f < kFrames; ++f) {
        matches = matches && std::fabs(stream[f * 2] - (8 * 0.001f + f * 1e-5f)) < 1e-7f &&
                  std::fabs(stream[f * 2 + 1] - (9 * 0.001f + f * 1e-5f)) < 1e-7f;
    }
    CHECK(matches, "the stream's channels should come from its device channels 8-9");

    // Output buffers larger than the handler's scratch buffer are processed in chunks
    constexpr UInt32 kLarge = 5000;
    std::vector<float> large(kLarge * kNumChannels, 0.5f);
    base.OnWriteMixedOutput(std::shared_ptr<aspl::Stream>(), 0.0, 8192.0, large.data(),
                            static_cast<UInt32>(large.size() * sizeof(float)));
    std::vector<float> largeRead(kLarge * 2);
    const int64_t largePosition = io.harness.clock.snapshot().origin + 8192;
    CHECK(tx.read(largePosition, kLarge, largeRead.data(), 2, 0) == kLarge,
          "all 5000 output frames should reach the TX buffer at consecutive positions");
    io.txRouting.unpublish(&tx);
}

// ---------------------------------------------------------------------------
void testInputReadsByDeviceTime() {
    std::cout << "IO handler reads input by device time minus link offset" << std::endl;

    IOFixture io;
    aspl::IORequestHandler& base = io.handler;
    constexpr UInt32 kFrames = 5000;  // larger than the old 4096-frame limit
    constexpr int64_t kDeviceTime = 100000;
    const int64_t readPosition = io.harness.clock.snapshot().origin + kDeviceTime - kTestLinkOffset;

    TimestampedAudioBuffer stream(2, 8192);
    std::vector<float> ramp(kFrames * 2);
    for (UInt32 f = 0; f < kFrames; ++f) {
        ramp[f * 2] = static_cast<float>(f) * 1e-4f;
        ramp[f * 2 + 1] = -static_cast<float>(f) * 1e-4f;
    }
    stream.write(readPosition, kFrames, ramp.data(), 2, 0);
    CHECK(io.harness.routing.publish(&stream, 6), "route should publish");

    std::vector<float> clientA(kFrames * kNumChannels, -1.0f);
    std::vector<float> clientB(kFrames * kNumChannels, -2.0f);
    const auto bytes = static_cast<UInt32>(clientA.size() * sizeof(float));
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime,
                           clientA.data(), bytes);
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime,
                           clientB.data(), bytes);

    bool placed = true;
    bool othersSilent = true;
    for (UInt32 f = 0; f < kFrames; ++f) {
        placed = placed && clientA[f * kNumChannels + 6] == ramp[f * 2] && clientA[f * kNumChannels + 7] == ramp[f * 2 + 1];
        othersSilent = othersSilent && clientA[f * kNumChannels + 5] == 0.0f && clientA[f * kNumChannels + 8] == 0.0f &&
                       clientA[f * kNumChannels] == 0.0f;
    }
    CHECK(placed, "the stream should land on device channels 6-7 at device time minus link offset, all 5000 frames");
    CHECK(othersSilent, "channels no stream feeds should be silent");
    CHECK(clientA == clientB, "a second client in the same cycle should read identical input");
    CHECK(io.inputUnderruns.load() == 0, "fully covered reads should not count as underruns");

    std::vector<float> later(512 * kNumChannels, -1.0f);
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime + 50000,
                           later.data(), static_cast<UInt32>(later.size() * sizeof(float)));
    CHECK(std::all_of(later.begin(), later.end(), [](float v) { return v == 0.0f; }), "missing audio should read as silence");
    CHECK(io.inputUnderruns.load() == 1, "a read the stream does not cover should count one underrun");
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime + 50000,
                           later.data(), static_cast<UInt32>(later.size() * sizeof(float)));
    CHECK(io.inputUnderruns.load() == 1, "a second client missing the same audio is the same underrun (#115)");
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0,
                           kDeviceTime + 50000 + 512, later.data(), static_cast<UInt32>(later.size() * sizeof(float)));
    CHECK(io.inputUnderruns.load() == 2, "the next IO cycle without audio is another underrun");

    // Positions go back when the clock starts a new timeline
    const auto clock = io.harness.clock.snapshot();
    io.harness.clock.reset(clock.anchorHost, clock.origin, clock.samplesPerTick);
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime + kFrames,
                           later.data(), static_cast<UInt32>(later.size() * sizeof(float)));
    CHECK(io.inputUnderruns.load() == 3, "underruns still count after the timeline restarts");
    io.harness.routing.unpublish(&stream);

    // A stream whose sender has not started has no gaps yet (#115)
    TimestampedAudioBuffer waiting(2, 8192);
    CHECK(io.harness.routing.publish(&waiting, 6), "route should publish");
    base.OnReadClientInput(std::shared_ptr<aspl::Client>(), std::shared_ptr<aspl::Stream>(), 0.0, kDeviceTime + 60000,
                           later.data(), static_cast<UInt32>(later.size() * sizeof(float)));
    CHECK(io.inputUnderruns.load() == 3, "silence before the first packet is not an underrun");
    io.harness.routing.unpublish(&waiting);
}

// ---------------------------------------------------------------------------
// C2: device nominal rate must match the stream formats and follow rate changes.
// ---------------------------------------------------------------------------
void testDeviceSampleRate() {
    std::cout << "C2: device nominal sample rate" << std::endl;
    useDeviceRxConfig("device");

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    CHECK(device->GetNominalSampleRate() == 48000.0, "nominal rate should start at 48 kHz, not libASPL's 44.1 kHz default");
    CHECK(device->GetInputStream()->GetPhysicalFormat().mSampleRate == device->GetNominalSampleRate(),
          "input stream format should match the device nominal rate");

    // The saved stream is 48 kHz, so only 48 kHz can be offered.
    const auto rates = device->GetAvailableSampleRates();
    CHECK(rates.size() == 1 && rates[0].mMinimum == 48000.0,
          "available rates should be limited to what the active streams can deliver");
    device->SetNominalSampleRateAsync(96000.0);
    CHECK(device->GetNominalSampleRate() == 48000.0, "96 kHz should be refused while 48 kHz streams exist");

    // With no streams, a rate change must propagate everywhere.
    device->GetStreamManager()->removeAllStreams();
    device->SetNominalSampleRateAsync(96000.0);
    CHECK(device->GetNominalSampleRate() == 96000.0, "nominal rate should change to 96 kHz");
    CHECK(device->GetSampleRate() == 96000.0, "driver's own rate should follow the nominal rate");
    CHECK(device->GetStreamManager()->getDeviceSampleRate() == 96000.0, "StreamManager should follow the nominal rate");
    CHECK(device->GetInputStream()->GetPhysicalFormat().mSampleRate == 96000.0, "input physical format should follow");
    CHECK(device->GetOutputStream()->GetPhysicalFormat().mSampleRate == 96000.0, "output physical format should follow");
    CHECK(device->GetOutputStream()->GetVirtualFormat().mSampleRate == 96000.0, "output virtual format should follow");
}

// ---------------------------------------------------------------------------
// #172: main volume and mute in both directions, applied by the IO path.
// ---------------------------------------------------------------------------
void testVolumeAndMuteControls() {
    std::cout << "#172: volume and mute controls" << std::endl;
    useEmptyConfig("controls");

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    for (const AudioObjectPropertyScope scope : {kAudioObjectPropertyScopeInput, kAudioObjectPropertyScopeOutput}) {
        const bool output = scope == kAudioObjectPropertyScopeOutput;
        const char* const name = output ? "output" : "input";
        auto stream = output ? device->GetOutputStream() : device->GetInputStream();
        auto volume = output ? device->GetOutputVolumeControl() : device->GetInputVolumeControl();
        auto mute = output ? device->GetOutputMuteControl() : device->GetInputMuteControl();

        CHECK(device->GetVolumeControlCount(scope) == 1, name << ": the device should have one volume control");
        CHECK(device->GetMuteControlCount(scope) == 1, name << ": the device should have one mute control");
        CHECK(volume && device->GetVolumeControlByIndex(scope, 0) == volume, name << ": volume control is the device's");
        CHECK(mute && device->GetMuteControlByIndex(scope, 0) == mute, name << ": mute control is the device's");
        if (!volume || !mute) {
            continue;
        }
        CHECK(volume->GetScope() == scope && mute->GetScope() == scope, name << ": controls should have its scope");
        CHECK(volume->GetElement() == kAudioObjectPropertyElementMain, name << ": volume should be the main element");
        CHECK(volume->GetDecibelValue() == 0.0f && volume->GetScalarValue() == 1.0f,
              name << ": volume should start at 0 dB");
        CHECK(!mute->GetIsMuted(), name << ": should start unmuted");

        // Through the hook libASPL calls for this direction on the IO thread
        constexpr UInt32 kFrames = 4;
        constexpr UInt32 kChannels = AES67Device::kNumChannels;
        auto process = [&](std::vector<float> samples) {
            aspl::IORequestHandler& io = *device->GetIOHandler();
            if (output) {
                io.OnProcessMixedOutput(stream, 0.0, 0.0, samples.data(), kFrames, kChannels);
            } else {
                io.OnProcessClientInput(std::shared_ptr<aspl::Client>(), stream, 0.0, 0.0, samples.data(), kFrames,
                                        kChannels);
            }
            return samples;
        };
        std::vector<float> in(kFrames * kChannels);
        for (size_t i = 0; i < in.size(); ++i) {
            in[i] = (i % 3 == 0) ? 1.5f : (static_cast<float>(i % 17) / 17.0f - 0.5f);  // some beyond full scale
        }

        CHECK(process(in) == in, name << ": at 0 dB samples should pass untouched, none clipped");

        CHECK(volume->SetDecibelValue(-6.0f) == kAudioHardwareNoError, name << ": volume should take -6 dB");
        const float gain = std::pow(10.0f, -6.0f / 20.0f);
        CHECK(std::abs(VolumeScale::GainForRaw(volume->GetRawValue()) - gain) < 1e-6f,
              name << ": -6 dB should be a gain of about 0.5");
        const auto scaled = process(in);
        bool allScaled = true;
        for (size_t i = 0; i < in.size(); ++i) {
            allScaled = allScaled && std::abs(scaled[i] - in[i] * gain) < 1e-6f;
        }
        CHECK(allScaled, name << ": samples should be scaled by the gain, without clipping");

        CHECK(volume->SetScalarValue(0.0f) == kAudioHardwareNoError, name << ": volume should go to the bottom");
        CHECK(process(in) == std::vector<float>(in.size(), 0.0f), name << ": the bottom of the range is silence");

        CHECK(volume->SetDecibelValue(0.0f) == kAudioHardwareNoError, name << ": volume should go back to 0 dB");
        CHECK(mute->SetIsMuted(true) == kAudioHardwareNoError, name << ": mute should take");
        CHECK(process(in) == std::vector<float>(in.size(), 0.0f), name << ": muted is silence");
        CHECK(mute->SetIsMuted(false) == kAudioHardwareNoError, name << ": unmute should take");
        CHECK(process(in) == in, name << ": unmuted at 0 dB is untouched again");
    }

    CHECK(VolumeScale::GainForRaw(0) == 0.0f, "the bottom is a gain of 0");
    CHECK(VolumeScale::GainForRaw(VolumeScale::kRawSteps) == 1.0f, "the top is unity gain");
    CHECK(VolumeScale::GainForRaw(-5) == 0.0f && VolumeScale::GainForRaw(VolumeScale::kRawSteps + 5) == 1.0f,
          "raw values outside the range are clamped");
}

// ---------------------------------------------------------------------------
// #595: Core Audio saves volume and mute and sets them again at the next load,
// unless the device says no. A restart could then bring back a muted output.
// ---------------------------------------------------------------------------
void testControlsAreNotRestored() {
    std::cout << "#595: Core Audio is told not to restore volume and mute" << std::endl;
    useEmptyConfig("controlsrestored");
    auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
    device->Initialize();

    const AudioObjectID id = device->GetID();
    const AudioObjectPropertyAddress address{AES67Device::kWantsControlsRestoredSelector,
                                             kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CHECK(device->HasProperty(id, 0, &address), "the device should have the property");
    Boolean settable = true;
    CHECK(device->IsPropertySettable(id, 0, &address, &settable) == noErr && !settable, "it can't be set");
    UInt32 size = 0;
    CHECK(device->GetPropertyDataSize(id, 0, &address, 0, nullptr, &size) == noErr && size == sizeof(UInt32),
          "it is a UInt32");

    UInt32 value = 1;
    size = 0;
    CHECK(device->GetPropertyData(id, 0, &address, 0, nullptr, sizeof(value), &size, &value) == noErr &&
              size == sizeof(value) && value == 0,
          "it should read 0 (got " << value << ")");
    value = 1;
    CHECK(device->GetPropertyData(id, 0, &address, 0, nullptr, sizeof(value) - 1, &size, &value) ==
                  kAudioHardwareBadPropertySizeError &&
              value == 1,
          "a buffer that is too small should be refused and left alone");

    AudioObjectPropertyAddress other = address;
    other.mScope = kAudioObjectPropertyScopeOutput;
    CHECK(!device->HasProperty(id, 0, &other), "only the global scope has it");
    other = address;
    other.mElement = 1;
    CHECK(!device->HasProperty(id, 0, &other), "only the main element has it");
    CHECK(!device->HasProperty(device->GetOutputStream()->GetID(), 0, &address), "only the device has it");
}

// ---------------------------------------------------------------------------
// Phase 1: the device's Core Audio clock comes from its MediaClock.
// ---------------------------------------------------------------------------
void testDeviceClockFromMediaClock() {
    std::cout << "Device clock driven by MediaClock" << std::endl;
    useEmptyConfig("deviceclock");

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    CHECK(device->GetClockAlgorithm() == kAudioDeviceClockAlgorithmRaw,
          "clock algorithm should be Raw: timestamps come from the clock model, not HAL smoothing");
    CHECK(device->GetZeroTimeStampPeriod() == 16384, "zero timestamp period should be 16384 frames");
    CHECK(device->GetClockIsStable(), "the host-clock source should report a stable clock");

    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    const double hostTicksPerSecond = HostTimebase::current().ticksPerSecond();
    Float64 sampleTime = -1;
    UInt64 hostTime = 0;
    UInt64 seed = 0;
    const uint64_t before = hostTimeNow();
    CHECK(device->GetZeroTimeStamp(device->GetID(), 0, &sampleTime, &hostTime, &seed) == kAudioHardwareNoError,
          "GetZeroTimeStamp should succeed while running");
    CHECK(std::fmod(sampleTime, 16384.0) == 0.0, "zero timestamp should sit on a period boundary");
    CHECK(hostTime <= before && static_cast<double>(before - hostTime) < 16384.0 / 48000.0 * hostTicksPerSecond,
          "zero timestamp should be the latest boundary before now at 48 kHz");
    CHECK(seed != 0, "seed should be set");

    // The timestamp must come from the device's own MediaClock: its host time
    // is exactly where that sample starts on the clock, and the seed is the
    // clock's generation (libASPL's default clock would match neither)
    const auto clock = device->GetMediaClock().snapshot();
    CHECK(clock.sampleAt(hostTime) - clock.origin == static_cast<int64_t>(sampleTime) &&
              clock.sampleAt(hostTime - 1) - clock.origin == static_cast<int64_t>(sampleTime) - 1,
          "zero timestamp should land exactly on the device's MediaClock");
    CHECK(seed == clock.generation, "seed should be the MediaClock generation");

    // PTP corrects the rate within a period: Core Audio must not get the same
    // sample time with another host time. A correction this large moves the
    // period's start by more than a tick after 1 ms already
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(device->GetZeroTimeStamp(device->GetID(), 0, &sampleTime, &hostTime, &seed) == kAudioHardwareNoError,
          "GetZeroTimeStamp should succeed before the correction");
    auto& steered = const_cast<MediaClock&>(device->GetMediaClock());
    int compared = 0;
    for (int i = 0; i < 40; ++i) {
        steered.setRate(hostTimeNow(), clock.samplesPerTick * (i % 2 == 0 ? 1.01 : 0.99));
        Float64 sampleAgain = -1;
        UInt64 hostAgain = 0;
        UInt64 seedAgain = 0;
        device->GetZeroTimeStamp(device->GetID(), 0, &sampleAgain, &hostAgain, &seedAgain);
        if (sampleAgain == sampleTime) {
            ++compared;
            CHECK(hostAgain == hostTime, "a corrected rate should not move the period that Core Audio already has");
        }
        sampleTime = sampleAgain;
        hostTime = hostAgain;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(compared > 20, "most corrections should fall within a period");

    // Rate change: new timeline (seed) at the new rate
    device->StopIO(device->GetID(), 0);
    device->GetStreamManager()->removeAllStreams();
    device->SetNominalSampleRateAsync(96000.0);
    device->StartIO(device->GetID(), 0);
    Float64 sampleTime96 = -1;
    UInt64 hostTime96 = 0;
    UInt64 seed96 = 0;
    const uint64_t before96 = hostTimeNow();
    device->GetZeroTimeStamp(device->GetID(), 0, &sampleTime96, &hostTime96, &seed96);
    CHECK(seed96 != seed, "a sample rate change should start a new timeline (seed)");
    CHECK(static_cast<double>(before96 - hostTime96) < 16384.0 / 96000.0 * hostTicksPerSecond,
          "after the change, boundaries should be spaced for 96 kHz");
    device->StopIO(device->GetID(), 0);
}

// ---------------------------------------------------------------------------
// Step 2 phase 3: the device clock follows its received stream, and a
// timeline restart returns it to the nominal rate.
// ---------------------------------------------------------------------------
void testDeviceClockFollowsReceivedStream() {
    std::cout << "Device clock follows a received stream" << std::endl;
    useDeviceRxConfig("recovered");

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    const double nominal = MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current());

    // A sender 1500 ppm fast for 3 s: the device clock must speed up towards it
    LoopbackSender sender(kDeviceRxGroup, kDeviceRxPort);
    AudioThreadPriority::configureForRealTime();
    const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e6 / 1.0015));
    auto next = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 3000; ++i) {
        sender.sendL24(static_cast<uint16_t>(i), i * kFramesPerPacket, 8, 0.5f);
        std::this_thread::sleep_until(next += period);
    }
    AudioThreadPriority::restoreNormalPriority();

    const double steered = device->GetMediaClock().snapshot().samplesPerTick / nominal - 1.0;
    CHECK(steered > 300e-6 && steered <= 2000e-6,
          "the device clock should speed up towards a fast sender (" << steered * 1e6 << " ppm)");
    // #153: it was reported stable all along
    CHECK(!device->GetClockIsStable(), "a clock still being pulled towards the sender is not stable");

    // IO restart = new timeline at the nominal rate, recovery starts over
    const uint32_t generation = device->GetMediaClock().snapshot().generation;
    device->StopIO(device->GetID(), 0);
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should restart");
    const auto restarted = device->GetMediaClock().snapshot();
    CHECK(restarted.generation != generation && restarted.samplesPerTick == nominal,
          "a timeline restart should return the device clock to nominal");
    device->StopIO(device->GetID(), 0);
}

// ---------------------------------------------------------------------------
// PTP: off unless ptp.json turns it on; when on and a master is followed, it
// has the device clock and a received stream no longer steers it.
// ---------------------------------------------------------------------------
void usePtpSettings(const std::string& json) {
    const std::string path = laneTempPath("aes67_regression_", "ptp_settings.json");
    std::ofstream(path) << json;
    setenv("AES67_PTP_CONFIG_PATH", path.c_str(), 1);
    // The device's time receiver uses this binary's test ports, not 319 and 320
    setenv("AES67_PTP_EVENT_PORT", std::to_string(PtpTest::testEventPort()).c_str(), 1);
}

void noPtpSettings() { setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1); }

// #170: "clockSource" in streams.json limits what steers the device clock
void testClockSourceSettingLimitsTheClock() {
    std::cout << "#170: only what clockSource allows steers the device clock" << std::endl;
    const std::string chosen = std::string(kDeviceRxGroup) + ":" + std::to_string(kDeviceRxPort);
    const struct {
        std::string source;
        bool streamSteers, ptp;
    } cases[] = {
        {"auto", true, true}, {chosen, true, false}, {"239.69.99.2:5004", false, false},
        {"mac", false, false}, {"ptp", false, true},
    };
    const double nominal = MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current());
    for (const auto& c : cases) {
        const std::string path = useDeviceRxConfig("clocksource");
        std::ifstream in(path);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::ofstream(path) << "{\"clockSource\": \"" << c.source << "\", " << text.substr(1);
        // PTP on, but with no master it never takes the clock
        usePtpSettings(R"({"enabled": true, "interface": "lo0"})");
        auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        device->Initialize();
        CHECK((device->GetPtpClockSource() != nullptr) == c.ptp, c.source << ": PTP " << (c.ptp ? "runs" : "is off"));
        CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");

        // A sender 1500 ppm fast
        LoopbackSender sender(kDeviceRxGroup, kDeviceRxPort);
        AudioThreadPriority::configureForRealTime();
        const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e6 / 1.0015));
        auto next = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < 1500; ++i) {
            sender.sendL24(static_cast<uint16_t>(i), i * kFramesPerPacket, 8, 0.5f);
            std::this_thread::sleep_until(next += period);
        }
        AudioThreadPriority::restoreNormalPriority();
        const auto streams = device->GetStreamManager()->getActiveStreams();
        CHECK(streams.size() == 1 && streams[0].stats.packetsReceived > 0, c.source << ": the stream is received");
        const double rate = device->GetMediaClock().snapshot().samplesPerTick;
        CHECK((rate != nominal) == c.streamSteers,
              c.source << ": the stream " << (c.streamSteers ? "steers" : "doesn't steer") << " the clock ("
                       << (rate / nominal - 1.0) * 1e6 << " ppm)");
        CHECK(device->GetClockDomain() == 0, c.source << ": in no domain before the clock has settled");
        device->StopIO(device->GetID(), 0);
    }
    noPtpSettings();
}

void testPtpIsOffByDefault() {
    std::cout << "PTP is off without ptp.json" << std::endl;
    useEmptyConfig("ptpoff");
    noPtpSettings();
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    CHECK(device->GetPtpClockSource() == nullptr, "no PTP clock source: nothing is sent");
    CHECK(device->GetClockIsStable() && device->GetClockDomain() == 0, "a stable clock in no domain, as before");
    usePtpSettings(R"({"enabled": false, "interface": "lo0"})");
    auto disabled = std::make_shared<AES67Device>(context);
    disabled->Initialize();
    CHECK(disabled->GetPtpClockSource() == nullptr, "nor with enabled false");
    noPtpSettings();
}

// #196: the servo settings in ptp.json reach the servo of the device's own
// time receiver, and without them it runs on the defaults
void testPtpServoSettingsReachTheServo() {
    std::cout << "PTP: the servo settings in ptp.json reach the device's servo" << std::endl;
    useEmptyConfig("ptp-servo-settings");
    const Ptp::Servo::Config defaults;
    const struct {
        const char* name;
        const char* json;
        double window, lock, holdover, rate;
    } cases[] = {
        {"full", R"({"enabled": true, "interface": "lo0", "servo": {"windowSeconds": 40, "lockThresholdNs": 150000,
                     "holdoverLimitSeconds": 30, "maxRateErrorPpm": 250}})",
         40.0, 150000.0, 30.0, 250.0},
        {"short window only", R"({"enabled": true, "interface": "lo0", "servo": {"windowSeconds": 40}})", 40.0,
         defaults.lockThresholdNs, 36.0, defaults.maxRateErrorPpm},
        {"absent", R"({"enabled": true, "interface": "lo0"})", defaults.windowSeconds, defaults.lockThresholdNs,
         defaults.holdoverLimitSeconds, defaults.maxRateErrorPpm},
    };
    for (const auto& c : cases) {
        usePtpSettings(c.json);
        auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        device->Initialize();
        const PtpClockSource* const source = device->GetPtpClockSource();
        const bool receiving = source && TestWait::waitUntil([&] { return source->receiving(); });
        CHECK(receiving, c.name << ": the time receiver runs");
        if (!receiving) continue;
        const Ptp::Servo::Config& used = PtpClockSourceTestAccess::servoConfig(*source);
        CHECK(used.windowSeconds == c.window && used.lockThresholdNs == c.lock &&
                  used.holdoverLimitSeconds == c.holdover && used.maxRateErrorPpm == c.rate,
              c.name << ": window " << used.windowSeconds << " s, lock " << used.lockThresholdNs << " ns, holdover "
                     << used.holdoverLimitSeconds << " s, rate " << used.maxRateErrorPpm << " ppm");
    }
    noPtpSettings();
}

// #419: the same for the list of grandmasters to follow
void testExpectedGrandmastersReachTheReceiver() {
    std::cout << "PTP: expectedGrandmasters in ptp.json reaches the device's time receiver" << std::endl;
    useEmptyConfig("ptp-expected-grandmasters");
    usePtpSettings(R"({"enabled": true, "interface": "lo0", "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"]})");
    auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
    device->Initialize();
    const PtpClockSource* const source = device->GetPtpClockSource();
    CHECK(source, "PTP is on");
    if (source) {
        const std::vector<Ptp::ClockIdentity> expected{
            Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, 0x56}}};
        CHECK(PtpClockSourceTestAccess::expectedGrandmasters(*source) == expected, "it follows only the one listed");
    }
    noPtpSettings();
}

// #641: and for the rest of ptp.json. Every value differs from the default.
// "hybrid" and "peerDelay" can't both be on, so there are two files
void testPtpSettingsReachTheReceiver() {
    std::cout << "#641: the other settings in ptp.json reach the device's time receiver" << std::endl;
    useEmptyConfig("ptp-other-settings");
    const auto check = [](const char* json, const auto& compare) {
        usePtpSettings(json);
        auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        device->Initialize();
        const PtpClockSource* const source = device->GetPtpClockSource();
        CHECK(source, "PTP is on");
        if (!source) return;
        compare(PtpClockSourceTestAccess::receiverConfig(*source), PtpClockSourceTestAccess::ownTimePath(*source));
    };
    check(R"({"enabled": true, "interface": "lo0", "domain": 5, "hybrid": true, "dscp": 34, "kernelSendTime": true,
              "grandmaster": true})",
          [](const Ptp::TimeReceiver::Config& used, const std::string& ownTimePath) {
              CHECK(used.networkInterface == "lo0", "interface: " << used.networkInterface);
              CHECK(used.domain == 5, "domain: " << int(used.domain));
              CHECK(used.unicastDelayRequests && !used.peerDelay, "hybrid");
              CHECK(used.dscp == 34, "dscp: " << int(used.dscp));
              CHECK(used.kernelSendTimes, "kernelSendTime");
              CHECK(used.grandmaster, "grandmaster");
              const std::string file = std::getenv("AES67_PTP_CONFIG_PATH");
              CHECK(ownTimePath == file.substr(0, file.rfind('/') + 1) + "ptp-time",
                    "the Mac's own time is kept next to ptp.json: " << ownTimePath);
          });
    check(R"({"enabled": true, "interface": "lo0", "peerDelay": true})",
          [](const Ptp::TimeReceiver::Config& used, const std::string& ownTimePath) {
              CHECK(used.peerDelay && !used.unicastDelayRequests, "peerDelay");
              CHECK(!used.grandmaster && ownTimePath.empty(), "no time of its own to keep: " << ownTimePath);
          });
    noPtpSettings();
}

// HAL property reads while StartPtp publishes the PTP clock source. Before
// #112 the assignment and these reads did not share a lock: a data race
// (the thread-sanitizer job reports it), and with the destructor's locked
// clear, a read that could use a freed source.
void testClockPropertiesReadWhilePtpStarts() {
    std::cout << "PTP: clock properties read on another thread while PTP starts" << std::endl;
    useEmptyConfig("ptp-start-reads");
    usePtpSettings(R"({"enabled": true, "interface": "lo0"})");
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    std::atomic<bool> reading{true};
    std::atomic<uint64_t> reads{0};
    std::thread hal([&] {
        while (reading.load(std::memory_order_acquire)) {
            (void)device->GetClockIsStable();
            (void)device->GetClockDomain();
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    CHECK(TestWait::waitUntil([&] { return reads.load(std::memory_order_relaxed) > 0; }), "reads started");
    device->Initialize();
    const uint64_t before = reads.load(std::memory_order_relaxed);
    const bool readAfter =
        TestWait::waitUntil([&] { return reads.load(std::memory_order_relaxed) > before; });
    reading.store(false, std::memory_order_release);
    hal.join();
    CHECK(readAfter, "reads continued after PTP started");
    CHECK(device->GetPtpClockSource() != nullptr, "PTP started");
    device.reset();
    noPtpSettings();
}

// A TX packet as captured: lag is the master's time at arrival minus its end
struct SentPacket { uint16_t sequence; uint32_t timestamp; bool marker; int64_t lag; };

// How the timestamps of a captured TX window step, and whether the markers
// match. The transmitter marks a packet when its timestamp does not follow on
// from the previous packet's, so a marker is judged against the packet before
// it. The first packet in the window, and one after a lost packet, have no
// previous packet here, so their marker is listed but not judged (#297)
struct TxMarks {
    size_t partSteps = 0, sequenceBreaks = 0, skips = 0;
    std::vector<size_t> markedAt;    // every marked packet
    std::vector<size_t> mismatched;  // a marker without a step, or a step without one
};

TxMarks countTxMarks(const std::vector<SentPacket>& sent) {
    constexpr auto frames = static_cast<int32_t>(kFramesPerPacket);
    TxMarks marks;
    for (size_t i = 0; i < sent.size(); ++i) {
        if (sent[i].marker) marks.markedAt.push_back(i);
        if (i == 0) continue;
        if (static_cast<uint16_t>(sent[i].sequence - sent[i - 1].sequence) != 1) {
            ++marks.sequenceBreaks;
            continue;
        }
        const auto step = static_cast<int32_t>(sent[i].timestamp - sent[i - 1].timestamp);
        if (step <= 0 || step % frames != 0) {
            ++marks.partSteps;  // backwards counts too
        } else if (step != frames) {
            ++marks.skips;  // a stalled machine
        }
        if (sent[i].marker != (step != frames)) marks.mismatched.push_back(i);
    }
    return marks;
}

// Each marked packet: its index in the window, sequence number, RTP timestamp
// and step from the previous packet, for a failure read from the CI log alone
std::string describeTxMarks(const std::vector<SentPacket>& sent, const TxMarks& marks) {
    std::ostringstream out;
    out << marks.markedAt.size() << " marked, " << marks.skips << " skipped ahead, " << marks.mismatched.size()
        << " mismatched;";
    for (const size_t i : marks.markedAt) {
        out << " [" << i << ": seq " << sent[i].sequence << ", ts " << sent[i].timestamp << ", step ";
        if (i == 0) out << "none, first in window";
        else if (static_cast<uint16_t>(sent[i].sequence - sent[i - 1].sequence) != 1) out << "none, after a lost packet";
        else out << static_cast<int32_t>(sent[i].timestamp - sent[i - 1].timestamp);
        out << "]";
    }
    if (!marks.mismatched.empty()) {
        out << " mismatched at";
        for (const size_t i : marks.mismatched) out << " " << i;
    }
    return out.str();
}

// A packet's lag says when it arrived, not only what its timestamp reads. A
// stalled transmit thread sends a packet late and then skips ahead (#239,
// #240), and on a busy machine the kernel can hold back packets that were
// sent on time, with no skip at all (#309, #310). Either way the lag comes
// back down within a few packets, as the packets sent after the stall arrive
// on time. A transmitter off the master's time is off on every packet, so
// the lowest lag in each run of kTxLagRun packets (50 ms, several times the
// longest hold-up seen on CI) must be under kTxLagLimit (10 ms). A packet
// held back is never early, so that limit is on every packet.
constexpr size_t kTxLagRun = 50;
constexpr int64_t kTxLagLimit = 480;

struct TxLag {
    size_t packets = 0;
    int64_t earliest = 0, latest = 0;
    int64_t worstRun = 0;   // the highest of the lowest lags in each run
    size_t worstRunAt = 0;  // where that run starts
};

// The lag of the packets from `from` on
TxLag judgeTxLag(const std::vector<SentPacket>& sent, size_t from) {
    TxLag lag;
    if (from >= sent.size()) return lag;
    lag.packets = sent.size() - from;
    const auto byLag = [](const SentPacket& a, const SentPacket& b) { return a.lag < b.lag; };
    const auto [earliest, latest] = std::minmax_element(sent.begin() + static_cast<ptrdiff_t>(from), sent.end(), byLag);
    lag.earliest = earliest->lag;
    lag.latest = latest->lag;
    const size_t run = std::min(kTxLagRun, lag.packets);
    lag.worstRun = std::numeric_limits<int64_t>::min();
    for (size_t i = from; i + run <= sent.size(); ++i) {
        const auto start = sent.begin() + static_cast<ptrdiff_t>(i);
        const int64_t lowest = std::min_element(start, start + static_cast<ptrdiff_t>(run), byLag)->lag;
        if (lowest > lag.worstRun) {
            lag.worstRun = lowest;
            lag.worstRunAt = i;
        }
    }
    return lag;
}

// #297: the check across an IO restart counted a marker on the first captured
// packet, whose previous packet was outside the window, against the skips it
// could see. Under load a skip landed just before the window and the check
// failed though the transmitter marked correctly
void testTxMarksAreJudgedAgainstThePreviousPacket() {
    std::cout << "#297: TX markers are judged against the packet before them, not the window" << std::endl;
    const uint32_t f = kFramesPerPacket;
    auto window = [](std::vector<std::pair<uint32_t, bool>> stamps) {
        std::vector<SentPacket> sent;
        uint16_t sequence = 65533;  // wraps inside the window
        for (const auto& [timestamp, marker] : stamps) sent.push_back({sequence++, timestamp, marker, 0});
        return sent;
    };

    // The failing run: the first packet marked for a skip before the window,
    // then one skip inside it. Counting markers against skips gave 2 and 1
    const auto failing = window({{1000, true}, {1000 + f, false}, {1000 + 3 * f, true}, {1000 + 4 * f, false}});
    const TxMarks failingMarks = countTxMarks(failing);
    CHECK(failingMarks.markedAt.size() == 2 && failingMarks.skips == 1, "two marked, one skip seen in the window");
    CHECK(failingMarks.mismatched.empty(), "and every marker matches a step (" << describeTxMarks(failing, failingMarks) << ")");
    const std::string described = describeTxMarks(failing, failingMarks);
    CHECK(described.find("[0: seq 65533, ts 1000, step none, first in window]") != std::string::npos &&
              described.find("[2: seq 65535, ts " + std::to_string(1000 + 3 * f) + ", step 96]") != std::string::npos,
          "each marked packet is described (" << described << ")");

    // Timestamps wrapping, a lost packet and a marked step after it: nothing judged wrong
    auto lost = window({{0xFFFFFFFFu - f + 1, false}, {0, false}, {f, false}});
    lost.push_back({static_cast<uint16_t>(lost.back().sequence + 2), 5 * f, true, 0});
    const TxMarks lostMarks = countTxMarks(lost);
    CHECK(lostMarks.mismatched.empty() && lostMarks.sequenceBreaks == 1 && lostMarks.skips == 0,
          "a wrap is no step and a marker after a lost packet is not judged (" << describeTxMarks(lost, lostMarks) << ")");

    // What the check is there to catch: a marker where the timestamps follow
    // on, and a skip without a marker
    const auto wrong = window({{0, false}, {f, true}, {3 * f, false}, {4 * f, false}});
    const TxMarks wrongMarks = countTxMarks(wrong);
    CHECK((wrongMarks.mismatched == std::vector<size_t>{1, 2}),
          "a marker without a step and a step without a marker are both caught (" << describeTxMarks(wrong, wrongMarks)
                                                                                    << ")");
}

// #310: the check across an IO restart judged each packet's own lag. It
// failed on one packet 621 samples behind, and a run that passed had one 371
// behind with no skip at all: the kernel held packets back on their way, as
// the load test measured (#309)
void testTxLagIsJudgedOverRuns() {
    std::cout << "#310: TX lag is judged by the lowest in each run, not by the latest packet" << std::endl;
    const auto f = static_cast<int64_t>(kFramesPerPacket);
    auto window = [](int64_t lag) {
        std::vector<SentPacket> sent;
        for (uint16_t i = 0; i < 1000; ++i) sent.push_back({i, i * kFramesPerPacket, false, lag});
        return sent;
    };

    // Packets held back 13 ms arrive together, each a packet less late than
    // the one before; and a stalled thread's late packet is the last one
    // captured, the skip after it outside the window
    auto held = window(6);
    for (int64_t i = 0; i < 13; ++i) held[400 + static_cast<size_t>(i)].lag = 621 - i * f;
    held.back().lag = 510;
    const TxLag heldLag = judgeTxLag(held, 0);
    CHECK(heldLag.latest == 621 && heldLag.worstRun < kTxLagLimit,
          "a hold-up and a late last packet pass (latest " << heldLag.latest << ", worst run " << heldLag.worstRun
                                                           << ")");

    // What the check is there to catch: behind the master's time for a run,
    // or throughout, and a packet early
    auto behind = window(6);
    for (size_t i = 300; i < 300 + kTxLagRun; ++i) behind[i].lag = kTxLagLimit;
    const TxLag behindLag = judgeTxLag(behind, 0);
    CHECK(behindLag.worstRun == kTxLagLimit && behindLag.worstRunAt == 300,
          "a run behind the master's time is caught (worst run " << behindLag.worstRun << " from "
                                                                 << behindLag.worstRunAt << ")");
    CHECK(judgeTxLag(window(kTxLagLimit), 0).worstRun == kTxLagLimit, "behind throughout is caught");
    auto early = window(6);
    early[700].lag = -10;
    CHECK(judgeTxLag(early, 0).earliest == -10 && judgeTxLag(early, 701).earliest == 6,
          "an early packet is caught, from where judging starts");
}

void testPtpTakesTheDeviceClock() {
    std::cout << "PTP on lo0: takes the device clock; a received stream no longer steers it" << std::endl;
    useDeviceRxConfig("ptp");
    usePtpSettings(R"({"enabled": true, "interface": "lo0"})");
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    CHECK(device->GetPtpClockSource() != nullptr, "a PTP clock source");
    CHECK(!device->GetClockIsStable() && device->GetClockDomain() == 0, "not stable, no domain, before a master");

    // A master on this binary's PTP test ports, on lo0 only (TTL 0)
    PtpTest::ScriptedMaster::Settings settings;
    PtpTest::ScriptedMaster master(settings);
    CHECK(TestWait::waitUntil([&] { return device->GetClockIsStable(); }, std::chrono::seconds(25)),
          "stable once the master is followed");
    CHECK(device->GetClockDomain() == PtpClockSource::clockDomainFor(master.identity().clock, 0),
          "in the grandmaster's clock domain");
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const uint32_t generation = device->GetMediaClock().snapshot().generation;
    const double nominal = MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current());
    auto rateNow = [&] { return (device->GetMediaClock().snapshot().samplesPerTick / nominal - 1.0) * 1e6; };
    // Just after lock the servo's line still moves (on lo0 its slope by up to
    // ~25 ppm a refit, and its value now by up to ~200 us), and PTP slews each
    // move out at up to maxSlewPpm. So the clock is judged against the
    // servo's rate, within that slew; the margin allows for the rate and the
    // status being a step apart. The received stream moves it by hundreds
    auto servoRate = [&] {
        const auto estimate = device->GetPtpClockSource()->status().receiver.estimate;
        return estimate ? (estimate->rate - 1.0) * 1e6 : 0.0;
    };
    const double allowed = PtpClockControl::Config{}.maxSlewPpm + 25.0;
    CHECK(std::fabs(servoRate() - 100.0) < 50, "the servo at the master's +100 ppm (" << servoRate() << ")");
    CHECK(std::fabs(rateNow() - servoRate()) < allowed,
          "the clock at the servo's rate (" << rateNow() << " vs " << servoRate() << ")");

    // A sender 1500 ppm fast: the recovered clock would chase it; PTP must not let it
    LoopbackSender sender(kDeviceRxGroup, kDeviceRxPort);
    AudioThreadPriority::configureForRealTime();
    const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e6 / 1.0015));
    auto next = std::chrono::steady_clock::now();
    double worst = 0;
    for (uint32_t i = 0; i < 2000; ++i) {
        sender.sendL24(static_cast<uint16_t>(i), i * kFramesPerPacket, 8, 0.5f);
        if (i % 100 == 0) worst = std::max(worst, std::fabs(rateNow() - servoRate()));
        std::this_thread::sleep_until(next += period);
    }
    AudioThreadPriority::restoreNormalPriority();
    CHECK(worst < allowed, "still at the servo's rate with a fast stream arriving (worst " << worst << " ppm off)");
    CHECK(device->GetMediaClock().snapshot().generation == generation, "and never a new timeline");

    // TX on PTP time: each packet's RTP timestamp (mediaclk offset 0) is the
    // master's time in samples at its first frame, so when it arrives the
    // master's time is about one packet on
    const auto grandmaster = device->GetStreamManager()->ptpGrandmaster();
    CHECK(grandmaster && grandmaster->identity == master.identity().clock.toString() && grandmaster->domain == 0,
          "TX streams are told the grandmaster to announce");
    RTP::RTPSocket capture;
    CHECK(capture.openReceiver("239.69.99.49", testPort(25088)), "capture socket should open");
    const StreamID tx =
        device->GetStreamManager()->createTxStream("PTP TX", "239.69.99.49", testPort(25088), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!tx.isNull(), "a TX stream");
    std::vector<int64_t> lag;  // master's time at arrival minus the packet's end, samples
    std::vector<uint8_t> buffer(2048);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < until) {
        RTP::RTPPacket packet;
        uint64_t arrival = 0;
        if (capture.receive(packet, buffer.data(), buffer.size(), &arrival) <= 0 || arrival == 0) continue;
        const MediaPosition ptp =
            ptpSamples(master.clockAt(HostTimebase::current().ticksToNanos(arrival)), 48000.0);
        lag.push_back(static_cast<int32_t>(static_cast<uint32_t>(ptp.sample) - (packet.header.timestamp + kFramesPerPacket)));
    }
    // #103: restarting IO starts a new device timeline. With PTP locked the
    // transmitter stays on the master's time through it: timestamps step by
    // whole packets with only skips ahead marked, and still read the master's time
    std::vector<SentPacket> around;
    const auto restartAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    const auto restartEnd = restartAt + std::chrono::seconds(1);
    bool restarted = false;
    size_t sentBeforeRestart = 0;
    while (std::chrono::steady_clock::now() < restartEnd) {
        if (!restarted && std::chrono::steady_clock::now() >= restartAt) {
            device->StopIO(device->GetID(), 0);
            CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should restart");
            restarted = true;
            sentBeforeRestart = around.size();
        }
        RTP::RTPPacket packet;
        uint64_t arrival = 0;
        if (capture.receive(packet, buffer.data(), buffer.size(), &arrival) <= 0 || arrival == 0) continue;
        const MediaPosition ptp =
            ptpSamples(master.clockAt(HostTimebase::current().ticksToNanos(arrival)), 48000.0);
        around.push_back({packet.header.sequenceNumber, packet.header.timestamp, packet.header.marker != 0,
                          static_cast<int32_t>(static_cast<uint32_t>(ptp.sample) -
                                               (packet.header.timestamp + kFramesPerPacket))});
    }
    CHECK(device->GetMediaClock().snapshot().generation != generation, "the IO restart started a new timeline");
    const TxMarks marks = countTxMarks(around);
    const TxLag after = judgeTxLag(around, sentBeforeRestart);
    std::cout << "  across an IO restart: " << around.size() << " TX packets (" << after.packets << " after it), "
              << marks.partSteps << " part-packet timestamp steps, " << marks.markedAt.size() << " marked, lag after it "
              << after.earliest << " to " << after.latest << " samples, at most " << after.worstRun
              << " in each run of " << kTxLagRun << " (worst from packet " << after.worstRunAt << ")" << std::endl;
    CHECK(sentBeforeRestart > 300 && after.packets > 600,
          "TX packets before the restart and after it (" << sentBeforeRestart << ", " << after.packets << ")");
    CHECK(marks.sequenceBreaks == 0, "sequence numbers carry on (" << marks.sequenceBreaks << " breaks)");
    CHECK(marks.partSteps == 0,
          "timestamps step by whole packets through the restart (" << marks.partSteps << " did not)");
    CHECK(marks.mismatched.empty(),
          "only skips ahead are marked as timestamp steps (" << describeTxMarks(around, marks) << ")");
    CHECK(after.earliest > -5 && after.worstRun < kTxLagLimit,
          "and still read the master's time (lag " << after.earliest << " to " << after.latest << ", " << after.worstRun
                                                   << " in the worst run of " << kTxLagRun << ", from packet "
                                                   << after.worstRunAt << ")");

    device->GetStreamManager()->removeStream(tx);
    capture.close();
    std::sort(lag.begin(), lag.end());
    const int64_t median = lag.empty() ? 1 << 30 : lag[lag.size() / 2];
    std::cout << "  " << lag.size() << " TX packets; master's time at arrival minus packet end: median " << median
              << " samples, range " << (lag.empty() ? 0 : lag.front()) << " to " << (lag.empty() ? 0 : lag.back())
              << std::endl;
    CHECK(lag.size() > 800, "TX packets arrive (" << lag.size() << ")");
    CHECK(!lag.empty() && lag.front() > -5 && median < 48,
          "stamped with the master's time: none early, most within a millisecond (median " << median << ")");
    device->StopIO(device->GetID(), 0);
    noPtpSettings();
}

// ---------------------------------------------------------------------------
// TX streams must reload as transmitters.
// ---------------------------------------------------------------------------
void testTxStreamSurvivesReload() {
    std::cout << "TX stream survives save/reload and transmits continuously" << std::endl;
    useEmptyConfig("txreload");

    constexpr const char* kGroup = "239.69.99.2";
    const uint16_t kPort = testPort(25010);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};

    StreamID txID;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        txID = manager.createTxStream("Regression TX", kGroup, kPort, 8, makeMapping(8, 8), kHostOnly);
        CHECK(!txID.isNull(), "TX stream should be created");
    }

    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(reloaded.loadSavedStreams(), "saved TX stream should load");

    // AES67 senders send continuously: no Core Audio client is running here
    // A loaded machine runs the transmitter late, so it gets a longer window
    MulticastListener listener(kGroup, kPort);
    const auto window = TestWait::timingLimit(std::chrono::milliseconds(200), std::chrono::milliseconds(1000));
    const size_t expected = static_cast<size_t>(window.count()) * TestWait::timingLimit(3, 2) / 4;
    const size_t packets = listener.countPackets(window);
    CHECK(packets > expected, "a configured TX stream should transmit without IO (saw " << packets << " packets in "
                                                                                       << window.count() << " ms)");

    // Packets sent before the removal can still be queued in the listener's
    // socket: read them first. A stream that never stops never goes quiet.
    reloaded.removeAllStreams();
    TestWait::waitUntil([&] { return listener.countPackets(std::chrono::milliseconds(50)) == 0; },
                        std::chrono::milliseconds(2000));
    const size_t afterRemoval = listener.countPackets(std::chrono::milliseconds(100));
    CHECK(afterRemoval <= 1, "a removed TX stream should stop (saw " << afterRemoval << " packets)");
}

// ---------------------------------------------------------------------------
// A TX stream's interface and TTL are part of its configuration: both must
// survive a save (saving used to drop every stream's interface).
// ---------------------------------------------------------------------------
void testTxOptionsAreSaved() {
    std::cout << "TX interface and TTL are saved" << std::endl;
    const std::string path = useEmptyConfig("txoptions");
    RxHarness harness;
    TxRouting txRouting;
    {
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        const StreamID id = manager.createTxStream("Options TX", "239.69.99.6", testPort(25026), 2, makeMapping(2, 0),
                                                   StreamManager::TxOptions{"127.0.0.1", 0});
        CHECK(!id.isNull(), "TX stream should be created");
    }
    std::ifstream file(path);
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(json.find("\"networkInterface\": \"127.0.0.1\"") != std::string::npos, "the TX stream's interface should be saved");
    CHECK(json.find("\"ttl\": 0") != std::string::npos, "the TX stream's TTL should be saved");
}

// ---------------------------------------------------------------------------
// A stream's interface setting is kept as written. Loading used to replace
// "lo0" or "en0" with its address at that moment, and the next save made the
// address permanent, so a later DHCP change broke the stream for good.
// ---------------------------------------------------------------------------
void testInterfaceSettingSurvivesReloadAndSave() {
    std::cout << "Interface settings are kept as written through reload and save" << std::endl;
    const std::string path = useEmptyConfig("ifacesetting");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(!manager.createTxStream("Iface TX", "239.69.99.16", testPort(25044), 2, makeMapping(2, 0),
                                      StreamManager::TxOptions{"lo0", 0}).isNull(),
              "a TX stream on lo0 should be created");
    }
    {
        StreamManager reloaded(harness.context(), txContext, testSap());
        CHECK(reloaded.loadSavedStreams(), "the TX stream should reload");
        // Adding a stream saves every stream's configuration again
        CHECK(!reloaded.addStream(makeRxSDP("239.69.99.17", testPort(25046), 2), makeMapping(2, 0)).isNull(),
              "an RX stream should be added");
    }
    std::ifstream file(path);
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(json.find("\"networkInterface\": \"lo0\"") != std::string::npos,
          "the TX stream's interface should still read lo0");
    CHECK(json.find("127.0.0.1") == std::string::npos, "no interface address should have been written in its place");
}

// ---------------------------------------------------------------------------
// When a stream's interface changes (new address, link down/up, replugged
// adapter), its streams rejoin and resend on it as it is now, so a DHCP
// renewal or Wi-Fi roam no longer stops them until coreaudiod restarts. The
// interface state is scripted; the restarted streams use lo0 for real.
// ---------------------------------------------------------------------------
void testStreamsRestartWhenTheirInterfaceChanges() {
    std::cout << "Streams rejoin when their interface changes" << std::endl;
    useEmptyConfig("ifacechange");
    std::mutex stateMutex;
    auto loopback = NetworkInterfaceDetection::currentState("lo0");
    CHECK(loopback.has_value(), "lo0 should exist");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    network.provider = [&](const std::string& setting, const std::string& destination)
        -> std::optional<NetworkInterfaceDetection::InterfaceState> {
        std::lock_guard<std::mutex> lock(stateMutex);
        return setting == "lo0" ? loopback : NetworkInterfaceDetection::currentState(setting, destination);
    };

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    CHECK(!manager.createTxStream("Net TX", "239.69.99.18", testPort(25048), 2, makeMapping(2, 0),
                                  StreamManager::TxOptions{"lo0", 0}).isNull(),
          "a TX stream on lo0 should be created");
    CHECK(!manager.createTxStream("Other TX", "239.69.99.19", testPort(25050), 2, makeMapping(2, 2), kHostOnly).isNull(),
          "a TX stream on the default interface should be created");
    const StreamID rx = manager.addStream(makeRxSDP("239.69.99.18", testPort(25048), 2), makeMapping(2, 0), "lo0");
    CHECK(!rx.isNull(), "an RX stream on lo0 should be added");
    manager.setIOActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(manager.getNetworkRestartCount() == 0, "nothing restarts while nothing changes");

    {
        std::lock_guard<std::mutex> lock(stateMutex);
        loopback->ipv4 = "127.0.0.2";  // as if DHCP had renewed with a new address
    }
    // Wait for both restarts, then a few more 30 ms polls so a third (the
    // other TX) would be seen too
    TestWait::waitUntil([&] { return manager.getNetworkRestartCount() >= 2; });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(manager.getNetworkRestartCount() == 2, "the RX and TX streams on lo0 restart, the other TX does not (got "
                                                     << manager.getNetworkRestartCount() << ")");

    // Both restarted streams work: the RX on lo0 still hears the TX on lo0
    const auto before = manager.getStreamStatistics(rx);
    TestWait::waitUntil([&] {
        const auto now = manager.getStreamStatistics(rx);
        return before && now && now->packetsReceived > before->packetsReceived + 100;
    });
    const auto after = manager.getStreamStatistics(rx);
    CHECK(before && after && after->packetsReceived > before->packetsReceived + 100,
          "after restarting, the RX on lo0 should still receive the TX on lo0");
    manager.setIOActive(false);
}

// #119: with no interface named, a stream uses the one that routes its group.
// When a group's route changes, the streams on that group restart, no others.
void testAutoStreamsRestartWhenTheirRouteChanges() {
    std::cout << "#119: streams with no interface named restart when their group's route changes" << std::endl;
    useEmptyConfig("routechange");
    const std::string moved = "239.69.99.21";
    std::mutex stateMutex;
    NetworkInterfaceDetection::InterfaceState route{"en7", 9, "192.0.2.7", true};
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    network.provider = [&](const std::string&, const std::string& destination)
        -> std::optional<NetworkInterfaceDetection::InterfaceState> {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (destination == moved) return route;
        return NetworkInterfaceDetection::InterfaceState{"en0", 4, "192.0.2.4", true};
    };

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    CHECK(!manager.createTxStream("Moved TX", moved, testPort(25060), 2, makeMapping(2, 0), kHostOnly).isNull(),
          "a TX stream should be created");
    CHECK(!manager.createTxStream("Other TX", "239.69.99.22", testPort(25062), 2, makeMapping(2, 2), kHostOnly).isNull(),
          "a TX stream on another group should be created");
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        route.ipv4 = "192.0.2.8";  // as after DHCP on the audio interface
    }
    TestWait::waitUntil([&] { return manager.getNetworkRestartCount() >= 1; });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));  // a few more polls
    CHECK(manager.getNetworkRestartCount() == 1,
          "the stream on that group restarts, the other does not (got " << manager.getNetworkRestartCount() << ")");
}

/// Whether a socket has `port`: another one that doesn't share it can't
bool isPortOpen(uint16_t port) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    const bool isFree = bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    close(fd);
    return !isFree;
}

// #562: a change of the interface between a stream's start and its first look
// at the interface went unseen
void testInterfaceIsWatchedBeforeTheStreamStarts() {
    std::cout << "#562: a stream's interface is watched from before the stream starts" << std::endl;
    constexpr const char* kGroup = "239.69.99.23";
    constexpr const char* kRefused = "239.69.99.24";
    const uint16_t port = testPort(26992);
    std::mutex mutex;
    std::map<std::string, int> looks;  // by group
    bool wasOpenAtFirstLook = false;
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    network.provider = [&](const std::string& setting, const std::string& destination) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (++looks[destination] == 1 && destination == kGroup) wasOpenAtFirstLook = isPortOpen(port);
        }
        return NetworkInterfaceDetection::currentState(setting, destination);
    };
    const auto looksAt = [&](const char* group) {
        std::lock_guard<std::mutex> lock(mutex);
        return looks[group];
    };
    const auto wasOpen = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        return wasOpenAtFirstLook;
    };
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        useEmptyConfig("watchfirst");
        StreamManager manager(harness.context(), txContext, testSap(), network);
        manager.setIOActive(true);
        CHECK(!manager.addStream(makeRxSDP(kGroup, port, 2), makeMapping(2, 0)).isNull(), "an RX stream should be added");
        CHECK(isPortOpen(port), "and run");
        CHECK(looksAt(kGroup) > 0 && !wasOpen(), "a new stream's interface is looked at before it starts");

        // One that is refused is watched no longer
        manager.failNewTransmitterStartsForTesting(true);
        CHECK(manager.createTxStream("Refused TX", kRefused, testPort(26994), 2, makeMapping(2, 0), kHostOnly).isNull(),
              "a TX stream that can't start is refused");
        const auto passes = [&] {  // enough for one that was under way to end
            const int before = looksAt(kGroup);
            return TestWait::waitUntil([&] { return looksAt(kGroup) >= before + 3; });
        };
        CHECK(passes(), "the monitor should go on");
        const int refusedLooks = looksAt(kRefused);
        CHECK(refusedLooks > 0, "the refused stream's interface was looked at");
        CHECK(passes() && looksAt(kRefused) == refusedLooks, "and is not after that");
        manager.setIOActive(false);
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        looks.clear();
        wasOpenAtFirstLook = false;
    }
    writeStreamsFile(useEmptyConfig("watchfirstsaved"), {savedEntry(makeRxSDP(kGroup, port, 2), makeMapping(2, 0), true)});
    StreamManager manager(harness.context(), txContext, testSap(), network);
    manager.setIOActive(true);
    CHECK(manager.loadSavedStreams() && isPortOpen(port), "a saved RX stream should be loaded and run");
    CHECK(looksAt(kGroup) > 0 && !wasOpen(), "a saved stream's interface is looked at before it starts");
    manager.setIOActive(false);
}

// #562: SendFailureWatch has the rule, and TestStreamRecovery its tests
void testFailingSenderGetsANewSocket() {
    std::cout << "#562: a send stream whose every send fails opens its socket again" << std::endl;
    useEmptyConfig("sendreopen");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    const StreamID id =
        manager.createTxStream("Failing TX", "239.69.99.25", testPort(26996), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!id.isNull(), "a TX stream should be created");
    const auto sent = [&] {
        const auto stats = manager.getStreamStatistics(id);
        return stats ? stats->packetsSent : 0;
    };
    CHECK(TestWait::waitUntil([&] { return sent() > 100; }), "it should send");
    CHECK(manager.getSendReopenCount() == 0, "its socket stays while sends work");

    const auto failingSince = std::chrono::steady_clock::now();
    failSends(1'000'000, ENXIO);
    CHECK(TestWait::waitUntil([&] { return manager.getSendReopenCount() > 0; }), "a new socket once every send fails");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // many polls
    // Count first: a stalled machine can take longer than the first pause
    const uint64_t reopens = manager.getSendReopenCount();
    CHECK(reopens == 1 || std::chrono::steady_clock::now() - failingSince >= SendFailureWatch::kFirstPause,
          "and not another one at each poll (got " << reopens << ")");
    failSends(0, 0);
    const uint64_t before = sent();
    CHECK(TestWait::waitUntil([&] { return sent() > before + 100; }), "it sends again");
    CHECK(manager.getNetworkRestartCount() == 0 && manager.getStartRetryCount() == 0, "nothing else restarted it");
}

// Sends one RTP packet to a group on lo0
void sendOneRtpPacket(const char* group, uint16_t port) {
    RTP::RTPSocket sender;
    CHECK(sender.openTransmitter(group, port, if_nametoindex("lo0"), 0), "a sender on lo0 should open");
    uint8_t payload[6]{};
    RTP::RTPPacket packet;
    packet.payload = payload;
    packet.payloadSize = sizeof(payload);
    sender.send(packet);
}

// Whether the kernel gives the socket a packet sent to its group: it reads
// the socket itself, past the checks RTPSocket::receive() adds
bool kernelDelivers(const RTP::RTPSocket& socket, const char* group, uint16_t port,
                    std::chrono::milliseconds timeout = TestWait::kDefaultTimeout) {
    sendOneRtpPacket(group, port);
    uint8_t buffer[64];
    return TestWait::waitUntil([&] { return recv(socket.getFd(), buffer, sizeof(buffer), 0) > 0; }, timeout);
}

// #353: the rule itself, with real sockets on lo0 in simulated time
void testSilentGroupsAreJoinedAgain() {
    std::cout << "#353: the streams of a silent group leave it together and join it again" << std::endl;
    using RTP::RTPSocket;
    constexpr uint64_t kSecond = 1'000'000'000;
    constexpr const char* kSilent = "239.69.99.250";
    constexpr const char* kBusy = "239.69.99.251";
    const std::chrono::milliseconds quiet{200};
    const unsigned lo0 = if_nametoindex("lo0");
    const uint16_t firstPort = testPort(26920);
    const uint16_t secondPort = testPort(26922);
    const uint16_t busyPort = testPort(26924);

    RTPSocket first;
    RTPSocket second;
    RTPSocket busy;
    CHECK(first.openReceiver(kSilent, firstPort, lo0) && second.openReceiver(kSilent, secondPort, lo0) &&
              busy.openReceiver(kBusy, busyPort, lo0),
          "the receivers should open");
    GroupRejoin rejoin;  // the default 10 s, 30 s and 1 s
    uint64_t secondReceived = 0;
    uint64_t secondUnusable = 0;
    uint64_t busyReceived = 0;
    bool busyStayed = true;
    const auto at = [&](double seconds) {
        rejoin.poll({{&first, 5, 0}, {&second, secondReceived, secondUnusable}, {&busy, ++busyReceived, 0}},
                    1000 * kSecond + static_cast<uint64_t>(seconds * 1e9));
        busyStayed = busyStayed && busy.inGroup();
    };

    at(0);
    at(9.9);
    CHECK(first.inGroup() && second.inGroup(), "both stay for 10 s");
    at(10);
    CHECK(!first.inGroup() && !second.inGroup(), "then both leave, or the kernel would report nothing");
    CHECK(!kernelDelivers(first, kSilent, firstPort, quiet), "really");
    at(10.9);
    CHECK(!first.inGroup() && !second.inGroup() && rejoin.rejoins() == 0, "and wait a second");
    at(11);
    CHECK(first.inGroup() && second.inGroup() && rejoin.rejoins() == 1, "before both join");
    CHECK(kernelDelivers(first, kSilent, firstPort) && kernelDelivers(second, kSilent, secondPort),
          "and hear the group again");
    at(40.9);
    CHECK(first.inGroup(), "no other rejoin within 30 s");
    at(41);
    CHECK(!first.inGroup() && !second.inGroup(), "the next one");
    at(42);
    CHECK(first.inGroup() && second.inGroup() && rejoin.rejoins() == 2, "joins again");

    // One stream of the group hears packets, or packets it can't use: the
    // network sends the group, so the silent stream leaves it alone
    for (int t = 72; t < 100; ++t) {
        ++(t % 2 == 0 ? secondReceived : secondUnusable);
        at(t);
    }
    CHECK(first.inGroup() && second.inGroup() && rejoin.rejoins() == 2, "no rejoin while one stream hears the group");
    CHECK(busyStayed, "a group with packets is never left");

    // Closed and opened again between two polls: the silence rule still holds
    first.close();
    second.close();
    CHECK(first.openReceiver(kSilent, firstPort, lo0) && second.openReceiver(kSilent, secondPort, lo0),
          "the receivers should open again");
    at(109);
    CHECK(!first.inGroup() && !second.inGroup(), "a group opened again and still silent is left");
    // Closed and opened again while out of the group
    first.close();
    CHECK(first.openReceiver(kSilent, firstPort, lo0) && first.inGroup(), "opening joins");
    at(110);
    CHECK(first.inGroup() && second.inGroup(), "and the other joins as well");
}

// #353: a stream for one sender joins again for that sender only (#107)
void testRejoinKeepsTheSender() {
    std::cout << "#353: joining again keeps the stream's sender" << std::endl;
    constexpr const char* kGroup = "239.69.99.252";
    const unsigned lo0 = if_nametoindex("lo0");
    const uint16_t port = testPort(26926);
    const uint16_t otherPort = testPort(26928);
    in_addr ours{};
    in_addr other{};
    inet_pton(AF_INET, "127.0.0.1", &ours);   // what a socket on lo0 sends from
    inet_pton(AF_INET, "192.0.2.1", &other);  // TEST-NET-1: never this host
    RTP::RTPSocket fromUs;
    RTP::RTPSocket fromOther;
    CHECK(fromUs.openReceiver(kGroup, port, lo0, ours) && fromOther.openReceiver(kGroup, otherPort, lo0, other),
          "the receivers should open");
    CHECK(fromUs.leaveGroup() && fromOther.leaveGroup() && !fromUs.inGroup() && !fromOther.inGroup(), "both leave");
    CHECK(fromUs.joinGroup() && fromOther.joinGroup() && fromUs.inGroup() && fromOther.inGroup(), "both join again");
    CHECK(kernelDelivers(fromUs, kGroup, port), "the stream hears its own sender");
    CHECK(!kernelDelivers(fromOther, kGroup, otherPort, std::chrono::milliseconds(200)),
          "and the kernel still keeps other senders from the other stream");
}

// #353: the manager runs the rule for its receive streams. Only the silent
// stream's group is joined again, no stream restarts, and the silent stream
// plays once its sender starts.
void testSilentStreamRejoinsItsGroup() {
    std::cout << "#353: a silent receive stream joins its group again" << std::endl;
    useEmptyConfig("grouprejoin");
    constexpr const char* kSilent = "239.69.99.253";
    constexpr const char* kBusy = "239.69.99.254";
    const uint16_t silentPort = testPort(26930);
    const uint16_t busyPort = testPort(26932);
    const StreamManager::TxOptions onLoopback{"lo0", 0};
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    GroupRejoin::Times times;
    times.afterNs = 3'000'000'000;    // a loaded machine can hold the busy sender up for a second
    times.everyNs = 300'000'000'000;  // so each group is left once at most in this test
    times.gapNs = 100'000'000;
    manager.setRejoinTimesForTesting(times);

    CHECK(!manager.createTxStream("Busy TX", kBusy, busyPort, 2, makeMapping(2, 0), onLoopback).isNull(),
          "a TX stream should be created");
    const StreamID busy = manager.addStream(makeRxSDP(kBusy, busyPort, 2), makeMapping(2, 0), "lo0");
    const StreamID silent = manager.addStream(makeRxSDP(kSilent, silentPort, 2), makeMapping(2, 2), "lo0");
    CHECK(!busy.isNull() && !silent.isNull(), "the RX streams should be added");
    manager.setIOActive(true);
    const auto received = [&](const StreamID& id) {
        const auto stats = manager.getStreamStatistics(id);
        return stats ? stats->packetsReceived : 0;
    };

    CHECK(TestWait::waitUntil([&] { return manager.getGroupRejoinCount() == 1; }, std::chrono::seconds(20)),
          "the silent group should be joined again");
    CHECK(received(silent) == 0, "nothing was sent to it");
    const uint64_t busyBefore = received(busy);
    CHECK(TestWait::waitUntil([&] { return received(busy) > busyBefore + 100; }), "the other stream still receives");
    CHECK(manager.getGroupRejoinCount() == 1, "its group was not left");
    CHECK(manager.getNetworkRestartCount() == 0 && manager.getStartRetryCount() == 0, "no stream restarted");

    CHECK(!manager.createTxStream("Late TX", kSilent, silentPort, 2, makeMapping(2, 2), onLoopback).isNull(),
          "the silent stream's sender should start");
    CHECK(TestWait::waitUntil([&] { return received(silent) > 100; }), "and the stream should receive it");
    manager.setIOActive(false);
}

// Sends a receiver's RTCP report about `ssrc` to a group on lo0. Each one that
// is heard adds one to RtcpSession::Status::lossReports.
void sendLossReport(const char* group, uint16_t rtcpPort, uint32_t ssrc) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0, "a socket for the report should open");
    const unsigned lo0 = if_nametoindex("lo0");
    const uint8_t hostOnly = 0;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IFINDEX, &lo0, sizeof(lo0));
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &hostOnly, sizeof(hostOnly));
    sockaddr_in to{};
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_port = htons(rtcpPort);
    inet_pton(AF_INET, group, &to.sin_addr);
    Rtcp::Report report;
    report.ssrc = ssrc + 1;
    report.blocks.push_back({ssrc, 64, 3, 0, 2, 0, 0});
    const auto packet = Rtcp::build(report, "receiver");
    sendto(fd, packet.data(), packet.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    close(fd);
}

// #459: the kernel reports a join only if no socket was in the group, so a send
// stream's RTCP socket has to leave with the receive streams. Real sockets on
// lo0 in simulated time.
void testRtcpSocketRejoinsWithTheStreams() {
    std::cout << "#459: a send stream's RTCP socket leaves a silent group with its receive streams" << std::endl;
    constexpr uint64_t kSecond = 1'000'000'000;
    constexpr const char* kGroup = "239.69.99.248";
    constexpr const char* kOtherGroup = "239.69.99.249";
    constexpr uint32_t kSsrc = 0x459;
    const unsigned lo0 = if_nametoindex("lo0");
    const uint16_t txPort = testPort(26934);
    const uint16_t otherTxPort = testPort(26936);
    const uint16_t rxPort = testPort(26938);

    RtcpReporter reporter;
    const StreamID tx = StreamID::generate();
    const StreamID otherTx = StreamID::generate();
    const auto counters = [](uint64_t) { return RtcpReporter::Counters{}; };
    reporter.start(tx, {"Same group", kGroup, txPort, "lo0", 0, kSsrc, 1000.0, counters});
    reporter.start(otherTx, {"Other group", kOtherGroup, otherTxPort, "lo0", 0, kSsrc, 1000.0, counters});
    const auto hears = [&](const StreamID& id, const char* group, uint16_t port,
                           std::chrono::milliseconds timeout = TestWait::kDefaultTimeout) {
        const auto lossReports = [&] {
            const auto status = reporter.status(id);
            return status ? status->lossReports : 0;
        };
        const uint64_t before = lossReports();
        sendLossReport(group, static_cast<uint16_t>(port + 1), kSsrc);
        return TestWait::waitUntil([&] { return lossReports() > before; }, timeout);
    };
    const std::chrono::milliseconds quiet{300};
    CHECK(hears(tx, kGroup, txPort) && hears(otherTx, kOtherGroup, otherTxPort), "both hear their receivers");

    RTP::RTPSocket rx;
    CHECK(rx.openReceiver(kGroup, rxPort, lo0), "the receiver should open");
    GroupRejoin rejoin;  // the default 10 s, 30 s and 1 s
    const auto at = [&](uint64_t seconds, bool hasReceiver = true) {
        std::vector<GroupRejoin::Member> members;
        if (hasReceiver) members.push_back({&rx, 5, 0});
        rejoin.poll(members, (1000 + seconds) * kSecond, &reporter);
    };
    at(0);
    at(10);
    CHECK(!rx.inGroup(), "the silent stream leaves");
    CHECK(!hears(tx, kGroup, txPort, quiet), "and so does the RTCP socket");
    CHECK(hears(otherTx, kOtherGroup, otherTxPort), "the one of another group stays");
    at(11);
    CHECK(rx.inGroup() && rejoin.rejoins() == 1, "the stream joins again");
    CHECK(hears(tx, kGroup, txPort), "and so does the RTCP socket");

    // The receive stream is removed while the group is left
    at(41);
    CHECK(!hears(tx, kGroup, txPort, quiet), "both leave again");
    rx.close();
    at(41, false);
    CHECK(!hears(tx, kGroup, txPort, quiet), "the RTCP socket waits out the second on its own");
    at(42, false);
    CHECK(hears(tx, kGroup, txPort), "and then joins again");
}

// #459: a rejoin counts only if every socket left the group
void testRejoinWithASocketLeftBehindIsNotCounted() {
    std::cout << "#459: a rejoin that another socket kept from being reported is not counted" << std::endl;
    struct Others : GroupRejoin::OtherSockets {
        bool canLeave{false};
        bool canJoin{true};
        bool leaveGroup(unsigned, in_addr) override { return answer(canLeave); }
        bool joinGroup(unsigned, in_addr) override { return answer(canJoin); }
        static bool answer(bool isOk) {
            if (!isOk) errno = ENOBUFS;
            return isOk;
        }
    };
    RTP::RTPSocket rx;
    CHECK(rx.openReceiver("239.69.99.248", testPort(26938), if_nametoindex("lo0")), "the receiver should open");
    Others others;
    GroupRejoin rejoin;  // the default 10 s, 30 s and 1 s
    const auto at = [&](uint64_t seconds) { rejoin.poll({{&rx, 5, 0}}, (1000 + seconds) * 1'000'000'000, &others); };
    at(0);
    at(10);
    CHECK(!rx.inGroup(), "the stream leaves");
    at(11);
    CHECK(rx.inGroup() && rejoin.rejoins() == 0, "and joins, but another socket never left: not counted");
    others.canLeave = true;
    at(41);
    others.canJoin = false;
    at(42);
    CHECK(rejoin.rejoins() == 0, "nor while another socket can't join");
    others.canJoin = true;
    at(43);
    CHECK(rejoin.rejoins() == 1, "once all left and joined, it counts");
}

// #459: the manager's own RTCP sockets take part
void testManagerRejoinsRtcpSockets() {
    std::cout << "#459: the manager takes its RTCP sockets out of a silent group too" << std::endl;
    std::ofstream(useEmptyConfig("rtcprejoin")) << R"({"version": "1.0", "rtcp": true, "streams": []})";
    constexpr const char* kGroup = "239.69.99.247";
    const uint16_t txPort = testPort(26954);
    const uint16_t rxPort = testPort(26942);
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    GroupRejoin::Times times;
    times.afterNs = 500'000'000;
    times.everyNs = 300'000'000'000;  // so the group is left once in this test
    times.gapNs = 3'000'000'000;      // long enough to see that nothing is heard
    manager.setRejoinTimesForTesting(times);

    // The stream's SSRC, which a report has to name, is in its packets
    RTP::RTPSocket capture;
    CHECK(capture.openReceiver(kGroup, txPort, if_nametoindex("lo0")), "a capture socket should open");
    const StreamID tx = manager.createTxStream("RTCP TX", kGroup, txPort, 2, makeMapping(2, 0),
                                               StreamManager::TxOptions{"lo0", 0});
    CHECK(!tx.isNull(), "a TX stream should be created");
    uint8_t buffer[2048];
    RTP::RTPPacket packet;
    CHECK(TestWait::waitUntil([&] { return capture.receive(packet, buffer, sizeof(buffer)) > 0; }),
          "the stream should send");
    capture.close();  // or it would stay in the group

    const auto hears = [&](std::chrono::milliseconds timeout) {
        const auto lossReports = [&] {
            const auto status = manager.getRtcpStatus(tx);
            return status ? status->lossReports : 0;
        };
        const uint64_t before = lossReports();
        sendLossReport(kGroup, static_cast<uint16_t>(txPort + 1), packet.header.ssrc);
        return TestWait::waitUntil([&] { return lossReports() > before; }, timeout);
    };
    CHECK(hears(TestWait::kDefaultTimeout), "the send stream hears its receivers");
    CHECK(!manager.addStream(makeRxSDP(kGroup, rxPort, 2), makeMapping(2, 0), "lo0").isNull(),
          "an RX stream on the group should be added");
    manager.setIOActive(true);
    CHECK(TestWait::waitUntil([&] { return !hears(std::chrono::milliseconds(500)); }, std::chrono::seconds(20)),
          "its RTCP socket leaves the group with the silent stream");
    CHECK(TestWait::waitUntil([&] { return manager.getGroupRejoinCount() == 1; }, std::chrono::seconds(20)),
          "the group is joined again");
    CHECK(hears(TestWait::kDefaultTimeout), "and the send stream hears its receivers again");
    manager.setIOActive(false);
}

// #489: a group that isn't heard after its interface changed is left and joined
// again soon. Simulated time.
void testGroupIsJoinedAgainAfterAnInterfaceChange() {
    std::cout << "#489: a group silent after an interface change is joined again without the long wait" << std::endl;
    RTP::RTPSocket rx;
    CHECK(rx.openReceiver("239.69.99.248", testPort(26938), if_nametoindex("lo0")), "the receiver should open");
    GroupRejoin rejoin;  // the default 10 s, 30 s, 1 s and 2 s
    const auto at = [&](uint64_t seconds, uint64_t received) {
        rejoin.poll({{&rx, received, 0}}, (1000 + seconds) * 1'000'000'000);
    };
    at(0, 5);
    rejoin.interfaceChanged(rx);
    at(1, 0);  // the restart set the counter back
    at(2, 3);
    at(3, 3);
    at(4, 3);
    CHECK(rx.inGroup(), "a stream that hears its sender after the change stays");

    rejoin.interfaceChanged(rx);
    at(5, 0);
    at(6, 0);
    CHECK(rx.inGroup(), "a silent one waits 2 s");
    at(7, 0);
    CHECK(!rx.inGroup(), "then leaves");
    at(8, 0);
    CHECK(rx.inGroup() && rejoin.rejoins() == 1, "and joins again");
    // The switch may have missed that report: the usual 10 s run on
    at(14, 0);
    CHECK(rx.inGroup(), "it stays until 10 s after the change");
    at(15, 0);
    CHECK(!rx.inGroup(), "then leaves as in any silence");
    at(16, 0);
    CHECK(rx.inGroup() && rejoin.rejoins() == 2, "and joins again");
    at(45, 0);
    CHECK(rx.inGroup(), "from then on 30 s after each join");
    at(46, 0);
    CHECK(!rx.inGroup(), "it leaves again");
    at(47, 0);
    at(76, 0);
    CHECK(rx.inGroup() && rejoin.rejoins() == 3, "every 31 s");
    at(77, 0);
    CHECK(!rx.inGroup(), "while the sender is off");
}

// #489: the manager does that when an interface changes but keeps its index,
// and its RTCP sockets take part. The long wait never ends in this test.
void testManagerRejoinsRtcpSocketsAfterAnInterfaceChange() {
    std::cout << "#489: after an interface change the RTCP sockets leave the group with the streams" << std::endl;
    std::ofstream(useEmptyConfig("rtcpchange")) << R"({"version": "1.0", "rtcp": true, "streams": []})";
    constexpr const char* kGroup = "239.69.99.247";
    const uint16_t txPort = testPort(26954);
    const uint16_t rxPort = testPort(26942);
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    GroupRejoin::Times times;
    times.afterNs = 300'000'000'000;
    times.everyNs = 300'000'000'000;
    times.gapNs = 3'000'000'000;  // long enough to see that nothing is heard
    times.afterChangeNs = 500'000'000;
    manager.setRejoinTimesForTesting(times);

    // The stream's SSRC, which a report has to name, is in its packets
    RTP::RTPSocket capture;
    CHECK(capture.openReceiver(kGroup, txPort, if_nametoindex("lo0")), "a capture socket should open");
    const StreamID tx = manager.createTxStream("RTCP TX", kGroup, txPort, 2, makeMapping(2, 0),
                                               StreamManager::TxOptions{"lo0", 0});
    CHECK(!tx.isNull(), "a TX stream should be created");
    uint8_t buffer[2048];
    RTP::RTPPacket packet;
    CHECK(TestWait::waitUntil([&] { return capture.receive(packet, buffer, sizeof(buffer)) > 0; }),
          "the stream should send");
    capture.close();  // or it would stay in the group

    const auto hears = [&](std::chrono::milliseconds timeout) {
        const auto lossReports = [&] {
            const auto status = manager.getRtcpStatus(tx);
            return status ? status->lossReports : 0;
        };
        const uint64_t before = lossReports();
        sendLossReport(kGroup, static_cast<uint16_t>(txPort + 1), packet.header.ssrc);
        return TestWait::waitUntil([&] { return lossReports() > before; }, timeout);
    };
    CHECK(!manager.addStream(makeRxSDP(kGroup, rxPort, 2), makeMapping(2, 0), "lo0").isNull(),
          "an RX stream on the group should be added");
    manager.setIOActive(true);
    CHECK(hears(TestWait::kDefaultTimeout), "the send stream hears its receivers");
    CHECK(manager.getGroupRejoinCount() == 0, "nothing is joined again before the change");

    manager.interfaceChangedForTesting("lo0");
    CHECK(TestWait::waitUntil([&] { return !hears(std::chrono::milliseconds(500)); }, std::chrono::seconds(20)),
          "its RTCP socket leaves the group with the silent stream");
    CHECK(TestWait::waitUntil([&] { return manager.getGroupRejoinCount() == 1; }, std::chrono::seconds(20)),
          "the group is joined again");
    CHECK(hears(TestWait::kDefaultTimeout), "and the send stream hears its receivers again");
    manager.setIOActive(false);
}

// ---------------------------------------------------------------------------
// Restarting the streams on a changed interface used to hold the streams lock
// for every stream at once, so StartIO waited out all the thread joins (#71).
// Each stream now restarts under the lock on its own.
// ---------------------------------------------------------------------------

// How long others waited for the streams lock while the monitor restarted streams
struct RestartTiming {
    using Clock = std::chrono::steady_clock;
    bool everyStreamRestarted{true};
    Clock::duration longestWait{};
    Clock::duration restartTook{};

    bool letOthersIn() const { return longestWait * 4 < restartTook; }
    std::string text() const {
        const auto us = [](Clock::duration d) {
            return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(d).count()) + " us";
        };
        return "the longest wait for the lock (" + us(longestWait) + ") is a fraction of the whole restart (" +
               us(restartTook) + ")";
    }
};

// Times a cheap locked call over and over while `streams` streams restart.
// `restart` sets that off, and `restarts` counts them.
template <typename Restarts, typename Restart>
RestartTiming timeRestarts(const StreamManager& manager, uint64_t streams, Restarts restarts, Restart restart) {
    using Clock = RestartTiming::Clock;
    RestartTiming timing;
    std::atomic<bool> probing{true};
    std::thread probe([&] {
        while (probing.load()) {
            const auto start = Clock::now();
            manager.getStreamCount();
            timing.longestWait = std::max(timing.longestWait, Clock::now() - start);
        }
    });
    const uint64_t before = restarts();
    const auto asked = Clock::now();
    restart();
    // From the first stream restarted to the last: the monitor's polling delay doesn't count
    std::optional<Clock::time_point> firstRestarted;
    while (restarts() < before + streams && Clock::now() - asked < std::chrono::seconds(5)) {
        if (!firstRestarted && restarts() > before) firstRestarted = Clock::now();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    timing.restartTook = Clock::now() - firstRestarted.value_or(asked);
    probing = false;
    probe.join();
    timing.everyStreamRestarted = restarts() == before + streams;
    return timing;
}

// A probe thread descheduled by a loaded machine looks like a long wait, so
// this takes the best of three tries: holding the lock throughout fails all three.
template <typename Try>
void checkRestartsLetOthersIn(Try timeOnce) {
    RestartTiming timing;
    for (int attempt = 0; attempt < 3 && timing.everyStreamRestarted && !timing.letOthersIn(); ++attempt) {
        timing = timeOnce(attempt);
    }
    CHECK(timing.everyStreamRestarted, "every stream restarts");
    CHECK(timing.letOthersIn(), timing.text());
}

void testInterfaceRestartLetsOthersIn() {
    std::cout << "#71: restarting streams on an interface change doesn't hold the streams lock throughout" << std::endl;
    useEmptyConfig("ifacelock");
    std::mutex stateMutex;
    auto loopback = NetworkInterfaceDetection::currentState("lo0");
    CHECK(loopback.has_value(), "lo0 should exist");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    network.provider = [&](const std::string& setting, const std::string& destination)
        -> std::optional<NetworkInterfaceDetection::InterfaceState> {
        std::lock_guard<std::mutex> lock(stateMutex);
        return setting == "lo0" ? loopback : NetworkInterfaceDetection::currentState(setting, destination);
    };

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    constexpr int kStreams = 16;
    for (int i = 0; i < kStreams; ++i) {
        const std::string group = "239.69.99." + std::to_string(120 + i);
        CHECK(!manager.addStream(makeRxSDP(group.c_str(), static_cast<uint16_t>(testPort(25150) + 2 * i), 2),
                                 makeMapping(2, static_cast<uint16_t>(2 * i)), "lo0").isNull(),
              "RX stream " << i << " should be added");
    }
    manager.setIOActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    checkRestartsLetOthersIn([&](int attempt) {
        return timeRestarts(manager, kStreams, [&] { return manager.getNetworkRestartCount(); }, [&] {
            std::lock_guard<std::mutex> lock(stateMutex);
            loopback->ipv4 = attempt % 2 == 0 ? "127.0.0.2" : "127.0.0.1";
        });
    });
    manager.setIOActive(false);
}

// #654: the same for the retry of failed starts. Streams that failed at the
// same moment are all due in one pass of the monitor.
struct FailedReceivers {
    explicit FailedReceivers(const std::string& name, uint16_t count) {
        useEmptyConfig(name);
        NetworkMonitor::Config network;
        network.interval = std::chrono::milliseconds(20);
        network.provider = [this](const std::string& setting, const std::string& destination) {
            ++polls;
            std::lock_guard<std::mutex> wait(monitorMutex);
            return NetworkInterfaceDetection::currentState(setting, destination);
        };
        manager = std::make_unique<StreamManager>(harness.context(), TxContext{harness.clock, txRouting}, testSap(),
                                                  network);
        for (uint16_t i = 0; i < count; ++i) {
            const std::string group = "239.69.99." + std::to_string(120 + i);
            const StreamID id = manager->addStream(
                makeRxSDP(group.c_str(), static_cast<uint16_t>(testPort(25150) + 2 * i), 2),
                makeMapping(2, static_cast<uint16_t>(2 * i)), "lo0");
            CHECK(!id.isNull(), "RX stream " << i << " should be added");
            ids.push_back(id);
        }
    }

    // Starts IO while no stream can start, and returns once every stream could
    // and is due. The monitor waits for the lock that this returns.
    std::unique_lock<std::mutex> failAll() {
        std::unique_lock<std::mutex> monitorWaits(monitorMutex);
        std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
        for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
            blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
            CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
        }
        manager->setIOActive(true);
        for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
        const bool allDue = TestWait::waitUntil([&] {
            const auto streams = manager->streamStatuses();
            return std::all_of(streams.begin(), streams.end(), [](const auto& s) { return s.nextTryInMs == 0u; });
        });
        CHECK(allDue, "every start fails, and is due again");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));  // 0 can be a part of a millisecond
        return monitorWaits;
    }

    size_t running() const {
        const auto streams = manager->streamStatuses();
        return static_cast<size_t>(std::count_if(streams.begin(), streams.end(), [](const auto& s) {
            return s.state == Control::StreamState::Running;
        }));
    }

    RxHarness harness;
    TxRouting txRouting;
    std::mutex monitorMutex;
    std::atomic<int> polls{0};  // that the monitor began
    std::vector<StreamID> ids;
    std::unique_ptr<StreamManager> manager;  // last, as its threads use the rest
};

void testStartRetryLetsOthersIn() {
    std::cout << "#654: retrying failed starts doesn't hold the streams lock throughout" << std::endl;
    constexpr uint16_t kStreams = 16;
    FailedReceivers failed("retrylock", kStreams);
    StreamManager& manager = *failed.manager;
    checkRestartsLetOthersIn([&](int) {
        auto monitorWaits = failed.failAll();
        const RestartTiming timing = timeRestarts(manager, kStreams, [&] { return manager.getStartRetryCount(); },
                                                  [&] { monitorWaits.unlock(); });
        CHECK(failed.running() == kStreams, "every stream runs");
        manager.setIOActive(false);
        return timing;
    });
}

// #654: what others change between two streams counts for the streams after
// that. Each start is reported once the lock is free, so the changes are made there.
void testStartRetryLooksAtEachStreamAgain() {
    std::cout << "#654: a stream removed or stopped during the retries isn't started" << std::endl;
    constexpr uint16_t kStreams = 6;
    std::mutex startedMutex;
    std::vector<uint64_t> triesAtStart;  // for each stream that started
    FailedReceivers failed("retryagain", kStreams);
    StreamManager& manager = *failed.manager;
    auto monitorWaits = failed.failAll();
    manager.setStreamStatusCallback([&](const StreamInfo& info) {
        if (!info.isActive) return;
        std::lock_guard<std::mutex> lock(startedMutex);
        triesAtStart.push_back(manager.getStartRetryCount());
        if (triesAtStart.size() == 1) {
            manager.removeStream(failed.ids[failed.ids[0] == info.id ? 1 : 0]);
        } else if (triesAtStart.size() == 3) {
            std::thread([&] { manager.setIOActive(false); }).join();  // on a thread of its own, as StopIO
        }
    });
    monitorWaits.unlock();
    const auto tries = [&] {
        std::lock_guard<std::mutex> lock(startedMutex);
        return triesAtStart;
    };
    CHECK(TestWait::waitUntil([&] { return tries().size() >= 3; }), "the first streams start");
    const int polls = failed.polls;
    CHECK(TestWait::waitUntil([&] { return failed.polls > polls; }), "the monitor should go on");
    CHECK((tries() == std::vector<uint64_t>{1, 2, 3}), "each start is reported before the next stream is tried");
    CHECK(manager.getStartRetryCount() == 3,
          "neither the removed stream nor one that IO no longer needs is tried (" << manager.getStartRetryCount()
                                                                                  << " tries)");
    CHECK(failed.running() == 0 && manager.getStreamCount() == kStreams - 1, "no receiver runs without IO");
    manager.setIOActive(true);
    CHECK(failed.running() == kStreams - 1, "the others start with IO");
    manager.setIOActive(false);
}

// #654: Core Audio's threads start and stop IO and ask for another rate while
// the monitor's thread tries starts again, opens sockets again and joins groups
// again. Most of all for ThreadSanitizer.
void testIOStartsAndStopsWhileTheMonitorWorks() {
    std::cout << "#654: IO starts and stops while the monitor works on the streams" << std::endl;
    useEmptyConfig("monitorbusy");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(1);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    constexpr uint64_t kMs = 1'000'000;
    manager.setRejoinTimesForTesting({kMs, kMs, kMs, kMs});

    // One stream is silent, as every send of its sender fails, and another sender can't start
    constexpr const char* kGroup = "239.69.99.136";
    const uint16_t port = testPort(25182);
    const StreamManager::TxOptions onLoopback{"lo0", 0};
    const StreamID silent = manager.addStream(makeRxSDP(kGroup, port, 2), makeMapping(2, 0), "lo0");
    const StreamID failing = manager.createTxStream("Failing TX", kGroup, port, 2, makeMapping(2, 0), onLoopback);
    const StreamID stuck =
        manager.createTxStream("Stuck TX", "239.69.99.137", testPort(25184), 2, makeMapping(2, 2), onLoopback);
    CHECK(!silent.isNull() && !failing.isNull() && !stuck.isNull(), "the streams should be added");
    failSends(1'000'000, ENXIO);
    CHECK(manager.failTransmitterStartsForTesting(stuck), "the stream has a transmitter");
    manager.interfaceChangedForTesting("lo0");

    int turns = 0;
    int rateChanges = 0;
    const bool monitorDidAll = TestWait::waitUntil([&] {
        manager.setIOActive(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(turns++ % 10));
        if (manager.setDeviceSampleRate(96000.0)) ++rateChanges;
        manager.setIOActive(false);
        return manager.getStartRetryCount() > 0 && manager.getSendReopenCount() > 0 &&
               manager.getGroupRejoinCount() > 0;
    }, std::chrono::seconds(30));
    CHECK(monitorDidAll, "the monitor tries starts again (" << manager.getStartRetryCount() << "), opens sockets again ("
                             << manager.getSendReopenCount() << ") and joins groups again ("
                             << manager.getGroupRejoinCount() << ")");
    CHECK(rateChanges == 0, "the streams hold the rate throughout");

    // With the faults gone every stream runs. With the default times again, so
    // that the group isn't left between two packets
    failSends(0, 0);
    CHECK(manager.failTransmitterStartsForTesting(stuck, false), "the stream still has a transmitter");
    manager.setRejoinTimesForTesting({});
    manager.setIOActive(true);
    const auto received = [&] {
        const auto stats = manager.getStreamStatistics(silent);
        return stats ? stats->packetsReceived : 0;
    };
    CHECK(TestWait::waitUntil([&] { return received() > 100; }), "the silent stream hears its sender");
    CHECK(TestWait::waitUntil([&] {
        const auto streams = manager.streamStatuses();
        return std::all_of(streams.begin(), streams.end(),
                           [](const auto& s) { return s.state == Control::StreamState::Running; });
    }, std::chrono::seconds(20)), "every stream runs");
    manager.setIOActive(false);
}

// ---------------------------------------------------------------------------
// A fractional packet time (#22) is kept through save and reload, and
// StreamInfo reports it in microseconds as documented.
// ---------------------------------------------------------------------------
void testFractionalPtimeSurvivesReload() {
    std::cout << "Fractional packet times survive save and reload" << std::endl;
    const std::string path = useEmptyConfig("ptime");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    SDPSession sdp = makeRxSDP("239.69.99.20", testPort(25052), 2);
    sdp.ptime = 0.125;
    sdp.framecount = 6;
    StreamID id;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        id = manager.addStream(sdp, makeMapping(2, 0));
        CHECK(!id.isNull(), "a 125 us stream should be added");
        const auto info = manager.getStreamInfo(id);
        CHECK(info && info->ptime == 125, "StreamInfo::ptime is in microseconds (got " << (info ? info->ptime : 0) << ")");
    }
    std::ifstream file(path);
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(json.find("\"ptime\": 0.125") != std::string::npos, "the saved config should keep 0.125 ms");

    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(reloaded.loadSavedStreams(), "the stream should reload");
    const auto reloadedInfo = reloaded.getStreamInfo(id);
    CHECK(reloadedInfo && reloadedInfo->ptime == 125, "the reloaded stream should still be 125 us");
}

// ---------------------------------------------------------------------------
// SAP: a TX stream is announced while it is configured, with an SDP a
// receiver can subscribe from, and deleted when it goes. Its session ID is
// unique and survives a reload, so receivers do not list it twice.
// ---------------------------------------------------------------------------
std::vector<SDPSession> announcedSessions(const std::vector<Received>& packets, const std::string& name) {
    std::vector<SDPSession> sessions;
    for (const auto& p : packets) {
        if (isDeletion(p)) continue;
        const auto sap = SAPListener::parseAnnouncement(reinterpret_cast<const char*>(p.bytes.data()), p.bytes.size(), "");
        auto sdp = SDPParser::parseString(sap.sessionDescription);
        if (sdp && sdp->sessionName == name) sessions.push_back(*sdp);
    }
    return sessions;
}

std::vector<Received> packetsFrom(SapCapture& capture, size_t from) {
    const auto packets = capture.packets();
    if (packets.size() <= from) return {};
    return std::vector<Received>(packets.begin() + static_cast<ptrdiff_t>(from), packets.end());
}

size_t countDeletions(const std::vector<Received>& packets) {
    return static_cast<size_t>(std::count_if(packets.begin(), packets.end(), isDeletion));
}

// Waits until the capture holds an announcement of `name` among the packets
// from index `from` on. Returns whether one came.
bool waitForAnnouncement(SapCapture& capture, const std::string& name, size_t from = 0) {
    return TestWait::waitUntil([&] { return !announcedSessions(packetsFrom(capture, from), name).empty(); });
}

void testTxStreamIsAnnounced() {
    std::cout << "TX streams are announced over SAP while configured" << std::endl;
    useEmptyConfig("sap");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    size_t deletionsWhileRunning = 0;
    size_t announcementsOfBAfterRemoval = 0;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(!manager.createTxStream("SAP TX A", "239.69.99.7", testPort(25028), 2, makeMapping(2, 0), kHostOnly).isNull(),
              "TX stream A should be created");
        const StreamID idB = manager.createTxStream("SAP TX B", "239.69.99.8", testPort(25030), 2, makeMapping(2, 2), kHostOnly);
        CHECK(!idB.isNull(), "TX stream B should be created");
        CHECK(waitForAnnouncement(capture, "SAP TX A") && waitForAnnouncement(capture, "SAP TX B"),
              "both streams are announced once created");

        // Removing a stream withdraws it at once, while the manager runs
        const size_t before = capture.packets().size();
        manager.removeStream(idB);
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));  // over two re-announce intervals
        const auto during = capture.packets();
        for (size_t i = before; i < during.size(); ++i) {
            deletionsWhileRunning += isDeletion(during[i]) ? 1 : 0;
        }
        announcementsOfBAfterRemoval =
            announcedSessions(std::vector<Received>(during.begin() + static_cast<ptrdiff_t>(before), during.end()), "SAP TX B").size();
    }
    CHECK(deletionsWhileRunning == 1, "removing a stream should send its deletion (got " << deletionsWhileRunning << ")");
    CHECK(announcementsOfBAfterRemoval == 0, "a removed stream should no longer be announced");
    // The manager is gone: B's deletion came earlier, A's comes now
    TestWait::waitUntil([&] { return countDeletions(capture.packets()) >= 2; });
    const auto first = capture.packets();

    const auto a = announcedSessions(first, "SAP TX A");
    const auto b = announcedSessions(first, "SAP TX B");
    CHECK(!a.empty() && !b.empty(), "both streams should be announced");
    if (!a.empty() && !b.empty()) {
        const SDPSession& sdp = a.front();
        CHECK(sdp.connectionAddress == "239.69.99.7" && sdp.port == testPort(25028), "the announcement carries the stream's group and port");
        CHECK(sdp.direction == "recvonly", "receivers are told to receive (a=recvonly)");
        CHECK(sdp.originNetworkType == "IN" && sdp.originAddressType == "IP4" && sdp.originAddress == address,
              "o= names this Mac's address (got " << sdp.originAddress << ")");
        CHECK(sdp.framecount == 48 && sdp.ptime == 1, "1 ms packets of 48 frames at 48 kHz");
        CHECK(sdp.ptpDomain == -1, "no PTP reference is claimed without PTP");
        CHECK(sdp.otherRefClocks.size() == 1 && sdp.otherRefClocks[0].rfind("localmac=", 0) == 0,
              "the reference clock is signalled as this Mac's own (ts-refclk:localmac=)");
        // #118: without PTP the RTP timestamps start at a random value, so
        // no media clock offset is announced. Checked in the text: the parser
        // fills in direct=0 when a=mediaclk is missing
        for (const auto& p : first) {
            if (isDeletion(p)) continue;
            const auto sap =
                SAPListener::parseAnnouncement(reinterpret_cast<const char*>(p.bytes.data()), p.bytes.size(), "");
            if (sap.sessionDescription.find("s=SAP TX A\r\n") == std::string::npos) continue;
            CHECK(sap.sessionDescription.find("a=mediaclk") == std::string::npos,
                  "no a=mediaclk is announced without PTP");
        }
        CHECK(a.front().sessionID != b.front().sessionID && a.front().sessionID != 0,
              "each stream has its own session ID");
    }
    size_t deletions = 0;
    for (const auto& p : first) deletions += isDeletion(p) ? 1 : 0;
    CHECK(deletions == 2, "each stream is deleted exactly once (got " << deletions << ")");

    {
        StreamManager reloaded(harness.context(), txContext, testSap());
        CHECK(reloaded.loadSavedStreams(), "saved TX streams should load");
        CHECK(waitForAnnouncement(capture, "SAP TX A", first.size()), "the reloaded stream is announced");
    }
    const auto all = capture.packets();
    const auto reloadedA = announcedSessions(std::vector<Received>(all.begin() + static_cast<ptrdiff_t>(first.size()), all.end()),
                                             "SAP TX A");
    CHECK(!reloadedA.empty() && !a.empty() && reloadedA.front().sessionID == a.front().sessionID,
          "a reloaded stream keeps its session ID");
}

// A saved TX stream's sourceAddress goes stale when the interface's address
// changes (DHCP, a cleared static IP). Receivers filter on the announced
// source (a=source-filter), so a stream on a named interface announces that
// interface's live address. A stream with no interface leaves the route to
// the kernel, which can move it to another address, so it has no filter.
void testTxAnnouncesTheLiveSourceAddress() {
    std::cout << "TX streams announce their interface's current address as the source, or none" << std::endl;
    const std::string path = useEmptyConfig("sapsource");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    const std::string interfaceName = NetworkInterfaceDetection::getInterfaceForIPAddress(address);
    if (address.empty() || interfaceName.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    const auto savedStream = [](const std::string& name, const std::string& group, uint16_t port,
                                uint16_t deviceStart, const std::string& networkInterface) {
        SDPSession sdp;
        sdp.sessionName = name;
        sdp.connectionAddress = group;
        sdp.port = port;
        sdp.ttl = 0;
        sdp.encoding = "L24";
        sdp.payloadType = 97;
        sdp.sampleRate = 48000;
        sdp.numChannels = 2;
        sdp.ptime = 1;
        sdp.framecount = 48;
        sdp.direction = "sendonly";
        sdp.sessionID = 4242 + port;
        sdp.sourceAddress = "192.0.2.77";  // TEST-NET-1: never this Mac's address
        PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, makeMapping(2, deviceStart));
        config.networkInterface = networkInterface;
        return config;
    };
    std::ofstream(path) << StreamConfigManager::toJSON({
        savedStream("SAP Source Named", "239.69.99.10", testPort(25034), 0, interfaceName),
        savedStream("SAP Source Default", "239.69.99.11", testPort(25036), 2, ""),
    });

    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(manager.loadSavedStreams(), "the saved TX streams should load");
        TestWait::waitUntil([&] {
            const auto packets = capture.packets();
            return !announcedSessions(packets, "SAP Source Named").empty() &&
                   !announcedSessions(packets, "SAP Source Default").empty();
        }, std::chrono::milliseconds(2000));
    }
    const auto named = announcedSessions(capture.packets(), "SAP Source Named");
    const auto unnamed = announcedSessions(capture.packets(), "SAP Source Default");
    CHECK(!named.empty() && !unnamed.empty(), "both streams should be announced");
    if (!named.empty()) {
        CHECK(named.front().sourceAddress == address,
              "on " << interfaceName << " the source filter names the live address " << address << " (got "
                    << named.front().sourceAddress << ")");
    }
    if (!unnamed.empty()) {
        CHECK(unnamed.front().sourceAddress.empty(),
              "with no interface there is no source filter (got " << unnamed.front().sourceAddress << ")");
    }
}

// With PTP followed, TX streams name the grandmaster (ts-refclk:ptp, in the
// AES67 form Dante and RAVENNA use) and re-announce with a new version when
// it changes. Until then they keep ts-refclk:localmac.
std::vector<std::string> announcedTexts(const std::vector<Received>& packets, const std::string& name) {
    std::vector<std::string> texts;
    for (const auto& p : packets) {
        if (isDeletion(p)) continue;
        const auto sap = SAPListener::parseAnnouncement(reinterpret_cast<const char*>(p.bytes.data()), p.bytes.size(), "");
        auto sdp = SDPParser::parseString(sap.sessionDescription);
        if (sdp && sdp->sessionName == name) texts.push_back(sap.sessionDescription);
    }
    return texts;
}

void testTxAnnouncesThePtpGrandmaster() {
    std::cout << "TX streams announce the PTP grandmaster once it is followed, re-announcing when it changes" << std::endl;
    useEmptyConfig("sapptp");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(!manager.createTxStream("SAP PTP", "239.69.99.9", testPort(25032), 2, makeMapping(2, 0), kHostOnly).isNull(),
          "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP PTP"), "the stream is announced once created");
    const size_t beforePtp = capture.packets().size();
    const auto local = announcedSessions(capture.packets(), "SAP PTP");
    CHECK(!local.empty() && local.back().ptpDomain == -1, "before PTP: no PTP reference");

    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 0});
    // The old description withdrawn and one naming the grandmaster announced.
    // A periodic re-announcement of the old one may sit between the two.
    const auto announcesGrandmaster = [&](size_t from, const char* grandmaster) {
        return TestWait::waitUntil([&] {
            const auto since = packetsFrom(capture, from);
            const auto described = announcedTexts(since, "SAP PTP");
            return countDeletions(since) >= 1 && !described.empty() &&
                   described.back().find(grandmaster) != std::string::npos;
        });
    };
    CHECK(announcesGrandmaster(beforePtp, "00-1D-C1-FF-FE-12-34-56"), "re-announced with the grandmaster");
    // Nothing more may follow: a second deletion would arrive in this time
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto packets = capture.packets();
    const std::vector<Received> afterFirst(packets.begin() + static_cast<ptrdiff_t>(beforePtp), packets.end());
    const auto texts = announcedTexts(afterFirst, "SAP PTP");
    const auto sessions = announcedSessions(afterFirst, "SAP PTP");
    CHECK(!texts.empty() && texts.back().find("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0\r\n") !=
                                std::string::npos,
          "names the grandmaster and domain, AES67 form");
    CHECK(!texts.empty() && texts.back().find("localmac") == std::string::npos, "and no longer localmac");
    CHECK(!texts.empty() && texts.back().find("a=mediaclk:direct=0") != std::string::npos,
          "with the mediaclk offset its RTP timestamps use");
    CHECK(!sessions.empty() && !local.empty() && sessions.back().sessionVersion > local.back().sessionVersion &&
              sessions.back().sessionID == local.back().sessionID,
          "same session, new version");
    size_t deletions = 0;
    for (const auto& p : afterFirst) deletions += isDeletion(p) ? 1 : 0;
    CHECK(deletions == 1, "the old description is withdrawn (" << deletions << ")");

    // The same grandmaster again (lock regained): nothing to re-announce
    const size_t beforeSame = capture.packets().size();
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 0});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    packets = capture.packets();
    size_t sameDeletions = 0;
    for (size_t i = beforeSame; i < packets.size(); ++i) sameDeletions += isDeletion(packets[i]) ? 1 : 0;
    CHECK(sameDeletions == 0, "the same grandmaster changes nothing");

    // Another grandmaster: another version
    const size_t beforeNew = capture.packets().size();
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"AC-DE-48-FF-FE-00-11-22", 0});
    CHECK(announcesGrandmaster(beforeNew, "AC-DE-48-FF-FE-00-11-22"), "re-announced with the new grandmaster");
    packets = capture.packets();
    const std::vector<Received> afterNew(packets.begin() + static_cast<ptrdiff_t>(beforeNew), packets.end());
    const auto newTexts = announcedTexts(afterNew, "SAP PTP");
    const auto newSessions = announcedSessions(afterNew, "SAP PTP");
    CHECK(!newTexts.empty() && newTexts.back().find("IEEE1588-2008:AC-DE-48-FF-FE-00-11-22:0") != std::string::npos,
          "names the new grandmaster");
    CHECK(!newSessions.empty() && !sessions.empty() && newSessions.back().sessionVersion > sessions.back().sessionVersion,
          "with a newer version");

    // #518: PTP let go of the clock, so the streams follow another one
    const size_t beforeNone = capture.packets().size();
    manager.setPtpGrandmaster(std::nullopt);
    CHECK(TestWait::waitUntil([&] {
              const auto since = packetsFrom(capture, beforeNone);
              const auto described = announcedTexts(since, "SAP PTP");
              return countDeletions(since) >= 1 && !described.empty() &&
                     described.back().find("ts-refclk:ptp") == std::string::npos;
          }),
          "PTP lets go: re-announced without a grandmaster");
    manager.setPtpGrandmaster(std::nullopt);  // changes nothing
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const auto afterNone = packetsFrom(capture, beforeNone);
    const auto noneTexts = announcedTexts(afterNone, "SAP PTP");
    const auto noneSessions = announcedSessions(afterNone, "SAP PTP");
    CHECK(countDeletions(afterNone) == 1, "once (" << countDeletions(afterNone) << ")");
    CHECK(!noneTexts.empty() && noneTexts.back().find("a=mediaclk") == std::string::npos, "with no mediaclk offset");
    CHECK(!noneSessions.empty() && !newSessions.empty() &&
              noneSessions.back().sessionVersion > newSessions.back().sessionVersion &&
              noneSessions.back().sessionID == newSessions.back().sessionID,
          "same session, newer version");
}

// #148: a TX stream is announced only while it runs and has an address, and
// each change to what is announced carries a higher o= version, also across
// a restart.
bool namesText(const std::vector<std::string>& texts, const std::string& text) {
    return std::any_of(texts.begin(), texts.end(),
                       [&](const std::string& t) { return t.find(text) != std::string::npos; });
}

void testTxWithoutAddressIsWithdrawn() {
    std::cout << "A TX stream whose interface has no IPv4 address is withdrawn" << std::endl;
    useEmptyConfig("sapnoaddress");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(!manager.createTxStream("SAP No Address", "239.69.99.213", testPort(25330), 2, makeMapping(2, 0), kHostOnly)
               .isNull(),
          "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP No Address"), "the stream is announced once created");

    // As on a DHCP renew or Wi-Fi drop: the interface changes and has no address
    manager.setAnnounceAddressForTesting([](const std::string&) { return std::string{}; });
    const size_t before = capture.packets().size();
    manager.interfaceChangedForTesting("");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));  // over two re-announce intervals
    const auto since = packetsFrom(capture, before);
    const auto deletion = std::find_if(since.begin(), since.end(), isDeletion);
    CHECK(countDeletions(since) == 1, "its deletion is sent (got " << countDeletions(since) << ")");
    CHECK(deletion != since.end() &&
              announcedSessions(std::vector<Received>(deletion, since.end()), "SAP No Address").empty(),
          "and it is no longer announced with its old address");
}

void testStoppedTxIsNotAnnouncedOnGrandmasterChange() {
    std::cout << "A stopped TX stream is not re-announced when the PTP grandmaster changes" << std::endl;
    useEmptyConfig("sapstopped");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    const StreamID id =
        manager.createTxStream("SAP Stopped", "239.69.99.214", testPort(25332), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!id.isNull(), "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP Stopped"), "the stream is announced once created");

    // As a transmitter that failed to restart
    CHECK(manager.stopTransmitterForTesting(id), "the stream's transmitter stops");
    const size_t before = capture.packets().size();
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-57", 0});
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));  // over two re-announce intervals
    CHECK(!namesText(announcedTexts(packetsFrom(capture, before), "SAP Stopped"), "00-1D-C1-FF-FE-12-34-57"),
          "a stopped transmitter is not announced with the new grandmaster");
}

void testTxNewAddressGetsANewVersion() {
    std::cout << "A TX stream announced from a new address gets a new session version" << std::endl;
    useEmptyConfig("sapnewaddress");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty() || address == "127.0.0.1") {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    SapCapture loopback("239.255.255.255", testSapPort(), "127.0.0.1");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(!manager.createTxStream("SAP New Address", "239.69.99.215", testPort(25334), 2, makeMapping(2, 0), kHostOnly)
               .isNull(),
          "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP New Address"), "the stream is announced once created");
    const auto first = announcedSessions(capture.packets(), "SAP New Address");

    // Re-announced unchanged: the same version
    const size_t beforeUnchanged = capture.packets().size();
    manager.interfaceChangedForTesting("");
    CHECK(waitForAnnouncement(capture, "SAP New Address", beforeUnchanged), "re-announced after the restart");
    for (const auto& sdp : announcedSessions(packetsFrom(capture, beforeUnchanged), "SAP New Address")) {
        CHECK(!first.empty() && sdp.sessionVersion == first.back().sessionVersion,
              "an unchanged description keeps its version (was " << (first.empty() ? 0 : first.back().sessionVersion)
                                                                 << ", now " << sdp.sessionVersion << ")");
    }

    // The interface changes and now has another address
    manager.setAnnounceAddressForTesting([](const std::string&) { return std::string("127.0.0.1"); });
    manager.interfaceChangedForTesting("");
    const auto fromLoopback = [&] {
        std::vector<SDPSession> moved;
        for (const auto& sdp : announcedSessions(loopback.packets(), "SAP New Address")) {
            if (sdp.originAddress == "127.0.0.1") moved.push_back(sdp);
        }
        return moved;
    };
    CHECK(TestWait::waitUntil([&] { return !fromLoopback().empty(); }), "re-announced from the new address");
    const auto moved = fromLoopback();
    CHECK(!first.empty() && !moved.empty() && moved.front().sessionID == first.back().sessionID &&
              moved.front().sessionVersion > first.back().sessionVersion,
          "same session, new version (was " << (first.empty() ? 0 : first.back().sessionVersion) << ", now "
                                            << (moved.empty() ? 0 : moved.front().sessionVersion) << ")");
}

void testTxVersionIsHigherAfterARestart() {
    std::cout << "A TX stream's session version is higher after a restart than any announced before" << std::endl;
    useEmptyConfig("sapversion");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    // NTP seconds in 2026
    constexpr uint64_t kBefore = 3974000000ull;
    uint64_t highestBefore = 0;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        manager.setNtpSecondsForTesting([] { return kBefore; });
        CHECK(!manager.createTxStream("SAP Version", "239.69.99.216", testPort(25336), 2, makeMapping(2, 0), kHostOnly)
                   .isNull(),
              "TX stream should be created");
        CHECK(waitForAnnouncement(capture, "SAP Version"), "the stream is announced once created");
        // A new version that is not saved
        manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-58", 0});
        CHECK(TestWait::waitUntil([&] {
                  return namesText(announcedTexts(capture.packets(), "SAP Version"), "00-1D-C1-FF-FE-12-34-58");
              }),
              "re-announced with the grandmaster");
        for (const auto& sdp : announcedSessions(capture.packets(), "SAP Version")) {
            highestBefore = std::max(highestBefore, sdp.sessionVersion);
        }
    }
    const size_t before = capture.packets().size();
    StreamManager reloaded(harness.context(), txContext, testSap());
    reloaded.setNtpSecondsForTesting([] { return kBefore + 5; });  // a driver restart takes seconds
    CHECK(reloaded.loadSavedStreams(), "the saved TX stream should load");
    CHECK(waitForAnnouncement(capture, "SAP Version", before), "the reloaded stream is announced");
    const auto after = announcedSessions(packetsFrom(capture, before), "SAP Version");
    CHECK(!after.empty() && after.front().sessionVersion > highestBefore,
          "its version is above " << highestBefore << " (got " << (after.empty() ? 0 : after.front().sessionVersion)
                                  << ")");
}

void testTxLoadedAgainGetsANewVersion() {
    std::cout << "#141: a removed TX stream that is loaded again gets a new session version" << std::endl;
    const std::string path = useEmptyConfig("sapreload");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    uint64_t now = 3974000000ull;  // NTP seconds in 2026
    manager.setNtpSecondsForTesting([now] { return now; });
    const StreamID id =
        manager.createTxStream("SAP Reload", "239.69.99.208", testPort(26998), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!id.isNull(), "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP Reload"), "the stream is announced once created");
    std::ifstream file(path);
    const std::string saved((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    for (const bool all : {false, true}) {
        const std::string what = all ? "removeAllStreams(): " : "removeStream(): ";
        const size_t before = capture.packets().size();
        if (all) {
            manager.removeAllStreams();
        } else {
            CHECK(manager.removeStream(id), what + "the stream is removed");
        }
        CHECK(TestWait::waitUntil([&] { return countDeletions(packetsFrom(capture, before)) > 0; }),
              what + "it is withdrawn");
        // The same stream, unchanged
        const size_t removed = capture.packets().size();
        std::ofstream(path) << saved;
        now += 5;
        manager.setNtpSecondsForTesting([now] { return now; });
        CHECK(manager.loadSavedStreams(), what + "the stream loads again");
        CHECK(waitForAnnouncement(capture, "SAP Reload", removed), what + "it is announced again");
        const auto again = announcedSessions(packetsFrom(capture, removed), "SAP Reload");
        CHECK(!again.empty() && again.front().sessionVersion == now,
              what + "with a new version (got " << (again.empty() ? 0 : again.front().sessionVersion) << ")");
    }
}

void testTxThatMovesStaysAnnounced() {
    std::cout << "#27: a TX stream that moves to other channels sends on, announced as before" << std::endl;
    useEmptyConfig("sapmove");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    const StreamID id =
        manager.createTxStream("SAP Move", "239.69.99.217", testPort(25338), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!id.isNull(), "TX stream should be created");
    CHECK(waitForAnnouncement(capture, "SAP Move"), "the stream is announced once created");

    // A restart would fail now, so the move needs none
    CHECK(manager.failTransmitterStartsForTesting(id), "the stream has a transmitter");
    const uint64_t version = announcedSessions(capture.packets(), "SAP Move").back().sessionVersion;
    const size_t before = capture.packets().size();
    CHECK(manager.updateMapping(id, makeMapping(2, 4)), "the stream moves");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));  // over two re-announce intervals
    const auto since = packetsFrom(capture, before);
    const auto sessions = announcedSessions(since, "SAP Move");
    CHECK(countDeletions(since) == 0 && !sessions.empty() && sessions.back().sessionVersion == version,
          "it is announced on, with the same version");
}

// ---------------------------------------------------------------------------
// #174: with "rtcp" on in streams.json, a send stream sends RTCP sender reports
// on the port after its own and hears its receivers' reports.
// ---------------------------------------------------------------------------
void testRtcpReportsOnSendStreams() {
    std::cout << "#174: send streams report over RTCP, only when it is turned on" << std::endl;
    const char* group = "239.69.110.206";
    const uint16_t port = testPort(26940);
    const auto rtcpPort = static_cast<uint16_t>(port + 1);
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};

    useEmptyConfig("rtcpoff");
    {
        StreamManager manager(harness.context(), txContext, testSap());
        const StreamID id = manager.createTxStream("No RTCP", group, port, 2, makeMapping(2, 0), kHostOnly);
        CHECK(!id.isNull() && !manager.getRtcpStatus(id), "RTCP is off by default");
    }

    std::ofstream(useEmptyConfig("rtcpon")) << R"({"version": "1.0", "rtcp": true, "streams": []})";
    RTP::RTPSocket rtp;
    CHECK(rtp.openReceiver(group, port), "RTP capture socket should open");
    const int rtcp = socket(AF_INET, SOCK_DGRAM, 0);
    const int on = 1;
    setsockopt(rtcp, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(rtcp, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
    const uint8_t hostOnly = 0;
    setsockopt(rtcp, IPPROTO_IP, IP_MULTICAST_TTL, &hostOnly, sizeof(hostOnly));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(rtcpPort);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    CHECK(bind(rtcp, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "RTCP socket should bind");
    ip_mreq join{};
    join.imr_multiaddr.s_addr = inet_addr(group);
    join.imr_interface.s_addr = htonl(INADDR_ANY);
    CHECK(setsockopt(rtcp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &join, sizeof(join)) == 0, "RTCP socket should join");
    CHECK(setsockopt(rtcp, IPPROTO_IP, IP_RECVTOS, &on, sizeof(on)) == 0, "it should give each packet's TOS byte");
    address.sin_addr = join.imr_multiaddr;

    StreamManager manager(harness.context(), txContext, testSap());
    StreamManager::TxOptions options = kHostOnly;
    options.dscp = 10;
    const StreamID id = manager.createTxStream("RTCP TX", group, port, 2, makeMapping(2, 0), options);
    CHECK(!id.isNull() && manager.getRtcpStatus(id), "a send stream has an RTCP session once it is turned on");

    // The stream's packets are read all the while, so the last one is recent
    // when the report comes
    uint8_t buffer[2048];
    RTP::RTPPacket packet;
    std::optional<RTP::RTPHeader> lastRtp;
    const auto readRtp = [&] {
        while (rtp.receive(packet, buffer, sizeof(buffer)) > 0) lastRtp = packet.header;
    };
    int reportDscp = -1;  // of the last one that nextRtcp() found
    const auto nextRtcp = [&](auto&& wanted) {
        std::optional<Rtcp::Compound> found;
        TestWait::waitUntil([&] {
            uint8_t datagram[2048];
            alignas(cmsghdr) uint8_t control[CMSG_SPACE(sizeof(uint8_t))];
            iovec part{datagram, sizeof(datagram)};
            msghdr message{};
            message.msg_iov = &part;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof(control);
            const ssize_t size = recvmsg(rtcp, &message, MSG_DONTWAIT);
            if (size > 0) {
                auto compound = Rtcp::parse(datagram, static_cast<size_t>(size));
                if (compound && wanted(*compound)) {
                    found = std::move(compound);
                    const cmsghdr* tos = CMSG_FIRSTHDR(&message);
                    const bool hasTos = tos && tos->cmsg_level == IPPROTO_IP && tos->cmsg_type == IP_RECVTOS;
                    reportDscp = hasTos ? *CMSG_DATA(tos) >> 2 : -1;
                }
            }
            readRtp();
            return found.has_value();
        }, std::chrono::seconds(15));  // the first report comes after 1 to 3 s
        return found;
    };
    const auto report = nextRtcp([](const Rtcp::Compound& c) { return c.reports[0].sender.has_value(); });
    CHECK(report && lastRtp, "a sender report arrives on the next port, and the stream's packets on its own");
    if (report && lastRtp) {
        const Rtcp::SenderInfo& info = *report->reports[0].sender;
        CHECK(report->reports[0].ssrc == lastRtp->ssrc, "it names the stream's SSRC");
        // The counters are read while the stream runs, so one may be a packet ahead
        const int64_t extra = static_cast<int64_t>(info.octets) - static_cast<int64_t>(info.packets) * 288;
        CHECK(info.packets > 0 && std::abs(extra) <= 288,
              "it counts packets and their payload (" << info.packets << " and " << info.octets << ")");
        // The timestamps start at a random value, so a wrong mapping is far off
        const auto apart = static_cast<int32_t>(info.rtpTimestamp - lastRtp->timestamp);
        CHECK(std::abs(apart) < 48000, "its RTP time is the stream's (" << apart << " samples apart)");
        const auto seconds = static_cast<int64_t>(info.ntpTimestamp >> 32) - 2208988800ll;
        CHECK(std::abs(seconds - static_cast<int64_t>(time(nullptr))) < 15, "its wall clock is this Mac's");
        CHECK(report->names.size() == 1 && report->names[0].cname.size() == 16, "it has a random CNAME");
        CHECK(reportDscp == 10, "it carries the stream's DSCP mark (" << reportDscp << ")");

        Rtcp::Report receiver;
        receiver.ssrc = lastRtp->ssrc + 1;
        receiver.blocks.push_back({lastRtp->ssrc, 64, 3, lastRtp->sequenceNumber, 2, 0, 0});
        const auto answer = Rtcp::build(receiver, "receiver");
        sendto(rtcp, answer.data(), answer.size(), 0, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        CHECK(TestWait::waitUntil([&] {
            const auto status = manager.getRtcpStatus(id);
            return status && status->receivers.size() == 1 && status->lossReports == 1;
        }), "a receiver's report on the stream is heard");

        const uint32_t ssrc = lastRtp->ssrc;
        CHECK(manager.removeStream(id), "the stream is removed");
        CHECK(nextRtcp([&](const Rtcp::Compound& c) { return c.byes == std::vector<uint32_t>{ssrc}; }).has_value(),
              "and says goodbye");
        CHECK(!manager.getRtcpStatus(id), "its session is over");
    }
    close(rtcp);
}

// #174: receive streams report on their sender, over multicast and unicast, and
// the send stream on the same Mac hears it.
void testRtcpReportsOnReceiveStreams() {
    std::cout << "#174: receive streams report over RTCP" << std::endl;
    std::ofstream(useEmptyConfig("rtcprx")) << R"({"version": "1.0", "rtcp": true, "streams": []})";
    constexpr const char* group = "239.69.99.246";
    constexpr const char* unicast = "127.0.0.1";
    const uint16_t groupPort = testPort(26960);
    const uint16_t unicastPort = testPort(26962);
    const StreamManager::TxOptions onLoopback{"lo0", 0};
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.setIOActive(true);

    struct Pair {
        const char* what;
        StreamID tx;
        StreamID rx;
    };
    const Pair pairs[] = {
        {"multicast", manager.createTxStream("RTCP group TX", group, groupPort, 2, makeMapping(2, 0), onLoopback),
         manager.addStream(makeRxSDP(group, groupPort, 2), makeMapping(2, 0), "lo0")},
        {"unicast", manager.createTxStream("RTCP unicast TX", unicast, unicastPort, 2, makeMapping(2, 2), onLoopback),
         manager.addStream(makeRxSDP(unicast, unicastPort, 2), makeMapping(2, 2), "lo0")},
    };
    for (const Pair& pair : pairs) {
        CHECK(!pair.tx.isNull() && !pair.rx.isNull(), pair.what << ": the streams should be created");
        // The receiver's report after the sender's first: each comes within 7 s
        CHECK(TestWait::waitUntil([&] {
                  const auto status = manager.getRtcpStatus(pair.tx);
                  return status && status->receivers.size() == 1 && status->receivers[0].report.lastSenderReport != 0;
              }, std::chrono::seconds(30)),
              pair.what << ": the sender hears its receiver, which has heard the sender's report");
        const auto sent = manager.getRtcpStatus(pair.tx);
        const auto received = manager.getRtcpStatus(pair.rx);
        CHECK(sent && received && received->sender && received->sender->packets > 0 && !sent->receivers.empty() &&
                  sent->receivers[0].report.ssrc == received->sender->ssrc,
              pair.what << ": the receiver knows its sender");
    }

    // Another unicast stream on the port after the first one's
    const SDPSession onRtcpPort = makeRxSDP(unicast, static_cast<uint16_t>(unicastPort + 1), 2);
    CHECK(manager.addStream(onRtcpPort, makeMapping(2, 4), "no-such-interface").isNull(),
          "a stream that can't start should be refused");
    CHECK(manager.getRtcpStatus(pairs[1].rx).has_value(), "and the one whose RTCP port it wanted still reports");
    const StreamID next = manager.addStream(onRtcpPort, makeMapping(2, 4), "lo0");
    CHECK(!next.isNull(), "a stream on the RTCP port of another should be added");
    CHECK(!manager.getRtcpStatus(pairs[1].rx), "which gives up its reports for it");
    CHECK(manager.removeStream(next), "it should be removed");
    CHECK(manager.getRtcpStatus(pairs[1].rx).has_value(), "and the other reports again");

    manager.setIOActive(false);
    CHECK(!manager.getRtcpStatus(pairs[0].rx), "a stopped receive stream has no session");
    CHECK(TestWait::waitUntil([&] {
              const auto status = manager.getRtcpStatus(pairs[0].tx);
              return status && status->receivers.empty() && status->receiversLeft == 1;
          }),
          "and has said goodbye");
}

// #174: a receiver report must not name a sender heard before the last start
void testReceptionStartsOverWithTheReceiver() {
    std::cout << "#174: a restarted receiver has heard no sender yet" << std::endl;
    constexpr const char* group = "239.69.99.246";
    const uint16_t port = testPort(26968);
    RxHarness harness;
    RTPReceiver receiver(makeRxSDP(group, port, 2), makeMapping(2, 0), harness.context());
    CHECK(receiver.start(), "the receiver should start");
    CHECK(!receiver.getReception(), "nothing is heard yet");
    LoopbackSender sender(group, port);
    SendPacer pacer;
    sendRun(sender, pacer, 1000, 0, 10, 0.25f, 0x12345678);
    CHECK(waitForDatagrams(receiver, 10), "the packets should arrive");
    const auto heard = receiver.getReception();
    CHECK(heard && heard->ssrc == 0x12345678 && heard->address != 0, "the sender and its address are known");
    receiver.stop();
    CHECK(receiver.start(), "the receiver should start again");
    CHECK(!receiver.getReception(), "and has heard nobody in this run");
    receiver.stop();
}

// ---------------------------------------------------------------------------
// An RX stream's ts-refclk:ptp is compared with the grandmaster the device
// follows (#49). A 6-byte MAC is the same grandmaster as its EUI-64, case is
// ignored, and streams without a PTP refclk are skipped.
// ---------------------------------------------------------------------------
SDPSession withRefclk(SDPSession sdp, const char* grandmaster, int domain) {
    sdp.ptpMasterMAC = grandmaster;
    sdp.ptpDomain = domain;
    return sdp;
}

void testRefClockComparison() {
    std::cout << "An RX stream's PTP refclk is compared with the followed grandmaster" << std::endl;
    const StreamManager::PtpGrandmaster ours{"00-1D-C1-FF-FE-12-34-56", 0};
    const SDPSession base = makeRxSDP("239.69.99.230", testPort(25400), 2);
    CHECK(!StreamManager::refClockDiffers(withRefclk(base, "00-1D-C1-FF-FE-12-34-56", 0), ours), "same EUI-64");
    CHECK(!StreamManager::refClockDiffers(withRefclk(base, "00-1D-C1-12-34-56", 0), ours), "same grandmaster as a MAC");
    CHECK(!StreamManager::refClockDiffers(withRefclk(base, "00-1d-c1-ff-fe-12-34-56", 0), ours), "lower case");
    CHECK(!StreamManager::refClockDiffers(withRefclk(base, "00-1d-c1-12-34-56", 0), ours), "lower-case MAC");
    CHECK(StreamManager::refClockDiffers(withRefclk(base, "00-1D-C1-FF-FE-12-34-57", 0), ours), "another grandmaster");
    CHECK(StreamManager::refClockDiffers(withRefclk(base, "00-1D-C1-12-34-57", 0), ours), "another grandmaster's MAC");
    CHECK(StreamManager::refClockDiffers(withRefclk(base, "00-1D-C1-FF-FE-12-34-56", 1), ours), "another domain");
    CHECK(!StreamManager::refClockDiffers(withRefclk(base, "", -1), ours), "localmac= (no PTP refclk) is skipped");
    CHECK(!StreamManager::refClockDiffers(base, ours), "no refclk is skipped");
}

void testRxRefClockMismatchIsWarnedOnce() {
    std::cout << "An RX stream timed to another grandmaster is warned of once, and again after a change" << std::endl;
    useEmptyConfig("refclk");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    // Not following PTP yet: nothing to compare with
    const SDPSession other = withRefclk(makeRxSDP("239.69.99.231", testPort(25402), 2), "AC-DE-48-00-11-22", 0);
    CHECK(!manager.addStream(other, makeMapping(2, 0)).isNull(), "the stream is added");
    CHECK(manager.getRefClockWarningCount() == 0, "no warning before a grandmaster is followed");

    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 0});
    CHECK(manager.getRefClockWarningCount() == 1, "warned once the grandmaster is followed ("
                                                       << manager.getRefClockWarningCount() << ")");

    // A stream started against another grandmaster; one on ours, one with
    // the same grandmaster as a MAC, and one with no refclk are not warned of
    const SDPSession second = withRefclk(makeRxSDP("239.69.99.232", testPort(25404), 2), "AC-DE-48-FF-FE-00-11-23", 3);
    CHECK(!manager.addStream(second, makeMapping(2, 2)).isNull(), "a second stream is added");
    const SDPSession same = withRefclk(makeRxSDP("239.69.99.233", testPort(25406), 2), "00-1d-c1-12-34-56", 0);
    CHECK(!manager.addStream(same, makeMapping(2, 4)).isNull(), "a stream on our grandmaster is added");
    CHECK(!manager.addStream(makeRxSDP("239.69.99.234", testPort(25408), 2), makeMapping(2, 6)).isNull(),
          "a stream with no refclk is added");
    CHECK(manager.getRefClockWarningCount() == 2, "only the stream on another grandmaster is warned of ("
                                                       << manager.getRefClockWarningCount() << ")");

    // The same grandmaster again (lock regained): no repeat
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 0});
    CHECK(manager.getRefClockWarningCount() == 2, "no repeat for the same grandmaster");

    // Another grandmaster: each stream not on it is warned of once more,
    // including the one that matched before
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-AB-CD-EF", 0});
    CHECK(manager.getRefClockWarningCount() == 5, "warned again after the grandmaster changed ("
                                                       << manager.getRefClockWarningCount() << ")");

    // The first stream's grandmaster is followed: it is no longer warned of,
    // and the others are warned of once each
    manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"AC-DE-48-FF-FE-00-11-22", 0});
    CHECK(manager.getRefClockWarningCount() == 7, "the matching stream is not warned of ("
                                                       << manager.getRefClockWarningCount() << ")");
    CHECK(manager.getStreamCount() == 4, "no stream is refused or stopped");
}

// ---------------------------------------------------------------------------
// The same check on SDP text, through SDPParser (#311). A form that can't be
// compared is neither a match nor a mismatch, and is logged once per stream.
// ---------------------------------------------------------------------------
SDPSession parsedRxSDP(const char* group, uint16_t port, const std::string& refclkLines) {
    const auto sdp = SDPParser::parseString(std::string("v=0\r\no=- 1 1 IN IP4 10.0.0.5\r\ns=Refclk\r\n") +
                                            "c=IN IP4 " + group + "/0\r\nt=0 0\r\n" +
                                            "m=audio " + std::to_string(port) + " RTP/AVP 97\r\n" +
                                            "a=rtpmap:97 L24/48000/2\r\na=ptime:1\r\n" + refclkLines);
    CHECK(sdp.has_value(), "the SDP should parse with " << refclkLines);
    return sdp.value_or(makeRxSDP(group, port, 2));
}

void testParsedRefClockForms() {
    std::cout << "#311: each ts-refclk form, parsed and compared with the followed grandmaster" << std::endl;
    using Check = StreamManager::RefClockCheck;
    const StreamManager::PtpGrandmaster ours{"39-A7-94-FF-FE-07-CB-D0", 0};
    const std::string is = "a=ts-refclk:ptp=IEEE1588-";
    const std::string gptp = "a=ts-refclk:ptp=IEEE802.1AS-2011:";
    std::string manyOthers;
    for (int i = 0; i < 40; ++i) manyOthers += is + "2008:39-A7-94-FF-FE-07-CB-D1:" + std::to_string(i) + "\r\n";

    const struct { std::string lines; Check expected; } cases[] = {
        {"", Check::None},
        {is + "2008:39-A7-94-FF-FE-07-CB-D0:0\r\n", Check::Same},
        {is + "2008:39-A7-94-FF-FE-07-CB-D1:0\r\n", Check::Differs},
        {is + "2019:39-A7-94-FF-FE-07-CB-D0:0\r\n", Check::Same},
        {is + "2019:39-a7-94-ff-fe-07-cb-d0:domain-nmbr=0\r\n", Check::Same},
        {is + "2019:39:A7:94:FF:FE:07:CB:D0:0\r\n", Check::Same},
        {is + "2019:39-A7-94-07-CB-D0\r\n", Check::Same},
        {is + "2019:39-A7-94-FF-FE-07-CB-D1:0\r\n", Check::Differs},
        {is + "2019:39-A7-94-FF-FE-07-CB-D0:1\r\n", Check::Differs},
        // gPTP: not the same for our grandmaster's identity, nor another for a different one
        {gptp + "39-A7-94-FF-FE-07-CB-D0\r\n", Check::Uncheckable},
        {gptp + "39-A7-94-FF-FE-07-CB-D0:0\r\n", Check::Uncheckable},
        {gptp + "39-A7-94-FF-FE-07-CB-D1\r\n", Check::Uncheckable},
        {is + "2002:39-A7-94-FF-FE-07-CB-D0:_DFLT\r\n", Check::Uncheckable},
        {is + "2002:39-A7-94-FF-FE-07-CB-D1:0\r\n", Check::Uncheckable},
        {is + "2008:traceable\r\n", Check::Uncheckable},
        {is + "2019:traceable\r\n", Check::Uncheckable},
        {"a=ts-refclk:localmac=39-A7-94-07-CB-D0\r\n", Check::Uncheckable},
        {is + "2019:39-A7-94-FF-FE-07-CB-D0:999\r\n", Check::Uncheckable},
        // Listed together they are equivalent: ours may be any of them
        {is + "2008:39-A7-94-FF-FE-07-CB-D1:0\r\n" + is + "2019:39-A7-94-FF-FE-07-CB-D0:0\r\n", Check::Same},
        {is + "2008:39-A7-94-FF-FE-07-CB-D0:0\r\n" + is + "2008:39-A7-94-FF-FE-07-CB-D1:0\r\n", Check::Same},
        {is + "2008:39-A7-94-FF-FE-07-CB-D1:0\r\n" + is + "2008:39-A7-94-FF-FE-07-CB-D2:0\r\n", Check::Differs},
        {"a=ts-refclk:localmac=39-A7-94-07-CB-D0\r\n" + is + "2008:39-A7-94-FF-FE-07-CB-D0:0\r\n", Check::Same},
        {manyOthers, Check::Uncheckable},  // more than are kept: ours may be among the rest
    };
    for (const auto& c : cases) {
        const SDPSession sdp = parsedRxSDP("239.69.99.235", testPort(25410), c.lines);
        const Check got = StreamManager::compareRefClock(sdp, ours);
        CHECK(got == c.expected, "expected " << static_cast<int>(c.expected) << ", got " << static_cast<int>(got)
                                             << " for " << c.lines.substr(0, 160));
    }
}

void testRefClockLogText() {
    std::cout << "#311: what the log says of a clock reference" << std::endl;
    const StreamManager::PtpGrandmaster ours{"39-A7-94-FF-FE-07-CB-D0", 0};
    SDPSession sdp = makeRxSDP("239.69.99.238", testPort(25416), 2);
    CHECK(!StreamManager::namedGrandmaster(sdp), "no reference names no grandmaster");

    // Only the other references name one: the warning must still have a name
    sdp.ptpDomain = -1;
    sdp.otherRefClocks = {"localmac=39-A7-94-07-CB-D0", "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D1:3"};
    CHECK(StreamManager::compareRefClock(sdp, ours) == StreamManager::RefClockCheck::Differs, "it differs from ours");
    const auto named = StreamManager::namedGrandmaster(sdp);
    CHECK(named && named->identity == "39-A7-94-FF-FE-07-CB-D1" && named->domain == 3, "the warning names it");
    sdp.ptpMasterMAC = "39-A7-94-FF-FE-07-CB-D2";
    sdp.ptpDomain = 1;
    const auto first = StreamManager::namedGrandmaster(sdp);
    CHECK(first && first->identity == "39-A7-94-FF-FE-07-CB-D2" && first->domain == 1, "the first one otherwise");

    const std::string end = " against the PTP grandmaster the device follows";
    const auto textFor = [](const std::string& lines) {
        return StreamManager::uncheckableRefClockText(parsedRxSDP("239.69.99.238", testPort(25416), lines));
    };
    const auto checkText = [](const std::string& got, const std::string& expected) {
        CHECK(got == expected, "expected <" << expected << ">, got <" << got << ">");
    };
    const std::string traceable = "a=ts-refclk:ptp=IEEE1588-2008:traceable\r\n";
    checkText(textFor(traceable), "its clock reference (ts-refclk:ptp=IEEE1588-2008:traceable) can't be checked" + end);
    checkText(textFor(traceable + "a=ts-refclk:gps\r\na=ts-refclk:local\r\n"),
              "its clock reference (ts-refclk:ptp=IEEE1588-2008:traceable, and 2 more) can't be checked" + end);
    std::string servers;
    std::string grandmasters;
    for (int i = 0; i < 40; ++i) {
        servers += "a=ts-refclk:ntp=server" + std::to_string(i) + "\r\n";
        grandmasters += "a=ts-refclk:ptp=IEEE1588-2008:39-A7-94-FF-FE-07-CB-D1:" + std::to_string(i) + "\r\n";
    }
    checkText(textFor(servers), "its clock reference (ts-refclk:ntp=server0, and at least 15 more) can't be checked" + end);
    checkText(textFor(grandmasters), "it lists too many clock references (17 or more) to check" + end);
}

void testUncheckableRefClockIsLoggedOnce() {
    std::cout << "#311: a clock reference that can't be checked is logged once per stream" << std::endl;
    useEmptyConfig("refclk_uncheckable");
    RxHarness harness;
    TxRouting txRouting;
    const StreamManager::PtpGrandmaster ours{"39-A7-94-FF-FE-07-CB-D0", 0};
    const std::string traceable = "a=ts-refclk:ptp=IEEE1588-2008:traceable\r\n";
    const std::string localmac = "a=ts-refclk:localmac=39-A7-94-07-CB-D0\r\n";
    const char* const group = "239.69.99.236";
    const uint16_t port = testPort(25412);
    {
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        const auto logged = [&] { return manager.getRefClockUncheckableCount(); };

        StreamID id = manager.addStream(parsedRxSDP(group, port, traceable), makeMapping(2, 0));
        CHECK(!id.isNull(), "the stream is added");
        CHECK(logged() == 0, "nothing is logged before a grandmaster is followed");
        manager.setPtpGrandmaster(ours);
        CHECK(logged() == 1, "logged once a grandmaster is followed (" << logged() << ")");
        manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"39-A7-94-FF-FE-07-CB-D1", 0});
        manager.setPtpGrandmaster(ours);
        CHECK(logged() == 1, "not again when the grandmaster changes (" << logged() << ")");

        // Announced again, with a new session version
        const auto replace = [&](const std::string& lines, uint64_t version) {
            CHECK(manager.removeStream(id), "the stream is removed");
            SDPSession sdp = parsedRxSDP(group, port, lines);
            sdp.sessionVersion = version;
            id = manager.addStream(sdp, makeMapping(2, 0));
            CHECK(!id.isNull(), "the stream is added again");
        };
        for (uint64_t version = 2; version < 6; ++version) replace(traceable, version);
        CHECK(logged() == 1, "not again when the stream is announced again (" << logged() << ")");

        replace(localmac, 6);
        CHECK(logged() == 2, "a changed reference is logged (" << logged() << ")");
        replace(traceable, 7);
        CHECK(logged() == 2, "going back to one already logged is not (" << logged() << ")");
        for (int i = 0; i < 20; ++i) replace("a=ts-refclk:ntp=server" + std::to_string(i) + "\r\n", 8);
        CHECK(logged() == StreamManager::kMaxRefClockNotesPerStream,
              "a reference that keeps changing is logged a few times only (" << logged() << ")");

        const StreamID other =
            manager.addStream(parsedRxSDP("239.69.99.237", testPort(25414), localmac), makeMapping(2, 2));
        CHECK(!other.isNull() && logged() == StreamManager::kMaxRefClockNotesPerStream + 1,
              "another stream gets its own line (" << logged() << ")");
        CHECK(manager.getRefClockWarningCount() == 0, "none is warned of as a mismatch");

        const StreamID elsewhere = manager.addStream(
            parsedRxSDP("239.69.99.239", testPort(25418), "a=ts-refclk:ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D1:0\r\n"),
            makeMapping(2, 4));
        CHECK(!elsewhere.isNull() && manager.getRefClockWarningCount() == 1, "a 2019 grandmaster that isn't ours is");
        CHECK(manager.saveAllStreams(), "the streams are saved");
    }

    // streams.json keeps the other references too (#376), so the two streams
    // whose reference can't be checked are noted again after a reload
    StreamManager reloaded(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(reloaded.loadSavedStreams() && reloaded.getStreamCount() == 3, "the streams load again");
    reloaded.setPtpGrandmaster(ours);
    CHECK(reloaded.getRefClockWarningCount() == 1, "the mismatch is warned of again after a reload ("
                                                       << reloaded.getRefClockWarningCount() << ")");
    CHECK(reloaded.getRefClockUncheckableCount() == 2, "the references that can't be checked are kept ("
                                                           << reloaded.getRefClockUncheckableCount() << ")");
}

void testNetworkTextInLogLines() {
    std::cout << "#311: control characters and long text from the network stay out of the log" << std::endl;
    CHECK(forLog("Studio A", 64) == "Studio A", "plain text is unchanged");
    CHECK(forLog("B\xC3\xBChne \xC3\x9C", 64) == "B\xC3\xBChne \xC3\x9C", "letters in UTF-8 are unchanged");
    CHECK(forLog("a\x1B[2Jb\tc\nd\x7F", 64) == "a?[2Jb?c?d?", "control characters are replaced");
    CHECK(forLog("a\xC2\x9B" "2Jb\x9B", 64) == "a??2Jb?", "so are U+0080 to U+009F");
    CHECK(forLog(std::string(1000, 'x'), 8) == "xxxxxxxx...", "long text is cut");
    CHECK(forLog("abc\xC3\x9C" "def", 4) == "abc...", "and never inside a character");
    CHECK(forUser("a\xE2\x80\xAE" "b", 64) == "ab", "marks that turn the text around are taken out");
    CHECK(forUser("a\xE2\xE2\x80\xAE\x80\xAE" "b", 64) == "ab", "also one that is there only after another is out");
    CHECK(forUser("a\xE2\x80\xE2\x80\xAE\xAE" "b", 64) == "ab", "wherever the other was in it");
}

// ---------------------------------------------------------------------------
// Input and output channels are separate: a Core Audio device has 128 of
// each, in different buffers, so RX on inputs 1-2 and TX from outputs 1-2 is
// the ordinary setup, not an overlap.
// ---------------------------------------------------------------------------
void testInputAndOutputChannelsAreSeparate() {
    std::cout << "Input and output channels are allocated separately" << std::endl;
    useEmptyConfig("iochannels");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    using Direction = StreamManager::Direction;

    const StreamID rx = manager.addStream(makeRxSDP("239.69.99.10", testPort(25032), 2), makeMapping(2, 0));
    CHECK(!rx.isNull(), "RX on input channels 0-1 should be added");
    const StreamID tx = manager.createTxStream("IO TX", "239.69.99.11", testPort(25034), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!tx.isNull(), "TX from output channels 0-1 should not clash with RX on input channels 0-1");
    CHECK(manager.getAvailableChannelCount(Direction::Receive) == 126, "2 input channels in use");
    CHECK(manager.getAvailableChannelCount(Direction::Transmit) == 126, "2 output channels in use");

    CHECK(manager.createTxStream("IO TX 2", "239.69.99.12", testPort(25036), 2, makeMapping(2, 1), kHostOnly).isNull(),
          "a second TX overlapping output channels 0-1 should be refused");
    CHECK(manager.addStream(makeRxSDP("239.69.99.13", testPort(25038), 2), makeMapping(2, 1)).isNull(),
          "a second RX overlapping input channels 0-1 should be refused");

    CHECK(manager.getAllMappings(Direction::Receive).size() == 1 && manager.getAllMappings(Direction::Transmit).size() == 1,
          "each direction lists its own mappings");
    CHECK(manager.getMapping(tx).has_value() && manager.getMapping(rx).has_value(), "both streams' mappings are found");

    manager.removeStream(tx);
    CHECK(manager.getAvailableChannelCount(Direction::Transmit) == 128, "removing the TX frees its output channels");
    CHECK(manager.getAvailableChannelCount(Direction::Receive) == 126, "and leaves the inputs alone");
}

// ---------------------------------------------------------------------------
// #151: the device has 128 channels each way, so it can hold 128 mono
// streams. The IO thread's route table held 64: the 65th stream was accepted
// and reported active, and never routed. Send streams use the same table
// (TestRxTimestamp fills both); 128 transmitters would each send 1000 packets
// a second, which is more than this test needs to load the machine with.
// The 128 sockets and receive threads already make this the slowest test in
// the file (about 40 s locally, longer under ThreadSanitizer).
// ---------------------------------------------------------------------------
void testEveryDeviceChannelCanCarryAStream() {
    std::cout << "#151: 128 mono receive streams are all routed" << std::endl;
    useEmptyConfig("routes128");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    size_t added = 0;
    const uint32_t kChannels = RxRouting::kDeviceChannels;
    for (uint16_t channel = 0; channel < kChannels; ++channel) {
        const std::string group = "239.69.110." + std::to_string(channel + 1);
        SDPSession sdp = makeRxSDP(group.c_str(), static_cast<uint16_t>(testPort(26000) + 2 * channel), 1);
        sdp.sessionName = "Mono RX " + std::to_string(channel);
        if (!manager.addStream(sdp, makeMapping(1, channel)).isNull()) ++added;
    }
    CHECK(added == kChannels, "128 mono RX streams fit 128 input channels (" << added << ")");
    CHECK(manager.getAvailableChannelCount(StreamManager::Direction::Receive) == 0, "every input channel is in use");

    auto routes = [](const auto& routing) {
        std::vector<bool> channels(kChannels, false);
        size_t count = 0;
        routing.read([&](const auto& route) {
            ++count;
            channels[route.deviceChannelStart] = true;
        });
        return std::make_pair(count, static_cast<size_t>(std::count(channels.begin(), channels.end(), true)));
    };
    manager.setIOActive(true);
    const auto rx = routes(harness.routing);
    CHECK(rx.first == kChannels && rx.second == kChannels,
          "IO start routes all 128, one per input channel (" << rx.first << " routes, " << rx.second << " channels)");
    CHECK(manager.getActiveStreams().size() == kChannels, "and all 128 are reported active");

    manager.setIOActive(false);
    manager.removeAllStreams();
    CHECK(routes(harness.routing).first == 0, "removing them clears every route");
}

// #151: a receiver that can't start when IO starts is kept, but it is not
// reported active, the status callback says so, and the next IO start tries
// it again
void testStreamThatCannotStartIsNotReportedActive() {
    std::cout << "#151: a receiver that fails to start at IO start is reported, and retried at the next" << std::endl;
    useEmptyConfig("startfailure");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    std::vector<std::pair<std::string, bool>> reported;
    manager.setStreamStatusCallback([&](const StreamInfo& info) { reported.emplace_back(info.name, info.isActive); });

    SDPSession sdp = makeRxSDP("239.69.110.200", testPort(26900), 2);
    sdp.sessionName = "Blocked";
    const StreamID id = manager.addStream(sdp, makeMapping(2, 0));
    CHECK(!id.isNull(), "the stream is added while IO is stopped");

    // No free route: the receiver's start fails when it publishes its buffer
    std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
    for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
        blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
        CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
    }
    manager.setIOActive(true);
    CHECK(manager.hasStream(id), "the stream is kept");
    CHECK(manager.getStreamInfo(id) && !manager.getStreamInfo(id)->isActive, "but is not reported active");
    CHECK(manager.getActiveStreams().empty(), "and is not among the active streams");
    CHECK(reported.size() == 1 && reported[0] == std::make_pair(std::string("Blocked"), false),
          "the status callback reports it stopped (" << reported.size() << " calls)");

    manager.setIOActive(false);
    for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
    manager.setIOActive(true);
    CHECK(manager.getStreamInfo(id) && manager.getStreamInfo(id)->isActive, "the next IO start starts it");
    CHECK(reported.size() == 2 && reported[1].second, "and the status callback reports it running");
    manager.setIOActive(false);
}

// #151: a receiver that failed to start is also tried again when its
// interface changes, and reported active once it starts
void testFailedReceiverStartsWhenItsInterfaceChanges() {
    std::cout << "#151: a receiver that failed to start is retried when its interface changes" << std::endl;
    useEmptyConfig("startfailureiface");
    std::mutex stateMutex;
    auto loopback = NetworkInterfaceDetection::currentState("lo0");
    CHECK(loopback.has_value(), "lo0 should exist");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    network.provider = [&](const std::string& setting, const std::string& destination)
        -> std::optional<NetworkInterfaceDetection::InterfaceState> {
        std::lock_guard<std::mutex> lock(stateMutex);
        return setting == "lo0" ? loopback : NetworkInterfaceDetection::currentState(setting, destination);
    };
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    const StreamID id = manager.addStream(makeRxSDP("239.69.110.201", testPort(26902), 2), makeMapping(2, 0), "lo0");
    CHECK(!id.isNull(), "the stream is added while IO is stopped");

    std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
    for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
        blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
        CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
    }
    manager.setIOActive(true);
    CHECK(manager.getStreamInfo(id) && !manager.getStreamInfo(id)->isActive, "with no free route it is not active");

    for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        loopback->ipv4 = "127.0.0.2";
    }
    TestWait::waitUntil([&] { return manager.getNetworkRestartCount() >= 1; });
    CHECK(manager.getNetworkRestartCount() == 1, "the interface change restarts it");
    CHECK(manager.getStreamInfo(id) && manager.getStreamInfo(id)->isActive, "and it is reported active again");
    manager.setIOActive(false);
}

// ---------------------------------------------------------------------------
// A sender's SDP may describe its own role (a=sendonly or sendrecv). Added as
// a receive stream it must stay one: on input channels, and still a receiver
// (not a transmitter) after a reload.
// ---------------------------------------------------------------------------
void testSenderSdpDirectionDoesNotMakeATransmitter() {
    std::cout << "A received stream stays a receiver whatever its SDP's direction" << std::endl;
    useEmptyConfig("rxdirection");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    using Direction = StreamManager::Direction;

    SDPSession senderSdp = makeRxSDP("239.69.99.14", testPort(25040), 2);
    senderSdp.direction = "sendonly";  // as the sender sees it
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(!manager.addStream(senderSdp, makeMapping(2, 0)).isNull(), "the RX stream should be added");
        CHECK(manager.getAvailableChannelCount(Direction::Receive) == 126 &&
                  manager.getAvailableChannelCount(Direction::Transmit) == 128,
              "it should take input channels, not output channels");
    }
    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(reloaded.loadSavedStreams(), "the RX stream should reload");
    CHECK(reloaded.getAvailableChannelCount(Direction::Receive) == 126 &&
              reloaded.getAvailableChannelCount(Direction::Transmit) == 128,
          "after a reload it should still be a receive stream");
    MulticastListener listener("239.69.99.14", testPort(25040));
    CHECK(listener.countPackets(std::chrono::milliseconds(100)) == 0, "nothing should be transmitted to its group");
}

// ---------------------------------------------------------------------------
// Timeline restarts (IO start, sample rate change) never reuse media
// positions, so no buffer slot written on an old timeline can be read as
// current on the new one (TX would replay old output).
// ---------------------------------------------------------------------------
void testTimelineRestartNeverReusesPositions() {
    std::cout << "Timeline restarts never reuse media positions" << std::endl;
    useEmptyConfig("monotonic");
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    int64_t previous = device->GetMediaClock().snapshot().sampleAt(hostTimeNow());
    bool increasing = true;
    for (int i = 0; i < 3; ++i) {
        const uint32_t generation = device->GetMediaClock().snapshot().generation;
        CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
        const auto clock = device->GetMediaClock().snapshot();
        CHECK(clock.generation != generation, "IO start should begin a new timeline");
        const int64_t now = clock.sampleAt(hostTimeNow());
        increasing = increasing && now > previous + 16384;
        previous = now;
        device->StopIO(device->GetID(), 0);
    }
    CHECK(increasing, "each new timeline should start beyond every position the previous one could have used");
}

// ---------------------------------------------------------------------------
// #118: a line break in a TX stream's name would add lines (a second c=, say)
// to the SDP announced over SAP. The stream is refused instead.
// ---------------------------------------------------------------------------
void testTxNameWithLineBreakIsRefused() {
    std::cout << "A TX stream whose name holds a line break is refused" << std::endl;
    useEmptyConfig("linebreak");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.createTxStream("Evil\r\nc=IN IP4 239.69.99.99/32", "239.69.99.20", testPort(25052), 2, makeMapping(2, 0),
                                 kHostOnly)
              .isNull(),
          "a TX stream named with CR LF should be refused");
    CHECK(manager.createTxStream(std::string("Nul\0name", 8), "239.69.99.20", testPort(25052), 2, makeMapping(2, 0), kHostOnly)
              .isNull(),
          "a TX stream named with NUL should be refused");
    CHECK(manager.getStreamCount() == 0, "no stream was added");
}

// ---------------------------------------------------------------------------
// #104: with no configuration the device has no streams. A built-in RX
// stream joined 239.1.1.1 on every install, took inputs 1 to 8, held the
// device at 48 kHz and was saved into streams.json. A built-in TX stream
// would transmit (and be announced) continuously.
// ---------------------------------------------------------------------------
void testNoDefaultStreams() {
    std::cout << "#104: no built-in stream without a configuration" << std::endl;
    const std::string path = useNoConfig("defaults");
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    MulticastListener listener("239.1.1.2", 5004);
    CHECK(listener.countPackets(std::chrono::milliseconds(100)) == 0, "nothing should be sent to the old TX test group");
    CHECK(device->GetStreamManager()->getStreamCount() == 0,
          "no stream should exist (got " << device->GetStreamManager()->getStreamCount() << ")");
    CHECK(!std::filesystem::exists(path), "no streams.json should be written");
    CHECK(device->GetAvailableSampleRates().size() == AES67Device::kSupportedSampleRates.size(),
          "every supported rate should be offered (got " << device->GetAvailableSampleRates().size() << ")");
    device->SetNominalSampleRateAsync(96000.0);
    CHECK(device->GetNominalSampleRate() == 96000.0, "the device should not be held at 48 kHz");
}

// ---------------------------------------------------------------------------
// streams.json entries the driver doesn't load (#63, #64, #66) stay in the
// file: disabled or unreadable entries are written back on every save, and a
// config whose streams all fail to load is never saved over.
// ---------------------------------------------------------------------------
std::string savedEntry(const SDPSession& sdp, const ChannelMapping& mapping, bool enabled) {
    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.enabled = enabled;
    return StreamConfigManager::configToJSON(config).dump();
}

void writeStreamsFile(const std::string& path, const std::vector<std::string>& entries) {
    std::string json = "{\"version\": \"1.0\", \"streams\": [";
    for (size_t i = 0; i < entries.size(); ++i) json += (i ? ", " : "") + entries[i];
    std::ofstream(path) << json << "]}";
}

// `text` with the first occurrence of `from` replaced by `to`.
std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

std::string readText(const std::string& path) {
    std::ifstream file(path);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void testUnloadedStreamsStayInTheConfig() {
    std::cout << "#64: disabled and unreadable streams stay in streams.json across saves" << std::endl;
    const std::string path = useEmptyConfig("keptentries");
    SDPSession enabledSdp = makeRxSDP("239.69.99.40", testPort(25070), 2);
    enabledSdp.sessionName = "Enabled One";
    SDPSession disabledSdp = makeRxSDP("239.69.99.41", testPort(25071), 2);
    disabledSdp.sessionName = "Disabled One";
    std::string unreadable = savedEntry(makeRxSDP("239.69.99.42", testPort(25072), 2), makeMapping(2, 4), true);
    const size_t domain = unreadable.find("\"ptpDomain\": 0");
    unreadable.replace(domain, std::strlen("\"ptpDomain\": 0"), "\"ptpDomain\": 99999999999");
    writeStreamsFile(path, {savedEntry(enabledSdp, makeMapping(2, 0), true),
                            savedEntry(disabledSdp, makeMapping(2, 2), false), unreadable});

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(manager.loadSavedStreams(), "the enabled stream should load");
    CHECK(manager.getStreamCount() == 1, "only the enabled stream should run (got " << manager.getStreamCount() << ")");

    SDPSession added = makeRxSDP("239.69.99.43", testPort(25073), 2);
    added.sessionName = "Added Later";
    const StreamID addedID = manager.addStream(added, makeMapping(2, 6));
    CHECK(!addedID.isNull(), "a stream should be added (and saved)");
    std::string json = readText(path);
    CHECK(json.find("Added Later") != std::string::npos && json.find("Enabled One") != std::string::npos,
          "the running streams should be saved");
    CHECK(json.find("Disabled One") != std::string::npos, "the disabled stream should survive the save");
    CHECK(json.find("99999999999") != std::string::npos, "the unreadable entry should survive the save");

    CHECK(manager.removeStream(addedID), "the added stream should be removed (and saved)");
    json = readText(path);
    CHECK(json.find("Added Later") == std::string::npos, "the removed stream should be gone from the file");
    CHECK(json.find("Disabled One") != std::string::npos && json.find("99999999999") != std::string::npos,
          "the entries not loaded should survive a removal too");

    const auto reloaded = StreamConfigManager::fromJSON(json);
    size_t disabledCount = 0;
    for (const auto& entry : reloaded ? *reloaded : std::vector<SavedStreamEntry>{}) {
        if (entry.config && !entry.config->enabled) ++disabledCount;
    }
    CHECK(disabledCount == 1, "the disabled stream should still be disabled");
}

void testConfigWithNoLoadableStreamIsKept() {
    std::cout << "#63: a config whose streams don't load is not saved over" << std::endl;
    const std::string path = useEmptyConfig("allunloadable");
    SDPSession a = makeRxSDP("239.69.99.44", testPort(25074), 2);
    a.sessionName = "User Stream A";
    SDPSession b = makeRxSDP("239.69.99.45", testPort(25075), 2);
    b.sessionName = "User Stream B";
    writeStreamsFile(path, {savedEntry(a, makeMapping(2, 0), false), savedEntry(b, makeMapping(2, 2), false)});
    const std::string before = readText(path);

    {
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        CHECK(device->GetStreamManager()->getStreamCount() == 0,
              "no stream should run (got " << device->GetStreamManager()->getStreamCount() << ")");
    }
    CHECK(readText(path) == before, "streams.json should be untouched");

    // An empty list is the user's choice too
    useEmptyConfig("allunloadable");
    {
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        CHECK(device->GetStreamManager()->getStreamCount() == 0, "an empty stream list should stay empty");
    }

    // A corrupt file is kept for the user to fix, not replaced
    std::ofstream(path) << "{\"streams\": [";
    {
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        CHECK(device->GetStreamManager()->getStreamCount() == 0, "a corrupt config should run no stream");
    }
    CHECK(readText(path) == "{\"streams\": [", "the corrupt file should still be there");
    CHECK(!std::filesystem::exists(path + ".bak"), "and no copy is made (#629)");

    // A file the driver can't read (permissions, sandbox) is still the user's
    writeStreamsFile(path, {savedEntry(a, makeMapping(2, 0), true)});
    const std::string locked = readText(path);
    chmod(path.c_str(), 0000);
    // The driver could replace the file, so only its own care keeps it
    CHECK(UnprivilegedUser::give(path), "the file should change owner");
    size_t lockedCount = 0;
    std::string whyNot;
    {
        const UnprivilegedUser user;
        whyNot = user.whyNotUsable(path);
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        lockedCount = device->GetStreamManager()->getStreamCount();
    }
    chmod(path.c_str(), 0644);
    if (!whyNot.empty()) {
        TestSkip::skip(whyNot);
    } else {
        CHECK(lockedCount == 0, "an unreadable config should run no stream");
        CHECK(readText(path) == locked, "and should not be saved over");
    }
}

// ---------------------------------------------------------------------------
// Behaviour changes in the streams.json rework, end to end.
// ---------------------------------------------------------------------------

// The streams in a saved file, parsed.
std::vector<SavedStreamEntry> savedEntries(const std::string& path) {
    auto entries = StreamConfigManager::fromJSON(readText(path));
    return entries ? *entries : std::vector<SavedStreamEntry>{};
}

void testConfigPathEnvironmentIsAuthoritative() {
    std::cout << "AES67_CONFIG_PATH is used even when it doesn't exist and a user config does" << std::endl;
    const std::string home = laneTempPath("aes67_regression_", "home");
    std::filesystem::remove_all(home);
    std::filesystem::create_directories(home + "/Library/Application Support/AES67Driver");
    const std::string userPath = home + "/Library/Application Support/AES67Driver/streams.json";
    SDPSession user = makeRxSDP("239.69.99.50", testPort(25080), 2);
    user.sessionName = "User Config Stream";
    writeStreamsFile(userPath, {savedEntry(user, makeMapping(2, 0), true)});
    const std::string userBefore = readText(userPath);

    const char* realHome = std::getenv("HOME");
    const std::string savedHome = realHome ? realHome : "";
    setenv("HOME", home.c_str(), 1);

    const std::string envPath = useNoConfig("envpath");
    {
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        CHECK(device->GetStreamManager()->getStreamCount() == 0,
              "a missing AES67_CONFIG_PATH file means no config: no streams, not the user's");
    }
    CHECK(readText(userPath) == userBefore, "the user's config should be untouched");
    CHECK(!std::filesystem::exists(envPath), "nothing should be saved at AES67_CONFIG_PATH");

    // Without the variable the search still finds the user's file
    unsetenv("AES67_CONFIG_PATH");
    {
        auto context = std::make_shared<aspl::Context>();
        auto device = std::make_shared<AES67Device>(context);
        device->Initialize();
        const auto streams = device->GetStreamManager()->getActiveStreams();
        CHECK(streams.size() == 1 && streams[0].name == "User Config Stream", "the user's config should load");
    }

    setenv("HOME", savedHome.c_str(), 1);
    std::filesystem::remove_all(home);
    std::remove(envPath.c_str());
}

void testOldFileSurvivesLoadAndSave() {
    std::cout << "A streams.json from the old writer keeps every field through load and save" << std::endl;
    const std::string path = useEmptyConfig("upgrade");
    // As the old writer wrote it: a raw control character in a name, uppercase UUID
    std::ofstream(path) << R"({
  "version": "1.0",
  "streams": [
    {
      "enabled": true,
      "description": "",
      "createdTimestamp": 1759400000,
      "modifiedTimestamp": 1759400000,
      "jitterBufferDepth": 0,
      "networkInterface": "lo0",
      "sdp": {
        "sessionName": "Old)" "\x01" R"(Name [with] {brackets}",
        "sessionInfo": "Old writer",
        "sessionID": 18446744073709551615,
        "sessionVersion": 9007199254740993,
        "originUsername": "olduser",
        "originAddress": "192.168.1.20",
        "connectionAddress": "239.69.99.60",
        "ttl": 0,
        "port": )" << testPort(25090) << R"(,
        "payloadType": 98,
        "encoding": "L16",
        "sampleRate": 48000,
        "numChannels": 4,
        "ptime": 0.333,
        "framecount": 16,
        "sourceAddress": "192.168.1.20",
        "ptpDomain": -1,
        "ptpMasterMAC": "00-1D-C1-FF-FE-12-34-56",
        "mediaClockType": "direct",
        "direction": "recvonly"
      },
      "mapping": {
        "streamID": "0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0",
        "streamName": "Old mapping",
        "streamChannelCount": 4,
        "streamChannelOffset": 0,
        "deviceChannelStart": 20,
        "deviceChannelCount": 4
      }
    }
  ]
})";
    const auto before = savedEntries(path);
    CHECK(before.size() == 1 && before[0].config, "the old file should parse");
    if (before.empty() || !before[0].config) return;

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(manager.loadSavedStreams(), "the old stream should load");
        CHECK(manager.saveAllStreams(), "and save");
    }
    const auto after = savedEntries(path);
    CHECK(after.size() == 1 && after[0].config, "the saved file should parse");
    if (after.empty() || !after[0].config) return;

    const JsonValue was = StreamConfigManager::configToJSON(*before[0].config);
    const JsonValue now = StreamConfigManager::configToJSON(*after[0].config);
    CHECK(was.find("sdp")->dump() == now.find("sdp")->dump(),
          "every SDP field should survive\nwas " << was.find("sdp")->dump() << "\nnow " << now.find("sdp")->dump());
    CHECK(was.find("mapping")->dump() == now.find("mapping")->dump(),
          "every mapping field should survive\nwas " << was.find("mapping")->dump() << "\nnow " << now.find("mapping")->dump());
    CHECK(after[0].config->networkInterface == "lo0", "the interface setting should survive");
    CHECK(after[0].config->sdp.sessionID == UINT64_MAX && after[0].config->sdp.sessionVersion == 9007199254740993ull,
          "64-bit IDs above 2^53 should be exact");
}

// #172: a stream runs with the trim it was saved with, and a save keeps it
void testSavedTrimIsApplied() {
    std::cout << "#172: streams loaded from the file run with their trim and keep it" << std::endl;
    const std::string path = useEmptyConfig("trim");
    constexpr const char* kRxGroup = "239.69.99.112";
    constexpr const char* kTxGroup = "239.69.99.113";
    const uint16_t rxPort = testPort(25450);
    const uint16_t txPort = testPort(25452);
    const double halfDb = -20.0 * std::log10(2.0);
    const auto entry = [&](const char* group, uint16_t port, const char* direction) {
        SDPSession sdp = makeRxSDP(group, port, 2);
        sdp.direction = direction;
        PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, makeMapping(2, 0));
        config.trimDb = halfDb;
        return StreamConfigManager::configToJSON(config).dump();
    };
    writeStreamsFile(path, {entry(kRxGroup, rxPort, "recvonly"), entry(kTxGroup, txPort, "sendonly")});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 2, "both streams should load");
    CHECK(manager.saveAllStreams(), "and save");
    const auto saved = savedEntries(path);
    CHECK(saved.size() == 2, "both streams should be in the file");
    for (const auto& one : saved) {
        CHECK(one.config && std::fabs(one.config->trimDb - halfDb) < 1e-9, "the trim should be saved");
    }

    // Send: the output holds 0.5, so the packets hold 0.25
    MulticastListener listener(kTxGroup, txPort);
    const std::vector<float> output(512 * TxRouting::kDeviceChannels, 0.5f);
    int64_t written = harness.clock.snapshot().sampleAt(hostTimeNow());
    float sent = 0.0f;
    TestWait::waitUntil([&] {
        for (; written < harness.clock.snapshot().sampleAt(hostTimeNow()) + 4096; written += 512) {
            txRouting.read([&](const TxRouting::Route& route) {
                route.buffer->write(written, 512, output.data(), TxRouting::kDeviceChannels, route.deviceChannelStart);
            });
        }
        sent = listener.firstSample();
        return sent != 0.0f;
    });
    CHECK(std::fabs(sent - 0.25f) < 1e-3f, "the send stream should be at half the output's level (got " << sent << ")");

    // Receive: the packets hold 0.5, so the device's inputs hold 0.25
    manager.setIOActive(true);
    PlayoutReader reader(harness, 0);
    LoopbackSender sender(kRxGroup, rxPort);
    SendPacer pacer;
    for (uint16_t i = 0; i < 200; ++i) {
        sender.sendL24(i, i * kFramesPerPacket, 2, 0.5f);
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let playout pass the last packet
    const auto heard = reader.stop();
    manager.setIOActive(false);
    CHECK(countNear(heard, 0.25f) > 0 && countNear(heard, 0.25f) == countNonSilent(heard),
          "the receive stream should play at half its level (" << countNear(heard, 0.25f) << " of "
                                                               << countNonSilent(heard) << " samples)");
}

// The description is added, saved, loaded and played. On loopback the sender
// is 127.0.0.1, so the source filter names that; the rest is as exported
void testLongOriginStreamPlays() {
    std::cout << "A stream with an o= line above 64 bits is saved, loaded and played" << std::endl;
    const std::string path = useEmptyConfig("long-origin");
    TestSupport::LongOriginStream intercom;
    intercom.group = "239.69.99.114";
    intercom.source = "127.0.0.1";
    const uint16_t port = testPort(25454);
    intercom.port = std::to_string(port);
    const auto sdp = SDPParser::parseString(longOriginSdp(intercom));
    CHECK(sdp.has_value(), "the description should be read");
    if (!sdp) return;

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(!manager.addStream(*sdp, makeMapping(8, 0), "lo0").isNull(), "it should be added");
    }
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "it should load again");
    CHECK(manager.saveAllStreams(), "and save");
    const auto saved = savedEntries(path);
    CHECK(saved.size() == 1 && saved[0].config && SDPParser::generate(saved[0].config->sdp) == SDPParser::generate(*sdp),
          "with the same description");

    // Channel n holds n/16, in packets of 48 frames with payload type 96
    std::vector<uint8_t> packet(12 + kFramesPerPacket * 8 * 3);
    packet[0] = 0x80;
    packet[1] = 96;
    for (size_t sample = 0; sample < kFramesPerPacket * 8; ++sample) {
        packet[12 + sample * 3] = static_cast<uint8_t>((sample % 8 + 1) * 8);
    }
    manager.setIOActive(true);
    PlayoutReader reader(harness, {0, 1, 2, 3, 4, 5, 6, 7});
    LoopbackSender sender(intercom.group.c_str(), port, "lo0");
    SendPacer pacer;
    for (uint16_t i = 0; i < 200; ++i) {
        const uint32_t timestamp = i * kFramesPerPacket;
        packet[3] = static_cast<uint8_t>(i);
        packet[6] = static_cast<uint8_t>(timestamp >> 8);
        packet[7] = static_cast<uint8_t>(timestamp);
        sender.sendRaw(packet.data(), packet.size());
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let playout pass the last packet
    const auto heard = reader.stopAll();
    manager.setIOActive(false);
    for (size_t channel = 0; channel < heard.size(); ++channel) {
        const size_t right = countNear(heard[channel], static_cast<float>(channel + 1) / 16.0f);
        CHECK(right > 0 && right == countNonSilent(heard[channel]),
              "channel " << channel + 1 << " should have its own level (" << right << " of "
                         << countNonSilent(heard[channel]) << " samples)");
    }
}

// #157: a save used to replace a running stream's description with its SDP's
// i= line, set both timestamps to now and drop every field it didn't know
void testRunningStreamKeepsItsSavedFields() {
    std::cout << "#157: running streams keep their description, timestamps and unknown fields across saves" << std::endl;
    const std::string path = useEmptyConfig("savedfields");
    const auto entry = [](const char* group, int port, uint16_t deviceStart, const char* direction) {
        SDPSession sdp = makeRxSDP(group, testPort(port), 2);
        sdp.sessionInfo = "From the i= line";
        sdp.direction = direction;
        sdp.customAttributes["mid"] = "primary";
        PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, makeMapping(2, deviceStart), "By the door");
        config.createdTimestamp = 1759400000;
        config.modifiedTimestamp = 1759400001;
        std::string text = StreamConfigManager::configToJSON(config).dump();
        text = replaced(text, "\"enabled\"", "\"futureField\": {\"x\": [1, 2]}, \"enabled\"");
        text = replaced(text, "\"sessionName\"", "\"futureSdp\": 7, \"sessionName\"");
        return replaced(text, "\"streamID\"", "\"futureMapping\": \"m\", \"streamID\"");
    };
    writeStreamsFile(path, {entry("239.69.99.63", 25093, 0, "recvonly"), entry("239.69.99.64", 25094, 0, "sendonly")});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 2, "both streams should load");
    CHECK(manager.saveAllStreams(), "and save");

    const auto checkKept = [](const SavedStreamEntry& saved) {
        CHECK(saved.config, "the saved entry should be readable");
        if (!saved.config) return;
        CHECK(saved.config->description == "By the door", "the description should be the user's, not the i= line (is "
                                                              << saved.config->description << ")");
        CHECK(saved.config->sdp.sessionInfo == "From the i= line", "the i= line should be kept too");
        CHECK(saved.config->createdTimestamp == 1759400000, "the created time should be kept");
        const JsonValue* sdp = saved.raw.find("sdp");
        const JsonValue* mapping = saved.raw.find("mapping");
        CHECK(saved.raw.find("futureField") && sdp->find("futureSdp") && mapping->find("futureMapping"),
              "fields this version doesn't know should be kept");
        CHECK(saved.config->sdp.customAttributes.count("mid") == 1, "the SDP's other attributes should be kept");
    };
    auto saved = savedEntries(path);
    CHECK(saved.size() == 2, "both streams should be in the file (got " << saved.size() << ")");
    for (const auto& one : saved) {
        checkKept(one);
        CHECK(one.config && one.config->modifiedTimestamp == 1759400001, "a stream nobody changed keeps its modified time");
    }

    // Moving a stream to other channels changes it
    StreamID received;
    for (const auto& one : saved) {
        if (one.config && one.config->sdp.direction == "recvonly") received = one.config->mapping.streamID;
    }
    CHECK(manager.updateMapping(received, makeMapping(2, 10)), "the receive stream should move");
    saved = savedEntries(path);
    CHECK(saved.size() == 2, "both streams should still be in the file");
    for (const auto& one : saved) {
        checkKept(one);
        if (!one.config) continue;
        const bool moved = one.config->mapping.streamID == received;
        CHECK((one.config->modifiedTimestamp > 1759400001) == moved, "only the moved stream has a new modified time");
        CHECK(!moved || one.config->mapping.deviceChannelStart == 10, "the move should be saved");
    }
}

void testFileOfUnknownVersionIsLeftAlone() {
    std::cout << "#157: a streams.json of a newer version is not saved over" << std::endl;
    const std::string path = useEmptyConfig("newerfile");
    writeStreamsFile(path, {savedEntry(makeRxSDP("239.69.99.65", testPort(25095), 2), makeMapping(2, 0), true)});
    const std::string newer = replaced(readText(path), "\"1.0\"", "\"2.0\"");
    std::ofstream(path) << newer;

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(!manager.loadSavedStreams() && manager.getStreamCount() == 0, "none of its streams should run");
    CHECK(!manager.addStream(makeRxSDP("239.69.99.66", testPort(25096), 2), makeMapping(2, 0)).isNull(),
          "a stream can still be added");
    CHECK(!manager.saveAllStreams(), "a save should fail");
    CHECK(readText(path) == newer, "the file should be as it was");

    // Broken as well, so its version can't be read
    const std::string broken = newer.substr(0, newer.size() - 2);
    std::ofstream(path) << broken;
    CHECK(!manager.addStream(makeRxSDP("239.69.99.67", testPort(25097), 2), makeMapping(2, 2)).isNull(),
          "another stream can be added");
    CHECK(readText(path) == broken, "the autosave should leave the broken file as it was");
}

// #157: the driver holds none of the streams of a file it couldn't load. A
// save after the user repaired that file would drop them all.
void testRepairedFileIsNotSavedOverUntilLoaded() {
    std::cout << "#157: a streams.json repaired while the driver runs is not saved over until it is loaded" << std::endl;
    const std::string path = useEmptyConfig("repairedfile");
    SDPSession enabled = makeRxSDP("239.69.99.61", testPort(25091), 2);
    enabled.sessionName = "Repaired One";
    SDPSession disabled = makeRxSDP("239.69.99.62", testPort(25092), 2);
    disabled.sessionName = "Repaired Two";
    writeStreamsFile(path, {savedEntry(enabled, makeMapping(2, 0), true), savedEntry(disabled, makeMapping(2, 2), false)});
    const std::string repaired = readText(path);

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    const auto add = [](StreamManager& manager, const char* name, const char* group, uint16_t deviceStart) {
        SDPSession sdp = makeRxSDP(group, testPort(25093), 2);
        sdp.sessionName = name;
        const StreamID id = manager.addStream(sdp, makeMapping(2, deviceStart));
        CHECK(!id.isNull(), name << " should be added");
        return id;
    };
    const auto rewrite = [&path](const std::string& text) {
        std::filesystem::remove_all(path);
        std::ofstream(path) << text;
    };

    const struct {
        const char* what;
        std::string text;  // empty: a directory, whose read fails as root too
    } unusable[] = {
        {"malformed", repaired.substr(0, repaired.size() - 2)},
        {"version 2.0", replaced(repaired, "\"1.0\"", "\"2.0\"")},
        {"unreadable", ""},
    };
    for (const auto& c : unusable) {
        const auto breakFile = [&] {
            rewrite(c.text);
            if (!c.text.empty()) return;
            std::filesystem::remove(path);
            std::filesystem::create_directory(path);
        };
        {
            breakFile();
            StreamManager manager(harness.context(), txContext, testSap());
            CHECK(!manager.loadSavedStreams(), c.what << ": the file should not load");
            const StreamID first = add(manager, "Added One", "239.69.99.63", 4);
            CHECK(c.text.empty() ? std::filesystem::is_directory(path) : readText(path) == c.text,
                  c.what << ": the file should stay after an add");

            rewrite(repaired);
            add(manager, "Added Two", "239.69.99.64", 6);
            CHECK(readText(path) == repaired, c.what << ": an add should leave the repaired file alone");
            CHECK(manager.updateMapping(first, makeMapping(2, 8)), c.what << ": the stream should move");
            CHECK(readText(path) == repaired, c.what << ": so should a move");
            CHECK(manager.removeStream(first), c.what << ": the stream should be removed");
            CHECK(readText(path) == repaired, c.what << ": so should a removal");
            CHECK(!manager.saveAllStreams() && readText(path) == repaired, c.what << ": so should saveAllStreams()");

            CHECK(manager.loadSavedStreams(), c.what << ": the repaired file should load");
            add(manager, "Added Three", "239.69.99.65", 10);
            const std::string saved = readText(path);
            for (const char* name : {"Repaired One", "Repaired Two", "Added Two", "Added Three"}) {
                CHECK(saved.find(name) != std::string::npos, c.what << ": " << name << " should be saved after the reload");
            }
            CHECK(savedEntries(path).size() == 4, c.what << ": and nothing else");
        }
        for (const bool emptied : {false, true}) {
            breakFile();
            StreamManager manager(harness.context(), txContext, testSap());
            CHECK(!manager.loadSavedStreams(), c.what << ": the file should not load");
            std::filesystem::remove_all(path);
            if (emptied) rewrite("");
            const char* how = emptied ? "emptied" : "removed";
            add(manager, "Added One", "239.69.99.63", 4);
            CHECK(savedEntries(path).size() == 1, c.what << ": a save should work once the file is " << how);
            add(manager, "Added Two", "239.69.99.64", 6);
            CHECK(savedEntries(path).size() == 2, c.what << ": and go on working, " << how);
        }
    }
    std::error_code ec;
    std::filesystem::remove(path + ".bak", ec);
}

// #141: a change whose save fails still takes effect, and the manager can say
// that the file doesn't have it
void testFailedSaveIsReported() {
    std::cout << "#141: the result of an edit's save is known once the edit returns" << std::endl;
    using Status = StreamsFile::SaveResult::Status;
    const std::string path = useEmptyConfig("saveresult");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.loadSavedStreams();
    CHECK(manager.lastSave().status == Status::None, "nothing is saved yet");
    const StreamID first = manager.addStream(makeRxSDP("239.69.110.230", testPort(26988), 2), makeMapping(2, 0));
    CHECK(!first.isNull() && manager.lastSave().status == Status::Saved, "an add is saved");

    // A directory in the file's place: saving over it fails, as root too
    std::filesystem::remove(path);
    std::filesystem::create_directory(path);
    CHECK(manager.updateMapping(first, makeMapping(2, 4)), "the stream moves");
    CHECK(manager.lastSave().status == Status::Failed, "but the move isn't saved");
    CHECK(manager.lastSave().problem.find(path) != std::string::npos,
          "and the reason names the file (" << manager.lastSave().problem << ")");

    std::filesystem::remove(path);
    CHECK(manager.removeStream(first) && manager.lastSave().status == Status::Saved, "the next change is saved");
    CHECK(manager.lastSave().problem.empty() && savedEntries(path).empty(), "with nothing left to report");
}

// A FIFO in place of streams.json, as a slow disk: whoever reads the file
// waits until release(). After that no reader of the FIFO waits, however late
// it opens it, so a test that fails doesn't hang.
//
// Make it before the manager and the futures: their destructors may wait for
// a reader. release() before leaving the test early.
class SlowFile {
public:
    // The second name still reaches the FIFO once a save has replaced `path`
    explicit SlowFile(const std::string& path) : fifo_(path + ".fifo") {
        std::remove(fifo_.c_str());
        CHECK(mkfifo(path.c_str(), 0644) == 0, "the FIFO should be made");
        CHECK(link(path.c_str(), fifo_.c_str()) == 0, "the FIFO should get a second name");
    }
    ~SlowFile() {
        release();
        stop_ = true;
        releaser_.join();
        std::remove(fifo_.c_str());
    }
    SlowFile(const SlowFile&) = delete;
    SlowFile& operator=(const SlowFile&) = delete;

    /// Whether the manager reads the file in time. If not, the file is released.
    bool waitForReader() {
        if (TestWait::waitUntil([this] { return openForWriting(); })) return true;
        release();
        return false;
    }

    /// After waitForReader(): what the reader gets
    bool write(const std::string& text) {
        fcntl(fd_, F_SETFL, 0);  // wait for room
        return ::write(fd_, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    }

    void release() {
        if (releaser_.joinable()) return;
        closeFile();
        releaser_ = std::thread([this] {
            const auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
            while (!stop_) {
                pause();
                if (!openForWriting()) continue;
                pause();
                closeFile();  // the reader is at the end of the file
            }
        });
    }

private:
    // A FIFO opens for writing without waiting only once a reader opens it
    bool openForWriting() {
        fd_ = open(fifo_.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        return fd_ >= 0;
    }
    void closeFile() {
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
    }

    const std::string fifo_;
    int fd_{-1};  // the releaser's once it runs
    std::atomic<bool> stop_{false};
    std::thread releaser_;
};

// #120: a save used to flush the disk with the streams lock held, so the PTP
// thread waited for the disk. A FIFO in place of the file is the slow disk
// here: the save reads the old file first, and that read ends only when the
// test closes its end.
void testSlowSaveDoesNotHoldTheStreamsLock() {
    std::cout << "#120: a slow save doesn't hold the streams lock, and the newest streams end up saved" << std::endl;
    const std::string path = useNoConfig("slowsave");
    SlowFile disk(path);

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    const auto add = [&manager](const char* name, const char* group, int port, uint16_t deviceStart) {
        SDPSession sdp = makeRxSDP(group, testPort(port), 2);
        sdp.sessionName = name;
        return manager.addStream(sdp, makeMapping(2, deviceStart));
    };

    auto first = std::async(std::launch::async, [&] { return add("Slow One", "239.69.99.246", 25434, 0); });
    const bool saving = disk.waitForReader();
    CHECK(saving, "the add should be saving");
    if (!saving) return;

    auto ptp = std::async(std::launch::async, [&] {
        manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 0});
        return manager.getActiveStreams();
    });
    const bool isFree = ptp.wait_for(TestWait::kDefaultTimeout) == std::future_status::ready;
    CHECK(isFree, "the PTP thread should not wait for the save");
    if (!isFree) {
        disk.release();
        return;
    }
    const auto streams = ptp.get();
    CHECK(streams.size() == 1, "the stream being saved should be there");
    const StreamID firstID = streams.empty() ? StreamID::null() : streams[0].id;

    // Two more edits, whose saves wait for the first one, and a load, which
    // must not bring back the removed stream from the file
    auto removed = std::async(std::launch::async, [&] {
        const bool ok = manager.removeStream(firstID);
        const std::string text = readText(path);  // empty if it is still the FIFO
        return ok && !text.empty() && text.find("Slow One") == std::string::npos;
    });
    CHECK(TestWait::waitUntil([&] { return !manager.hasStream(firstID); }), "the stream should be removed meanwhile");
    auto second = std::async(std::launch::async, [&] { return add("Slow Two", "239.69.99.247", 25435, 0); });
    CHECK(TestWait::waitUntil([&] { return manager.getStreamCount() == 1; }), "another should be added meanwhile");
    auto loaded = std::async(std::launch::async, [&] { manager.loadSavedStreams(); });
    CHECK(std::filesystem::is_fifo(path), "nothing should be saved yet");

    disk.release();
    CHECK(!first.get().isNull(), "the first add should succeed");
    CHECK(removed.get(), "a removal should be in the file when removeStream() returns");
    const StreamID secondID = second.get();
    loaded.get();
    CHECK(manager.getStreamCount() == 1 && manager.hasStream(secondID), "only the second stream should run");
    const auto saved = savedEntries(path);
    CHECK(saved.size() == 1 && saved[0].config && saved[0].config->mapping.streamID == secondID,
          "only the second stream should be in the file (" << saved.size() << " entries)");
}

// #447: a stream added while the first load read the file was saved before
// the streams in the file were loaded, so that save dropped them all
void testAddDuringTheFirstLoadKeepsTheSavedStreams() {
    std::cout << "#447: a stream added while the saved ones are read doesn't replace them" << std::endl;
    const std::string path = useNoConfig("addduringload");
    const std::string regularFile = path + ".regular";
    SDPSession enabled = makeRxSDP("239.69.110.213", testPort(26944), 2);
    enabled.sessionName = "Saved Enabled";
    SDPSession disabled = makeRxSDP("239.69.110.214", testPort(26946), 2);
    disabled.sessionName = "Saved Disabled";
    writeStreamsFile(regularFile, {savedEntry(enabled, makeMapping(2, 0), true),
                                   savedEntry(disabled, makeMapping(2, 2), false)});
    const std::string text = readText(regularFile);
    SlowFile disk(path);

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    auto loaded = std::async(std::launch::async, [&] { return manager.loadSavedStreams(); });
    const bool loading = disk.waitForReader();
    CHECK(loading, "the load should be reading the file");
    if (!loading) return;
    CHECK(disk.write(text), "the file's text should be written");
    // The load has the FIFO open. Whatever opens the path next gets the regular file
    CHECK(std::rename(regularFile.c_str(), path.c_str()) == 0, "the regular file should take the FIFO's place");

    auto added = std::async(std::launch::async, [&] {
        SDPSession sdp = makeRxSDP("239.69.110.215", testPort(26948), 2);
        sdp.sessionName = "Added Meanwhile";
        return manager.addStream(sdp, makeMapping(2, 4));
    });
    CHECK(TestWait::waitUntil([&] { return manager.getStreamCount() == 1; }), "a stream should be added during the read");
    disk.release();

    CHECK(loaded.get(), "the enabled stream should load");
    const StreamID addedID = added.get();
    CHECK(manager.getStreamCount() == 2 && manager.hasStream(addedID), "it should run next to the added one");
    CHECK(manager.getStreamsNotLoaded().size() == 1, "the disabled stream should be listed");
    const std::string saved = readText(path);
    for (const char* name : {"Saved Enabled", "Saved Disabled", "Added Meanwhile"}) {
        CHECK(saved.find(name) != std::string::npos, name << " should be in the file");
    }
    CHECK(savedEntries(path).size() == 3, "and nothing else");
}

// #447: removeAllStreams() while an earlier edit is being saved, or still
// waits to be, leaves the file as the last change made it
void testRemoveAllStreamsDuringASave() {
    std::cout << "#447: removeAllStreams() during another edit's save ends up in the file" << std::endl;
    for (const bool withWaitingEdit : {false, true}) {
        const char* what = withWaitingEdit ? "with an edit waiting: " : "with one save: ";
        const std::string path = useNoConfig("removeallduringsave");
        SlowFile disk(path);
        RxHarness harness;
        TxRouting txRouting;
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        const auto add = [&manager](const char* group, int port, uint16_t deviceStart) {
            return manager.addStream(makeRxSDP(group, testPort(port), 2), makeMapping(2, deviceStart));
        };

        // This save has copied the first stream when it reads the old file
        auto first = std::async(std::launch::async, [&] { return add("239.69.110.216", 26950, 0); });
        const bool saving = disk.waitForReader();
        CHECK(saving, what << "the first add should be saving");
        if (!saving) return;
        std::future<StreamID> second;
        if (withWaitingEdit) {
            second = std::async(std::launch::async, [&] { return add("239.69.110.217", 26952, 2); });
            CHECK(TestWait::waitUntil([&] { return manager.getStreamCount() == 2; }), what << "another should be added");
        }
        auto removed = std::async(std::launch::async, [&] {
            manager.removeAllStreams();
            return readText(path);
        });
        CHECK(TestWait::waitUntil([&] { return manager.getStreamCount() == 0; }), what << "all should be removed");
        disk.release();

        CHECK(!first.get().isNull(), what << "the first add should succeed");
        CHECK(!withWaitingEdit || !second.get().isNull(), what << "so should the second");
        // Not so if it is still the FIFO, which reads as empty text
        const auto holdsNoStream = [](const std::string& text) {
            const auto entries = StreamConfigManager::fromJSON(text);
            return entries && entries->empty();
        };
        CHECK(holdsNoStream(removed.get()), what << "no stream should be in the file when removeAllStreams() returns");
        CHECK(holdsNoStream(readText(path)), what << "nor once every save is done");
    }
}

void testStreamThatFailsToLoadIsKeptEnabled() {
    std::cout << "A stream that fails to load stays enabled in the file and loads once it can" << std::endl;
    const std::string path = useEmptyConfig("failedload");
    SDPSession first = makeRxSDP("239.69.99.61", testPort(25091), 2);
    first.sessionName = "First";
    SDPSession clash = makeRxSDP("239.69.99.62", testPort(25092), 2);
    clash.sessionName = "Clashing";
    // Both want device channels 0-1: the second can't be mapped
    const std::string clashing = replaced(savedEntry(clash, makeMapping(2, 0), true), "\"enabled\": true",
                                          "\"enabled\": true, \"futureField\": {\"x\": [1, 2]}");
    writeStreamsFile(path, {savedEntry(first, makeMapping(2, 0), true), clashing});

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamID firstID;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(manager.loadSavedStreams(), "the first stream should load");
        const auto streams = manager.getActiveStreams();
        CHECK(streams.size() == 1 && streams[0].name == "First", "only the first stream should run");
        if (!streams.empty()) firstID = streams[0].id;
        CHECK(manager.removeStream(firstID), "removing the first stream frees its channels (and saves)");
    }
    const auto entries = savedEntries(path);
    CHECK(entries.size() == 1 && entries[0].config && entries[0].config->enabled &&
              entries[0].config->sdp.sessionName == "Clashing",
          "the clashing stream should still be saved, enabled");
    CHECK(readText(path).find("futureField") != std::string::npos, "with fields this version doesn't know");

    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(reloaded.loadSavedStreams() && reloaded.getStreamCount() == 1, "with its channels free it should load now");
}

// #102: a saved TX stream that can't start at load (its interface isn't up
// yet) is kept stopped and starts when its interface appears
void testSavedTxThatCannotStartStartsWhenItsInterfaceChanges() {
    std::cout << "#102: a saved TX stream that can't start at load starts when its interface changes" << std::endl;
    useEmptyConfig("txloadfailure");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamID id;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        id = manager.createTxStream("Late TX", "239.69.110.202", testPort(26904), 2, makeMapping(2, 0),
                                    StreamManager::TxOptions{"lo0", 0});
        CHECK(!id.isNull(), "a TX stream on lo0 should be created");
    }

    // lo0 is missing at load, as a dock that hasn't enumerated yet
    const auto present = NetworkInterfaceDetection::currentState("lo0");
    CHECK(present.has_value(), "lo0 should exist");
    std::mutex stateMutex;
    std::optional<NetworkInterfaceDetection::InterfaceState> loopback;
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    network.provider = [&](const std::string& setting, const std::string& destination)
        -> std::optional<NetworkInterfaceDetection::InterfaceState> {
        std::lock_guard<std::mutex> lock(stateMutex);
        return setting == "lo0" ? loopback : NetworkInterfaceDetection::currentState(setting, destination);
    };
    StreamManager manager(harness.context(), txContext, testSap(), network);
    manager.failNewTransmitterStartsForTesting(true);
    manager.loadSavedStreams();
    CHECK(manager.getStreamInfo(id) && !manager.getStreamInfo(id)->isActive && manager.getStreamsNotLoaded().empty(),
          "the stream is kept, not active");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(manager.getNetworkRestartCount() == 0, "nothing restarts while the interface stays missing");

    // The interface appears
    CHECK(manager.failTransmitterStartsForTesting(id, false), "the stream has a transmitter");
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        loopback = present;
    }
    TestWait::waitUntil([&] { return manager.getNetworkRestartCount() >= 1; });
    CHECK(manager.getNetworkRestartCount() == 1, "the interface change restarts it");
    CHECK(manager.getStreamInfo(id) && manager.getStreamInfo(id)->isActive, "and it is reported active");
}

// #158: a saved TX stream that can't start at load is tried again on a
// timer, with nothing changing on its interface: 1 s on, then 2 s after that
void testFailedTxStartIsRetriedWithBackoff() {
    std::cout << "#158: a TX stream that can't start is retried with backoff" << std::endl;
    useEmptyConfig("txretry");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamID id;
    {
        StreamManager manager(harness.context(), txContext, testSap());
        id = manager.createTxStream("Retry TX", "239.69.110.203", testPort(26906), 2, makeMapping(2, 0),
                                    StreamManager::TxOptions{"lo0", 0});
        CHECK(!id.isNull(), "a TX stream on lo0 should be created");
    }

    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    StreamManager manager(harness.context(), txContext, testSap(), network);
    manager.failNewTransmitterStartsForTesting(true);
    manager.loadSavedStreams();
    CHECK(manager.getStreamInfo(id) && !manager.getStreamInfo(id)->isActive, "the stream loads, not active");

    CHECK(TestWait::waitUntil([&] { return manager.getStartRetryCount() >= 1; }), "it is tried again");
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(manager.getStartRetryCount() == 1,
          "a failed try waits longer for the next (" << manager.getStartRetryCount() << " tries)");

    CHECK(manager.failTransmitterStartsForTesting(id, false), "the stream has a transmitter");
    CHECK(TestWait::waitUntil([&] { return manager.getStreamInfo(id) && manager.getStreamInfo(id)->isActive; }),
          "a later try starts it");
    CHECK(manager.getStartRetryCount() == 2, "on the second try (" << manager.getStartRetryCount() << ")");
    CHECK(manager.getNetworkRestartCount() == 0, "with no interface change");
}

// #158: a receiver that can't start when IO starts is tried again while IO
// runs, so a freed route is used without waiting for the next IO start
void testFailedRxStartIsRetriedWhileIoRuns() {
    std::cout << "#158: a receiver that can't start at IO start is retried while IO runs" << std::endl;
    useEmptyConfig("rxretry");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    std::mutex reportedMutex;  // the retry reports on the monitor's thread
    std::vector<bool> reported;
    manager.setStreamStatusCallback([&](const StreamInfo& info) {
        std::lock_guard<std::mutex> lock(reportedMutex);
        reported.push_back(info.isActive);
    });
    const StreamID id = manager.addStream(makeRxSDP("239.69.110.204", testPort(26908), 2), makeMapping(2, 0));
    CHECK(!id.isNull(), "the stream is added while IO is stopped");

    std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
    for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
        blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
        CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
    }
    manager.setIOActive(true);
    CHECK(manager.getStreamInfo(id) && !manager.getStreamInfo(id)->isActive, "with no free route it is not active");

    for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
    CHECK(TestWait::waitUntil([&] { return manager.getStreamInfo(id) && manager.getStreamInfo(id)->isActive; }),
          "once a route is free a retry starts it");
    CHECK(manager.getStartRetryCount() >= 1 && manager.getNetworkRestartCount() == 0,
          "by a retry, not an interface change or IO start");
    // Reported just after the stream is seen running, once the lock is free
    TestWait::waitUntil([&] {
        std::lock_guard<std::mutex> lock(reportedMutex);
        return reported.size() >= 2;
    });
    {
        std::lock_guard<std::mutex> lock(reportedMutex);
        CHECK(reported.size() == 2 && !reported[0] && reported[1],
              "the status callback reports it stopped, then running (" << reported.size() << " calls)");
    }
    manager.setIOActive(false);
}

// #577: why a stream is silent is logged as a notice, which macOS keeps on
// disk, once for each stream and not for each retry or start of IO
void testSilentStreamsAreLoggedOnce() {
    std::cout << "#577: the reason for a silent stream is logged once, as a notice" << std::endl;
    const std::string path = useEmptyConfig("silencenotices");
    const auto entry = [](const char* group, int lane0Port, uint16_t firstChannel, const std::string& interface,
                          bool isSender = false) {
        SDPSession sdp = makeRxSDP(group, testPort(lane0Port), 2);
        if (isSender) sdp.direction = "sendonly";
        PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, makeMapping(2, firstChannel));
        config.networkInterface = interface;
        return config;
    };
    const PersistedStreamConfig silent = entry("239.69.110.240", 26850, 0, "lo0");
    const PersistedStreamConfig channelsTaken = entry("239.69.110.241", 26852, 0, "lo0");
    PersistedStreamConfig otherRate = entry("239.69.110.242", 26854, 2, "lo0");
    otherRate.sdp.sampleRate = 96000;
    otherRate.sdp.framecount = 96;
    PersistedStreamConfig sameID = entry("239.69.110.243", 26856, 4, "lo0");
    sameID.mapping.streamID = silent.mapping.streamID;
    PersistedStreamConfig disabled = entry("239.69.110.244", 26858, 6, "lo0");
    disabled.enabled = false;
    const PersistedStreamConfig sender = entry("239.69.110.245", 26860, 0, "aes67none0", true);
    const PersistedStreamConfig receiver = entry("239.69.110.246", 26862, 8, "aes67none0");
    std::vector<std::string> entries;
    for (const auto& config : {silent, channelsTaken, otherRate, sameID, disabled, sender, receiver}) {
        entries.push_back(StreamConfigManager::configToJSON(config).dump());
    }
    writeStreamsFile(path, entries);

    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(20);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    const int before = TestSupport::noticesLogged;
    const auto logged = [&] { return TestSupport::noticesLogged - before; };
    const auto afterRetries = [&](uint64_t retries) {
        const uint64_t from = manager.getStartRetryCount();
        CHECK(TestWait::waitUntil([&] { return manager.getStartRetryCount() >= from + retries; },
                                  std::chrono::seconds(20)),
              "streams are tried again");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // a few polls
    };

    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 3, "three of the streams load");
    afterRetries(1);
    CHECK(logged() == 4, "without IO: taken channels, another rate, a repeated ID and the sender's missing interface ("
                             << logged() << ")");

    manager.setIOActive(true);
    CHECK(TestWait::waitUntil([&] { return logged() == 5; }), "with IO: the receiver's (" << logged() << ")");
    manager.setIOActive(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    manager.setIOActive(true);
    afterRetries(1);
    CHECK(logged() == 5, "not again when IO starts again, or for a retry (" << logged() << ")");

    CHECK(TestWait::waitUntil([&] { return logged() == 6; }, std::chrono::seconds(30)),
          "then the stream that gets no packets (" << logged() << ")");
    std::this_thread::sleep_for(std::chrono::seconds(1));
    CHECK(logged() == 6, "once (" << logged() << ")");
    manager.setIOActive(false);
}

// The stream's entry from StreamManager::listStreams(), by its ID as saved.
std::optional<Control::ListedStream> listed(const StreamManager& manager, const StreamID& id) {
    for (const auto& stream : manager.listStreams()) {
        const JsonValue* mapping = stream.entry.find("mapping");
        const JsonValue* saved = mapping ? mapping->find("streamID") : nullptr;
        const std::string* text = saved ? saved->asString() : nullptr;
        if (text && StreamID(*text) == id) return stream;
    }
    return std::nullopt;
}

/// Why the stream isn't running. "(none)" without a reason, "(not listed)" if it isn't there.
std::string reasonOf(const StreamManager& manager, const StreamID& id) {
    const auto stream = listed(manager, id);
    return stream ? stream->notRunningReason.value_or("(none)") : "(not listed)";
}

// #27: a stream that doesn't start says why, a retry updates that, and it is
// gone once the stream runs
void testStreamThatDoesNotStartSaysWhy() {
    std::cout << "#27: a stream that doesn't start says why until it runs" << std::endl;
    const std::string path = useEmptyConfig("startreason");
    SDPSession sdp = makeRxSDP("239.69.110.220", testPort(26970), 2);
    sdp.sessionName = "No interface";
    sdp.direction = "sendonly";
    const ChannelMapping mapping = makeMapping(2, 0);
    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.networkInterface = "aes67none0";
    writeStreamsFile(path, {StreamConfigManager::configToJSON(config).dump()});

    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);
    manager.failNewTransmitterStartsForTesting(true);
    manager.loadSavedStreams();
    const StreamID tx = mapping.streamID;
    CHECK(reasonOf(manager, tx) == "A test made this start fail", "the reason at load (" << reasonOf(manager, tx) << ")");

    CHECK(manager.failTransmitterStartsForTesting(tx, false), "the stream has a transmitter");
    const std::string noInterface =
        "There is no network interface \"aes67none0\" now. Connect it, or choose another one for the stream";
    CHECK(TestWait::waitUntil([&] { return reasonOf(manager, tx) == noInterface; }),
          "a retry that fails in another way gives that reason (" << reasonOf(manager, tx) << ")");
    CHECK(manager.updateMapping(tx, makeMapping(2, 4)) && reasonOf(manager, tx) == noInterface,
          "which still holds on other channels (" << reasonOf(manager, tx) << ")");
    CHECK(manager.removeStream(tx) && reasonOf(manager, tx) == "(not listed)", "a removed stream isn't listed");

    // A receiver, whose channels have no free route when IO starts
    const StreamID rx = manager.addStream(makeRxSDP("239.69.110.221", testPort(26972), 2), makeMapping(2, 0));
    CHECK(!rx.isNull() && reasonOf(manager, rx) == "(none)", "a receiver that waits for IO has no reason");
    std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
    for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
        blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
        CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
    }
    manager.setIOActive(true);
    CHECK(reasonOf(manager, rx) == "The device can't connect the stream to its input channels 1-2",
          "the reason when IO starts (" << reasonOf(manager, rx) << ")");
    CHECK(manager.updateMapping(rx, makeMapping(2, 4)), "it can be moved while it isn't running");
    const std::string moved = reasonOf(manager, rx);  // a retry may have come first
    CHECK(moved == "The stream was moved to other channels and hasn't been started on them yet" ||
              moved == "The device can't connect the stream to its input channels 5-6",
          "the reason no longer names the channels it left (" << moved << ")");
    for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
    CHECK(TestWait::waitUntil([&] { return reasonOf(manager, rx) == "(none)"; }), "none once a retry starts it");
    manager.setIOActive(false);
    CHECK(reasonOf(manager, rx) == "(none)", "and none when IO stops");
}

// #27: once IO stops, nothing tries a receiver's start again, so its reason
// could go stale. A send stream is still tried, and keeps its reason
void testReceiverHasNoReasonWithoutIo() {
    std::cout << "#27: a receiver that failed has no reason once IO stops" << std::endl;
    const std::string path = useEmptyConfig("ioreason");
    SDPSession sdp = makeRxSDP("239.69.110.227", testPort(26984), 2);
    sdp.sessionName = "Failing TX";
    sdp.direction = "sendonly";
    const ChannelMapping mapping = makeMapping(2, 0);
    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.networkInterface = "lo0";
    writeStreamsFile(path, {StreamConfigManager::configToJSON(config).dump()});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.failNewTransmitterStartsForTesting(true);
    manager.loadSavedStreams();
    const StreamID tx = mapping.streamID;
    const StreamID rx = manager.addStream(makeRxSDP("239.69.110.228", testPort(26986), 2), makeMapping(2, 0));
    CHECK(!rx.isNull(), "the receiver is added while IO is stopped");

    std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
    for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
        blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
        CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
    }
    const auto expect = [&](const StreamID& id, const std::string& reason, const char* when) {
        const std::string got = reasonOf(manager, id);
        CHECK(got == reason, when << ": '" << got << "' instead of '" << reason << "'");
    };
    manager.setIOActive(true);
    expect(rx, "The device can't connect the stream to its input channels 1-2", "the receiver fails when IO starts");
    manager.setIOActive(false);
    expect(rx, "(none)", "the receiver after IO stops");
    expect(tx, "A test made this start fail", "the send stream after IO stops");

    CHECK(manager.updateMapping(rx, makeMapping(2, 4)), "the receiver can be moved while IO is stopped");
    expect(rx, "(none)", "the receiver after the move");
    manager.setIOActive(true);
    expect(rx, "The device can't connect the stream to its input channels 5-6", "the receiver fails at the next start");
    expect(tx, "A test made this start fail", "the send stream while IO runs");

    for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
    manager.setIOActive(false);
}

// #27: saved streams that aren't loaded are listed with the reason too
void testStreamsNotLoadedSayWhy() {
    std::cout << "#27: saved streams that aren't loaded say why" << std::endl;
    const std::string path = useEmptyConfig("notloadedreason");
    const auto rx = [](const char* name, const char* group, int port) {
        SDPSession sdp = makeRxSDP(group, testPort(port), 2);
        sdp.sessionName = name;
        return sdp;
    };
    SDPSession otherRate = rx("Other rate", "239.69.110.224", 26978);
    otherRate.sampleRate = 96000;
    otherRate.framecount = framesPerPacket(otherRate);
    ChannelMapping running = makeMapping(2, 0);
    running.streamName = "Running";
    const ChannelMapping clashing = makeMapping(2, 1);
    const ChannelMapping off = makeMapping(2, 10);
    const ChannelMapping at96 = makeMapping(2, 20);
    const ChannelMapping unreadable = makeMapping(2, 30);
    const std::string port = std::to_string(testPort(26980));
    writeStreamsFile(path, {savedEntry(rx("Running", "239.69.110.222", 26974), running, true),
                            savedEntry(rx("Clashing", "239.69.110.223", 26976), clashing, true),
                            savedEntry(rx("Off", "239.69.110.226", 26982), off, false),
                            savedEntry(otherRate, at96, true),
                            replaced(savedEntry(rx("Unreadable", "239.69.110.225", 26980), unreadable, true),
                                     "\"port\": " + port, "\"port\": \"" + port + "\"")});
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.loadSavedStreams();
    CHECK(manager.getStreamCount() == 1 && manager.listStreams().size() == 5, "one stream runs and all five are listed");

    const auto expect = [&](const ChannelMapping& mapping, const std::string& reason) {
        CHECK(reasonOf(manager, mapping.streamID) == reason,
              "'" << reasonOf(manager, mapping.streamID) << "' instead of '" << reason << "'");
    };
    expect(running, "(none)");
    expect(clashing, "'Running' was using its input channel 2 when it was loaded");
    expect(off, "Turned off in streams.json");
    expect(at96, "Sample rate mismatch: stream=96000 Hz, device=48000 Hz");
    expect(unreadable, "Its entry in streams.json can't be read: a field is missing, has the wrong type or doesn't fit");
    const auto readable = [&](const ChannelMapping& mapping) {
        const auto stream = listed(manager, mapping.streamID);
        return stream && stream->readable;
    };
    CHECK(readable(running) && readable(off) && !readable(unreadable), "only the last one is listed as unreadable");

    // At another rate that it doesn't have either, it names the new one
    CHECK(manager.removeStream(running.streamID) && manager.setDeviceSampleRate(44100), "the device changes its rate");
    expect(at96, "Sample rate mismatch: stream=96000 Hz, device=44100 Hz");
}

// Runs `body` on its own thread, and ends the test program with a failure if
// it isn't done in time: a deadlocked thread can't be joined.
template<typename Body>
void mustFinish(const char* what, Body body) {
    std::promise<void> done;
    auto finished = done.get_future();
    std::thread thread([&] {
        body();
        done.set_value();
    });
    if (finished.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        std::cerr << "  FAIL: " << what << " did not finish: a deadlock" << std::endl;
        std::_Exit(1);
    }
    thread.join();
}

// #159: the added, removed and status callbacks ran with the streams lock
// held, so one that asked the manager anything waited for itself forever
void testStreamCallbacksMayUseTheManager() {
    std::cout << "#159: stream callbacks may query and change the streams" << std::endl;
    useEmptyConfig("callbacks");
    NetworkMonitor::Config network;
    network.interval = std::chrono::milliseconds(30);
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap(), network);

    std::mutex eventsMutex;
    std::vector<std::string> events;  // each with the number of streams the callback saw
    const auto record = [&](const std::string& what) {
        const std::string event = what + " " + std::to_string(manager.getActiveStreams().size()) + "/" +
                                  std::to_string(manager.getStreamCount());
        std::lock_guard<std::mutex> lock(eventsMutex);
        events.push_back(event);
    };
    const auto expect = [&](const std::vector<std::string>& expected, const char* what) {
        TestWait::waitUntil([&] {
            std::lock_guard<std::mutex> lock(eventsMutex);
            return events.size() >= expected.size();
        });
        std::lock_guard<std::mutex> lock(eventsMutex);
        std::string got;
        for (const auto& event : events) got += "[" + event + "]";
        CHECK(events == expected, what << " (got " << got << ")");
        events.clear();
    };
    const auto rx = [](const char* name, const char* group, int port) {
        SDPSession sdp = makeRxSDP(group, testPort(port), 2);
        sdp.sessionName = name;
        return sdp;
    };

    mustFinish("a stream callback that uses the manager", [&] {
        // Adding One adds Two from the callback: that is reported after the
        // callback returns, not inside it
        manager.setStreamAddedCallback([&](const StreamInfo& info) {
            record("added " + info.name);
            if (info.name == "One") {
                CHECK(!manager.addStream(rx("Two", "239.69.110.207", 26914), makeMapping(2, 2)).isNull(),
                      "a callback can add a stream");
                record("still in One");
            }
        });
        manager.setStreamRemovedCallback([&](const StreamInfo& info) { record("removed " + info.name); });
        manager.setStreamStatusCallback([&](const StreamInfo& info) {
            record(info.name + (info.isActive ? " active" : " inactive"));
        });

        const StreamID one = manager.addStream(rx("One", "239.69.110.206", 26912), makeMapping(2, 0));
        CHECK(!one.isNull(), "the stream is added");
        expect({"added One 1/1", "still in One 2/2", "added Two 2/2"}, "adds are reported in order");

        CHECK(manager.updateMapping(one, makeMapping(2, 8)), "the stream moves");
        expect({"One active 2/2"}, "a move is reported");
        CHECK(manager.removeStream(one), "the stream is removed");
        expect({"removed One 1/1"}, "a removal is reported");

        // From setIOActive(), then from the retry on the monitor's thread
        std::vector<std::unique_ptr<TimestampedAudioBuffer>> blockers;
        for (size_t i = 0; i < RxRouting::kMaxRoutes; ++i) {
            blockers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 256));
            CHECK(harness.routing.publish(blockers.back().get(), 100), "a blocking route is published");
        }
        manager.setIOActive(true);
        expect({"Two inactive 0/1"}, "a failed start is reported");
        for (const auto& blocker : blockers) harness.routing.unpublish(blocker.get());
        expect({"Two active 1/1"}, "a retry that works is reported");
        manager.setIOActive(false);

        // An exception ends neither the call nor the reports after it
        manager.setStreamAddedCallback([&](const StreamInfo& info) {
            record("added " + info.name);
            throw std::runtime_error("from a test callback");
        });
        CHECK(!manager.createTxStream("Three", "239.69.110.208", testPort(26916), 2, makeMapping(2, 0), kHostOnly)
                   .isNull(), "a stream is added although its callback throws");
        expect({"added Three 2/2"}, "and is reported");

        manager.removeAllStreams();
        // The monitor's thread can be the one that reports them, after the call returns
        TestWait::waitUntil([&] {
            std::lock_guard<std::mutex> lock(eventsMutex);
            return events.size() >= 2;
        });
        std::lock_guard<std::mutex> lock(eventsMutex);
        std::sort(events.begin(), events.end());  // removed in the order of their random IDs
        std::string got;
        for (const auto& event : events) got += "[" + event + "]";
        CHECK(events == (std::vector<std::string>{"removed Three 0/0", "removed Two 0/0"}),
              "each stream is reported removed, once all are gone (got " << got << ")");
    });
}

// #159: a callback replaced while it runs keeps what it holds until it
// returns, and a change made meanwhile is reported after it, not beside it
void testStreamCallbackReplacedWhileItRuns() {
    std::cout << "#159: a stream callback can be replaced while it runs, and events stay in order" << std::endl;
    useEmptyConfig("callbackreplaced");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    std::mutex eventsMutex;
    std::vector<std::string> events;
    const auto record = [&](const std::string& what) {
        std::lock_guard<std::mutex> lock(eventsMutex);
        events.push_back(what);
    };
    std::atomic<bool> isRunning{false};
    std::atomic<bool> mayReturn{false};
    auto held = std::make_shared<std::string>("held by the callback");
    const std::weak_ptr<std::string> alive = held;
    manager.setStreamAddedCallback([&, held](const StreamInfo&) {
        isRunning = true;
        TestWait::waitUntil([&] { return mayReturn.load(); }, std::chrono::seconds(20));
        record("added, " + *held);
    });
    held.reset();
    manager.setStreamRemovedCallback([&](const StreamInfo&) { record("removed"); });

    mustFinish("replacing a running callback", [&] {
        std::thread adder([&] {
            CHECK(!manager.addStream(makeRxSDP("239.69.110.209", testPort(26918), 2), makeMapping(2, 0)).isNull(),
                  "the stream is added");
        });
        const bool started = TestWait::waitUntil([&] { return isRunning.load(); });
        manager.setStreamAddedCallback([&](const StreamInfo&) { record("added, new callback"); });
        const bool isHeld = !alive.expired();
        const auto streams = manager.getActiveStreams();
        const bool removed = streams.size() == 1 && manager.removeStream(streams[0].id);
        size_t early = 0;
        {
            std::lock_guard<std::mutex> lock(eventsMutex);
            early = events.size();
        }
        mayReturn = true;
        adder.join();
        CHECK(started, "the callback runs");
        CHECK(isHeld, "a replaced callback keeps what it holds while it runs");
        CHECK(removed, "another thread can remove the stream meanwhile");
        CHECK(early == 0, "the removal is not reported before the add is");
        CHECK(events == (std::vector<std::string>{"added, held by the callback", "removed"}),
              "both are reported in order (" << events.size() << " events)");
        CHECK(alive.expired(), "and the old callback is gone once it has returned");

        events.clear();
        manager.setStreamAddedCallback(nullptr);
        CHECK(!manager.addStream(makeRxSDP("239.69.110.209", testPort(26918), 2), makeMapping(2, 0)).isNull(),
              "the stream is added again");
        CHECK(events.empty(), "a cleared callback is not called");
    });
}

// #159: removeAllStreams() was the one change that wasn't saved, so the
// streams were back at the next start
void testRemoveAllStreamsIsSaved() {
    std::cout << "#159: streams removed by removeAllStreams() stay gone after a reload" << std::endl;
    const std::string path = useEmptyConfig("removeall");
    const ChannelMapping parked = makeMapping(2, 8);
    writeStreamsFile(path, {savedEntry(makeRxSDP("239.69.110.210", testPort(26920), 2), makeMapping(2, 0), true),
                            savedEntry(makeRxSDP("239.69.110.211", testPort(26922), 2), makeMapping(2, 2), true),
                            savedEntry(makeRxSDP("239.69.110.212", testPort(26924), 2), parked, false)});
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 2, "two streams run");
    }
    CHECK(savedEntries(path).size() == 3, "the manager going away removes nothing from the file");
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 2, "both run again");
        manager.removeAllStreams();
    }
    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(!reloaded.loadSavedStreams() && reloaded.getStreamCount() == 0, "removed streams should not come back");
    const auto kept = reloaded.getStreamsNotLoaded();
    CHECK(kept.size() == 1 && kept[0].id == parked.streamID, "the disabled stream stays in the file");
}

// #158: a stream's connection state and statistics come from its receiver
// or transmitter, not fixed values
void testStreamInfoReportsLiveConnectionAndStatistics() {
    std::cout << "#158: stream info reports live connection and statistics" << std::endl;
    useEmptyConfig("liveinfo");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    const StreamID tx = manager.createTxStream("Live TX", "239.69.110.205", testPort(26910), 2, makeMapping(2, 0),
                                               StreamManager::TxOptions{"lo0", 0});
    CHECK(!tx.isNull(), "a TX stream on lo0 should be created");
    const StreamID rx = manager.addStream(makeRxSDP("239.69.110.205", testPort(26910), 2), makeMapping(2, 0), "lo0");
    CHECK(!rx.isNull(), "an RX stream on lo0 should be added");
    CHECK(manager.getStreamInfo(rx) && !manager.getStreamInfo(rx)->isConnected,
          "the receiver is not connected before IO starts");

    manager.setIOActive(true);
    CHECK(TestWait::waitUntil([&] {
              const auto info = manager.getStreamInfo(rx);
              return info && info->isConnected && info->stats.packetsReceived > 0;
          }),
          "the receiver hearing the TX is connected and counts its packets");
    const auto txInfo = manager.getStreamInfo(tx);
    CHECK(txInfo && txInfo->isConnected && txInfo->stats.packetsSent > 0 && txInfo->stats.bytesSent > 0,
          "the running transmitter is connected and counts what it sent");
    manager.setIOActive(false);
}

// #76: saved streams that aren't running can be listed and removed, and
// re-adding one that failed to start replaces it rather than doubling it.
void testStreamsNotLoadedCanBeListedAndRemoved() {
    std::cout << "#76: streams not loaded are listed, removable, and replaced when re-added" << std::endl;
    const std::string path = useEmptyConfig("notloaded");
    SDPSession running = makeRxSDP("239.69.99.70", testPort(25100), 2);
    running.sessionName = "Running";
    SDPSession disabled = makeRxSDP("239.69.99.71", testPort(25101), 2);
    disabled.sessionName = "Disabled";
    SDPSession failed = makeRxSDP("239.69.99.72", testPort(25102), 2);
    failed.sessionName = "Failed";
    const ChannelMapping disabledMapping = makeMapping(2, 10);
    const ChannelMapping failedMapping = makeMapping(2, 0);  // clashes with Running
    std::string unreadable = savedEntry(makeRxSDP("239.69.99.73", 25103, 2), makeMapping(2, 20), true);
    unreadable = replaced(unreadable, "\"port\": 25103", "\"port\": \"25103\"");
    writeStreamsFile(path, {savedEntry(running, makeMapping(2, 0), true), savedEntry(disabled, disabledMapping, false),
                            savedEntry(failed, failedMapping, true), unreadable});

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "only Running should load");

    const auto notLoaded = manager.getStreamsNotLoaded();
    CHECK(notLoaded.size() == 3, "three saved streams aren't running (got " << notLoaded.size() << ")");
    const auto find = [&](const std::string& name) -> const StreamManager::SavedStreamInfo* {
        for (const auto& s : notLoaded) if (s.name == name) return &s;
        return nullptr;
    };
    const auto* d = find("Disabled");
    CHECK(d && !d->enabled && d->readable && d->id == disabledMapping.streamID &&
              d->direction == StreamManager::Direction::Receive && d->deviceChannelStart == 10 && d->deviceChannelCount == 2,
          "the disabled stream is listed with its ID, direction and channels");
    const auto* f = find("Failed");
    CHECK(f && f->enabled && f->readable && f->id == failedMapping.streamID, "the stream that failed to load is listed, enabled");
    size_t unreadableCount = 0;
    for (const auto& s : notLoaded) if (!s.readable) ++unreadableCount;
    CHECK(unreadableCount == 1, "the unreadable entry is listed as unreadable");

    // Removing a disabled stream takes it out of the file
    CHECK(manager.removeStream(disabledMapping.streamID), "a disabled stream can be removed");
    CHECK(readText(path).find("\"Disabled\"") == std::string::npos, "and is gone from streams.json");
    CHECK(manager.getStreamsNotLoaded().size() == 2, "and from the list");
    CHECK(!manager.removeStream(disabledMapping.streamID), "removing it again finds nothing");

    // Re-adding the failed stream (same group, port, direction) replaces its saved copy
    SDPSession again = failed;
    const StreamID againID = manager.addStream(again, makeMapping(2, 4));
    CHECK(!againID.isNull(), "the failed stream can be added again on free channels");
    size_t failedEntries = 0;
    for (const auto& entry : savedEntries(path)) {
        if (entry.config && entry.config->sdp.sessionName == "Failed") ++failedEntries;
    }
    CHECK(failedEntries == 1, "streams.json should hold it once (holds " << failedEntries << ")");
    CHECK(readText(path).find("\"25103\"") != std::string::npos, "the unreadable entry is still kept");
}

// ---------------------------------------------------------------------------
// #176: two streams in one direction on one group:port are refused; a TX to
// an RX stream's group is allowed (with a warning). Saved streams that aren't
// running count, but a disabled one never stops an enabled one loading.
// ---------------------------------------------------------------------------
void testDuplicateGroupIsRejected() {
    std::cout << "#176: duplicate multicast group:port is rejected" << std::endl;
    const std::string path = useEmptyConfig("dupgroup");
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    {
        StreamManager manager(harness.context(), txContext, testSap());
        CHECK(!manager.addStream(makeRxSDP("239.69.99.80", testPort(25110), 2), makeMapping(2, 0)).isNull(),
              "the first RX stream should be added");
        CHECK(manager.addStream(makeRxSDP("239.69.99.80", testPort(25110), 2), makeMapping(2, 2)).isNull(),
              "a second RX stream on the same group:port should be refused");
        CHECK(!manager.addStream(makeRxSDP("239.69.99.80", testPort(25112), 2), makeMapping(2, 4)).isNull(),
              "an RX stream on the same group but another port should be added");

        CHECK(!manager.createTxStream("TX A", "239.69.99.81", testPort(25114), 2, makeMapping(2, 0), kHostOnly).isNull(),
              "the first TX stream should be created");
        CHECK(manager.createTxStream("TX B", "239.69.99.81", testPort(25114), 2, makeMapping(2, 2), kHostOnly).isNull(),
              "a second TX stream to the same group:port should be refused");
        CHECK(!manager.createTxStream("TX C", "239.69.99.80", testPort(25110), 2, makeMapping(2, 4), kHostOnly).isNull(),
              "a TX stream to an RX stream's group:port should be allowed");
        CHECK(manager.getStreamCount() == 4, "four streams should run (got " << manager.getStreamCount() << ")");
        manager.removeAllStreams();
    }

    // A disabled saved stream holds its group:port against new streams, but
    // not against an enabled one later in the file
    SDPSession disabled = makeRxSDP("239.69.99.82", testPort(25116), 2);
    disabled.sessionName = "Disabled";
    SDPSession enabled = makeRxSDP("239.69.99.82", testPort(25116), 2);
    enabled.sessionName = "Enabled";
    SDPSession parked = makeRxSDP("239.69.99.83", testPort(25118), 2);
    parked.sessionName = "Parked";
    writeStreamsFile(path, {savedEntry(disabled, makeMapping(2, 0), false), savedEntry(enabled, makeMapping(2, 2), true),
                            savedEntry(parked, makeMapping(2, 4), false)});
    StreamManager reloaded(harness.context(), txContext, testSap());
    CHECK(reloaded.loadSavedStreams() && reloaded.getStreamCount() == 1,
          "the enabled stream should load despite a disabled one on its group:port");
    CHECK(reloaded.addStream(makeRxSDP("239.69.99.83", testPort(25118), 2), makeMapping(2, 8)).isNull(),
          "an RX stream on a disabled saved stream's group:port should be refused");
    reloaded.removeAllStreams();
}

void testStreamAddressesAreParsed() {
    std::cout << "#106: any multicast group or unicast address is accepted, malformed ones refused" << std::endl;
    useEmptyConfig("addresses");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    for (const char* good : {"239.69.1.1", "224.0.1.129", "232.1.2.3", "192.168.1.20", "10.0.0.9", "127.0.0.1"}) {
        std::string error;
        CHECK(manager.canAddStream(makeRxSDP(good, testPort(25130), 2), &error), good << " should be accepted (" << error << ")");
    }
    for (const char* bad : {"239.1.1.300", "239.1", "239.1.1.1.1", "239.1.1.1 ", "0x7f.0.0.1", "abc", "0.0.0.0",
                            "255.255.255.255", "240.0.0.1", "::1"}) {
        std::string error;
        CHECK(!manager.canAddStream(makeRxSDP(bad, testPort(25130), 2), &error), "'" << bad << "' should be refused");
        CHECK(error.find("Invalid IP address") != std::string::npos, "with an error naming the address (" << error << ")");
    }

    // A unicast stream needs no group join: a TX stream to this host reaches a unicast receiver
    RTP::RTPSocket capture;
    CHECK(capture.openReceiver("127.0.0.1", testPort(25132)), "a unicast receive socket should open");
    const StreamID tx = manager.createTxStream("Unicast TX", "127.0.0.1", testPort(25132), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!tx.isNull(), "a unicast TX stream should be created");
    std::vector<uint8_t> buffer(2048);
    size_t received = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (received == 0 && std::chrono::steady_clock::now() < until) {
        RTP::RTPPacket packet;
        if (capture.receive(packet, buffer.data(), buffer.size()) > 0) ++received;
    }
    CHECK(received > 0, "packets sent to 127.0.0.1 should arrive on the unicast socket");
    manager.removeAllStreams();
    capture.close();
}

// A send stream at `rate` with `channels` channels, as createTxStream() builds it
SDPSession txSdpAt(uint32_t rate, uint16_t channels) {
    SDPSession sdp = makeRxSDP("239.69.99.160", testPort(25320), channels);
    sdp.sessionName = "Wide TX";
    sdp.direction = "sendonly";
    sdp.sampleRate = rate;
    sdp.ptime = standardPacketTimeMs(rate);
    sdp.framecount = framesPerPacket(sdp);
    return sdp;
}

void testSendStreamsMustFitOnePacket() {
    std::cout << "#100: a send stream whose packets don't fit in one network packet is refused" << std::endl;
    useEmptyConfig("txpacketsize");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    // L24, 1 ms packets: frames x channels x 3 bytes may be at most 1440.
    // Below 88.2 kHz the 8-channel send limit (#171) comes first.
    const std::pair<uint32_t, uint16_t> limits[] = {{44100, 10}, {48000, 10},  {88200, 5},  {96000, 5},
                                                    {176400, 2}, {192000, 2},  {352800, 1}, {384000, 1}};
    for (const auto& [rate, most] : limits) {
        CHECK(manager.setDeviceSampleRate(rate), "the device should take " << rate << " Hz");
        std::string error;
        const uint16_t accepted = std::min(most, kMaxSendStreamChannels);
        CHECK(manager.canAddStream(txSdpAt(rate, accepted), &error),
              accepted << " channels at " << rate << " Hz should be accepted (" << error << ")");
        error.clear();
        CHECK(!manager.canAddStream(txSdpAt(rate, most + 1), &error) &&
                  error.find("The most is " + std::to_string(most) + ".") != std::string::npos,
              most + 1 << " channels at " << rate << " Hz should be refused (" << error << ")");
    }

    CHECK(manager.setDeviceSampleRate(44100), "the device should take 44.1 kHz");
    CHECK(manager.getAddStreamError(txSdpAt(44100, 11)).find("at 44.1 kHz") != std::string::npos,
          "44.1 kHz is written as such (" << manager.getAddStreamError(txSdpAt(44100, 11)) << ")");
    // AES67's packet at 44.1 kHz is 48 frames, 1.09 ms in its a=ptime (#509)
    const StreamID cd = manager.createTxStream("CD TX", "239.69.99.160", testPort(25320), 2, makeMapping(2, 0), kHostOnly);
    const auto cdInfo = manager.getStreamInfo(cd);
    CHECK(cdInfo && cdInfo->framecount == 48 && cdInfo->ptime == 1090, "a new 44.1 kHz send stream has 48-frame packets");
    CHECK(cdInfo && cdInfo->multicast.ttl == kHostOnly.ttl, "and the TTL it was created with");
    CHECK(cdInfo && cdInfo->source.port == testPort(25320) && cdInfo->source.ip.empty(),
          "and its source port, with no source address");
    CHECK(cdInfo && cdInfo->ptp.domain == 0 && cdInfo->description.empty() && cdInfo->isConnected,
          "and PTP domain 0 and no description, and it is connected while it runs");
    CHECK(manager.removeStream(cd), "and is removed");

    CHECK(manager.setDeviceSampleRate(48000), "back to 48 kHz");
    CHECK(manager.getAddStreamError(txSdpAt(48000, 16)) ==
              "16 channels don't fit in one packet at 48 kHz. The most is 10. Use two or more send streams. "
              "Streams of 8 channels work with every AES67 receiver.",
          "the error names the channels, the rate and the limit (" << manager.getAddStreamError(txSdpAt(48000, 16))
                                                                   << ")");
    CHECK(manager.setDeviceSampleRate(96000), "the device should take 96 kHz");
    CHECK(manager.getAddStreamError(txSdpAt(96000, 6)) ==
              "6 channels don't fit in one packet at 96 kHz. The most is 5. Use two or more send streams, "
              "or packets of 0.25 ms (\"ptime\": 0.25).",
          "a 96 kHz refusal doesn't suggest 8-channel streams (" << manager.getAddStreamError(txSdpAt(96000, 6))
                                                                << ")");
    // The limits above are for 1 ms packets: shorter ones carry more (#540)
    CHECK(manager.setDeviceSampleRate(192000), "the device should take 192 kHz");
    SDPSession shortPackets = txSdpAt(192000, 8);
    shortPackets.ptime = 0.25;
    shortPackets.framecount = framesPerPacket(shortPackets);
    std::string shortError;
    CHECK(manager.canAddStream(shortPackets, &shortError),
          "8 channels at 192 kHz in 0.25 ms packets should be accepted (" << shortError << ")");
    CHECK(manager.setDeviceSampleRate(48000), "back to 48 kHz");
    CHECK(manager.getAddStreamError(txSdpAt(48000, 129)).find("Invalid channel count") != std::string::npos,
          "over 128 channels is a channel count error first (" << manager.getAddStreamError(txSdpAt(48000, 129))
                                                              << ")");
    CHECK(manager.createTxStream("Wide TX", "239.69.99.160", testPort(25320), 11, makeMapping(11, 0), kHostOnly)
              .isNull(),
          "createTxStream should refuse 11 channels at 48 kHz");
    CHECK(manager.getStreamCount() == 0, "nothing was added");
}

void testReceiveStreamsMustFitThePayloadLimit() {
    std::cout << "#100: a receive stream whose packets the receiver would drop is refused" << std::endl;
    useEmptyConfig("rxpacketsize");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    // frames x channels x bytes per sample may be at most kMaxReceivePayloadBytes (1500)
    struct Case {
        const char* encoding;
        double ptime;
        uint16_t most;
    };
    const Case cases[] = {
        {"L24", 0.25, 41},   // 12 frames x 3 bytes = 36 bytes a channel
        {"L16", 0.125, 125}, // 6 frames x 2 bytes = 12 bytes a channel
        {"L24", 1.0, 10},    // 48 frames x 3 bytes = 144 bytes a channel
        {"L16", 1.0, 15},    // 48 frames x 2 bytes = 96 bytes a channel
    };
    for (const auto& c : cases) {
        SDPSession sdp = makeRxSDP("239.69.99.161", testPort(25322), c.most);
        sdp.encoding = c.encoding;
        sdp.payloadType = 97;
        sdp.ptime = c.ptime;
        sdp.framecount = framesPerPacket(sdp);
        std::string error;
        CHECK(manager.canAddStream(sdp, &error),
              c.most << " channels of " << c.encoding << " in " << c.ptime << " ms packets should be accepted (" << error
                     << ")");
        sdp.numChannels = static_cast<uint16_t>(c.most + 1);
        error.clear();
        CHECK(!manager.canAddStream(sdp, &error) &&
                  error.find("at most " + std::to_string(kMaxReceivePayloadBytes)) != std::string::npos &&
                  error.find("The most is " + std::to_string(c.most) + ".") != std::string::npos,
              c.most + 1 << " channels of " << c.encoding << " in " << c.ptime << " ms packets should be refused ("
                         << error << ")");
    }

    // 1 ms at 44.1 kHz is 44 or 45 frames: the 45-frame packets must fit too
    CHECK(manager.setDeviceSampleRate(44100), "the device should take 44.1 kHz");
    SDPSession odd = makeRxSDP("239.69.99.161", testPort(25322), 16);
    odd.encoding = "L16";
    odd.payloadType = 97;
    odd.sampleRate = 44100;
    odd.framecount = framesPerPacket(odd);
    std::string oddError;
    CHECK(manager.canAddStream(odd, &oddError), "16 channels of L16 at 44.1 kHz should be accepted (" << oddError << ")");
    odd.numChannels = 17;
    oddError.clear();
    CHECK(!manager.canAddStream(odd, &oddError) &&
              oddError == "17 channels don't fit in one packet at 44.1 kHz. Its packets carry 1530 bytes of audio "
                          "and the driver receives at most 1500. The most is 16.",
          "17 channels of L16 at 44.1 kHz should be refused on the 45-frame packet (" << oddError << ")");
    CHECK(manager.setDeviceSampleRate(48000), "back to 48 kHz");

    SDPSession wide = makeRxSDP("239.69.99.161", testPort(25322), 11);
    CHECK(manager.addStream(wide, makeMapping(11, 0)).isNull(), "addStream should refuse 11 channels of L24 at 1 ms");
    CHECK(manager.getStreamCount() == 0, "nothing was added");
}

void testSavedWideSendStreamIsNotLoaded() {
    std::cout << "#100: a saved send stream too wide for one packet is listed as not loaded, with the reason"
              << std::endl;
    const std::string path = useEmptyConfig("savedwide");
    SDPSession wide = txSdpAt(48000, 16);
    wide.sessionName = "Saved wide";
    wide.ttl = 0;
    writeStreamsFile(path, {savedEntry(wide, makeMapping(16, 0), true)});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(!manager.loadSavedStreams() && manager.getStreamCount() == 0, "the wide stream should not load");
    const auto notLoaded = manager.getStreamsNotLoaded();
    CHECK(notLoaded.size() == 1 && notLoaded[0].name == "Saved wide" &&
              notLoaded[0].reason == manager.getAddStreamError(wide) &&
              notLoaded[0].reason.find("The most is 10.") != std::string::npos,
          "it is listed with the reason it was refused ("
              << (notLoaded.empty() ? std::string("none") : notLoaded[0].reason) << ")");
}

// #101: saved streams at another rate than the device's default 48 kHz. With
// none at 48 kHz the device starts at the first one's rate, and changing the
// rate loads those at the new one.
void testSavedStreamsAtAnotherRateLoad() {
    std::cout << "#101: saved streams that aren't 48 kHz load at their rate" << std::endl;
    const std::string path = useEmptyConfig("otherrate");
    const auto rxAt = [](const char* name, const char* group, uint16_t port, uint32_t rate) {
        SDPSession sdp = makeRxSDP(group, port, 2);
        sdp.sessionName = name;
        sdp.sampleRate = rate;
        sdp.framecount = framesPerPacket(sdp);
        return sdp;
    };
    const ChannelMapping at96 = makeMapping(2, 0);
    const ChannelMapping at44 = makeMapping(2, 2);
    writeStreamsFile(path, {savedEntry(rxAt("At 96k", "239.69.99.240", testPort(25420), 96000), at96, true),
                            savedEntry(rxAt("At 44.1k", "239.69.99.241", testPort(25421), 44100), at44, true)});

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    StreamManager& manager = *device->GetStreamManager();
    CHECK(device->GetNominalSampleRate() == 96000.0 && device->GetSampleRate() == 96000.0 &&
              manager.getDeviceSampleRate() == 96000.0 &&
              device->GetInputStream()->GetPhysicalFormat().mSampleRate == 96000.0,
          "the device starts at the first saved stream's rate, 96 kHz (got " << device->GetNominalSampleRate() << ")");
    const auto notLoaded = manager.getStreamsNotLoaded();
    CHECK(manager.getStreamCount() == 1 && manager.getMapping(at96.streamID) && notLoaded.size() == 1 &&
              notLoaded[0].name == "At 44.1k",
          "the 96 kHz stream runs and the 44.1 kHz one waits (" << manager.getStreamCount() << " running)");

    device->SetNominalSampleRateAsync(44100.0);
    CHECK(device->GetNominalSampleRate() == 96000.0, "44.1 kHz is refused while the 96 kHz stream runs");

    CHECK(manager.removeStream(at96.streamID), "the 96 kHz stream is removed");
    device->SetNominalSampleRateAsync(44100.0);
    CHECK(device->GetNominalSampleRate() == 44100.0, "then the device takes 44.1 kHz");
    CHECK(manager.getStreamCount() == 1 && manager.getMapping(at44.streamID) && manager.getStreamsNotLoaded().empty(),
          "and the 44.1 kHz stream loads (" << manager.getStreamCount() << " running, "
                                            << manager.getStreamsNotLoaded().size() << " not loaded)");
}

// The device tells Core Audio on a thread of its own (#529)
void waitForNotices(const AES67Device& device) {
    CHECK(TestWait::waitUntil([&] { return AES67DeviceTestAccess::noticesSent(device); }),
          "Core Audio should be told of the changes");
}

// Stands in for the HAL: reads the device's rates each time it is told they
// changed, from inside the notification. That deadlocks if the stream
// manager still holds its lock.
struct RatesHost {
    static inline const AES67Device* device = nullptr;
    static inline std::vector<size_t> ratesOffered;  // per notification

    static OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID object, UInt32 count,
                                      const AudioObjectPropertyAddress* addresses) {
        for (UInt32 i = 0; i < count; ++i) {
            if (object == device->GetID() &&
                addresses[i].mSelector == kAudioDevicePropertyAvailableNominalSampleRates) {
                ratesOffered.push_back(device->GetAvailableSampleRates().size());
            }
        }
        return kAudioHardwareNoError;
    }
};

// #105: the rates offered depend on the streams, so Core Audio is told when
// adding or removing one changes them, and only then.
void testAvailableRatesChangeIsNotified() {
    std::cout << "#105: Core Audio is told when the available sample rates change" << std::endl;
    const std::string path = useEmptyConfig("ratesnotified");
    const ChannelMapping at48 = makeMapping(2, 0);
    SDPSession sdp96 = makeRxSDP("239.69.99.243", testPort(25431), 2);
    sdp96.sampleRate = 96000;
    sdp96.framecount = framesPerPacket(sdp96);
    writeStreamsFile(path, {savedEntry(makeRxSDP("239.69.99.242", testPort(25430), 2), at48, true),
                            savedEntry(sdp96, makeMapping(2, 2), true)});

    AudioServerPlugInHostInterface host{};
    host.PropertiesChanged = &RatesHost::propertiesChanged;
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    RatesHost::device = device.get();
    RatesHost::ratesOffered.clear();
    context->Host = &host;

    StreamManager& manager = *device->GetStreamManager();
    const size_t all = AES67Device::kSupportedSampleRates.size();
    using Offered = std::vector<size_t>;
    const auto expect = [&device](const Offered& expected, const char* what) {
        if (device) waitForNotices(*device);
        CHECK(RatesHost::ratesOffered == expected, what << " (" << RatesHost::ratesOffered.size() << " notifications)");
        RatesHost::ratesOffered.clear();
    };

    const StreamID second = manager.addStream(makeRxSDP("239.69.99.244", testPort(25432), 2), makeMapping(2, 4));
    CHECK(!second.isNull(), "a second 48 kHz stream is added");
    CHECK(manager.removeStream(second), "and removed");
    expect({}, "no notification while another stream keeps the rate at 48 kHz");

    CHECK(manager.removeStream(at48.streamID), "the last running stream is removed");
    expect({all}, "removing the last stream is notified once, with every rate offered");

    device->SetNominalSampleRateAsync(96000.0);
    CHECK(manager.getStreamCount() == 1, "the saved 96 kHz stream loads at 96 kHz");
    expect({1}, "a saved stream loaded by a rate change is notified once, with one rate offered");

    manager.removeAllStreams();
    expect({all}, "removing all streams is notified once, with every rate offered");

    CHECK(!manager.createTxStream("Rates TX", "239.69.99.245", testPort(25433), 2, makeMapping(2, 0), kHostOnly).isNull(),
          "a send stream is added");
    expect({1}, "adding the first stream is notified once, with one rate offered");

    device.reset();
    expect({}, "no notification while the device is destroyed");
    context->Host = nullptr;
}

// #169: latencyMs in streams.json sets the receive latency, at any rate, and
// Core Audio is told it. The output reports the longest send packet.
void testDeviceLatencySetting() {
    std::cout << "#169: the device's latency comes from streams.json and is reported" << std::endl;
    const auto writeWithLatency = [](const std::string& path, const std::string& ms,
                                     const std::vector<std::string>& entries) {
        writeStreamsFile(path, entries);
        const std::string text = readText(path);
        std::ofstream(path) << "{\"latencyMs\": " << ms << ", " << text.substr(1);
    };
    const auto makeDevice = [] {
        auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        device->Initialize();
        return device;
    };
    const struct {
        const char* ms;
        UInt32 at48, at96;
    } cases[] = {{"2", 96, 192}, {"4.5", 216, 432}, {"20", 960, 1920}, {"0.5", 384, 768}, {"500", 384, 768}};
    for (const auto& c : cases) {
        writeWithLatency(useEmptyConfig("latency"), c.ms, {});
        const auto device = makeDevice();
        CHECK(device->GetInputStream()->GetLatency() == c.at48 &&
                  device->GetRTInterface()->linkOffsetFrames() == c.at48,
              c.ms << " ms should be " << c.at48 << " frames at 48 kHz (reports "
                   << device->GetInputStream()->GetLatency() << ", plays "
                   << device->GetRTInterface()->linkOffsetFrames() << " behind)");
        CHECK(device->GetOutputStream()->GetLatency() == 0, "with no send stream the output has no latency");
        device->SetNominalSampleRateAsync(96000.0);
        CHECK(device->GetInputStream()->GetLatency() == c.at96 &&
                  device->GetRTInterface()->linkOffsetFrames() == c.at96,
              c.ms << " ms should be " << c.at96 << " frames at 96 kHz");
    }

    // Send streams with 1 ms and 0.125 ms packets at 48 kHz, and one at 96 kHz
    const auto txEntry = [](const char* group, uint16_t port, uint32_t rate, double ptime, const ChannelMapping& map) {
        SDPSession sdp = txSdpAt(rate, 2);
        sdp.sessionName = group;
        sdp.connectionAddress = group;
        sdp.port = port;
        sdp.ptime = ptime;
        sdp.framecount = framesPerPacket(sdp);
        return savedEntry(sdp, map, true);
    };
    const ChannelMapping longPackets = makeMapping(2, 0);
    const ChannelMapping shortPackets = makeMapping(2, 2);
    writeWithLatency(useEmptyConfig("latencytx"), "4",
                     {txEntry("239.69.99.165", testPort(25328), 48000, 1.0, longPackets),
                      txEntry("239.69.99.166", testPort(25330), 48000, 0.125, shortPackets),
                      txEntry("239.69.99.167", testPort(25332), 96000, 1.0, makeMapping(2, 4))});
    const auto device = makeDevice();
    CHECK(device->GetStreamManager()->getStreamCount() == 2, "the two 48 kHz streams load");
    CHECK(device->GetOutputStream()->GetLatency() == 48,
          "output latency should be the longest packet, 48 frames (got " << device->GetOutputStream()->GetLatency()
                                                                         << ")");
    CHECK(device->GetInputStream()->GetLatency() == 192, "4 ms of input latency");
    CHECK(device->GetStreamManager()->removeStream(longPackets.streamID) &&
              device->GetStreamManager()->removeStream(shortPackets.streamID),
          "the 48 kHz streams are removed");
    device->SetNominalSampleRateAsync(96000.0);
    CHECK(device->GetStreamManager()->getStreamCount() == 1 && device->GetOutputStream()->GetLatency() == 96,
          "after the change to 96 kHz, the packet of the stream loaded there (got "
              << device->GetOutputStream()->GetLatency() << ")");
    CHECK(device->GetInputStream()->GetLatency() == 384, "and still 4 ms of input latency, also after two saves");
}

// A channel's name as the HAL reads it ("" if the device has none).
std::string channelName(const AES67Device& device, AudioObjectPropertyScope scope, UInt32 channel) {
    const AudioObjectPropertyAddress address{kAudioObjectPropertyElementName, scope, channel};
    if (!device.HasProperty(device.GetID(), 0, &address)) return "";
    CFStringRef text = nullptr;
    UInt32 size = 0;
    if (device.GetPropertyData(device.GetID(), 0, &address, 0, nullptr, sizeof(text), &size, &text) != noErr || !text) {
        return "";
    }
    char buffer[256] = {};
    CFStringGetCString(text, buffer, sizeof(buffer), kCFStringEncodingUTF8);
    CFRelease(text);
    return buffer;
}

// Stands in for the HAL: reads each channel name it is told of, from inside
// the notification, which deadlocks if a lock is still held.
struct NamesHost {
    static inline const AES67Device* device = nullptr;
    static inline std::vector<std::string> told;

    static OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID object, UInt32 count,
                                      const AudioObjectPropertyAddress* addresses) {
        for (UInt32 i = 0; i < count; ++i) {
            const auto& address = addresses[i];
            if (object != device->GetID() || address.mSelector != kAudioObjectPropertyElementName) continue;
            told.push_back((address.mScope == kAudioObjectPropertyScopeInput ? "in " : "out ") +
                           std::to_string(address.mElement) + "=" + channelName(*device, address.mScope, address.mElement));
        }
        return kAudioHardwareNoError;
    }
};

// #172: channels are named after the streams that use them, and Core Audio is
// told of each name that changes, and only of those.
void testChannelNames() {
    std::cout << "#172: channels are named after their streams" << std::endl;
    const std::string path = useEmptyConfig("channelnames");
    const auto rxNamed = [](const char* name, const char* group, int port, uint16_t channels) {
        SDPSession sdp = makeRxSDP(group, testPort(port), channels);
        sdp.sessionName = name;
        return sdp;
    };
    const ChannelMapping saved = makeMapping(2, 0);
    writeStreamsFile(path, {savedEntry(rxNamed("Stage box", "239.69.99.248", 25436, 2), saved, true)});

    AudioServerPlugInHostInterface host{};
    host.PropertiesChanged = &NamesHost::propertiesChanged;
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    NamesHost::device = device.get();
    NamesHost::told.clear();
    context->Host = &host;

    constexpr auto kIn = kAudioObjectPropertyScopeInput;
    constexpr auto kOut = kAudioObjectPropertyScopeOutput;
    CHECK(channelName(*device, kIn, 1) == "Stage box 1" && channelName(*device, kIn, 2) == "Stage box 2",
          "a saved stream names its channels (got " << channelName(*device, kIn, 1) << ")");
    CHECK(channelName(*device, kIn, 3) == "3" && channelName(*device, kIn, 128) == "128" &&
              channelName(*device, kOut, 1) == "1",
          "free channels have their number");
    CHECK(channelName(*device, kIn, 0).empty() && channelName(*device, kIn, 129).empty() &&
              channelName(*device, kAudioObjectPropertyScopeGlobal, 1).empty(),
          "nothing else has a channel name");
    const AudioObjectPropertyAddress first{kAudioObjectPropertyElementName, kIn, 1};
    Boolean settable = true;
    UInt32 size = 0;
    CHECK(device->IsPropertySettable(device->GetID(), 0, &first, &settable) == noErr && !settable,
          "a channel name can't be set");
    CHECK(device->GetPropertyDataSize(device->GetID(), 0, &first, 0, nullptr, &size) == noErr &&
              size == sizeof(CFStringRef),
          "a channel name is a CFString");

    const auto expect = [&device](const std::vector<std::string>& expected, const char* what) {
        if (device) waitForNotices(*device);
        std::string got;
        for (const auto& name : NamesHost::told) got += "<" + name + ">";
        CHECK(NamesHost::told == expected, what << " (told " << got << ")");
        NamesHost::told.clear();
    };
    StreamManager& manager = *device->GetStreamManager();
    const StreamID mono = manager.addStream(rxNamed("Talkback", "239.69.99.249", 25437, 1), makeMapping(1, 4));
    CHECK(!mono.isNull(), "a 1-channel stream is added");
    expect({"in 5=Talkback"}, "a 1-channel stream's channel has its name alone");
    CHECK(manager.updateMapping(mono, makeMapping(1, 5)), "it is moved");
    expect({"in 5=5", "in 6=Talkback"}, "both channels are told when a stream moves");
    CHECK(!manager.createTxStream("Main", "239.69.99.250", testPort(25438), 2, makeMapping(2, 0), kHostOnly).isNull(),
          "a send stream is added");
    expect({"out 1=Main 1", "out 2=Main 2"}, "a send stream names outputs");
    CHECK(manager.removeStream(mono), "the 1-channel stream is removed");
    expect({"in 6=6"}, "its channel has its number again");

    // Names come from the network: none, and one that isn't UTF-8
    const StreamID unnamed = manager.addStream(rxNamed("-", "239.69.99.251", 25439, 1), makeMapping(1, 6));
    CHECK(!unnamed.isNull(), "a stream without a name is added");
    expect({}, "it leaves its channel's number");
    CHECK(!manager.addStream(rxNamed("B\xFChne", "239.69.99.252", 25440, 1), makeMapping(1, 7)).isNull(),
          "a stream with a Latin-1 name is added");
    CHECK(channelName(*device, kIn, 8) == "8", "a name that isn't UTF-8 leaves the number");

    waitForNotices(*device);
    NamesHost::told.clear();
    device.reset();
    expect({}, "nothing is told while the device is destroyed");
    context->Host = nullptr;
}

// #172: "deviceName" gives the device a name and a UID of its own; without it
// both stay what apps already know.
void testDeviceNameAndUID() {
    std::cout << "#172: the device's name and UID" << std::endl;
    const std::string path = useEmptyConfig("devicename");
    const struct {
        const char* text;
        const char* name;
        const char* uid;
    } cases[] = {
        {"{\"streams\": []}", "AES67 Device", "com.aes67.driver.device"},
        {"{\"deviceName\": \"Stage left Mac\", \"streams\": []}", "Stage left Mac",
         "com.aes67.driver.device.Stage left Mac"},
        {"{\"deviceName\": \"B\xFChne\", \"streams\": []}", "AES67 Device", "com.aes67.driver.device"},
    };
    for (const auto& c : cases) {
        std::ofstream(path) << c.text;
        const auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        CHECK(device->GetName() == c.name && device->GetDeviceUID() == c.uid,
              c.text << " should give " << c.name << " and " << c.uid << " (got " << device->GetName() << " and "
                     << device->GetDeviceUID() << ")");
    }
}

void testSendStreamsCarryAtMostEightChannels() {
    std::cout << "#171: a send stream over 8 channels is refused; a receive stream may be wider" << std::endl;
    const std::string path = useEmptyConfig("eightchannels");
    RxHarness harness;
    TxRouting txRouting;
    {
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        std::string error;
        CHECK(manager.canAddStream(txSdpAt(48000, 8), &error), "8 send channels are accepted (" << error << ")");
        CHECK(!manager.canAddStream(txSdpAt(48000, 9), &error) &&
                  error.find("A send stream carries at most 8 channels and this one has 9.") != std::string::npos &&
                  error.find("Split it into streams of up to 8 channels") != std::string::npos,
              "9 send channels are refused, saying how to split them (" << error << ")");
        CHECK(manager.createTxStream("Nine", "239.69.99.162", testPort(25324), 9, makeMapping(9, 0), kHostOnly)
                  .isNull(),
              "createTxStream refuses 9 channels");
        error.clear();
        CHECK(manager.canAddStream(makeRxSDP("239.69.99.163", testPort(25326), 10), &error),
              "a 10-channel receive stream is accepted (" << error << ")");
        CHECK(!manager.addStream(makeRxSDP("239.69.99.163", testPort(25326), 10), makeMapping(10, 0)).isNull(),
              "and added");
    }

    // A send stream saved by an older version is refused at load, with the
    // reason, and stays in the file
    SDPSession nine = txSdpAt(48000, 9);
    nine.sessionName = "Saved nine";
    nine.connectionAddress = "239.69.99.164";
    SDPSession eight = txSdpAt(48000, 8);
    eight.sessionName = "Saved eight";
    eight.connectionAddress = "239.69.99.165";
    eight.port = testPort(25328);
    writeStreamsFile(path, {savedEntry(nine, makeMapping(9, 0), true), savedEntry(eight, makeMapping(8, 16), true)});

    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "only the 8-channel send stream loads");
    const auto notLoaded = manager.getStreamsNotLoaded();
    CHECK(notLoaded.size() == 1 && notLoaded[0].name == "Saved nine" &&
              notLoaded[0].reason.find("at most 8 channels") != std::string::npos &&
              notLoaded[0].reason.find("Split it") != std::string::npos,
          "the 9-channel one is listed with how to split it ("
              << (notLoaded.empty() ? std::string("none") : notLoaded[0].reason) << ")");
    CHECK(manager.saveAllStreams(), "the streams are saved");
    bool kept = false;
    for (const auto& entry : StreamConfigManager::fromJSON(readText(path)).value_or(std::vector<SavedStreamEntry>{})) {
        kept = kept || (entry.config && entry.config->sdp.sessionName == "Saved nine" &&
                        entry.config->sdp.numChannels == 9 && entry.config->enabled);
    }
    CHECK(kept, "the 9-channel stream is written back unchanged");
    manager.removeAllStreams();
}

// Only the encodings the RTP path implements, and dynamic payload types, are
// accepted when a stream is added (#117)
void testEncodingAndPayloadTypeRefused() {
    std::cout << "#117: AM824 and payload types outside 96-127 are refused when adding a stream" << std::endl;
    useEmptyConfig("encodingpt");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());

    std::string error;
    SDPSession am824 = makeRxSDP("239.69.99.95", testPort(25150), 2);
    am824.encoding = "AM824";
    CHECK(!manager.canAddStream(am824, &error) && error.find("Unsupported encoding") != std::string::npos,
          "an AM824 RX stream should be refused (" << error << ")");

    for (uint8_t pt : {uint8_t{95}, uint8_t{128}, uint8_t{224}}) {
        error.clear();
        SDPSession bad = makeRxSDP("239.69.99.96", testPort(25152), 2);
        bad.payloadType = pt;
        CHECK(!manager.canAddStream(bad, &error) && error.find("Payload type must be 96-127") != std::string::npos,
              "payload type " << int(pt) << " should be refused (" << error << ")");
    }

    error.clear();
    SDPSession good = makeRxSDP("239.69.99.97", testPort(25154), 2);
    good.payloadType = 127;
    CHECK(manager.canAddStream(good, &error), "payload type 127 should be accepted (" << error << ")");
    manager.removeAllStreams();
}

void testUnicastRxNeedsItsOwnPort() {
    std::cout << "#106: a unicast RX stream needs a port no other RX stream uses" << std::endl;
    useEmptyConfig("unicastport");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(!manager.addStream(makeRxSDP("239.69.99.90", testPort(25140), 2), makeMapping(2, 0)).isNull(),
          "a multicast RX stream should be added");
    std::string error;
    CHECK(!manager.canAddStream(makeRxSDP("127.0.0.1", testPort(25140), 2), &error) &&
              error.find("unicast RX stream needs a port") != std::string::npos,
          "a unicast RX stream on a multicast RX stream's port should be refused (" << error << ")");
    CHECK(!manager.addStream(makeRxSDP("127.0.0.1", testPort(25142), 2), makeMapping(2, 2)).isNull(),
          "a unicast RX stream on its own port should be added");
    CHECK(manager.addStream(makeRxSDP("239.69.99.91", testPort(25142), 2), makeMapping(2, 4)).isNull(),
          "a multicast RX stream on a unicast RX stream's port should be refused");
    CHECK(manager.addStream(makeRxSDP("10.0.0.9", testPort(25142), 2), makeMapping(2, 4)).isNull(),
          "a second unicast RX stream on that port should be refused");
    CHECK(!manager.addStream(makeRxSDP("239.69.99.91", testPort(25144), 2), makeMapping(2, 4)).isNull(),
          "multicast RX streams on other ports are unaffected");
    CHECK(!manager.createTxStream("Port TX", "127.0.0.1", testPort(25142), 2, makeMapping(2, 0), kHostOnly).isNull(),
          "a TX stream to the unicast RX port is allowed");
    manager.removeAllStreams();
}

void testUnicastTxUsesItsTtlAndInterface() {
    std::cout << "#106: unicast TX sets IP_TTL and IP_BOUND_IF, and is not announced" << std::endl;
    const unsigned loopback = if_nametoindex("lo0");
    RTP::RTPSocket sender;
    CHECK(sender.openTransmitter("127.0.0.1", testPort(25150), loopback, 5), "a unicast transmitter should open on lo0");
    int ttl = -1;
    unsigned boundTo = 0;
    socklen_t length = sizeof(ttl);
    getsockopt(sender.getFd(), IPPROTO_IP, IP_TTL, &ttl, &length);
    length = sizeof(boundTo);
    getsockopt(sender.getFd(), IPPROTO_IP, IP_BOUND_IF, &boundTo, &length);
    CHECK(ttl == 5, "a unicast transmitter should use the configured TTL (got " << ttl << ")");
    CHECK(loopback != 0 && boundTo == loopback, "and be bound to the configured interface (got " << boundTo << ")");
    sender.close();

    useEmptyConfig("unicastsap");
    const std::string address = NetworkInterfaceDetection::resolveIPv4Address("");
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SapCapture capture("239.255.255.255", testSapPort(), address);
    RxHarness harness;
    TxRouting txRouting;
    {
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        CHECK(!manager.createTxStream("SAP unicast", "127.0.0.1", testPort(25152), 2, makeMapping(2, 0), kHostOnly).isNull(),
              "a unicast TX stream should be created");
        CHECK(!manager.createTxStream("SAP multicast", "239.69.99.92", testPort(25154), 2, makeMapping(2, 2), kHostOnly).isNull(),
              "a multicast TX stream should be created");
        // Both streams were created by now: one for the unicast stream would
        // have been sent before this one
        CHECK(waitForAnnouncement(capture, "SAP multicast"), "the multicast TX stream is announced once created");
    }
    const auto packets = capture.packets();
    CHECK(!announcedSessions(packets, "SAP multicast").empty(), "the multicast TX stream should be announced");
    CHECK(announcedSessions(packets, "SAP unicast").empty(), "the unicast TX stream should not be announced");
}

// #551: addStream() without a mapping picked the channels while the saved copy
// of the same stream still held its own
void testReaddedStreamFindsItsSavedChannels() {
    std::cout << "#551: a failed stream added again without a mapping finds the channels its saved copy holds" << std::endl;
    const std::string path = useEmptyConfig("readddefault");
    SDPSession failed = makeRxSDP("239.69.110.231", testPort(26956), 2);
    failed.sessionName = "Failed";
    failed.sampleRate = 44100;  // the device runs at 48 kHz, so it fails to load
    SDPSession parked = makeRxSDP("239.69.110.232", testPort(26958), 125);
    parked.sessionName = "Parked";
    // Only the last input is free
    writeStreamsFile(path, {savedEntry(failed, makeMapping(2, 0), true), savedEntry(parked, makeMapping(125, 2), false)});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.loadSavedStreams();
    const auto freeInputs = [&] { return manager.getAvailableChannelCount(StreamManager::Direction::Receive); };
    CHECK(manager.getStreamCount() == 0 && freeInputs() == 1, "no stream loads, and both hold their channels");

    // 3 inputs are free without the saved copy, but not in a row
    SDPSession wider = failed;
    wider.sampleRate = 48000;
    wider.numChannels = 3;
    CHECK(manager.addStream(wider).isNull(), "a stream that doesn't fit is refused");
    CHECK(freeInputs() == 1, "and the saved copy holds its channels again");

    failed.sampleRate = 48000;
    const auto mapping = manager.getMapping(manager.addStream(failed));
    CHECK(mapping && mapping->deviceChannelStart == 0, "the stream takes the channels of its saved copy");
    CHECK(manager.getStreamsNotLoaded().size() == 1, "and replaces it");
}

// #551: two adds at once picked the same channels, and the second was refused
void testAddsAtOnceTakeDifferentChannels() {
    std::cout << "#551: two streams added at once without a mapping both get channels" << std::endl;
    useEmptyConfig("addsatonce");
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> holding{false};

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    // The new send stream holds the streams lock while its address is looked up
    manager.setAnnounceAddressForTesting([&](const std::string&) {
        holding = true;
        released.wait();
        return std::string{};
    });
    auto holder = std::async(std::launch::async, [&] {
        return manager.createTxStream("Holder", "239.69.110.233", testPort(26964), 2, makeMapping(2, 0), kHostOnly);
    });
    CHECK(TestWait::waitUntil([&] { return holding.load(); }), "a send stream should hold the lock");

    const auto add = [&manager](const char* group, int port) {
        return manager.addStream(makeRxSDP(group, testPort(port), 2));
    };
    auto first = std::async(std::launch::async, [&] { return add("239.69.110.234", 26966); });
    auto second = std::async(std::launch::async, [&] { return add("239.69.110.235", 26992); });
    // Both now wait for the lock. If one is later than this, the test can
    // miss the fault but not fail without it.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    release.set_value();

    CHECK(!holder.get().isNull(), "the send stream should be added");
    const auto a = manager.getMapping(first.get());
    const auto b = manager.getMapping(second.get());
    CHECK(a && b, "both receive streams should be added");
    CHECK(a && b && a->deviceChannelStart + b->deviceChannelStart == 2, "on inputs 1-2 and 3-4");
}

void testSavedStreamsHoldTheirChannels() {
    std::cout << "Saved streams that aren't running hold their channels" << std::endl;
    const std::string path = useEmptyConfig("reserve");
    const auto rx = [](const char* name, const char* group, uint16_t port) {
        SDPSession sdp = makeRxSDP(group, port, 2);
        sdp.sessionName = name;
        return sdp;
    };
    // Written before reservations: a disabled stream listing the channels a running one uses
    const ChannelMapping oldClash = makeMapping(2, 0);
    const ChannelMapping running = makeMapping(2, 0);
    const ChannelMapping disabled = makeMapping(2, 2);
    const ChannelMapping unreadableMapping = makeMapping(2, 4);
    const ChannelMapping failed = makeMapping(2, 6);
    const ChannelMapping failedAgain = makeMapping(2, 10);
    const ChannelMapping disabledTx = makeMapping(2, 0);
    SDPSession failedSdp = rx("Failed", "239.69.99.84", testPort(25114));
    failedSdp.sampleRate = 44100;  // the device runs at 48 kHz, so it fails to load
    SDPSession failedAgainSdp = rx("FailedAgain", "239.69.99.85", testPort(25115));
    failedAgainSdp.sampleRate = 44100;
    SDPSession txSdp = rx("DisabledTx", "239.69.99.86", testPort(25116));
    txSdp.direction = "sendonly";
    std::string unreadable = savedEntry(rx("Unreadable", "239.69.99.83", 25113), unreadableMapping, true);
    unreadable = replaced(unreadable, "\"port\": 25113", "\"port\": \"25113\"");
    writeStreamsFile(path, {savedEntry(rx("OldClash", "239.69.99.80", testPort(25110)), oldClash, false),
                            savedEntry(rx("Running", "239.69.99.81", testPort(25111)), running, true),
                            savedEntry(rx("Disabled", "239.69.99.82", testPort(25112)), disabled, false), unreadable,
                            savedEntry(failedSdp, failed, true), savedEntry(failedAgainSdp, failedAgain, true),
                            savedEntry(txSdp, disabledTx, false)});

    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "only Running should load");

    const auto saved = [&](const std::string& name) {
        for (const auto& s : manager.getStreamsNotLoaded()) if (s.name == name) return std::optional(s);
        return std::optional<StreamManager::SavedStreamInfo>();
    };
    CHECK(manager.getMapping(running.streamID), "Running keeps its channels over the earlier disabled entry");
    CHECK(saved("OldClash") && !saved("OldClash")->channelsReserved, "the disabled entry on Running's channels holds none");
    CHECK(saved("Disabled") && saved("Disabled")->channelsReserved, "a disabled stream holds its channels");
    CHECK(saved("Failed") && saved("Failed")->channelsReserved, "a stream that failed to load holds its channels");
    size_t unreadableReserved = 0;
    for (const auto& s : manager.getStreamsNotLoaded()) {
        if (!s.readable && s.channelsReserved && s.id == unreadableMapping.streamID && s.deviceChannelStart == 4 &&
            s.deviceChannelCount == 2) ++unreadableReserved;
    }
    CHECK(unreadableReserved == 1, "an unreadable entry with readable channels holds them");
    CHECK(saved("DisabledTx") && saved("DisabledTx")->channelsReserved &&
              saved("DisabledTx")->direction == StreamManager::Direction::Transmit,
          "a disabled TX stream holds output channels");
    CHECK(manager.getAvailableChannelCount(StreamManager::Direction::Receive) == 118,
          "inputs held: Running, Disabled, Unreadable, Failed, FailedAgain (free "
              << manager.getAvailableChannelCount(StreamManager::Direction::Receive) << ")");
    CHECK(manager.getAvailableChannelCount(StreamManager::Direction::Transmit) == 126, "outputs held: DisabledTx");
    CHECK(manager.getAllMappings(StreamManager::Direction::Receive).size() == 1 && !manager.getMapping(disabled.streamID),
          "mapping queries list running streams only");

    // New streams go around held channels
    const StreamID added = manager.addStream(rx("New", "239.69.99.87", testPort(25117)));
    const auto addedMapping = manager.getMapping(added);
    CHECK(addedMapping && addedMapping->deviceChannelStart == 8,
          "a new stream takes the first free block, 8 (got " << (addedMapping ? addedMapping->deviceChannelStart : -1) << ")");
    CHECK(manager.addStream(rx("OnDisabled", "239.69.99.88", testPort(25118)), makeMapping(2, 2)).isNull(),
          "a new stream can't take a disabled stream's channels");

    // The stream that failed to load, added again, gets its own channels back
    failedSdp.sampleRate = 48000;
    CHECK(!manager.addStream(failedSdp, makeMapping(2, 6)).isNull(), "a failed stream re-added takes its saved channels");
    CHECK(!saved("Failed"), "and replaces its saved copy");

    // A re-add that fails leaves the saved copy holding its channels
    CHECK(manager.addStream(failedAgainSdp, makeMapping(2, 10)).isNull(), "a re-add at the wrong rate fails");
    CHECK(saved("FailedAgain") && saved("FailedAgain")->channelsReserved, "and the saved copy holds its channels again");
    CHECK(manager.addStream(rx("OnFailedAgain", "239.69.99.89", testPort(25119)), makeMapping(2, 10)).isNull(),
          "so another stream still can't take them");

    // Removing a saved stream frees its channels
    CHECK(manager.removeStream(disabled.streamID), "a disabled stream can be removed");
    CHECK(!manager.addStream(rx("OnFreed", "239.69.99.88", testPort(25118)), makeMapping(2, 2)).isNull(),
          "and its channels can then be used");

    // Channels a running stream frees go to a saved stream listing them
    CHECK(manager.removeStream(running.streamID), "Running can be removed");
    CHECK(saved("OldClash") && saved("OldClash")->channelsReserved, "and the disabled entry on its channels takes them");

    manager.removeAllStreams();
    CHECK(saved("Unreadable") && saved("Unreadable")->channelsReserved, "removing every running stream keeps saved ones");
    CHECK(!manager.addStream(rx("OnFree", "239.69.99.91", testPort(25121)), makeMapping(2, 20)).isNull(),
          "free channels can be used after removing every stream");
    CHECK(manager.addStream(rx("OnUnreadable", "239.69.99.90", testPort(25120)), makeMapping(2, 4)).isNull(),
          "which still hold their channels");
}

// ---------------------------------------------------------------------------
// A stream's mapping covers all of its channels, whatever count a caller or
// the file gives (#69); a mapping that is refused changes nothing (#70); and
// channelMap, which never routed anything, no longer decides ownership (#68).
// ---------------------------------------------------------------------------
using Routes = std::vector<std::pair<uint32_t, uint32_t>>;

// The device channels receivers publish to, as {start, count}, sorted.
Routes liveRoutes(const RxHarness& harness) {
    Routes routes;
    harness.routing.read([&](const RxRouting::Route& route) {
        routes.emplace_back(route.deviceChannelStart, static_cast<uint32_t>(route.buffer->channels()));
    });
    std::sort(routes.begin(), routes.end());
    return routes;
}

SDPSession namedRx(const char* name, const char* group, uint16_t port, uint16_t channels) {
    SDPSession sdp = makeRxSDP(group, port, channels);
    sdp.sessionName = name;
    return sdp;
}

void testMappingCoversTheWholeStream() {
    std::cout << "#69, #70: a new mapping covers the whole stream, and a refused one changes nothing" << std::endl;
    const std::string path = useEmptyConfig("fullmapping");
    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    manager.setIOActive(true);
    using Direction = StreamManager::Direction;

    const StreamID a = manager.addStream(namedRx("A", "239.69.99.100", testPort(25130), 8), makeMapping(8, 0));
    const StreamID b = manager.addStream(namedRx("B", "239.69.99.101", testPort(25131), 8));
    CHECK(!a.isNull() && !b.isNull(), "A and B should be added");

    // #69: a mapping that asks for 1 channel still reserves all 8 the stream publishes
    CHECK(manager.updateMapping(b, makeMapping(1, 120)), "B should move to 120");
    const auto moved = manager.getMapping(b);
    CHECK(moved && moved->deviceChannelStart == 120 && moved->deviceChannelCount == 8 &&
              moved->streamChannelCount == 8,
          "B holds 120-127 (got " << (moved ? moved->deviceChannelStart : -1) << " x "
                                  << (moved ? moved->deviceChannelCount : -1) << ")");
    CHECK(manager.addStream(namedRx("C", "239.69.99.102", testPort(25132), 4), makeMapping(4, 124)).isNull(),
          "a stream on 124-127 is refused: B uses them");
    CHECK(manager.getAvailableChannelCount(Direction::Receive) == 112,
          "16 inputs in use (free " << manager.getAvailableChannelCount(Direction::Receive) << ")");
    CHECK(liveRoutes(harness) == (Routes{{0, 8}, {120, 8}}), "A routes 0-7, B 120-127");

    // #70: 8 channels at 121 don't fit; nothing changes
    CHECK(!manager.updateMapping(b, makeMapping(1, 121)), "B can't move to 121");
    const auto kept = manager.getMapping(b);
    CHECK(kept && kept->deviceChannelStart == 120 && kept->deviceChannelCount == 8, "B's mapping stays 120-127");
    CHECK(manager.addStream(namedRx("D", "239.69.99.103", testPort(25133), 1), makeMapping(1, 120)).isNull(),
          "120 is still B's");
    CHECK(liveRoutes(harness) == (Routes{{0, 8}, {120, 8}}), "B still routes 120-127");
    CHECK(manager.saveAllStreams(), "streams should save");
    bool savedAt120 = false;
    for (const auto& entry : savedEntries(path)) {
        if (entry.config && entry.config->mapping.streamID == b) {
            savedAt120 = entry.config->mapping.deviceChannelStart == 120 &&
                         entry.config->mapping.deviceChannelCount == 8;
        }
    }
    CHECK(savedAt120, "B is saved at 120-127");

    // The same for a transmitter, whose mapping the transmitter itself used to refuse
    const StreamID tx = manager.createTxStream("Mapping TX", "239.69.99.104", testPort(25134), 2, makeMapping(2, 0), kHostOnly);
    CHECK(!tx.isNull(), "TX should be created");
    CHECK(!manager.updateMapping(tx, makeMapping(1, 127)), "2 output channels at 127 don't fit");
    const auto txKept = manager.getMapping(tx);
    CHECK(txKept && txKept->deviceChannelStart == 0 && txKept->deviceChannelCount == 2, "TX's mapping stays 0-1");
    CHECK(manager.getAvailableChannelCount(Direction::Transmit) == 126, "TX holds 2 outputs");
}

void testSavedMappingCoversTheWholeStream() {
    std::cout << "#69: a saved mapping covers the whole stream, whatever count the file gives" << std::endl;
    const std::string path = useEmptyConfig("savedfullmapping");
    const auto narrowEntry = [](const SDPSession& sdp, uint16_t start) {
        ChannelMapping mapping = makeMapping(8, start);
        mapping.deviceChannelCount = 1;
        mapping.streamChannelCount = 1;
        return savedEntry(sdp, mapping, true);
    };
    writeStreamsFile(path, {narrowEntry(namedRx("Fits", "239.69.99.105", testPort(25135), 8), 0),
                            narrowEntry(namedRx("PastTheEnd", "239.69.99.106", testPort(25136), 8), 121)});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "only Fits should load");
    manager.setIOActive(true);

    const auto mappings = manager.getAllMappings(StreamManager::Direction::Receive);
    CHECK(mappings.size() == 1 && mappings[0].deviceChannelStart == 0 && mappings[0].deviceChannelCount == 8,
          "Fits holds 0-7");
    CHECK(manager.addStream(namedRx("OnFits", "239.69.99.107", testPort(25137), 2), makeMapping(2, 4)).isNull(),
          "a stream on 4-5 is refused: Fits uses them");
    CHECK(liveRoutes(harness) == (Routes{{0, 8}}), "only Fits routes");

    bool pastTheEndHoldsNothing = false;
    for (const auto& saved : manager.getStreamsNotLoaded()) {
        if (saved.name == "PastTheEnd") {
            pastTheEndHoldsNothing = !saved.channelsReserved && saved.deviceChannelCount == 8;
        }
    }
    CHECK(pastTheEndHoldsNothing, "PastTheEnd, 8 channels at 121, isn't loaded and holds no channels");
    CHECK(!manager.addStream(namedRx("OnPastTheEnd", "239.69.99.108", testPort(25138), 1), makeMapping(1, 121)).isNull(),
          "so 121 is free");
}

void testChannelMapIsIgnored() {
    std::cout << "#68: an old channelMap is ignored and dropped on save" << std::endl;
    const std::string path = useEmptyConfig("channelmap");
    const std::string entry = savedEntry(namedRx("Mapped", "239.69.99.109", testPort(25139), 2), makeMapping(2, 0), true);
    const std::string withMap =
        replaced(entry, "\"deviceChannelCount\": 2", "\"deviceChannelCount\": 2, \"channelMap\": [10, 11]");
    CHECK(withMap != entry, "the test should have added a channelMap");
    writeStreamsFile(path, {withMap});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "the stream should load");
    CHECK(manager.addStream(namedRx("On0", "239.69.99.110", testPort(25140), 2), makeMapping(2, 0)).isNull(),
          "0-1, where the stream routes, are taken");
    CHECK(!manager.addStream(namedRx("On10", "239.69.99.111", testPort(25141), 2), makeMapping(2, 10)).isNull(),
          "10-11, from the channelMap, are free");
    CHECK(manager.saveAllStreams(), "streams should save");
    CHECK(readText(path).find("channelMap") == std::string::npos, "the saved file has no channelMap");
}

// #118: a stream in streams.json whose name holds a line break is not loaded,
// so it is never announced
void testSavedNameWithLineBreakIsRefused() {
    std::cout << "A saved stream whose name holds a line break is not loaded" << std::endl;
    const std::string path = useEmptyConfig("savedlinebreak");
    SDPSession good = makeRxSDP("239.69.99.46", testPort(25076), 2);
    good.sessionName = "Good One";
    SDPSession evil = makeRxSDP("239.69.99.47", testPort(25077), 2);
    evil.sessionName = "Evil\r\nc=IN IP4 239.69.99.99/32";
    writeStreamsFile(path, {savedEntry(good, makeMapping(2, 0), true), savedEntry(evil, makeMapping(2, 2), true)});

    RxHarness harness;
    TxRouting txRouting;
    StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
    CHECK(manager.loadSavedStreams(), "the good stream should load");
    CHECK(manager.getStreamCount() == 1, "the stream named with CR LF should not load (got "
                                             << manager.getStreamCount() << " streams)");
}

void testDuplicateEntryIsSavedOnce() {
    std::cout << "A stream listed twice runs once and is saved once" << std::endl;
    const std::string path = useEmptyConfig("duplicate");
    const std::string entry = savedEntry(makeRxSDP("239.69.99.63", testPort(25093), 2), makeMapping(2, 0), true);
    writeStreamsFile(path, {entry, entry});
    RxHarness harness;
    TxRouting txRouting;
    const TxContext txContext{harness.clock, txRouting};
    StreamManager manager(harness.context(), txContext, testSap());
    CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "one copy should run");
    CHECK(manager.saveAllStreams(), "and save");
    CHECK(savedEntries(path).size() == 1, "the file should hold it once (holds " << savedEntries(path).size() << ")");
}

// #517: an entry copied without a new streamID is another stream, and stays in
// the file
void testOtherStreamWithTheSameIDIsKept() {
    std::cout << "#517: another stream with a running stream's ID is kept and says why" << std::endl;
    const SDPSession first = makeRxSDP("239.69.110.229", testPort(26988), 2);
    SDPSession otherGroup = first;
    otherGroup.connectionAddress = "239.69.110.230";
    SDPSession otherPort = first;
    otherPort.port = testPort(26990);
    SDPSession otherDirection = first;
    otherDirection.direction = "sendonly";
    const ChannelMapping mapping = makeMapping(2, 0);
    ChannelMapping copied = mapping;
    copied.deviceChannelStart = 2;

    for (SDPSession sdp : {otherGroup, otherPort, otherDirection}) {
        sdp.sessionName = "Copy";
        const std::string path = useEmptyConfig("sameid");
        writeStreamsFile(path, {savedEntry(first, mapping, true), savedEntry(sdp, copied, true)});
        RxHarness harness;
        TxRouting txRouting;
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        const auto reasonIn = [](const StreamManager& from) -> std::string {
            const auto kept = from.getStreamsNotLoaded();
            return kept.size() == 1 && kept[0].name == "Copy" ? kept[0].reason : "(not listed)";
        };
        const auto reason = [&] { return reasonIn(manager); };
        CHECK(manager.loadSavedStreams() && manager.getStreamCount() == 1, "only the first stream should run");
        CHECK(reason() == "A running stream has the same ID in streams.json", "the copy says why: " << reason());
        CHECK(manager.saveAllStreams(), "and save");
        const auto saved = savedEntries(path);
        CHECK(saved.size() == 2 && saved[1].config && saved[1].config->sdp.sessionName == "Copy",
              "the file should still hold the copy (holds " << saved.size() << ")");
        {
            RxHarness nextHarness;
            TxRouting nextRouting;
            StreamManager next(nextHarness.context(), TxContext{nextHarness.clock, nextRouting}, testSap());
            CHECK(next.loadSavedStreams() && next.getStreamCount() == 1 &&
                      reasonIn(next) == "A running stream has the same ID in streams.json",
                  "the next start reads the saved file the same way: " << reasonIn(next));
        }
        CHECK(manager.removeStream(mapping.streamID), "the running stream is removed");
        CHECK(reason() == "Another stream had the same ID when it was loaded", "the copy stays: " << reason());
    }
}

// ---------------------------------------------------------------------------
// Receive path (step 2 phase 2): audio is placed by RTP timestamp. Tests
// judge the stream as heard, from its first to its last non-silent sample.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// A packet must hold the stream's channels for one packet time (#59). Its
// frame count used to be whatever the payload divided into, so a 16-channel
// sender into an 8-channel stream was decoded as garbage (1152 bytes is 24
// frames of 16 channels or 48 of 8: only the RTP timestamps, stepping by 24,
// tell them apart, so the first such packet still gets through). At 44.1 kHz
// and 1 ms a packet is 44 or 45 frames, or AES67's 48 (#509), so all three
// are accepted. A sender that marks every packet as a timestamp jump is still
// dropped (#301): the marker counts only once the stream has stepped correctly.
// ---------------------------------------------------------------------------
void testPacketsMustMatchTheStream() {
    std::cout << "#59: packets that don't hold the stream's channels for one packet time are dropped" << std::endl;
    struct Case {
        const char* what;
        uint32_t sampleRate;
        uint16_t sentChannels;
        size_t frames;
        size_t extraBytes;
        bool accepted;
        uint64_t firstAccepted;  // packets let through before the timestamps show the mismatch
        bool marked;             // every packet carries the marker
    };
    const Case cases[] = {
        {"8 channels x 48 frames", 48000, 8, 48, 0, true, 0, false},
        {"16 channels x 24 frames (the same 1152 bytes)", 48000, 16, 24, 0, false, 1, false},
        {"8 channels x 24 frames", 48000, 8, 24, 0, false, 0, false},
        {"8 channels x 48 frames + 5 bytes", 48000, 8, 48, 5, false, 0, false},
        {"4 channels x 48 frames", 48000, 4, 48, 0, false, 0, false},
        {"8 channels x 44 frames at 44.1 kHz", 44100, 8, 44, 0, true, 0, false},
        {"8 channels x 45 frames at 44.1 kHz", 44100, 8, 45, 0, true, 0, false},
        {"8 channels x 46 frames at 44.1 kHz", 44100, 8, 46, 0, false, 0, false},
        {"8 channels x 48 frames at 44.1 kHz", 44100, 8, 48, 0, true, 0, false},
        {"16 channels x 24 frames, every packet marked", 48000, 16, 24, 0, false, 1, true},
    };
    constexpr int kPackets = 50;
    uint16_t port = testPort(25200);
    for (const auto& c : cases) {
        const std::string group = "239.69.99." + std::to_string(port - testPort(25200) + 160);
        RxHarness harness;
        SDPSession sdp = makeRxSDP(group.c_str(), port, 8);
        sdp.sampleRate = c.sampleRate;
        RTPReceiver receiver(sdp, makeMapping(8, 0), harness.context());
        CHECK(receiver.start(), c.what << ": receiver should start");
        LoopbackSender sender(group.c_str(), port);
        for (int i = 0; i < kPackets; ++i) {
            sender.sendL24(static_cast<uint16_t>(i), static_cast<uint32_t>(i * c.frames), c.sentChannels, 0.25f,
                           0x12345678, c.frames, c.extraBytes, c.marked);
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
        CHECK(waitForDatagrams(receiver, kPackets), c.what << ": the receiver should read every packet");
        const auto stats = receiver.getStatistics();
        receiver.stop();
        if (c.accepted) {
            CHECK(stats.packetsReceived == kPackets && stats.malformedPackets == 0,
                  c.what << ": should be accepted (received " << stats.packetsReceived << ", dropped "
                         << stats.malformedPackets << ")");
        } else {
            CHECK(stats.packetsReceived == c.firstAccepted && stats.malformedPackets == kPackets - c.firstAccepted,
                  c.what << ": should be dropped (received " << stats.packetsReceived << ", dropped "
                         << stats.malformedPackets << ")");
        }
        ++port;
    }
}

// ---------------------------------------------------------------------------
// #144: a packet the stream cannot use must not become the timestamp
// reference. Before the fix, one header-only (or wrong-PT half-size) packet
// latched its frame count, and the next valid packet was dropped for a
// timestamp step that never happened. One forged packet per real packet
// therefore denied the stream 1:1.
// ---------------------------------------------------------------------------
void testRejectedPacketDoesNotDropTheNext() {
    std::cout << "#144: a rejected packet does not drop the next valid packet" << std::endl;

    struct BadPacket {
        const char* what;
        const char* group;
        uint16_t port;
        bool headerOnly;  // else: wrong payload type, half a packet of payload
    };
    const BadPacket cases[] = {
        {"header-only packet", "239.69.99.200", testPort(25300), true},
        {"wrong payload type, 24 frames", "239.69.99.201", testPort(25302), false},
    };

    for (const auto& c : cases) {
        RxHarness harness;
        RTPReceiver receiver(makeRxSDP(c.group, c.port, 2), makeMapping(2, 0), harness.context());
        CHECK(receiver.start(), c.what << ": receiver should start");
        LoopbackSender sender(c.group, c.port);

        SendPacer pacer;
        sendRun(sender, pacer, 1000, 0, 10, 0.25f, 0x12345678);

        // Same SSRC and the sequence number the real sender would use next, so
        // the old code bridged the gap and checked the following packet against
        // this one's bogus frame count.
        if (c.headerOnly) {
            uint8_t packet[12] = {0x80, kPayloadTypeL24, 0x03, 0xF2,  // seq 1010, ts 480
                                  0x00, 0x00, 0x01, 0xE0,
                                  0x12, 0x34, 0x56, 0x78};
            sender.sendRaw(packet, sizeof(packet));
        } else {
            // PT 96 with 24 frames of 2 channels: structurally wrong for a
            // PT 97 stream expecting 48 frames.
            std::vector<uint8_t> packet(12 + 24 * 2 * 3, 0);
            packet[0] = 0x80;
            packet[1] = 96;
            packet[2] = 0x03;
            packet[3] = 0xF2;
            packet[4] = 0x00; packet[5] = 0x00; packet[6] = 0x01; packet[7] = 0xE0;
            packet[8] = 0x12; packet[9] = 0x34; packet[10] = 0x56; packet[11] = 0x78;
            sender.sendRaw(packet.data(), packet.size());
        }
        pacer.wait();

        sendRun(sender, pacer, 1011, 11 * kFramesPerPacket, 10, 0.25f, 0x12345678);

        CHECK(waitForDatagrams(receiver, 21), c.what << ": the receiver should read all 21 packets");
        const auto stats = receiver.getStatistics();
        receiver.stop();

        CHECK(stats.packetsReceived == 20,
              c.what << ": all 20 valid packets should be accepted (got " << stats.packetsReceived << ")");
        CHECK(stats.malformedPackets == 1,
              c.what << ": only the injected packet should count as malformed (got " << stats.malformedPackets << ")");
    }
}

// The other half of #144: a structurally valid packet whose timestamp does not
// step correctly must become the reference so the next packet can resume.
// Latching only accepted packets would lock the stream out.
//
// #103: whether the packet itself is dropped depends on the stream. One that
// has stepped correctly for 8 packets has shown its packet size fits, so a
// jump is its sender moving the timestamps and is followed. One that has not
// may be a stream of another packet size (#59), and the packet is dropped.
// #301: a marked jump is the sender saying it moved its timestamps (a
// transmitter that stalls and skips soon after it starts sends one). It is
// followed once the stream has stepped correctly once, which a stream of
// another packet size never does; before that it costs one packet.
void testTimestampStepResyncsAfterOnePacket() {
    std::cout << "#144, #103, #301: a timestamp step is followed on a proven stream or marked after one correct "
                 "step, and costs one packet otherwise"
              << std::endl;

    struct Case {
        const char* what;
        const char* group;
        uint16_t port;
        int packetsBefore;
        int packetsBetween;  // before a second jump; 0 for none
        uint64_t malformed;
        uint64_t resyncs;
        bool marked;  // the jumped packet carries the marker
    };
    const Case cases[] = {
        {"after 10 packets", "239.69.99.202", testPort(25304), 10, 0, 0, 1, false},
        {"after 4 packets", "239.69.99.203", testPort(25306), 4, 0, 1, 0, false},
        // A transmitter catching up skips twice within a few packets
        {"twice, 3 packets apart", "239.69.99.204", testPort(25308), 10, 3, 0, 2, false},
        {"marked, after 4 packets", "239.69.99.205", testPort(25316), 4, 0, 0, 1, true},
        {"marked, after 2 packets (one correct step)", "239.69.99.206", testPort(25318), 2, 0, 0, 1, true},
        {"marked, after 1 packet (no correct step yet)", "239.69.99.207", testPort(25324), 1, 0, 1, 0, true},
    };
    for (const auto& c : cases) {
        RxHarness harness;
        RTPReceiver receiver(makeRxSDP(c.group, c.port, 2), makeMapping(2, 0), harness.context());
        CHECK(receiver.start(), c.what << ": receiver should start");
        LoopbackSender sender(c.group, c.port);

        SendPacer pacer;
        const auto n = static_cast<uint16_t>(c.packetsBefore);
        sendRun(sender, pacer, 2000, 0, n, 0.25f, 0x12345678);
        // Contiguous sequence, timestamp jumps by 1000 frames: valid RTP,
        // another place on the timeline.
        const uint32_t jumped = static_cast<uint32_t>(n - 1) * kFramesPerPacket + 1000;
        sender.sendL24(static_cast<uint16_t>(2000 + n), jumped, 2, 0.5f, 0x12345678, kFramesPerPacket, 0, c.marked);
        pacer.wait();
        auto sequence = static_cast<uint16_t>(2001 + n);
        uint32_t timestamp = jumped + kFramesPerPacket;
        int extra = 0;
        if (c.packetsBetween > 0) {
            const auto between = static_cast<uint16_t>(c.packetsBetween);
            sendRun(sender, pacer, sequence, timestamp, between, 0.25f, 0x12345678);
            sequence = static_cast<uint16_t>(sequence + between);
            timestamp += between * kFramesPerPacket + 1000;
            extra = c.packetsBetween;
        }
        sendRun(sender, pacer, sequence, timestamp, 10, 0.25f, 0x12345678);

        const uint64_t sent = static_cast<uint64_t>(c.packetsBefore + extra) + 11;
        CHECK(waitForDatagrams(receiver, sent), c.what << ": the receiver should read all " << sent << " packets");
        receiver.stop();
        const auto stats = receiver.getStatistics();
        const auto placement = receiver.getPlacementStatistics();

        const uint64_t expected = static_cast<uint64_t>(c.packetsBefore + extra) + 10 + (c.malformed ? 0 : 1);
        CHECK(stats.packetsReceived == expected,
              c.what << ": " << expected << " packets should be accepted (got " << stats.packetsReceived << ")");
        CHECK(stats.malformedPackets == c.malformed && placement.timestampStepDrops == c.malformed,
              c.what << ": " << c.malformed << " packet(s) dropped for the step (got " << stats.malformedPackets
                     << ", " << placement.timestampStepDrops << " for the step)");
        CHECK(stats.packetsLost == 0, c.what << ": a packet dropped for the step is not lost (got " << stats.packetsLost
                                             << ")");
        CHECK(placement.timestampResyncs == c.resyncs,
              c.what << ": " << c.resyncs << " step(s) followed (got " << placement.timestampResyncs << ")");
    }
}

// #457: another sender's packets reset what the stream's own had proven, so a
// jump it made soon after them was dropped.
void testStrayPacketsDoNotUnproveTheStream() {
    std::cout << "#457: another sender's packets take nothing from the stream's own" << std::endl;

    constexpr uint32_t kSender = 0x12345678;
    constexpr uint32_t kStray = 0x0BAD0001;
    {
        RxHarness harness;
        RTPReceiver receiver(makeRxSDP("239.69.99.218", testPort(25340), 2), makeMapping(2, 0), harness.context());
        CHECK(receiver.start(), "receiver should start");
        LoopbackSender sender("239.69.99.218", testPort(25340));
        SendPacer pacer;
        uint16_t straySeq = 7;
        // Three packets in sequence whose timestamps step by two packets
        const auto sendStrays = [&] {
            for (int i = 0; i < 3; ++i, ++straySeq) {
                sender.sendL24(straySeq, 700000u + straySeq * 2u * kFramesPerPacket, 2, 0.9f, kStray);
            }
        };

        sendRun(sender, pacer, 2000, 0, 10, 0.25f, kSender);
        sendStrays();
        sendRun(sender, pacer, 2010, 10 * kFramesPerPacket, 2, 0.25f, kSender);
        // The sender moves its timestamps by 1000 frames
        sendRun(sender, pacer, 2012, 12 * kFramesPerPacket + 1000, 5, 0.25f, kSender);
        sendStrays();
        // 2017 is lost
        sendRun(sender, pacer, 2018, 18 * kFramesPerPacket + 1000, 5, 0.25f, kSender);

        CHECK(waitForDatagrams(receiver, 28), "the receiver should read all 28 packets");
        receiver.stop();
        const auto stats = receiver.getStatistics();
        const auto placement = receiver.getPlacementStatistics();
        CHECK(stats.packetsReceived == 22, "the sender's 22 packets count (got " << stats.packetsReceived << ")");
        CHECK(placement.timestampResyncs == 1, "its jump is followed (got " << placement.timestampResyncs << ")");
        CHECK(placement.foreignDrops == 1 && placement.timestampStepDrops == 5,
              "the other's first packet is refused as foreign and its wrong steps as such (got "
                  << placement.foreignDrops << " and " << placement.timestampStepDrops << ")");
        CHECK(stats.packetsLost == 1, "and they don't hide the lost packet (got " << stats.packetsLost << ")");
    }
    {
        // A sender that replaces the first is then the one that keeps its
        // record. The first stops one packet before it is confirmed, so the
        // number of packets settles the change, not when they arrive: a busy
        // machine may never send the 50 ms of steady packets that replacing a
        // confirmed sender takes
        constexpr uint32_t kNewSender = 0x0BADF00D;
        constexpr uint16_t kUnconfirmed = RtpPlacement::kSourceSwitchPackets - 1;
        RxHarness harness;
        RTPReceiver receiver(makeRxSDP("239.69.99.219", testPort(25342), 2), makeMapping(2, 0), harness.context());
        CHECK(receiver.start(), "receiver should start");
        LoopbackSender sender("239.69.99.219", testPort(25342));
        SendPacer pacer;
        sendRun(sender, pacer, 2000, 0, kUnconfirmed, 0.25f, kSender);
        sendRun(sender, pacer, 40000, kUnconfirmed * kFramesPerPacket, 10, 0.5f, kNewSender);
        sender.sendL24(7, 700000, 2, 0.9f, kStray);
        sendRun(sender, pacer, 40010, (kUnconfirmed + 10) * kFramesPerPacket + 1000, 5, 0.5f, kNewSender);

        CHECK(waitForDatagrams(receiver, kUnconfirmed + 16), "the receiver should read all " << kUnconfirmed + 16
                                                                                             << " packets");
        receiver.stop();
        const auto placement = receiver.getPlacementStatistics();
        CHECK(placement.foreignDrops == RtpPlacement::kSourceSwitchPackets,
              "the new sender takes over with its fourth packet, and the stray one is refused (got "
                  << placement.foreignDrops << " refused)");
        CHECK(placement.timestampResyncs == 1,
              "the new sender's jump is followed (got " << placement.timestampResyncs << ")");
    }
}

void testReceiverFollowsSenderRestart() {
    std::cout << "RX follows a sender restart" << std::endl;

    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer = restartPacer();
    uint16_t sent = 0;
    const auto samples = receiveAndListen("239.69.99.3", testPort(25012), [&pacer, &sent](LoopbackSender& sender) {
        sendRun(sender, pacer, 1000, 0, 40, 0.25f, 0x12345678);
        pacer.clearCounts();
        // Sender restarts with a new SSRC and unrelated sequence and timestamp bases
        sent = sendRestartRun(sender, pacer, 40000, 900000, 200, -0.5f, 0x0BADF00D);
    }, &stats);

    // The switch waits for 50 ms of packets whose arrival agrees: a jittery
    // machine restarts that run, so the quiet limit is a timing limit, and
    // each sender stall may cost one more run (never following plays none)
    const size_t restarted = countNear(samples, -0.5f) / kFramesPerPacket;
    const size_t limit = restartPlayLimit(TestWait::timingLimit<size_t>(150, 75), pacer);
    std::cout << "  restarted sender: " << restarted << " of " << sent << " packets played, " << stallSummary(pacer)
              << ", missed playout " << stats.missedPlayout << std::endl;
    CHECK(restarted >= limit, "audio from the restarted sender should play promptly (got " << restarted
                                  << " packets, want " << limit << ", " << pacer.stalls() << " sender stalls, "
                                  << dropSummary(stats, pacer) << ")");
    CHECK(stats.reanchors >= 1, "the restart should re-anchor");
}

void testLostPacketKeepsTimeline() {
    std::cout << "RX lost packet leaves exactly its own gap" << std::endl;

    constexpr uint16_t kPackets = 30;
    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer;
    ArrivalLog arrivalLog("239.69.99.4", testPort(25014));
    const auto region = heardRegion(receiveAndListen("239.69.99.4", testPort(25014), [&pacer](LoopbackSender& sender) {
        sendRun(sender, pacer, 2000, 0, kPackets, 0.25f, 0x12345678, [](uint16_t i) { return i == 15; });
    }, &stats));

    const ArrivalCheck arrivals = checkArrivals(arrivalLog.read(), 0x12345678, 2000, kPackets);

    // Only a packet that reached the host too late to be heard in full, or one
    // counted as missedPlayout, may cost tone (#395). The lost packet was never
    // sent, so the log must hold all the others and it can't count as late.
    CHECK(arrivals.seen == kPackets - 1,
          "every packet but the lost one should reach the arrival log (got " << arrivals.seen << ")");
    checkHeardRun(region, kPackets - 1, 1, arrivals.late + static_cast<size_t>(stats.missedPlayout),
                  dropSummary(stats, pacer) + "; " + arrivalSummary(arrivals), "the lost packet");
}

void testLatePacketIsIgnored() {
    std::cout << "RX ignores a single very late packet" << std::endl;

    constexpr uint16_t kPackets = 60;
    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer;
    ArrivalLog arrivalLog("239.69.99.5", testPort(25016));
    const auto region = heardRegion(receiveAndListen("239.69.99.5", testPort(25016), [&pacer](LoopbackSender& sender) {
        for (uint16_t i = 0; i < kPackets; ++i) {
            sender.sendL24(static_cast<uint16_t>(3000 + i), 400 * kFramesPerPacket + i * kFramesPerPacket, 2, 0.25f);
            if (i == 30) {
                sender.sendL24(static_cast<uint16_t>(3000 - 400), 0, 2, 0.9f);  // 400 packets late
            }
            pacer.wait();
        }
    }, &stats));
    const ArrivalCheck arrivals = checkArrivals(arrivalLog.read(), 0x12345678, 3000, kPackets);

    // The packet sent 400 packets late is itself one late drop. Beyond it,
    // only an in-order packet that reached the host too late to be heard in
    // full may cost up to a packet of tone: dropped past its playout point,
    // or heard in part. So may a packet counted as missedPlayout (#185),
    // written after playout had read some or all of it.
    const size_t late = arrivals.late + static_cast<size_t>(stats.missedPlayout);
    const size_t tone = countNear(region, 0.25f);
    const size_t silence = countNear(region, 0.0f);
    const size_t want = static_cast<size_t>(kPackets) * kFramesPerPacket;
    const std::string why = dropSummary(stats, pacer) + "; " + arrivalSummary(arrivals);
    CHECK(arrivals.seen == kPackets, "every in-order packet should reach the arrival log (got " << arrivals.seen << ")");
    CHECK(countNear(region, 0.9f) == 0, "the late packet should not be played");
    CHECK(tone <= want && tone + late * kFramesPerPacket >= want,
          "every in-order packet should still be played (got " << tone << " of " << want << " samples; " << why << ")");
    CHECK(silence <= late * kFramesPerPacket,
          "a late packet should not cause silence (got " << silence << " samples; " << why << ")");
}

void testInterleavedSecondSourceIsIgnored() {
    std::cout << "RX ignores an interleaved second source" << std::endl;

    constexpr uint16_t kPackets = 100;
    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer;
    ArrivalLog arrivalLog("239.69.99.6", testPort(25018));
    const auto region = heardRegion(receiveAndListen("239.69.99.6", testPort(25018), [&](LoopbackSender& sender) {
        for (uint16_t i = 0; i < kPackets; ++i) {
            sender.sendL24(static_cast<uint16_t>(5000 + i), i * kFramesPerPacket, 2, 0.25f, 0xAAAA0001);
            sender.sendL24(static_cast<uint16_t>(20000 + i), 777 + i * kFramesPerPacket, 2, 0.9f, 0xBBBB0002);
            pacer.wait();
        }
    }, &stats));
    const ArrivalCheck arrivals = checkArrivals(arrivalLog.read(), 0xAAAA0001, 5000, kPackets);

    // A packet of the first source that reached the host too late to be
    // heard in full, or one counted as missedPlayout, may cost up to a packet
    // of tone. With neither, every sample of the first source is heard.
    const size_t late = arrivals.late + static_cast<size_t>(stats.missedPlayout);
    const size_t tone = countNear(region, 0.25f);
    const size_t silence = countNear(region, 0.0f);
    const size_t want = static_cast<size_t>(kPackets) * kFramesPerPacket;
    const std::string why = dropSummary(stats, pacer) + "; " + arrivalSummary(arrivals);
    std::cout << "  first source: " << tone << " of " << want << " samples played; " << why << std::endl;
    CHECK(arrivals.seen == kPackets,
          "every packet of the first source should reach the arrival log (got " << arrivals.seen << ")");
    CHECK(countNear(region, 0.9f) == 0, "the second source should never be played");
    CHECK(tone <= want && tone + late * kFramesPerPacket >= want,
          "the first source should play uninterrupted (got " << tone << " of " << want << " samples; " << why << ")");
    CHECK(silence <= late * kFramesPerPacket,
          "the second source should not cause silence (got " << silence << " samples; " << why << ")");
}

void runRestartBehindPlayout(const char* group, uint16_t port, uint32_t restartSsrc, const char* label) {
    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer = restartPacer();
    uint16_t sent = 0;
    const auto samples = receiveAndListen(group, port, [restartSsrc, &pacer, &sent](LoopbackSender& sender) {
        sendRun(sender, pacer, 6000, 200 * kFramesPerPacket, 60, 0.25f, 0x12345678);
        pacer.clearCounts();
        // Restart with timestamps ~150 packets behind where playout has reached
        sent = sendRestartRun(sender, pacer, 5900, 110 * kFramesPerPacket, 150, -0.5f, restartSsrc);
    }, &stats);

    const size_t played = countNear(samples, -0.5f) / kFramesPerPacket;
    const size_t limit = restartPlayLimit(TestWait::timingLimit<size_t>(100, 30), pacer);
    std::cout << "  " << label << ": " << played << " of " << sent << " packets played, " << stallSummary(pacer)
              << ", missed playout " << stats.missedPlayout << std::endl;
    // As above: how soon the restart is followed is a timing limit
    CHECK(played >= limit, label << ": the restarted stream should play (got " << played << " of " << sent
                                 << " packets, want "
                                 << limit << ", " << pacer.stalls() << " sender stalls, " << dropSummary(stats, pacer)
                                 << ")");
}

void testRestartBehindPlayoutIsFollowed() {
    std::cout << "RX follows a restart that lands behind playout" << std::endl;
    runRestartBehindPlayout("239.69.99.7", testPort(25020), 0x12345678, "same SSRC");
    runRestartBehindPlayout("239.69.99.8", testPort(25022), 0x0BADF00D, "new SSRC");
}

void testOutageKeepsTimeline() {
    std::cout << "RX outage plays as its own length of silence" << std::endl;

    constexpr uint16_t kOutagePackets = 40;
    RTPReceiver::PlacementStatistics stats{};
    SendPacer pacer;
    ArrivalLog arrivalLog("239.69.99.9", testPort(25024));
    const auto region = heardRegion(receiveAndListen("239.69.99.9", testPort(25024), [&pacer](LoopbackSender& sender) {
        // Packets 30..69 are lost in a 40 ms outage
        sendRun(sender, pacer, 7000, 0, 100, 0.25f, 0x12345678,
                [](uint16_t i) { return i >= 30 && i < 30 + kOutagePackets; });
    }, &stats));

    const ArrivalCheck arrivals = checkArrivals(arrivalLog.read(), 0x12345678, 7000, 100);

    // Judged by arrival, as the lost packet above (#395)
    CHECK(arrivals.seen == 100 - kOutagePackets,
          "every packet outside the outage should reach the arrival log (got " << arrivals.seen << ")");
    checkHeardRun(region, 100 - kOutagePackets, kOutagePackets, arrivals.late + static_cast<size_t>(stats.missedPlayout),
                  dropSummary(stats, pacer) + "; " + arrivalSummary(arrivals), "the outage");
}

// ---------------------------------------------------------------------------
// #185: a packet that arrived on time but was written after the IO thread had
// read its positions plays as silence. Placement judges it by its kernel
// arrival time, so no drop counter sees it: missedPlayout must. So must the
// packet the read point was inside, whose first frames play as silence (#327).
//
// The receive thread is stopped with thread_suspend while packets queue in
// its socket and this thread plays the IO thread. Nothing is read between
// resuming the receive thread and it writing the queued packets, so in a
// stalled run every packet is exactly one of heard in full, counted or
// dropped.
// ---------------------------------------------------------------------------
std::vector<thread_act_t> taskThreads() {
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return {};
    std::vector<thread_act_t> threads(list, list + count);
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), count * sizeof(thread_act_t));
    return threads;
}

struct MissedPlayoutRun {
    size_t wholePackets{0};    // heard in full
    size_t partialSamples{0};  // of a packet the read point was inside when it was written
    uint64_t received{0};
    RTPReceiver::PlacementStatistics stats{};

    // Packets not heard in full
    size_t unheard(size_t sent) const { return sent - wholePackets; }
    uint64_t accounted() const { return stats.missedPlayout + stats.lateDrops + stats.earlyDrops; }
};

MissedPlayoutRun runMissedPlayout(const char* group, uint16_t port, uint16_t packets, std::chrono::milliseconds stall,
                                  bool reading) {
    RxHarness harness;
    const std::vector<thread_act_t> before = taskThreads();
    RTPReceiver receiver(makeRxSDP(group, port, 2), makeMapping(2, 0), harness.context());
    CHECK(receiver.start(), "receiver should start");
    // Stays: lets the receive thread reach poll() before it is suspended, which the receiver has no signal for
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // The receiver's thread is the one start() created
    std::vector<thread_act_t> receiveThreads;
    for (thread_act_t thread : taskThreads()) {
        if (std::find(before.begin(), before.end(), thread) == before.end()) receiveThreads.push_back(thread);
    }
    CHECK(!receiveThreads.empty(), "the receive thread should be found");

    // Allocated before the receive thread is stopped
    std::vector<float> heard;
    heard.reserve(48000);
    std::vector<float> frames(4096 * 128);
    int64_t next = harness.readPositionNow();
    const auto pump = [&] {
        const int64_t target = harness.readPositionNow();
        while (reading && next < target) {
            const auto count = static_cast<size_t>(std::min<int64_t>(target - next, 4096));
            std::fill(frames.begin(), frames.begin() + count * 128, 0.0f);
            harness.routing.read([&](const RxRouting::Route& route) {
                route.buffer->read(next, count, frames.data(), 128, route.deviceChannelStart);
            });
            for (size_t f = 0; f < count; ++f) heard.push_back(frames[f * 128]);
            next += static_cast<int64_t>(count);
        }
    };

    LoopbackSender sender(group, port);
    AudioThreadPriority::configureForRealTime();
    pump();
    const bool stalled = stall.count() > 0;
    if (stalled) {
        for (thread_act_t thread : receiveThreads) thread_suspend(thread);
    }
    const auto start = std::chrono::steady_clock::now();
    for (uint16_t i = 0; i < packets; ++i) {
        sender.sendL24(static_cast<uint16_t>(8000 + i), i * kFramesPerPacket, 2, 0.25f);
        std::this_thread::sleep_until(start + std::chrono::milliseconds(i + 1));
        pump();
    }
    if (stalled) {
        std::this_thread::sleep_until(start + stall);
        pump();
        for (thread_act_t thread : receiveThreads) thread_resume(thread);
    }
    AudioThreadPriority::restoreNormalPriority();

    MissedPlayoutRun run;
    // No reads until the queued packets are written
    TestWait::waitUntil([&] { return receiver.getStatistics().packetsReceived >= packets; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let playout pass the last packet
    pump();

    run.received = receiver.getStatistics().packetsReceived;
    run.stats = receiver.getPlacementStatistics();
    receiver.stop();
    for (thread_act_t thread : receiveThreads) mach_port_deallocate(mach_task_self(), thread);

    const size_t tone = countNear(heard, 0.25f);
    run.wholePackets = tone / kFramesPerPacket;
    run.partialSamples = tone % kFramesPerPacket;
    return run;
}

std::string missedPlayoutSummary(const MissedPlayoutRun& run, uint16_t packets) {
    std::ostringstream out;
    out << run.wholePackets << " of " << packets << " packets heard in full, " << run.partialSamples
        << " samples of another, missed playout " << run.stats.missedPlayout << ", late drops " << run.stats.lateDrops
        << ", early drops " << run.stats.earlyDrops << ", " << run.received << " received";
    return out.str();
}

void testMissedPlayoutIsCounted() {
    std::cout << "#185: RX packets written after playout passed them are counted" << std::endl;

    constexpr uint16_t kPackets = 30;

    // Receive thread stopped for the whole 30 ms run, 8 ms link offset: about
    // the first 22 packets are written behind the read point
    const MissedPlayoutRun stalled =
        runMissedPlayout("239.69.99.210", testPort(25310), kPackets, std::chrono::milliseconds(30), true);
    std::cout << "  30 ms stall: " << missedPlayoutSummary(stalled, kPackets) << std::endl;
    CHECK(stalled.received == kPackets, "every packet should be received after the stall (got " << stalled.received << ")");
    CHECK(stalled.stats.missedPlayout > 0 && stalled.accounted() >= kPackets / 2,
          "a 30 ms stall should put most of the run behind playout (" << missedPlayoutSummary(stalled, kPackets) << ")");
    CHECK(stalled.accounted() == stalled.unheard(kPackets),
          "every packet not heard in full should be counted, and no other ("
              << stalled.unheard(kPackets) << " not heard in full; " << missedPlayoutSummary(stalled, kPackets) << ")");

    // No stall: nothing heard in full may be counted, so a run heard in full
    // counts 0. The machine may still hold the receive thread back, which is
    // what the counter is for; those packets are not heard in full.
    const MissedPlayoutRun quiet = runMissedPlayout("239.69.99.211", testPort(25312), kPackets, std::chrono::milliseconds(0), true);
    std::cout << "  no stall: " << missedPlayoutSummary(quiet, kPackets) << std::endl;
    CHECK(quiet.received == kPackets, "every packet should be received (got " << quiet.received << ")");
    CHECK(quiet.accounted() + quiet.wholePackets <= kPackets,
          "no packet that was heard in full should be counted (" << missedPlayoutSummary(quiet, kPackets) << ")");
    CHECK(quiet.wholePackets + quiet.accounted() >= kPackets,
          "every packet not heard in full should be counted (" << missedPlayoutSummary(quiet, kPackets) << ")");

    // Nothing reading: playout has passed nothing, however long the stall
    const MissedPlayoutRun unread =
        runMissedPlayout("239.69.99.212", testPort(25314), kPackets, std::chrono::milliseconds(30), false);
    std::cout << "  30 ms stall, nothing reading: " << missedPlayoutSummary(unread, kPackets) << std::endl;
    CHECK(unread.received == kPackets && unread.stats.missedPlayout == 0,
          "packets written before the first read should never be counted (" << missedPlayoutSummary(unread, kPackets)
                                                                           << ")");
}

// ---------------------------------------------------------------------------
// #137: the IO thread reads a whole Core Audio buffer whose start can be one
// IO period behind now. A 4096-frame read therefore spans about
// ioBuf + 2 * linkOffset frames; the old 4096-frame ring lost its oldest
// ~8% to overwrites and played them as silence.
// ---------------------------------------------------------------------------
void testLargeIoBufferReadsTheWholeCycle() {
    std::cout << "#137: a 4096-frame IO read is served completely" << std::endl;

    constexpr size_t kIoFrames = 4096;
    constexpr uint16_t kPackets = 600;  // 600 ms, more than the read window

    // A sender stalled by a loaded machine delivers packets after their
    // playout time, and the receiver drops them; a stall before the window
    // is pinned moves it past the last packet. Those are scheduling results,
    // not capacity ones, so such a run is repeated (up to three times).
    // Overwrites in a ring that is too small happen in every run.
    size_t valid = 0;
    uint64_t lateDrops = 0;
    uint64_t received = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        RxHarness harness;
        RTPReceiver receiver(makeRxSDP("239.69.99.203", testPort(25306), 2), makeMapping(2, 0), harness.context());
        CHECK(receiver.start(), "receiver should start");

        LoopbackSender sender("239.69.99.203", testPort(25306));
        AudioThreadPriority::configureForRealTime();
        auto next = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastSent;
        for (uint16_t i = 0; i < kPackets; ++i) {
            sender.sendL24(i, i * kFramesPerPacket, 2, 0.25f);
            lastSent = std::chrono::steady_clock::now();
            std::this_thread::sleep_until(next += std::chrono::milliseconds(1));
        }

        // Pin the end of the window now, while the stream is still the newest
        // data. Draining (below) lets wall-clock time run past the last packet,
        // which would move a now-relative window beyond what was sent.
        const int64_t readEnd = harness.readPositionNow();
        const bool pinnedLate = std::chrono::steady_clock::now() - lastSent > std::chrono::milliseconds(2);
        AudioThreadPriority::restoreNormalPriority();

        // Let the receive thread drain the socket before reading. Slower builds
        // (sanitizers) must not turn this capacity test into a scheduling test.
        TestWait::waitUntil([&] { return receiver.getStatistics().packetsReceived >= kPackets; });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // The oldest cycle the HAL can ask for: one IO buffer behind the read
        // point (which is already link-offset behind the media clock).
        const int64_t start = readEnd - static_cast<int64_t>(kIoFrames);
        std::vector<float> out(kIoFrames * 128, -1.0f);
        valid = 0;
        harness.routing.read([&](const RxRouting::Route& route) {
            valid += route.buffer->read(start, kIoFrames, out.data(), 128, route.deviceChannelStart);
        });
        lateDrops = receiver.getPlacementStatistics().lateDrops;
        received = receiver.getStatistics().packetsReceived;
        receiver.stop();
        if (valid == kIoFrames || (lateDrops == 0 && received == kPackets && !pinnedLate)) {
            break;
        }
    }

    CHECK(valid == kIoFrames, "a 4096-frame IO read should return every frame (got "
                                  << valid << " of " << kIoFrames << ", " << lateDrops << " late drops, "
                                  << received << " of " << kPackets << " packets received)");
}

// ---------------------------------------------------------------------------
// kAudioStreamPropertyIsActive belongs to the HAL: it activates the streams
// its clients use. The device must not change it on IO start/stop, because
// libASPL's Stream::SetIsActive() sends a property-change notification, and
// AudioServerPlugIn.h forbids devices from notifying changes that affect IO.
// ---------------------------------------------------------------------------
void testIOStartStopLeavesStreamActivityToHAL() {
    std::cout << "IO start/stop leaves stream activity to the HAL" << std::endl;
    useEmptyConfig("streamactive");

    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    // The HAL deactivates a stream no client uses (here: the output)
    device->GetOutputStream()->SetIsActive(false);

    device->StartIO(device->GetID(), 0);
    CHECK(!device->GetOutputStream()->GetIsActive(), "starting IO must not reactivate a stream the HAL deactivated");
    CHECK(device->GetInputStream()->GetIsActive(), "starting IO must leave the input stream as the HAL set it");

    device->StopIO(device->GetID(), 0);
    CHECK(device->GetInputStream()->GetIsActive(), "stopping IO must not deactivate streams (the HAL owns that property)");
}

} // namespace

// ---------------------------------------------------------------------------
// Real-time threads get the time-constraint policy, with the period they ask
// for (#62). The extended + precedence policy they had before still woke
// about 115 us late on every timer, a whole packet at 125 us packet time.
// configureForRealTime reports success only when the policy is applied.
// ---------------------------------------------------------------------------
namespace {

// The thread's time-constraint policy, or nullopt if it has none.
std::optional<thread_time_constraint_policy_data_t> timeConstraintOf(thread_act_t thread) {
    thread_time_constraint_policy_data_t policy{};
    mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t getDefault = FALSE;
    if (thread_policy_get(thread, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy), &count,
                          &getDefault) != KERN_SUCCESS || getDefault) {
        return std::nullopt;
    }
    return policy;
}

int64_t ticksToMicroseconds(uint32_t ticks) {
    return static_cast<int64_t>(std::llround(static_cast<double>(ticks) / HostTimebase::current().ticksPerSecond() * 1e6));
}

// The time-constraint periods of every thread in this process, in microseconds, sorted.
std::vector<int64_t> timeConstraintPeriods() {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    std::vector<int64_t> periods;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return periods;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        if (const auto policy = timeConstraintOf(threads[i])) periods.push_back(ticksToMicroseconds(policy->period));
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
    std::sort(periods.begin(), periods.end());
    return periods;
}

} // namespace

void testRealTimePriorityReportsSuccess() {
    std::cout << "#62: real-time threads get the time-constraint policy they ask for" << std::endl;
    bool reported = false;
    std::optional<thread_time_constraint_policy_data_t> applied;
    std::optional<thread_time_constraint_policy_data_t> restored;
    std::thread([&] {
        reported = AudioThreadPriority::configureForRealTime(std::chrono::microseconds(250));
        applied = timeConstraintOf(pthread_mach_thread_np(pthread_self()));
        AudioThreadPriority::restoreNormalPriority();
        restored = timeConstraintOf(pthread_mach_thread_np(pthread_self()));
    }).join();
    CHECK(reported, "configureForRealTime should report the success");
    CHECK(applied && ticksToMicroseconds(applied->period) == 250 && applied->computation <= applied->constraint &&
              applied->constraint <= applied->period && applied->computation > 0,
          "the thread should run with a 250 us time-constraint policy (period "
              << (applied ? ticksToMicroseconds(applied->period) : -1) << " us)");
    CHECK(!restored, "restoreNormalPriority should return the thread to the standard policy");

    // The receive and transmit threads, at their packet time (capped at the 1 ms they poll at)
    useEmptyConfig("rtpolicy");
    const std::vector<int64_t> before = timeConstraintPeriods();
    RxHarness harness;
    TxRouting txRouting;
    {
        StreamManager manager(harness.context(), TxContext{harness.clock, txRouting}, testSap());
        SDPSession fast = makeRxSDP("239.69.99.140", testPort(25170), 2);
        fast.ptime = 0.125;
        fast.framecount = 6;
        CHECK(!manager.addStream(fast, makeMapping(2, 0)).isNull(), "a 125 us RX stream should be added");
        CHECK(!manager.createTxStream("RT TX", "239.69.99.141", testPort(25172), 2, makeMapping(2, 0), kHostOnly).isNull(),
              "a TX stream should be created");
        manager.setIOActive(true);

        // Each thread sets its own policy once it runs
        const std::vector<int64_t> wanted{125, 1000};
        const auto addedPeriods = [&] {
            std::vector<int64_t> periods = timeConstraintPeriods();
            for (int64_t period : before) {
                const auto it = std::find(periods.begin(), periods.end(), period);
                if (it != periods.end()) periods.erase(it);
            }
            return periods;
        };
        TestWait::waitUntil([&] { return addedPeriods() == wanted; });
        const std::vector<int64_t> added = addedPeriods();
        std::ostringstream periods;
        for (int64_t period : added) periods << period << " ";
        CHECK(added == wanted,
              "the RX thread runs at 125 us and the TX thread at 1000 us (got: " << periods.str() << ")");
        manager.setIOActive(false);
    }
}

// Holds one thread until the device's destruction has started, then a little
// longer, so that the destructor goes on meanwhile if it doesn't wait
class HeldUntilTeardown {
public:
    /// On the thread to hold. Holds the first caller only; returns whether it did.
    bool hold() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (held_) return false;
        held_ = true;
        changed_.notify_all();
        if (changed_.wait_for(lock, std::chrono::seconds(30), [this] { return tearingDown_; })) {
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return true;
    }
    /// Once a thread is held: let it go on. Returns whether one was.
    bool startTeardown(std::chrono::seconds limit) {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool held = changed_.wait_for(lock, limit, [this] { return held_; });
        tearingDown_ = true;
        changed_.notify_all();
        return held;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool held_ = false;
    bool tearingDown_ = false;
};

// #58: the device cleared ptpClock_ before PTP's thread had ended, which was
// null then when OnPtpChanged read it. That thread is held just before.
void testPtpLockChangeDuringTeardown() {
    std::cout << "#58: a PTP lock change while the device is destroyed" << std::endl;
    useEmptyConfig("ptp-teardown");
    usePtpSettings(R"({"enabled": true, "interface": "lo0"})");
    HeldUntilTeardown held;
    std::atomic<bool> returned{false};
    auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
    AES67DeviceTestAccess::onPtpChanged(*device, [&] {
        if (held.hold()) returned = true;
    });
    device->Initialize();

    PtpTest::ScriptedMaster::Settings settings;
    PtpTest::ScriptedMaster master(settings);
    CHECK(held.startTeardown(std::chrono::seconds(25)), "the device sees the lock");
    device.reset();
    CHECK(returned, "the device waits for PTP's thread before it is gone");
    noPtpSettings();
}

namespace teardown {
HeldUntilTeardown held;
const AES67Device* device = nullptr;
size_t ratesRead = 0;  // read once the device is gone

OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
                           const AudioObjectPropertyAddress* addresses) {
    const bool ratesChange = std::any_of(addresses, addresses + count, [](const AudioObjectPropertyAddress& a) {
        return a.mSelector == kAudioDevicePropertyAvailableNominalSampleRates;
    });
    if (ratesChange && held.hold()) ratesRead = device->GetAvailableSampleRates().size();
    return kAudioHardwareNoError;
}
OSStatus copyFromStorage(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef* data) {
    *data = nullptr;
    return kAudioHardwareUnspecifiedError;
}
OSStatus writeToStorage(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef) { return kAudioHardwareNoError; }
OSStatus deleteFromStorage(AudioServerPlugInHostRef, CFStringRef) { return kAudioHardwareNoError; }
OSStatus requestConfigurationChange(AudioServerPlugInHostRef, AudioObjectID, UInt64, void*) {
    return kAudioHardwareNoError;
}
const AudioServerPlugInHostInterface host = {propertiesChanged, copyFromStorage, writeToStorage,
                                             deleteFromStorage, requestConfigurationChange};
} // namespace teardown

// #529: Core Audio may read the rates from inside the notice, and they come
// from the stream manager, so that must stay until the call has returned
void testRatesNoticeDuringTeardown() {
    std::cout << "#529: the rates are read from a notice while the device is destroyed" << std::endl;
    useEmptyConfig("rates-teardown");
    auto context = std::make_shared<aspl::Context>();
    context->Host = &teardown::host;
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    teardown::device = device.get();
    CHECK(!device->GetStreamManager()->addStream(makeRxSDP("239.69.99.244", testPort(25432), 2), makeMapping(2, 0))
               .isNull(), "a stream is added");

    CHECK(teardown::held.startTeardown(std::chrono::seconds(25)), "Core Audio is told that the rates changed");
    device.reset();
    // Every rate if the stream manager had gone, none if the call wasn't waited for
    CHECK(teardown::ratesRead == 1, "the stream's rate alone is offered until then (read " << teardown::ratesRead
                                                                                           << ")");
}

// #529: Core Audio may make a notice wait until StopIO returns. StopIO waits
// for the receive threads, so none of them may be the one that waits.
namespace stopio {
std::mutex mutex;
std::condition_variable changed;
int held = 0;                 // notices that wait or have waited
bool stopReturned = false;
bool released = false;        // a wait is over
bool releasedByStop = false;  // because StopIO returned, not by the time limit

OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
                           const AudioObjectPropertyAddress* addresses) {
    const bool holds = std::any_of(addresses, addresses + count, [](const AudioObjectPropertyAddress& a) {
        return a.mSelector == kAudioObjectPropertyElementName || a.mSelector == kAudioDevicePropertyClockIsStable;
    });
    std::unique_lock<std::mutex> lock(mutex);
    if (!holds || stopReturned) return kAudioHardwareNoError;
    ++held;
    releasedByStop = changed.wait_for(lock, std::chrono::seconds(10), [] { return stopReturned; });
    released = true;
    changed.notify_all();
    return kAudioHardwareNoError;
}
const AudioServerPlugInHostInterface host = {propertiesChanged, teardown::copyFromStorage, teardown::writeToStorage,
                                             teardown::deleteFromStorage, teardown::requestConfigurationChange};
} // namespace stopio

void testStopIODoesNotWaitForANotice() {
    std::cout << "#529: StopIO returns while Core Audio holds a notice" << std::endl;
    useDeviceRxConfig("stopio-notice");
    auto context = std::make_shared<aspl::Context>();
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    CHECK(TestWait::waitUntil([&] { return AES67DeviceTestAccess::noticesSent(*device); }), "nothing left to tell");
    context->Host = &stopio::host;
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");

    // A second stream names its channels: Core Audio holds that notice
    CHECK(!device->GetStreamManager()->addStream(makeRxSDP("239.69.99.246", testPort(25436), 2), makeMapping(2, 16))
               .isNull(), "a stream is added");
    const bool told = TestWait::waitUntil([] {
        std::lock_guard<std::mutex> lock(stopio::mutex);
        return stopio::held > 0;
    });
    CHECK(told, "Core Audio is told of the channel names");

    // The first packet makes the first stream the clock's reference, and its
    // receive thread reports that the clock is no longer stable
    LoopbackSender sender(kDeviceRxGroup, kDeviceRxPort);
    uint32_t packet = 0;
    CHECK(TestWait::waitUntil([&] {
        sender.sendL24(static_cast<uint16_t>(packet), packet * kFramesPerPacket, 8, 0.5f);
        ++packet;
        return !device->GetClockIsStable();
    }), "the clock isn't stable once a stream steers it");

    CHECK(device->StopIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    {
        std::unique_lock<std::mutex> lock(stopio::mutex);
        stopio::stopReturned = true;
        stopio::changed.notify_all();
        if (told) stopio::changed.wait(lock, [] { return stopio::released; });
        CHECK(stopio::releasedByStop, "StopIO returned while the notice was held");
    }
    device.reset();
}

// Core Audio stops and starts IO each time it is told that the clock's
// stability changed. A start and a stop of IO change it themselves when a
// stream steers the clock, so telling it while IO runs never ended.
namespace clockstable {
std::atomic<int> notices{0};

OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
                           const AudioObjectPropertyAddress* addresses) {
    notices += static_cast<int>(std::count_if(addresses, addresses + count, [](const AudioObjectPropertyAddress& a) {
        return a.mSelector == kAudioDevicePropertyClockIsStable;
    }));
    return kAudioHardwareNoError;
}
const AudioServerPlugInHostInterface host = {propertiesChanged, teardown::copyFromStorage, teardown::writeToStorage,
                                             teardown::deleteFromStorage, teardown::requestConfigurationChange};
} // namespace clockstable

void testReceivedStreamSendsNoClockStableNotice() {
    std::cout << "A received stream that steers the clock doesn't make Core Audio restart IO" << std::endl;
    useDeviceRxConfig("clock-stable-rx");
    clockstable::notices = 0;
    auto context = std::make_shared<aspl::Context>();
    context->Host = &clockstable::host;
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    const auto allSent = [&] { return AES67DeviceTestAccess::noticesSent(*device); };

    LoopbackSender sender(kDeviceRxGroup, kDeviceRxPort);
    uint32_t packet = 0;
    for (int session = 0; session < 2; ++session) {
        CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
        CHECK(TestWait::waitUntil([&] {
            sender.sendL24(static_cast<uint16_t>(packet), packet * kFramesPerPacket, 8, 0.5f);
            ++packet;
            return !device->GetClockIsStable();
        }), "whoever asks is told that the clock isn't stable");
        // The receive thread changes the answer first and reports it a moment later
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(TestWait::waitUntil(allSent), "the notifier has nothing left to do");
        CHECK(clockstable::notices == 0, "no notice while IO runs (got " << clockstable::notices << ")");
        CHECK(device->StopIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
        CHECK(device->GetClockIsStable(), "stable again without the stream");
        CHECK(TestWait::waitUntil(allSent), "the notifier has nothing left to do");
        CHECK(clockstable::notices == 0, "nor after it, as it is what Core Audio knows (got "
                                             << clockstable::notices << ")");
    }
}

// StopIO stops the receivers one by one. The first may be the one that steers
// the clock: the next packet of another then steers it, until that stops too.
void testStoppingTwoStreamsSendsNoClockStableNotice() {
    std::cout << "Two received streams: stopping them one by one sends no clock notice" << std::endl;
    const std::string path = useEmptyConfig("clock-stable-two");
    const char* const groups[] = {kDeviceRxGroup, "239.69.99.246"};
    const uint16_t ports[] = {static_cast<uint16_t>(kDeviceRxPort), testPort(25436)};
    writeStreamsFile(path, {savedEntry(makeRxSDP(groups[0], ports[0], 2), makeMapping(2, 0), true),
                            savedEntry(makeRxSDP(groups[1], ports[1], 2), makeMapping(2, 2), true)});
    clockstable::notices = 0;
    auto context = std::make_shared<aspl::Context>();
    context->Host = &clockstable::host;
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();

    // Either stream can be the one that stops first, so each steers the clock in turn
    for (int session = 0; session < 20; ++session) {
        CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
        std::atomic<bool> sending{true};
        std::atomic<bool> both{false};
        std::thread network([&] {
            LoopbackSender first(groups[session % 2], ports[session % 2]);
            LoopbackSender second(groups[1 - session % 2], ports[1 - session % 2]);
            for (uint32_t packet = 0; sending; ++packet) {
                first.sendL24(static_cast<uint16_t>(packet), packet * kFramesPerPacket, 2, 0.5f);
                if (both) second.sendL24(static_cast<uint16_t>(packet), packet * kFramesPerPacket, 2, 0.5f);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        CHECK(TestWait::waitUntil([&] { return !device->GetClockIsStable(); }), "the first stream steers the clock");
        both = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(device->StopIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
        sending = false;
        network.join();
        CHECK(device->GetClockIsStable(), "stable once both have stopped");
    }
    CHECK(TestWait::waitUntil([&] { return AES67DeviceTestAccess::noticesSent(*device); }),
          "the notifier has nothing left to do");
    CHECK(clockstable::notices == 0, "Core Audio is told nothing (got " << clockstable::notices << ")");
}

void testClockStableNoticeWaitsForIOToStop() {
    std::cout << "PTP locks while IO runs: Core Audio is told once IO has stopped" << std::endl;
    useEmptyConfig("clock-stable-ptp");
    usePtpSettings(R"({"enabled": true, "interface": "lo0"})");
    clockstable::notices = 0;
    auto context = std::make_shared<aspl::Context>();
    context->Host = &clockstable::host;
    auto device = std::make_shared<AES67Device>(context);
    device->Initialize();
    const auto allSent = [&] { return AES67DeviceTestAccess::noticesSent(*device); };
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start");

    PtpTest::ScriptedMaster::Settings settings;
    PtpTest::ScriptedMaster master(settings);
    CHECK(TestWait::waitUntil([&] { return device->GetClockIsStable(); }, std::chrono::seconds(25)),
          "stable once the master is followed");
    // The PTP thread changes the answer first and reports it a moment later
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(TestWait::waitUntil(allSent), "the notifier has nothing left to do");
    CHECK(clockstable::notices == 0, "no notice while IO runs (got " << clockstable::notices << ")");

    CHECK(device->StopIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    CHECK(TestWait::waitUntil([] { return clockstable::notices == 1; }), "told once IO has stopped");

    // Nothing changed since: the next session ends without a notice
    CHECK(device->StartIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should start again");
    CHECK(device->StopIO(device->GetID(), 0) == kAudioHardwareNoError, "IO should stop again");
    CHECK(TestWait::waitUntil(allSent), "the notifier has nothing left to do");
    CHECK(clockstable::notices == 1, "and not again (got " << clockstable::notices << ")");
    device.reset();
    noPtpSettings();
}

// ---------------------------------------------------------------------------
// Two copies of a test binary at once must not share ports (#254). Each lane
// moves a binary's ports by a stride; the lanes of one row must not overlap,
// nor reach the next row. This process holds its lane, so a second claimant
// gets another lane or none.
// ---------------------------------------------------------------------------
void testCopiesClaimDifferentPortLanes() {
    std::cout << "Test port lanes don't overlap, and a second process can't take this one's" << std::endl;

    // Within a row, each lane ends before the next starts, and the top lane
    // ends below the row's limit
    for (const PortRow& row : kPortRows) {
        for (int lane = 0; lane < kTestPortLanes; ++lane) {
            const int first = laneShiftedPort(row.first, row.stride, lane);
            const int last = laneShiftedPort(row.last, row.stride, lane);
            CHECK(first == row.first + row.stride * lane, row.what << " lane " << lane << " starts at " << first);
            if (lane + 1 < kTestPortLanes) {
                const int nextFirst = laneShiftedPort(row.first, row.stride, lane + 1);
                CHECK(last < nextFirst, row.what << " lane " << lane << " ends at " << last
                                                 << ", past lane " << lane + 1 << " at " << nextFirst);
            } else {
                CHECK(last < row.limit, row.what << " top lane ends at " << last << ", past " << row.limit);
            }
        }
    }
    // No lane of one row meets any lane of another
    for (const PortRow& a : kPortRows) {
        for (const PortRow& b : kPortRows) {
            if (&a == &b) continue;
            for (int laneA = 0; laneA < kTestPortLanes; ++laneA) {
                for (int laneB = 0; laneB < kTestPortLanes; ++laneB) {
                    const int aFirst = a.first + a.stride * laneA, aLast = a.last + a.stride * laneA;
                    const int bFirst = b.first + b.stride * laneB, bLast = b.last + b.stride * laneB;
                    CHECK(aLast < bFirst || bLast < aFirst, a.what << " lane " << laneA << " meets " << b.what
                                                                   << " lane " << laneB);
                }
            }
        }
    }
    CHECK(laneShiftedPort(25000, kCriticalPathRtpLaneStride, 0) == 25000 &&
              laneShiftedPort(25000, kCriticalPathRtpLaneStride, 1) == 27000 &&
              laneShiftedPort(25000, kCriticalPathRtpLaneStride, 2) == 29000,
          "TestCriticalPathRegressions RTP lanes start at 25000, 27000 and 29000");
    CHECK(laneShiftedPort(31339, kPtpLaneStride, 0) == 31339 && laneShiftedPort(31339, kPtpLaneStride, 1) == 31369 &&
              laneShiftedPort(31339, kPtpLaneStride, 2) == 31399,
          "this binary's PTP lanes start at 31339, 31369 and 31399");
    CHECK(laneShiftedPort(19875, kSapLaneStride, 0) == 19875 && laneShiftedPort(19875, kSapLaneStride, 1) == 19895 &&
              laneShiftedPort(19875, kSapLaneStride, 2) == 19915,
          "this binary's SAP lanes are 19875, 19895 and 19915");

    // This process uses its own lane's ports
    const int lane = testPortLane();
    CHECK(lane >= 0 && lane < kTestPortLanes, "the lane is one of " << kTestPortLanes << " (" << lane << ")");
    CHECK(testPort(25000) == laneShiftedPort(25000, kCriticalPathRtpLaneStride, lane), "RTP ports are on this lane");
    CHECK(testSapPort() == laneShiftedPort(AES67_SAP_TEST_PORT, kSapLaneStride, lane), "the SAP port is on this lane");
    CHECK(PtpTest::testEventPort() == laneShiftedPort(AES67_PTP_TEST_EVENT_PORT, kPtpLaneStride, lane),
          "the PTP ports are on this lane");

    const TestSupport::detail::LaneClaim other = TestSupport::detail::tryClaimLane();
    CHECK(other.fd >= 0 || other.lane == -1, "a second claim gets a free lane or none (lane " << other.lane << ")");
    CHECK(other.lane != lane, "a second claim never gets this process's lane " << lane);
    if (other.fd >= 0) close(other.fd);
}

int main() {
    // No test may pick up a real ptp.json: PTP only where a test asks for it
    noPtpSettings();
    testCopiesClaimDifferentPortLanes();
    testMixedOutputReachesTxBuffers();
    testInputReadsByDeviceTime();
    testDeviceSampleRate();
    testDeviceLatencySetting();
    testChannelNames();
    testDeviceNameAndUID();
    testVolumeAndMuteControls();
    testControlsAreNotRestored();
    testDeviceClockFromMediaClock();
    testRealTimePriorityReportsSuccess();
    testIOStartStopLeavesStreamActivityToHAL();
    testDeviceClockFollowsReceivedStream();
    testClockSourceSettingLimitsTheClock();
    testPtpIsOffByDefault();
    testPtpServoSettingsReachTheServo();
    testExpectedGrandmastersReachTheReceiver();
    testPtpSettingsReachTheReceiver();
    testClockPropertiesReadWhilePtpStarts();
    testTxMarksAreJudgedAgainstThePreviousPacket();
    testTxLagIsJudgedOverRuns();
    testPtpTakesTheDeviceClock();
    testPtpLockChangeDuringTeardown();
    testRatesNoticeDuringTeardown();
    testStopIODoesNotWaitForANotice();
    testReceivedStreamSendsNoClockStableNotice();
    testStoppingTwoStreamsSendsNoClockStableNotice();
    testClockStableNoticeWaitsForIOToStop();
    testTxOptionsAreSaved();
    testInterfaceSettingSurvivesReloadAndSave();
    testFractionalPtimeSurvivesReload();
    testStreamsRestartWhenTheirInterfaceChanges();
    testAutoStreamsRestartWhenTheirRouteChanges();
    testInterfaceIsWatchedBeforeTheStreamStarts();
    testFailingSenderGetsANewSocket();
    testSilentGroupsAreJoinedAgain();
    testRejoinKeepsTheSender();
    testSilentStreamRejoinsItsGroup();
    testRtcpSocketRejoinsWithTheStreams();
    testRejoinWithASocketLeftBehindIsNotCounted();
    testManagerRejoinsRtcpSockets();
    testGroupIsJoinedAgainAfterAnInterfaceChange();
    testManagerRejoinsRtcpSocketsAfterAnInterfaceChange();
    testInterfaceRestartLetsOthersIn();
    testStartRetryLetsOthersIn();
    testStartRetryLooksAtEachStreamAgain();
    testIOStartsAndStopsWhileTheMonitorWorks();
    testInputAndOutputChannelsAreSeparate();
    testEveryDeviceChannelCanCarryAStream();
    testStreamThatCannotStartIsNotReportedActive();
    testFailedReceiverStartsWhenItsInterfaceChanges();
    testSavedTxThatCannotStartStartsWhenItsInterfaceChanges();
    testFailedTxStartIsRetriedWithBackoff();
    testFailedRxStartIsRetriedWhileIoRuns();
    testStreamThatDoesNotStartSaysWhy();
    testSilentStreamsAreLoggedOnce();
    testReceiverHasNoReasonWithoutIo();
    testStreamsNotLoadedSayWhy();
    testStreamCallbacksMayUseTheManager();
    testStreamCallbackReplacedWhileItRuns();
    testRemoveAllStreamsIsSaved();
    testStreamInfoReportsLiveConnectionAndStatistics();
    testSenderSdpDirectionDoesNotMakeATransmitter();
    testTxStreamIsAnnounced();
    testTxNameWithLineBreakIsRefused();
    testTxAnnouncesTheLiveSourceAddress();
    testTxAnnouncesThePtpGrandmaster();
    testRefClockComparison();
    testRxRefClockMismatchIsWarnedOnce();
    testParsedRefClockForms();
    testRefClockLogText();
    testUncheckableRefClockIsLoggedOnce();
    testNetworkTextInLogLines();
    testTxWithoutAddressIsWithdrawn();
    testStoppedTxIsNotAnnouncedOnGrandmasterChange();
    testTxNewAddressGetsANewVersion();
    testTxVersionIsHigherAfterARestart();
    testTxLoadedAgainGetsANewVersion();
    testTxThatMovesStaysAnnounced();
    testRtcpReportsOnSendStreams();
    testRtcpReportsOnReceiveStreams();
    testReceptionStartsOverWithTheReceiver();
    testTimelineRestartNeverReusesPositions();
    testNoDefaultStreams();
    testUnloadedStreamsStayInTheConfig();
    testConfigWithNoLoadableStreamIsKept();
    testConfigPathEnvironmentIsAuthoritative();
    testOldFileSurvivesLoadAndSave();
    testSavedTrimIsApplied();
    testLongOriginStreamPlays();
    testRunningStreamKeepsItsSavedFields();
    testFileOfUnknownVersionIsLeftAlone();
    testRepairedFileIsNotSavedOverUntilLoaded();
    testFailedSaveIsReported();
    testSlowSaveDoesNotHoldTheStreamsLock();
    testAddDuringTheFirstLoadKeepsTheSavedStreams();
    testRemoveAllStreamsDuringASave();
    testStreamThatFailsToLoadIsKeptEnabled();
    testSavedNameWithLineBreakIsRefused();
    testDuplicateEntryIsSavedOnce();
    testOtherStreamWithTheSameIDIsKept();
    testStreamsNotLoadedCanBeListedAndRemoved();
    testReaddedStreamFindsItsSavedChannels();
    testAddsAtOnceTakeDifferentChannels();
    testSavedStreamsHoldTheirChannels();
    testDuplicateGroupIsRejected();
    testStreamAddressesAreParsed();
    testEncodingAndPayloadTypeRefused();
    testSendStreamsMustFitOnePacket();
    testSendStreamsCarryAtMostEightChannels();
    testReceiveStreamsMustFitThePayloadLimit();
    testSavedWideSendStreamIsNotLoaded();
    testSavedStreamsAtAnotherRateLoad();
    testAvailableRatesChangeIsNotified();
    testUnicastRxNeedsItsOwnPort();
    testUnicastTxUsesItsTtlAndInterface();
    testMappingCoversTheWholeStream();
    testSavedMappingCoversTheWholeStream();
    testChannelMapIsIgnored();
    testTxStreamSurvivesReload();
    testPacketsMustMatchTheStream();
    testRejectedPacketDoesNotDropTheNext();
    testTimestampStepResyncsAfterOnePacket();
    testStrayPacketsDoNotUnproveTheStream();
    testReceiverFollowsSenderRestart();
    testLostPacketKeepsTimeline();
    testLatePacketIsIgnored();
    testInterleavedSecondSourceIsIgnored();
    testRestartBehindPlayoutIsFollowed();
    testOutageKeepsTimeline();
    testMissedPlayoutIsCounted();
    testLargeIoBufferReadsTheWholeCycle();

    std::cout << "\nCritical path regressions: " << checksPassed << " passed, "
              << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
