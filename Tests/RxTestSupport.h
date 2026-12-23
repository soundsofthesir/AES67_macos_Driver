//
// RxTestSupport.h
// AES67 macOS Driver
// Shared helpers for tests of the timestamp-driven receive path: the device
// context a receiver runs against, a reader that plays the IO thread's part,
// a host-only RTP sender, and a log of when its packets arrived.
//

#pragma once

#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Clock/MediaClock.h"
#include "../NetworkEngine/RTP/RtpPlacement.h"
#include "../NetworkEngine/RTP/RxContext.h"
#include "../NetworkEngine/RTP/RxRouting.h"
#include "../Driver/AudioThreadPriority.h"
#include "TestWait.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace AES67::TestSupport {

constexpr uint32_t kFramesPerPacket = 48;
constexpr int64_t kTestLinkOffset = 8 * 48;  // 8 ms at 48 kHz
constexpr uint8_t kPayloadTypeL24 = 97;

/// What the device provides to its receivers: a running host-clock media
/// clock, the shared network time mapping, IO routing and the link offset.
struct RxHarness {
    MediaClock clock;
    NetworkTimeMapping networkTime;
    RxRouting routing;
    std::atomic<int64_t> linkOffsetFrames{kTestLinkOffset};

    RxHarness() {
        clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()));
    }

    RxContext context() { return RxContext{clock, networkTime, routing, linkOffsetFrames}; }

    /// Media position the IO thread would be reading now.
    int64_t readPositionNow() const {
        return clock.snapshot().sampleAt(hostTimeNow()) - linkOffsetFrames.load();
    }
};

/// Plays the IO thread: reads device channels through the routing as the
/// read point advances in real time, collecting everything it hears.
class PlayoutReader {
public:
    PlayoutReader(RxHarness& harness, std::vector<uint32_t> deviceChannels)
        : harness_(harness), channels_(std::move(deviceChannels)), samples_(channels_.size()),
          next_(harness.readPositionNow()) {
        thread_ = std::thread([this] {
            // Real-time priority, like Core Audio's IO thread: a starved reader
            // falls more than a buffer behind and sees overwritten audio
            AudioThreadPriority::configureForRealTime();
            std::vector<float> frames(4096 * 128);
            while (running_) {
                pump(frames);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            pump(frames);
        });
    }

    PlayoutReader(RxHarness& harness, uint32_t deviceChannel)
        : PlayoutReader(harness, std::vector<uint32_t>{deviceChannel}) {}

    ~PlayoutReader() {
        if (thread_.joinable()) stopAll();
    }

    /// Stop and return what the first channel heard.
    std::vector<float> stop() { return stopAll().front(); }

    /// Stop and return what each channel heard, in constructor order.
    std::vector<std::vector<float>> stopAll() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        return samples_;
    }

private:
    void pump(std::vector<float>& frames) {
        const int64_t target = harness_.readPositionNow();
        while (next_ < target) {
            const auto count = static_cast<size_t>(std::min<int64_t>(target - next_, 4096));
            std::fill(frames.begin(), frames.begin() + count * 128, 0.0f);
            harness_.routing.read([&](const RxRouting::Route& route) {
                route.buffer->read(next_, count, frames.data(), 128, route.deviceChannelStart);
            });
            for (size_t c = 0; c < channels_.size(); ++c) {
                for (size_t f = 0; f < count; ++f) samples_[c].push_back(frames[f * 128 + channels_[c]]);
            }
            next_ += static_cast<int64_t>(count);
        }
    }

    RxHarness& harness_;
    const std::vector<uint32_t> channels_;
    std::vector<std::vector<float>> samples_;
    int64_t next_;
    std::atomic<bool> running_{true};
    std::thread thread_;
};

/// Waits until the receiver has judged `count` datagrams: each one it reads is
/// counted as received, as malformed or as another sender's. Returns whether it got that far.
template <typename Receiver>
bool waitForDatagrams(Receiver& receiver, uint64_t count,
                      std::chrono::milliseconds timeout = TestWait::kDefaultTimeout) {
    return TestWait::waitUntil(
        [&] {
            const auto stats = receiver.getStatistics();
            return stats.packetsReceived + stats.malformedPackets + receiver.getPlacementStatistics().foreignDrops >= count;
        },
        timeout);
}

/// Number of non-silent samples.
inline size_t countNonSilent(const std::vector<float>& samples) {
    return static_cast<size_t>(std::count_if(samples.begin(), samples.end(), [](float s) { return s != 0.0f; }));
}

/// The stretch from the first to the last non-silent sample: the stream as
/// heard, including any silence inside it.
inline std::vector<float> heardRegion(const std::vector<float>& samples) {
    const auto first = std::find_if(samples.begin(), samples.end(), [](float s) { return s != 0.0f; });
    if (first == samples.end()) return {};
    const auto last = std::find_if(samples.rbegin(), samples.rend(), [](float s) { return s != 0.0f; }).base();
    return std::vector<float>(first, last);
}

inline size_t countNear(const std::vector<float>& samples, float value) {
    return static_cast<size_t>(std::count_if(samples.begin(), samples.end(),
                                             [value](float s) { return std::fabs(s - value) < 1e-3f; }));
}

/// Multicast sender that only delivers to this host (TTL 0). Sends on the
/// interface the routing table picks for the group, or on `interfaceName`
/// ("lo0") for a receiver joined there.
class LoopbackSender {
public:
    LoopbackSender(const char* group, uint16_t port, const char* interfaceName = nullptr) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        unsigned char ttl = 0;
        unsigned char loop = 1;
        setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
        setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
        if (interfaceName) {
            const unsigned int index = if_nametoindex(interfaceName);
            setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IFINDEX, &index, sizeof(index));
        }
        dest_.sin_family = AF_INET;
        dest_.sin_port = htons(port);
        dest_.sin_addr.s_addr = inet_addr(group);
    }
    ~LoopbackSender() { if (fd_ >= 0) close(fd_); }

    /// One L24 packet of `frames` frames where every sample of every channel
    /// equals `value`, followed by `extraBytes` zero bytes. `marker` sets M.
    void sendL24(uint16_t seq, uint32_t timestamp, uint16_t channels, float value, uint32_t ssrc = 0x12345678,
                 size_t frames = kFramesPerPacket, size_t extraBytes = 0, bool marker = false) {
        std::vector<uint8_t> pkt(12 + frames * channels * 3 + extraBytes);
        pkt[0] = 0x80;
        pkt[1] = static_cast<uint8_t>(kPayloadTypeL24 | (marker ? 0x80 : 0));
        pkt[2] = seq >> 8;
        pkt[3] = seq & 0xFF;
        for (int i = 0; i < 4; ++i) pkt[4 + i] = (timestamp >> (24 - 8 * i)) & 0xFF;
        for (int i = 0; i < 4; ++i) pkt[8 + i] = (ssrc >> (24 - 8 * i)) & 0xFF;
        const int32_t pcm = static_cast<int32_t>(value * 8388607.0f);
        for (size_t s = 0; s < frames * channels; ++s) {
            pkt[12 + s * 3 + 0] = (pcm >> 16) & 0xFF;
            pkt[12 + s * 3 + 1] = (pcm >> 8) & 0xFF;
            pkt[12 + s * 3 + 2] = pcm & 0xFF;
        }
        sendto(fd_, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&dest_), sizeof(dest_));
    }

    /// Copy of an arbitrary datagram, for malformed-packet regressions.
    void sendRaw(const uint8_t* data, size_t size) {
        sendto(fd_, data, size, 0, reinterpret_cast<sockaddr*>(&dest_), sizeof(dest_));
    }

private:
    int fd_{-1};
    sockaddr_in dest_{};
};

/// Paces a test sender and counts the sends the OS made late. A shared CI VM
/// can stall the sending thread for tens of milliseconds; the packets sent
/// after it arrive past their playout point through no fault of the
/// receiver, which judges lateness by the kernel's arrival timestamp.
/// A send counts as late once it is half the link offset behind schedule.
///
/// With a stall threshold it also counts stalls: each stretch of sends more
/// than that threshold behind schedule is one stall, however many sends it
/// delays, and stalledSends() counts those sends.
class SendPacer {
public:
    explicit SendPacer(std::chrono::nanoseconds period = std::chrono::milliseconds(1),
                       std::chrono::nanoseconds stallThreshold = std::chrono::nanoseconds::max())
        : period_(period), stallThreshold_(stallThreshold) {}

    /// Sleep until the next send is due. The schedule starts at the first call,
    /// just after the first send.
    ///
    /// Each send is judged here, after it went out: the thread can be paused
    /// between waking and sending, so lateness measured on waking would miss
    /// that pause and leave a dropped packet unexcused.
    void wait() {
        const auto now = std::chrono::steady_clock::now();
        if (started_) {
            record(now - next_);
        } else {
            next_ = now;
            started_ = true;
        }
        std::this_thread::sleep_until(next_ += period_);
    }

    /// Start counting afresh, keeping the schedule.
    void clearCounts() {
        maxBehind_ = std::chrono::steady_clock::duration{0};
        lateSends_ = 0;
        stalls_ = 0;
        stalledSends_ = 0;
        sendsSinceStall_ = 0;
        inStall_ = false;
    }

    uint32_t lateSends() const { return lateSends_; }
    uint32_t stalls() const { return stalls_; }
    uint32_t stalledSends() const { return stalledSends_; }
    /// Sends judged since the last stalled one (all of them if none stalled).
    uint32_t sendsSinceStall() const { return sendsSinceStall_; }
    double maxBehindMs() const { return std::chrono::duration<double, std::milli>(maxBehind_).count(); }

private:
    void record(std::chrono::steady_clock::duration behind) {
        maxBehind_ = std::max(maxBehind_, behind);
        if (behind > kLateThreshold) ++lateSends_;
        const bool stalled = behind > stallThreshold_;
        if (stalled) ++stalledSends_;
        if (stalled && !inStall_) ++stalls_;
        inStall_ = stalled;
        sendsSinceStall_ = stalled ? 0 : sendsSinceStall_ + 1;
    }

    static constexpr auto kLateThreshold = std::chrono::microseconds(kTestLinkOffset * 1000 / 48 / 2);
    std::chrono::nanoseconds period_;
    std::chrono::nanoseconds stallThreshold_;
    std::chrono::steady_clock::time_point next_;
    bool started_{false};
    std::chrono::steady_clock::duration maxBehind_{0};
    uint32_t lateSends_{0};
    uint32_t stalls_{0};
    uint32_t stalledSends_{0};
    uint32_t sendsSinceStall_{0};
    bool inStall_{false};
};

/// Records when each packet sent to a group reached this host, by the kernel
/// timestamp the receiver judges lateness by (SO_TIMESTAMP_MONOTONIC). The
/// kernel stamps a packet as it queues it, so the log is read after the run.
class ArrivalLog {
public:
    struct Arrival {
        uint32_t ssrc{0};
        uint16_t sequence{0};
        uint32_t timestamp{0};
        uint64_t hostTime{0};  // 0 if the kernel gave no timestamp
    };

    /// Joins on the default interface, or on the one with `interfaceAddress`
    /// (INADDR_LOOPBACK for a sender on "lo0").
    ArrivalLog(const char* group, uint16_t port, uint32_t interfaceAddress = INADDR_ANY) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        int on = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
        setsockopt(fd_, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &on, sizeof(on));
        int bufferBytes = 4 * 1024 * 1024;  // holds a whole run
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &bufferBytes, sizeof(bufferBytes));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(group);
        mreq.imr_interface.s_addr = htonl(interfaceAddress);
        setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    }
    ~ArrivalLog() { if (fd_ >= 0) close(fd_); }
    ArrivalLog(const ArrivalLog&) = delete;
    ArrivalLog& operator=(const ArrivalLog&) = delete;

    /// Every packet queued so far, in the order it arrived.
    std::vector<Arrival> read() {
        std::vector<Arrival> arrivals;
        uint8_t packet[2048];
        char control[CMSG_SPACE(sizeof(uint64_t)) + 64];
        for (;;) {
            iovec iov{packet, sizeof(packet)};
            msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof(control);
            const ssize_t size = recvmsg(fd_, &msg, MSG_DONTWAIT);
            if (size < 0) break;
            if (size < 12) continue;
            Arrival arrival;
            for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP_MONOTONIC) {
                    uint64_t ticks = 0;
                    std::memcpy(&ticks, CMSG_DATA(c), sizeof(ticks));
                    arrival.hostTime = hostTimeFromKernelTimestamp(ticks);
                }
            }
            const auto word = [&packet](size_t at) {
                return uint32_t{packet[at]} << 24 | uint32_t{packet[at + 1]} << 16 | uint32_t{packet[at + 2]} << 8 |
                       uint32_t{packet[at + 3]};
            };
            arrival.sequence = static_cast<uint16_t>(packet[2] << 8 | packet[3]);
            arrival.timestamp = word(4);
            arrival.ssrc = word(8);
            arrivals.push_back(arrival);
        }
        return arrivals;
    }

private:
    int fd_{-1};
};

struct ArrivalCheck {
    size_t seen{0};       // of the stream's packets, with a kernel timestamp
    size_t late{0};       // of those, too late to be heard in full
    double worstMs{0.0};  // furthest behind the schedule
};

/// Judges the packets numbered firstSeq to firstSeq + count - 1 from `ssrc` by
/// when they reached this host, as the receiver does. The first of them to
/// arrive sets the schedule: the receiver places it to end at its arrival, a
/// link offset ahead of the read point. A later packet more than a link offset
/// less one packet time behind that schedule arrives after the read point has
/// passed its first frame, so it may be dropped as late or heard only in part.
///
/// The sender's pacer can't see all of that (#327). The loopback delivery can
/// be held back on a loaded machine. So can the sender between its first send
/// and the pacer's first look at the clock, which moves the whole schedule the
/// pacer judges by later than the receiver's.
///
/// Streams that share one device context share the schedule the first of them
/// sets, as long as their timestamps fit it. `start` is that stream's first
/// arrival, for a second stream sent with the same timestamps.
inline ArrivalCheck checkArrivals(const std::vector<ArrivalLog::Arrival>& arrivals, uint32_t ssrc, uint16_t firstSeq,
                                  uint16_t count, const ArrivalLog::Arrival* start = nullptr) {
    constexpr double kLateFrames = kTestLinkOffset - kFramesPerPacket;
    constexpr double kSampleRate = 48000.0;
    const HostTimebase timebase = HostTimebase::current();
    const double nanosPerTick = static_cast<double>(timebase.numer) / timebase.denom;
    const auto framesBehind = [nanosPerTick](const ArrivalLog::Arrival& from, const ArrivalLog::Arrival& arrival) {
        const auto ticks = static_cast<int64_t>(arrival.hostTime - from.hostTime);
        const double arrivedFrames = static_cast<double>(ticks) * nanosPerTick * kSampleRate / 1e9;
        return arrivedFrames - static_cast<int32_t>(arrival.timestamp - from.timestamp);
    };
    ArrivalCheck check;
    const ArrivalLog::Arrival* first = nullptr;
    for (const auto& arrival : arrivals) {
        if (arrival.ssrc != ssrc || arrival.hostTime == 0 ||
            static_cast<uint16_t>(arrival.sequence - firstSeq) >= count) {
            continue;
        }
        if (first == nullptr) {
            first = start != nullptr && framesBehind(*start, arrival) < kTestLinkOffset ? start : &arrival;
        }
        ++check.seen;
        const double behindFrames = framesBehind(*first, arrival);
        check.worstMs = std::max(check.worstMs, behindFrames * 1000.0 / kSampleRate);
        if (behindFrames > kLateFrames) ++check.late;
    }
    return check;
}

inline std::string arrivalSummary(const ArrivalCheck& check) {
    std::ostringstream out;
    out << check.late << " arrived late, worst " << check.worstMs << " ms behind on arrival";
    return out.str();
}

} // namespace AES67::TestSupport
