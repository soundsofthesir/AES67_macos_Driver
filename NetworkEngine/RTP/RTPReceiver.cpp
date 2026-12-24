//
// RTPReceiver.cpp
// AES67 macOS Driver
// RTP packet receiver: L16/L24 decoding, placed by RTP timestamp
//

#include "RTPReceiver.h"
#include "SimpleRTP.h"
#include "StartFailure.h"
#include "../StreamAddress.h"
#include "../StreamTrim.h"
#include "../Clock/ClockSourceSetting.h"
#include "../Clock/HostTime.h"
#include "../LogText.h"
#include "../../Driver/DebugLog.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <exception>
#include <poll.h>

namespace AES67 {

namespace {

constexpr size_t kMaxLoggedName = 64;  // bytes of a stream's name in a log line

size_t nextPowerOfTwo(size_t value) {
    size_t power = 1;
    while (power < value) power <<= 1;
    return power;
}

} // namespace

RTPReceiver::RTPReceiver(
    const SDPSession& sdp,
    const ChannelMapping& mapping,
    RxContext context,
    const std::string& networkInterface,
    double trimDb
)
    : sdp_(sdp)
    , mapping_(mapping)
    , context_(context)
    , bytesPerSample_(sdp.encoding == "L16" ? 2 : 3)
    , trimGain_(trimGain(trimDb))
    , networkInterface_(networkInterface)
{
    // The interface is resolved at each start(), never here: its address or
    // index may change while the stream exists (DHCP, Wi-Fi roam, replug)

    if (!context_.clockStream.empty() &&
        context_.clockStream != ClockSourceSetting::streamKey(sdp.connectionAddress, sdp.port)) {
        context_.clockRecovery = nullptr;  // another stream was chosen to steer the clock
    }
}

RTPReceiver::~RTPReceiver() {
    stop();
}

uint32_t RTPReceiver::parseMediaClockOffset(const std::string& mediaClockType) {
    return AES67::parseMediaClockOffset(mediaClockType);
}

bool RTPReceiver::start() {
    startFailure_.clear();
    if (running_ || rtpSocket_.isOpen()) {
        startFailure_ = "The stream is already running";
        AES67_LOGF("RTPReceiver::start: already running or socket open (stream=%s)",
                   sdp_.sessionName.c_str());
        return false;
    }

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    if (failStartsForTesting) {
        startFailure_ = "A test made this start fail";
        return false;
    }
#endif

    // Validate SDP configuration
    if (sdp_.connectionAddress.empty() || sdp_.port == 0) {
        startFailure_ = StartFailure::noAddress();
        AES67_LOGF("RTPReceiver::start: invalid SDP - address='%s' port=%u: %s (stream=%s)",
                   sdp_.connectionAddress.c_str(), sdp_.port, startFailure_.c_str(), sdp_.sessionName.c_str());
        return false;
    }

    if (sdp_.numChannels == 0 || sdp_.numChannels > DeviceConfig::kMaxChannels) {
        startFailure_ = StartFailure::badChannelCount(sdp_.numChannels);
        AES67_LOGF("RTPReceiver::start: invalid channel count %u: %s (stream=%s)",
                   sdp_.numChannels, startFailure_.c_str(), sdp_.sessionName.c_str());
        return false;
    }

    // Join on the configured interface as it is now
    unsigned interfaceIndex = 0;
    if (!NetworkInterfaceDetection::socketInterfaceIndex(networkInterface_, sdp_.connectionAddress, interfaceIndex,
                                                         interfaceDescription_, &joinedInterface_)) {
        startFailure_ = StartFailure::noInterface(networkInterface_);
        AES67_LOGF("RTPReceiver::start: interface %s: %s (stream=%s)", interfaceDescription_.c_str(),
                   startFailure_.c_str(), sdp_.sessionName.c_str());
        return false;
    }
    if (isUnicastAddress(sdp_.connectionAddress)) joinedInterface_.clear();
    checkAddress();
    // The SDP's source filter names the one host this stream comes from
    in_addr sender{};
    if (!sdp_.sourceAddress.empty() && inet_pton(AF_INET, sdp_.sourceAddress.c_str(), &sender) != 1) {
        AES67_NOTICEF("WARNING: RTPReceiver: the source address of '%s' isn't an IPv4 address: packets from any "
                      "sender are accepted", sdp_.sessionName.c_str());
    }
    if (!rtpSocket_.openReceiver(sdp_.connectionAddress.c_str(), sdp_.port, interfaceIndex, sender,
                                 receiveBufferBytes(sdp_))) {
        startFailure_ = "Can't receive " + sdp_.connectionAddress + ":" + std::to_string(sdp_.port) + " (" +
                        interfaceDescription_ + "): " + rtpSocket_.openFailure();
        AES67_LOGF("RTPReceiver::start: socket open failed for %s:%u on %s: %s (stream=%s)",
                   sdp_.connectionAddress.c_str(), sdp_.port, interfaceDescription_.c_str(),
                   startFailure_.c_str(), sdp_.sessionName.c_str());
        return false;
    }

    // Everything below allocates or creates a thread. A throw here must not
    // leave the socket open, a route published, or running_ true (#147).
    try {
        if (startStreaming()) {
            return true;
        }
    } catch (const std::exception& e) {
        try {
            startFailure_ = std::string("The driver couldn't set up receiving: ") + e.what();
            AES67_LOGF("RTPReceiver::start: %s failed: %s", sdp_.sessionName.c_str(), startFailure_.c_str());
        } catch (...) {
        }
    } catch (...) {
        try {
            AES67_LOGF("RTPReceiver::start: %s failed with an unknown exception",
                       sdp_.sessionName.c_str());
        } catch (...) {
        }
    }
    cleanupFailedStart();
    return false;
}

void RTPReceiver::checkAddress() {
    in_addr address{};
    if (inet_pton(AF_INET, sdp_.connectionAddress.c_str(), &address) != 1 || address.s_addr == 0 ||
        IN_MULTICAST(ntohl(address.s_addr))) {
        return;
    }
    const std::optional<bool> hasAddress = NetworkInterfaceDetection::hasAddress(sdp_.connectionAddress);
    if (!hasAddress) {
        return;  // not known now: the last answer stands
    }
    const bool isMissing = !*hasAddress;
    rtpSocket_.setOnlyItsAddress(!isMissing);
    if (isMissing == addressMissing_) {
        return;
    }
    addressMissing_ = isMissing;
    const std::string name = forLog(sdp_.sessionName, kMaxLoggedName);
    if (isMissing) {
        AES67_NOTICEF("WARNING: RTP: this Mac doesn't have %s, the address of '%s', so the stream takes packets sent "
                      "to port %u on any of the Mac's addresses. If the address has changed, set the new one in the "
                      "stream and in the sender",
                      sdp_.connectionAddress.c_str(), name.c_str(), static_cast<unsigned>(sdp_.port));
    } else {
        AES67_NOTICEF("RTP: this Mac has %s again, the address of '%s': the stream takes only packets sent to it",
                      sdp_.connectionAddress.c_str(), name.c_str());
    }
}

bool RTPReceiver::prepareStreaming() {
    // Playout buffer: room for the playable window (two link offsets ahead of
    // the read point) plus packets in flight, with margin. The IO thread can
    // read a whole Core Audio buffer that starts up to one IO period before
    // now, so the ring must also span that buffer plus the link offset; a
    // 4096-frame client otherwise ran past the oldest slot (#137). Use the
    // same 16k-floor as TX, which already sizes for the largest IO buffer.
    constexpr size_t kMinBufferFrames = 16384;
    const int64_t linkOffset = context_.linkOffsetFrames.load(std::memory_order_relaxed);
    const size_t packetFrames = sdp_.framecount > 0 ? sdp_.framecount : kMaxFramesPerPacket;
    const size_t capacity = nextPowerOfTwo(
        std::max<size_t>(kMinBufferFrames, 4 * static_cast<size_t>(linkOffset) + 4 * packetFrames));
    buffer_ = std::make_unique<TimestampedAudioBuffer>(sdp_.numChannels, capacity);

    RtpPlacement::Config placementConfig;
    placementConfig.mediaClockOffset = parseMediaClockOffset(sdp_.mediaClockType);
    placementConfig.linkOffsetFrames = linkOffset;
    placementConfig.sourceSwitchFrames =
        static_cast<int64_t>(std::llround(sdp_.sampleRate * RtpPlacement::kSourceSwitchSeconds));
    linkOffsetFrames_ = linkOffset;
    lastNetworkOffset_ = NetworkTimeMapping::kUnset;
    placement_ = std::make_unique<RtpPlacement>(placementConfig, context_.networkTime);
    lastClockGeneration_ = 0;
    continuity_.reset();
    // The sequence numbers start over with them: packets sent while this
    // receiver was stopped are not lost
    resetStatistics();
    reception_.reset(sdp_.sampleRate / framesPerPacket(sdp_));
    reanchorsKeptCount_ = 0;
    reanchorLog_ = {};
    loggedName_ = forLog(sdp_.sessionName, kMaxLoggedName);
    decodeBuffer_.assign(kMaxFramesPerPacket * sdp_.numChannels, 0.0f);

    if (!context_.routing.publish(buffer_.get(), static_cast<uint32_t>(mapping_.deviceChannelStart))) {
        startFailure_ = StartFailure::noRoute("input", mapping_.deviceChannelStart, sdp_.numChannels);
        AES67_LOGF("RTPReceiver::start: cannot route %u channels at device channel %zu: %s (stream=%s)",
                   sdp_.numChannels, mapping_.deviceChannelStart, startFailure_.c_str(),
                   sdp_.sessionName.c_str());
        return false;
    }

    AES67_LOGF("RTPReceiver::start: %s:%u on %s from %s, link offset %lld frames, buffer %zu frames (stream=%s)",
               sdp_.connectionAddress.c_str(), sdp_.port,
               interfaceDescription_.c_str(),
               sdp_.sourceAddress.empty() ? "any sender" : sdp_.sourceAddress.c_str(),
               static_cast<long long>(linkOffset), capacity, sdp_.sessionName.c_str());
    if (const uint32_t frames = framesPerPacket(sdp_); static_cast<int64_t>(frames) >= linkOffset) {
        AES67_NOTICEF("WARNING: RTPReceiver: '%s' has %u frames in each packet, and the device plays %lld frames behind "
                      "now: part of every packet comes too late. Raise \"latencyMs\" in streams.json",
                      sdp_.sessionName.c_str(), static_cast<unsigned>(frames),
                      static_cast<long long>(linkOffset));
    }

    return true;
}

bool RTPReceiver::startStreaming() {
    if (!prepareStreaming()) {
        return false;
    }

    running_ = true;
    // Wakes per packet, and at least every 1 ms (the poll timeout)
    const auto wakePeriod = std::min<std::chrono::nanoseconds>(
        std::chrono::nanoseconds(std::llround(sdp_.ptime * 1e6)), std::chrono::milliseconds(1));
    receiveThread_ = std::thread([this, wakePeriod]() {
        if (!AudioThreadPriority::configureForRealTime(wakePeriod)) {
            AES67_LOGF("RTPReceiver: failed to set RT priority on receive thread (stream=%s)",
                       sdp_.sessionName.c_str());
        }
        receiveLoop();
    });

    return true;
}

void RTPReceiver::cleanupFailedStart() noexcept {
    running_ = false;
    try {
        if (receiveThread_.joinable()) {
            receiveThread_.join();
        }
    } catch (...) {
    }
    if (buffer_) {
        context_.routing.unpublish(buffer_.get());
    }
    rtpSocket_.close();
    buffer_.reset();
    placement_.reset();
    connected_ = false;
}

void RTPReceiver::stop() {
    if (!running_) {
        return;
    }

    running_ = false;
    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }

    // After this returns no IO read can still be using the buffer
    context_.routing.unpublish(buffer_.get());

    if (context_.clockRecovery) {
        context_.clockRecovery->streamStopped(this);
    }

    rtpSocket_.close();
    connected_ = false;
}

StatisticsSnapshot RTPReceiver::getStatistics() const {
    return stats_.snapshot();
}

RTPReceiver::PlacementStatistics RTPReceiver::getPlacementStatistics() const {
    return {lateDrops_.load(std::memory_order_relaxed), earlyDrops_.load(std::memory_order_relaxed),
            foreignDrops_.load(std::memory_order_relaxed), missedPlayout_.load(std::memory_order_relaxed),
            reanchors_.load(std::memory_order_relaxed),
            timestampResyncs_.load(std::memory_order_relaxed), timestampStepDrops_.load(std::memory_order_relaxed)};
}

std::vector<RtpPlacement::Reanchor> RTPReceiver::reanchorsAfterStop() const {
    return std::vector<RtpPlacement::Reanchor>(
        reanchorsKept_.begin(), reanchorsKept_.begin() + static_cast<std::ptrdiff_t>(reanchorsKeptCount_));
}

bool RTPReceiver::hadPackets() const {
    const StatisticsSnapshot stats = stats_.snapshot();
    return hadPacketsBefore_.load() || stats.packetsReceived > 0 || stats.malformedPackets > 0 ||
           foreignDrops_.load(std::memory_order_relaxed) > 0;
}

void RTPReceiver::resetStatistics() {
    if (hadPackets()) hadPacketsBefore_.store(true);
    stats_.reset();
    margins_.clear();
    for (auto* counter : {&lateDrops_, &earlyDrops_, &foreignDrops_, &missedPlayout_, &reanchors_, &timestampResyncs_,
                          &timestampStepDrops_}) {
        counter->store(0, std::memory_order_relaxed);
    }
    lastMalformed_.store({}, std::memory_order_relaxed);
}

int RTPReceiver::receiveBufferBytes(const SDPSession& sdp) {
    const double bytesPerFrame = static_cast<double>(sdp.numChannels) * (sdp.encoding == "L16" ? 2 : 3);
    const double packetsPerSecond = sdp.sampleRate / static_cast<double>(packetFrameRange(sdp).first);
    const double bytesPerSecond = sdp.sampleRate * bytesPerFrame + packetsPerSecond * kPacketOverheadBytes;
    const double bytes = kReceiveBufferSeconds * bytesPerSecond;
    return static_cast<int>(std::clamp<double>(bytes, kMinReceiveBufferBytes, RTP::RTPSocket::kMaxReceiveBufferBytes));
}

std::string RTPReceiver::lastMalformedText() const {
    const LastMalformed last = lastMalformed_.load(std::memory_order_relaxed);
    char text[128] = "";
    switch (last.reason) {
        case MalformedReason::None:
            break;
        case MalformedReason::Unreadable:
            return "not a whole RTP packet";
        case MalformedReason::Header:
            std::snprintf(text, sizeof(text), "RTP version %u, payload type %u, expected 2 and %u", last.version,
                          last.payloadType, sdp_.payloadType);
            break;
        case MalformedReason::Size: {
            // Too big for any stream, even with a frame count this one takes
            if (last.payloadSize > kMaxReceivePayloadBytes) {
                std::snprintf(text, sizeof(text), "%u bytes of audio, and the driver receives at most %zu",
                              last.payloadSize, kMaxReceivePayloadBytes);
                break;
            }
            const auto [fewest, most] = packetFrameRange(sdp_);
            const auto named = namedPacketFrames(sdp_);
            const std::string orNamed = named && *named > most ? " or " + std::to_string(*named) : "";
            std::snprintf(text, sizeof(text), "%u bytes of audio, expected %zu to %zu%s frames of %u channels",
                          last.payloadSize, fewest, most, orNamed.c_str(), sdp_.numChannels);
            break;
        }
        case MalformedReason::TimestampStep:
            return "timestamp step";
    }
    return text;
}

int64_t RTPReceiver::steadyNowNs() {
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
}

bool RTPReceiver::isConnected() const {
    if (!connected_) {
        return false;
    }

    // Consider disconnected if no packet in last 1 second
    int64_t lastNs = stats_.lastPacketTimeNs.load(std::memory_order_acquire);
    if (lastNs == 0) return false;
    return (nowNs_() - lastNs) < 1000000000LL; // 1 second in ns
}

int64_t RTPReceiver::getTimeSinceLastPacket() const {
    if (!connected_) {
        return -1;
    }

    int64_t lastNs = stats_.lastPacketTimeNs.load(std::memory_order_acquire);
    if (lastNs == 0) return -1;
    return (nowNs_() - lastNs) / 1000000; // ns to ms
}

bool RTPReceiver::updateMapping(const ChannelMapping& newMapping) {
    if (newMapping.deviceChannelStart + sdp_.numChannels > DeviceConfig::kMaxChannels) {
        return false;
    }
    if (running_ && !context_.routing.move(buffer_.get(), static_cast<uint32_t>(newMapping.deviceChannelStart))) {
        return false;
    }
    mapping_ = newMapping;
    return true;
}

void RTPReceiver::receiveLoop() {
    RTP::RTPPacket packet;

    clockHeardAt_ = hostTimeNow();
    clockSilent_ = false;
    clockDomain_ = 0;
    margins_.begin(hostTimeNow());
    while (running_) {
        checkClockSilence();
        logReanchors();  // those that waited, also when no packets come
        margins_.advance(hostTimeNow());

        int sockfd = rtpSocket_.getFd();
        if (sockfd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        // poll(), not select(): an fd_set has no room for descriptors from 1024 up.
        // 1 ms timeout: responsive but not spinning
        pollfd waiting{sockfd, POLLIN, 0};
        const int ready = ::poll(&waiting, 1, 1);
        const bool gone = (waiting.revents & (POLLHUP | POLLNVAL)) != 0;
        bool failed = ready < 0 || gone || (waiting.revents & POLLERR) != 0;

        if (ready > 0 && !gone) {  // on POLLERR too: reading clears the error
            uint64_t arrivalHostTime = 0;
            ssize_t bytesReceived = rtpSocket_.receive(packet, receiveBuffer_, sizeof(receiveBuffer_), &arrivalHostTime);
            if (bytesReceived > 0) {
                // The kernel timestamp is when the packet reached the host,
                // regardless of how late this thread was scheduled
                processPacket(packet, arrivalHostTime != 0 ? arrivalHostTime : hostTimeNow());
            } else if (bytesReceived == RTP::RTPSocket::kUnreadable) {
                countMalformed({MalformedReason::Unreadable});
            } else if (bytesReceived < 0) {
                failed = true;
            }
        }
        if (failed) {
            // poll() may return at once again: wait as long as its timeout
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

void RTPReceiver::checkClockSilence() {
    if (!context_.clockRecovery || context_.clockStream.empty() || clockSilent_) {
        return;
    }
    const uint64_t now = hostTimeNow();
    if (now <= clockHeardAt_ || static_cast<double>(now - clockHeardAt_) <
                                    kClockSilenceSeconds * HostTimebase::current().ticksPerSecond()) {
        return;
    }
    clockSilent_ = true;
    clockDomain_ = 0;  // whoever sends next may be another device
    context_.clockRecovery->streamSilent(this);
    AES67_NOTICEF("Clock source: nothing to follow from stream %s for %g s; the device clock keeps its rate",
                  context_.clockStream.c_str(), kClockSilenceSeconds);
}

void RTPReceiver::processPacket(const RTP::RTPPacket& packet, uint64_t arrivalHostTime) {
    arrivalHostTime_ = arrivalHostTime;
    // Exactly the stream's channels for one packet time (#59): the payload
    // alone can't tell 24 frames of 16 channels from 48 of 8
    const size_t frames = acceptedPayloadFrames(sdp_, packet.payloadSize);

    // Reject a structurally unusable packet before it becomes the timestamp
    // reference. Otherwise a single bad packet (the wrong payload type or a
    // payload whose frame count does not fit this stream) leaves its frame
    // count in continuity_, and the next valid packet is then dropped for a
    // timestamp step that never happened (#144). A forged zero-length packet
    // could do this forever, one real packet at a time.
    if (!validatePacket(packet) || !packet.payload || frames == 0) {
        const bool headerFits = packet.header.version == 2 && packet.header.payloadType == sdp_.payloadType;
        rejectMalformed(packet, headerFits ? MalformedReason::Size : MalformedReason::Header);
        return;
    }

    // ...which needs the timestamps: the packet after another from the same
    // source must start where that one's frames end. The rules are in
    // TimestampContinuity.h
    const TimestampContinuity::Verdict step =
        continuity_.onPacket({packet.header.ssrc, packet.header.sequenceNumber, packet.header.timestamp,
                              static_cast<uint32_t>(frames), packet.header.marker != 0});
    if (step == TimestampContinuity::Verdict::Follow) {
        timestampResyncs_.fetch_add(1, std::memory_order_relaxed);
    } else if (step == TimestampContinuity::Verdict::Drop) {
        timestampStepDrops_.fetch_add(1, std::memory_order_relaxed);
        if (!placement_->isForeign(packet.header.ssrc)) {
            trackLoss(packet);  // refused, but not lost
        }
        rejectMalformed(packet, MalformedReason::TimestampStep);
        return;
    }

    MediaClock::Snapshot clock = context_.clock.snapshot();
    if (clock.valid() && !context_.networkTime.belongsTo(clock.generation)) {
        // The device is part-way through a timeline restart: it writes the
        // mapping, then publishes the clock
        clock = context_.clock.snapshot();
    }
    if (!clock.valid() || !context_.networkTime.belongsTo(clock.generation)) {
        if (!placement_->isForeign(packet.header.ssrc)) {
            updateStats(packet);
        }
        return;  // placing by another timeline's mapping would anchor it wrongly
    }
    bool marginsJumped = false;
    if (clock.generation != lastClockGeneration_) {
        // The local timeline restarted: earlier placement no longer applies
        placement_->reset();
        lastClockGeneration_ = clock.generation;
        marginsJumped = true;
    }

    // Another stream re-anchoring the shared mapping moves this stream's
    // positions too, without this stream's placement reporting it. Read before
    // placing: a re-anchor in between is then seen (one packet late) rather
    // than missed.
    const int64_t networkOffset = context_.networkTime.offset();
    const int64_t previousOffset = lastNetworkOffset_;
    bool arrivalAnchorMoved = false;
    if (networkOffset != previousOffset) {
        if (context_.networkTime.fixed()) {
            // PTP set a new offset: network time's true place. Start over
            // against it, dropping any anchor of this stream's own. A sender on
            // this Mac moves its timestamps at the same moment: packets still
            // waiting in the socket can be from before that (#315). The time is
            // read here, after the offset, so it covers all of them, wherever
            // this thread was held up
            placement_->resetOntoPtp(clock.sampleAt(hostNow_()));
            marginsJumped = true;
        } else if (networkOffset == NetworkTimeMapping::kUnset || previousOffset == NetworkTimeMapping::kUnset) {
            marginsJumped = true;
        } else {
            arrivalAnchorMoved = true;  // whether this stream moved too shows below
        }
    }
    lastNetworkOffset_ = networkOffset;

    const MediaPosition arrival = clock.positionAt(arrivalHostTime);
    const RtpPlacement::Result placed = placement_->place(
        packet.header.timestamp, packet.header.ssrc, static_cast<uint32_t>(frames), arrival.sample);
    // Another sender's packets don't make this stream connected (#107)
    if (placed.verdict != RtpPlacement::Verdict::Foreign) {
        updateStats(packet);
        continuity_.follow(packet.header.ssrc);
    }
    marginsJumped = marginsJumped || placement_->tookOver();
    if (arrivalAnchorMoved && placed.verdict == RtpPlacement::Verdict::Foreign) {
        lastNetworkOffset_ = previousOffset;  // the stream's own next packet decides
    } else if (arrivalAnchorMoved && !placement_->hasOwnAnchor()) {
        // A stream with its own anchor stayed where it was: the servo's margin
        // still holds (#543)
        marginsJumped = true;
    }
    if (context_.clock.snapshot().generation != clock.generation) {
        // The timeline restarted between the snapshot and the placement, so
        // this packet was placed by the old clock, and may have anchored the
        // new timeline's mapping with it. Take that anchor back and drop the
        // packet: the next one starts over on the new timeline
        context_.networkTime.unanchorIf(context_.networkTime.offset());
        placement_->reset();
        return;
    }
    publishPlacementStatistics();
    // How far ahead of the read point the packet's end landed (samples)
    const int64_t wholeMargin = placed.position + static_cast<int64_t>(frames) - (arrival.sample - linkOffsetFrames_);
    const double margin = static_cast<double>(wholeMargin) - arrival.fraction;
    if (placed.verdict != RtpPlacement::Verdict::Foreign) {
        margins_.add(margin * 1000.0 / sdp_.sampleRate);
    }
#ifdef AES67_LOAD_TEST_HOOK
    if (placementObserverForTesting != nullptr) {
        placementObserverForTesting(placementContextForTesting, packet.header.timestamp, arrivalHostTime,
                                    placed.verdict, placed.reanchored);
    }
#endif

    if (placed.reanchored) {
        const RtpPlacement::Reanchor& why = placement_->lastReanchor();
        if (reanchorsKeptCount_ < reanchorsKept_.size()) {
            reanchorsKept_[reanchorsKeptCount_++] = why;
        }
        char line[ReanchorLog::kMaxLine];
        std::snprintf(line, sizeof(line),
                      "RTPReceiver: re-anchored timeline at ssrc=%08x ts=%u: margin %lld then %lld frames after a run "
                      "of %d from %lld (playable 1 to %lld), offset %lld to %lld, %s (stream=%s)",
                      packet.header.ssrc, packet.header.timestamp, static_cast<long long>(why.margin),
                      static_cast<long long>(why.marginAfter), why.runPackets, static_cast<long long>(why.firstMargin),
                      static_cast<long long>(2 * linkOffsetFrames_), static_cast<long long>(why.offsetBefore),
                      static_cast<long long>(why.offsetAfter),
                      why.backToPtp     ? "back on PTP's mapping"
                      : why.ptpFixed    ? "off PTP's mapping, this stream only"
                      : why.movedShared ? "shared"
                                        : "this stream only",
                      loggedName_.c_str());
        reanchorLog_.add(line, why.ptpFixed, ReanchorLog::Time(std::chrono::nanoseconds(nowNs_())));
        logReanchors();
    }
    if (context_.clockRecovery && (marginsJumped || placed.reanchored)) {
        context_.clockRecovery->streamReanchored(this);
    }
    if (placed.verdict != RtpPlacement::Verdict::Accepted) {
        return;
    }

    if (context_.clockRecovery) {
        if (!context_.clockStream.empty()) {
            clockHeardAt_ = arrivalHostTime;
            if (clockSilent_) {
                clockSilent_ = false;
                AES67_NOTICEF("Clock source: following stream %s again", context_.clockStream.c_str());
            }
            // Not on a new address alone: one SSRC from two addresses in turn
            // would change the domain with every packet
            if (clockDomain_ == 0 || clockDomainSsrc_ != packet.header.ssrc) {
                clockDomainSsrc_ = packet.header.ssrc;
                clockDomain_ = RecoveredClockSource::clockDomainFor(context_.clockStream, packet.source.s_addr,
                                                                    packet.header.ssrc);
            }
        }
        // The servo holds the margin constant, locking the device clock to the sender
        context_.clockRecovery->observe(this, arrivalHostTime, margin, clockDomain_);
    }

    if (decode(packet.payload, packet.payloadSize) == frames) {
        // Placement judged the packet by when it arrived. If this thread was
        // kept off the CPU since then, the IO thread may already have read
        // some or all of these positions as silence: count it (#185, #327).
        // Still written, so a reader that is behind the furthest one can use
        // it.
        if (placed.position < buffer_->readEnd()) {
            missedPlayout_.fetch_add(1, std::memory_order_relaxed);
        }
        buffer_->write(placed.position, frames, decodeBuffer_.data(), sdp_.numChannels, 0);
    }
}

void RTPReceiver::rejectMalformed(const RTP::RTPPacket& packet, MalformedReason reason) {
    countMalformed({reason, packet.header.version, packet.header.payloadType,
                    static_cast<uint32_t>(packet.payloadSize)});
}

void RTPReceiver::countMalformed(LastMalformed what) {
    lastMalformed_.store(what, std::memory_order_relaxed);
    stats_.malformedPackets.fetch_add(1, std::memory_order_relaxed);
}

bool RTPReceiver::validatePacket(const RTP::RTPPacket& packet) {
    // Check RTP version (should be 2)
    if (packet.header.version != 2) {
        return false;
    }

    // Check payload type matches SDP
    if (packet.header.payloadType != sdp_.payloadType) {
        return false;
    }

    // Payloads up to what canAddStream() allowed for this stream (#100)
    if (packet.payloadSize == 0 || packet.payloadSize > kMaxReceivePayloadBytes) {
        return false;
    }

    return true;
}

size_t RTPReceiver::decode(const uint8_t* payload, size_t payloadSize) {
    const size_t channels = sdp_.numChannels;
    const size_t frames = payloadSize / (bytesPerSample_ * channels);
    const size_t samples = frames * channels;
    if (frames == 0 || samples > decodeBuffer_.size()) {
        return 0;
    }

    if (bytesPerSample_ == 2) {
        // L16: 16-bit big-endian signed PCM
        for (size_t i = 0; i < samples; ++i) {
            const uint16_t raw = (static_cast<uint16_t>(payload[i * 2]) << 8) | payload[i * 2 + 1];
            decodeBuffer_[i] = static_cast<int16_t>(raw) / 32768.0f;
        }
    } else {
        // L24: 24-bit big-endian signed PCM. Assemble in the top bits of a
        // uint32_t, then arithmetic-shift to sign-extend (no signed overflow)
        for (size_t i = 0; i < samples; ++i) {
            const uint32_t raw = (static_cast<uint32_t>(payload[i * 3]) << 24) |
                                 (static_cast<uint32_t>(payload[i * 3 + 1]) << 16) |
                                 (static_cast<uint32_t>(payload[i * 3 + 2]) << 8);
            decodeBuffer_[i] = (static_cast<int32_t>(raw) >> 8) / 8388608.0f;
        }
    }
    // Before the device's input volume. A boost may go past full scale:
    // floats hold it, so the volume or the app can still bring it down
    applyTrim(decodeBuffer_.data(), samples, trimGain_);
    return frames;
}

void RTPReceiver::logReanchors() {
    const auto line = reanchorLog_.take(ReanchorLog::Time(std::chrono::nanoseconds(nowNs_())));
    if (!line) {
        return;
    }
    // The receive thread, not the Core Audio IO thread: os_log is fine here.
    // Under PTP a re-anchor moves the stream off PTP time or back: kept on
    // disk, so it can be found after the fact, even if PTP has let go since
    if (line->underPtp) {
        AES67_NOTICEF("%s", line->text);
    } else {
        AES67_LOG(line->text);
    }
}

void RTPReceiver::publishPlacementStatistics() {
    lateDrops_.store(placement_->lateDrops(), std::memory_order_relaxed);
    earlyDrops_.store(placement_->earlyDrops(), std::memory_order_relaxed);
    foreignDrops_.store(placement_->foreignDrops(), std::memory_order_relaxed);
    reanchors_.store(placement_->reanchors(), std::memory_order_relaxed);
}

void RTPReceiver::trackLoss(const RTP::RTPPacket& packet) {
    // A reset (from another thread) zeroes packetsReceived; start the
    // sequence tracking again from the next packet
    if (stats_.packetsReceived.load(std::memory_order_relaxed) == 0) {
        sequence_.reset();
    }
    const RtpSequenceTracker::Update update = sequence_.onPacket(packet.header.ssrc, packet.header.sequenceNumber);
    reception_.onPacket(update, packet, HostTimebase::current().ticksToNanos(arrivalHostTime_), sdp_.sampleRate);
    if (update.lostDelta > 0) {
        stats_.packetsLost.fetch_add(static_cast<uint64_t>(update.lostDelta), std::memory_order_relaxed);
    } else if (update.lostDelta < 0 && stats_.packetsLost.load(std::memory_order_relaxed) > 0) {
        stats_.packetsLost.fetch_sub(1, std::memory_order_relaxed);
    }
    if (update.outOfOrder) {
        stats_.outOfOrderPackets.fetch_add(1, std::memory_order_relaxed);
    }
}

void RTPReceiver::updateStats(const RTP::RTPPacket& packet) {
    connected_ = true;
    stats_.lastPacketTimeNs.store(nowNs_(), std::memory_order_release);
    trackLoss(packet);
    stats_.packetsReceived.fetch_add(1, std::memory_order_relaxed);
    stats_.bytesReceived.fetch_add(packet.payloadSize, std::memory_order_relaxed);
}

} // namespace AES67
