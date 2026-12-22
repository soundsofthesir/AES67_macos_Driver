//
// RTPTransmitter.cpp
// AES67 macOS Driver
// RTP packet transmitter with L16/L24 encoding, paced by the media clock
//

#include "RTPTransmitter.h"
#include "SimpleRTP.h"
#include "CriticalWait.h"
#include "../../Driver/DebugLog.h"
#include "../Clock/HostTime.h"
#include "../NetworkInterfaceDetection.h"
#include <mach/mach_time.h>
#include <algorithm>
#include <cstring>
#include <random>
#include <chrono>
#include <cerrno>

namespace AES67 {

namespace {

uint32_t framesPerPacketFor(const SDPSession& sdp) {
    return framesPerPacket(sdp);
}

size_t nextPowerOfTwo(size_t value) {
    size_t power = 1;
    while (power < value) power <<= 1;
    return power;
}

// Core Audio writes output ahead of its media time by up to its IO buffer and
// safety offset; the buffer must also hold the packet being sent
constexpr size_t kMinBufferFrames = 16384;

} // namespace

RTPTransmitter::RTPTransmitter(
    const SDPSession& sdp,
    const ChannelMapping& mapping,
    TxContext context,
    const std::string& networkInterface,
    uint8_t dscp
)
    : sdp_(sdp)
    , mapping_(mapping)
    , context_(context)
    , networkInterface_(networkInterface)
    , dscp_(dscp)
    , framesPerPacket_(framesPerPacketFor(sdp))
    , timeline_(framesPerPacket_, parseMediaClockOffset(sdp.mediaClockType), kMaxLatePackets)
{
    std::random_device rd;
    ssrc_ = rd();
    nextTimestamp_ = rd();  // RFC 3550: start the RTP timeline at a random value
    // RFC 3550 section 5.1: the initial sequence number SHOULD be random too
    // (truncating an unsigned is well-defined and keeps it uniform)
    sequenceNumber_ = static_cast<uint16_t>(rd());

    const size_t channels = std::max<size_t>(sdp_.numChannels, 1);
    buffer_ = std::make_unique<TimestampedAudioBuffer>(
        channels, nextPowerOfTwo(std::max<size_t>(kMinBufferFrames, 8 * static_cast<size_t>(framesPerPacket_))));

    // Pre-allocate so the transmit thread never allocates
    audioBuffer_.resize(static_cast<size_t>(framesPerPacket_) * channels);
    payloadBuffer_.resize(3 * static_cast<size_t>(framesPerPacket_) * channels);
}

RTPTransmitter::~RTPTransmitter() {
    stop();
}

bool RTPTransmitter::start() {
    if (running_ || rtpSocket_.isOpen()) {
        AES67_LOGF("RTPTransmitter::start: already running or socket open (stream=%s)",
                   sdp_.sessionName.c_str());
        return false; // Already running
    }
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    if (failStartsForTesting) {
        return false;
    }
#endif

    // Validate SDP configuration
    if (sdp_.connectionAddress.empty() || sdp_.port == 0) {
        AES67_LOGF("RTPTransmitter::start: invalid SDP - address='%s' port=%u (stream=%s)",
                   sdp_.connectionAddress.c_str(), sdp_.port, sdp_.sessionName.c_str());
        return false;
    }

    if (sdp_.numChannels == 0 || sdp_.numChannels > DeviceConfig::kMaxChannels) {
        AES67_LOGF("RTPTransmitter::start: invalid channel count %u (stream=%s)",
                   sdp_.numChannels, sdp_.sessionName.c_str());
        return false;
    }

    // Send on the configured interface as it is now (resolved at each start)
    unsigned interfaceIndex = 0;
    std::string interfaceDescription;
    if (!NetworkInterfaceDetection::socketInterfaceIndex(networkInterface_, sdp_.connectionAddress, interfaceIndex,
                                                         interfaceDescription)) {
        AES67_LOGF("RTPTransmitter::start: interface %s (stream=%s)", interfaceDescription.c_str(),
                   sdp_.sessionName.c_str());
        return false;
    }
    if (!rtpSocket_.openTransmitter(sdp_.connectionAddress.c_str(), sdp_.port, interfaceIndex, sdp_.ttl)) {
        AES67_LOGF("RTPTransmitter::start: socket open failed for %s:%u on %s (stream=%s)",
                   sdp_.connectionAddress.c_str(), sdp_.port, interfaceDescription.c_str(),
                   sdp_.sessionName.c_str());
        return false;
    }
    // Unmarked packets still play: a failure only costs their priority
    if (!rtpSocket_.setDscp(dscp_)) {
        AES67_LOGF("RTPTransmitter::start: sending unmarked: cannot set DSCP %u (%s) (stream=%s)",
                   static_cast<unsigned>(dscp_), std::strerror(errno), sdp_.sessionName.c_str());
    }

    // The IO thread writes this stream's output channels into the buffer
    if (!context_.routing.publish(buffer_.get(), static_cast<uint32_t>(mapping_.deviceChannelStart))) {
        // %zu takes a size_t: cast, since the channel fields are narrower
        AES67_LOGF("RTPTransmitter::start: no route for device channels %zu-%zu (stream=%s)",
                   static_cast<size_t>(mapping_.deviceChannelStart),
                   static_cast<size_t>(mapping_.deviceChannelStart + sdp_.numChannels - 1),
                   sdp_.sessionName.c_str());
        rtpSocket_.close();
        return false;
    }
    published_ = true;

    timestampSent_ = false;  // a stream start is not a timestamp step: its first packet is not marked
    running_ = true;
    // Wakes per packet, and at least every 1 ms (see transmitLoop)
    const auto wakePeriod = std::min<std::chrono::nanoseconds>(
        std::chrono::nanoseconds(static_cast<int64_t>(framesPerPacket_) * 1000000000 / sdp_.sampleRate),
        std::chrono::milliseconds(1));

    // If thread creation throws after the route is published, undo it; the
    // next start would otherwise see running_/published_ and refuse (#147).
    auto rollback = [this] {
        running_ = false;
        if (published_) {
            context_.routing.unpublish(buffer_.get());
            published_ = false;
        }
        rtpSocket_.close();
    };
    try {
        transmitThread_ = std::thread([this, wakePeriod]() {
            if (!AudioThreadPriority::configureForRealTime(wakePeriod)) {
                AES67_LOGF("RTPTransmitter: failed to set RT priority on transmit thread (stream=%s)",
                           sdp_.sessionName.c_str());
            }
            transmitLoop();
        });
    } catch (const std::exception& e) {
        rollback();
        try {
            AES67_LOGF("RTPTransmitter::start: thread creation failed: %s (stream=%s)",
                       e.what(), sdp_.sessionName.c_str());
        } catch (...) {
        }
        return false;
    } catch (...) {
        rollback();
        try {
            AES67_LOGF("RTPTransmitter::start: thread creation failed (stream=%s)",
                       sdp_.sessionName.c_str());
        } catch (...) {
        }
        return false;
    }

    AES67_NOTICEF("RTPTransmitter::start: %s:%u, %u frames per packet (stream=%s)",
               sdp_.connectionAddress.c_str(), sdp_.port, framesPerPacket_, sdp_.sessionName.c_str());
    return true;
}

void RTPTransmitter::stop() {
    if (!running_) {
        return;
    }

    running_ = false;

    if (transmitThread_.joinable()) {
        transmitThread_.join();
    }

    // After this returns no IO write can still be using the buffer
    if (published_) {
        context_.routing.unpublish(buffer_.get());
        published_ = false;
    }

    rtpSocket_.close();
}

void RTPTransmitter::transmitLoop() {
    const auto frames = static_cast<int64_t>(framesPerPacket_);
    const auto pollTicks = static_cast<uint64_t>(HostTimebase::current().ticksPerSecond() * 0.001);
    const auto ptpOffset = [this](uint32_t generation) { return ptpOffsetFor(generation); };
    CriticalWait wait;

    // A thread started again carries on the timeline the last one left (#146)
    timeline_.threadStarted();
    lateness_.begin(hostTimeNow());

    while (running_) {
        lateness_.advance(hostTimeNow());
        const MediaClock::Snapshot clock = context_.clock.snapshot();
        if (!clock.valid()) {
            wait.until(hostTimeNow() + pollTicks);
            continue;
        }

        const uint64_t followHost = hostTimeNow();
        const TxTimeline::Followed followed = timeline_.follow(clock.generation, followHost, clock.sampleAt(followHost),
                                                               clock.samplesPerTick, nextTimestamp_, ptpOffset);
        if (followed.packetsPassedOver > 0) {
            packetsSkipped_.fetch_add(followed.packetsPassedOver, std::memory_order_relaxed);
        }
        if (followed.timelineRestart) {
            timelineRestarts_.fetch_add(1, std::memory_order_relaxed);
        }
        const int64_t position = timeline_.position();

        // Due when the media clock reaches the packet's end. Wait in short
        // steps so stop() and clock changes are noticed promptly.
        const uint64_t due = clock.hostAt(position + frames);
        const uint64_t now = hostTimeNow();
        if (due > now) {
            wait.until(std::min(due, now + pollTicks));
            continue;
        }

        lateness_.add(static_cast<double>(HostTimebase::current().ticksToNanos(now - due)) / 1e6);
#ifdef AES67_LOAD_TEST_HOOK
        // Every wake for a due packet, whether it is then sent or skipped
        if (sendLatenessObserverForTesting != nullptr) {
            sendLatenessObserverForTesting(sendLatenessContextForTesting, now - due);
        }
#endif

        // Too far behind (the thread was descheduled): skip to the packet in
        // progress rather than bursting late packets at receivers. Whole packets from
        // `position`, not from the timeline's own grid: after a restart that
        // kept PTP time the packets are off that grid, and a skip must still
        // move the timestamps by whole packets
        const int64_t packetsBehind = TxTimeline::floorDiv(clock.sampleAt(now) - position, frames);
        if (packetsBehind > kMaxLatePackets) {
            packetsSkipped_.fetch_add(static_cast<uint64_t>(packetsBehind), std::memory_order_relaxed);
            timeline_.advance(packetsBehind);
            continue;
        }

        const uint32_t timestamp = timeline_.timestampFor(ptpOffsetFor(clock.generation));
        rtpLine_.store((static_cast<uint64_t>(clock.generation) << 32) |
                           static_cast<uint32_t>(timestamp - static_cast<uint32_t>(position)),
                       std::memory_order_relaxed);
#ifdef AES67_LOAD_TEST_HOOK
        if (sendingObserverForTesting != nullptr) {
            sendingObserverForTesting(sendLatenessContextForTesting, timestamp, due);
        }
#endif
        sendPosition(position, timestamp);
#ifdef AES67_LOAD_TEST_HOOK
        if (sentObserverForTesting != nullptr) {
            sentObserverForTesting(sendLatenessContextForTesting, timestamp, hostTimeNow());
        }
#endif
        timeline_.advance(1);
    }
}

void RTPTransmitter::sendPosition(int64_t position, uint32_t timestamp) {
    const size_t frames = framesPerPacket_;
    // Unwritten positions (no client running, or not yet written) read as silence
    buffer_->read(position, frames, audioBuffer_.data(), sdp_.numChannels, 0);

    uint8_t* payload = payloadBuffer_.data();
    size_t payloadSize = 0;
    if (sdp_.encoding == "L16") {
        RTP::L16Codec::encode(audioBuffer_.data(), frames * sdp_.numChannels, payload);
        payloadSize = frames * sdp_.numChannels * 2;
    } else if (sdp_.encoding == "L24") {
        RTP::L24Codec::encode(audioBuffer_.data(), frames * sdp_.numChannels, payload);
        payloadSize = frames * sdp_.numChannels * 3;
    } else {
        return;  // rejected at start-up by StreamManager validation
    }

    // The marker tells receivers the timestamps moved on purpose (onto or
    // off PTP time, a new PTP offset, skipped packets): a resync, not a
    // damaged stream
    const bool discontinuity = timestampSent_ && timestamp != nextTimestamp_;
    const bool sent = sendPacket(payload, payloadSize, timestamp, discontinuity);
    nextTimestamp_ = timestamp + framesPerPacket_;
    timestampSent_ = true;
    if (sent) {
        stats_.packetsSent.fetch_add(1, std::memory_order_relaxed);
        stats_.bytesSent.fetch_add(payloadSize, std::memory_order_relaxed);
        if (discontinuity) timestampSteps_.fetch_add(1, std::memory_order_relaxed);
    }
}

RTPTransmitter::TransmitStatistics RTPTransmitter::getTransmitStatistics() const {
    TransmitStatistics s;
    s.packetsSent = stats_.packetsSent.load(std::memory_order_relaxed);
    s.packetsSkipped = packetsSkipped_.load(std::memory_order_relaxed);
    s.timelineRestarts = timelineRestarts_.load(std::memory_order_relaxed);
    s.timestampSteps = timestampSteps_.load(std::memory_order_relaxed);
    return s;
}

std::optional<uint32_t> RTPTransmitter::rtpTimestampAt(uint64_t hostTime) const {
    const uint64_t line = rtpLine_.load(std::memory_order_relaxed);
    const MediaClock::Snapshot clock = context_.clock.snapshot();
    if (!clock.valid() || static_cast<uint32_t>(line >> 32) != clock.generation) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(clock.sampleAt(hostTime)) + static_cast<uint32_t>(line);
}

bool RTPTransmitter::updateMapping(const ChannelMapping& newMapping) {
    // Validate mapping
    if (newMapping.deviceChannelStart + sdp_.numChannels > DeviceConfig::kMaxChannels) {
        return false;
    }

    // Stop, update, restart (republishes the buffer on the new channels)
    const bool wasRunning = running_;
    if (wasRunning) {
        stop();
    }

    mapping_ = newMapping;

    if (wasRunning) {
        return start();
    }

    return true;
}

StatisticsSnapshot RTPTransmitter::getStatistics() const {
    // Return a consistent snapshot of atomic statistics
    return stats_.snapshot();
}

std::optional<int64_t> RTPTransmitter::ptpOffsetFor(uint32_t clockGeneration) const noexcept {
    return context_.networkTime ? context_.networkTime->fixedOffsetFor(clockGeneration) : std::nullopt;
}

bool RTPTransmitter::sendPacket(const uint8_t* payload, size_t payloadSize, uint32_t timestamp, bool marker) {
    if (!rtpSocket_.isOpen() || !payload || payloadSize == 0) {
        return false;
    }

    // Build RTP packet
    RTP::RTPPacket packet;
    packet.header.version = 2;
    packet.header.padding = 0;
    packet.header.extension = 0;
    packet.header.cc = 0;
    packet.header.marker = marker ? 1 : 0;
    packet.header.payloadType = sdp_.payloadType;
    packet.header.sequenceNumber = sequenceNumber_++;
    packet.header.timestamp = timestamp;
    packet.header.ssrc = ssrc_;
    packet.payload = const_cast<uint8_t*>(payload);
    packet.payloadSize = payloadSize;

    // Send packet
    ssize_t bytesSent = rtpSocket_.send(packet);

    if (bytesSent < 0) {
        uint64_t count = stats_.sendErrors.fetch_add(1, std::memory_order_relaxed) + 1;
        // Log first occurrence and then every 100th to avoid flooding
        if (count == 1 || count % 100 == 0) {
            // The sequence number just sent, as a 16-bit value: it can now be
            // 0 after wrapping, and (sequenceNumber_ - 1) would then be int -1
            const unsigned sentSequence = static_cast<uint16_t>(sequenceNumber_ - 1);
            AES67_LOGF("RTPTransmitter::sendPacket: send failed #%llu (seq=%u, errno=%d: %s) stream=%s",
                       (unsigned long long)count, sentSequence,
                       errno, strerror(errno), sdp_.sessionName.c_str());
        }
        return false;
    }
    return true;
}


} // namespace AES67