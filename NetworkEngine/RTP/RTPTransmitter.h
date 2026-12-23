/// @file RTPTransmitter.h
/// @brief RTP packet transmitter with L16/L24 encoding, paced by the media clock.

#pragma once

#include "../../Shared/Types.h"
#include "../../Driver/SDPParser.h"
#include "../StreamChannelMapper.h"
#include "../Clock/TimestampedAudioBuffer.h"
#include "SimpleRTP.h"
#include "../Dscp.h"
#include "TimingStats.h"
#include "TxContext.h"
#include "TxTimeline.h"
#include <algorithm>
#include <optional>
#include "../../Driver/AudioThreadPriority.h"
#include <thread>
#include <atomic>
#include <memory>
#include <vector>

namespace AES67 {

/// Transmits one stream from the device's output on the media clock.
///
/// The IO thread writes the output mix into this stream's TimestampedAudioBuffer
/// at each sample's media position (through TxRouting). The transmit thread
/// sends the packet holding media positions [M, M + F) when the media clock
/// reaches M + F, as hardware senders do: neither early nor late at receivers.
/// Positions nothing wrote (no Core Audio client running) are sent as silence,
/// so the stream flows continuously whenever the transmitter runs.
///
/// RTP timestamps: while PTP has the clock (the device's network time
/// mapping is fixed at PTP's offset K), PTP time plus the SDP's mediaclk
/// offset, M - K + mediaclk, as AES67 receivers expect. Otherwise M plus an
/// offset, adjusted at each timeline restart (new clock generation) and on
/// leaving PTP so the timestamps continue without a jump. Stopping and
/// starting the transmitter keeps the offset: the first packet after the
/// outage is stamped as far on as the media clock moved.
class RTPTransmitter {
public:
    struct TransmitStatistics {
        uint64_t packetsSent{0};       // handed to the network; failed sends are not in it
        uint64_t packetsSkipped{0};    // fell too far behind and were not sent
        uint64_t timelineRestarts{0};  // media clock generation changes followed
        uint64_t timestampSteps{0};    // packets sent with the marker: the timestamps moved
        int lastSendError{0};          // errno of the last failed send; 0 if none failed
    };

    /// @param sdp SDP session describing the TX stream configuration.
    /// @param mapping Channel mapping from device output channels to stream channels.
    /// @param context Media clock and the routing the IO thread writes through.
    /// @param networkInterface Interface name ("en0") or IP to bind multicast. Empty = default.
    /// @param dscp DSCP mark on sent packets, 0 to 63.
    /// @param trimDb Level correction of the sent audio, in dB.
    RTPTransmitter(
        const SDPSession& sdp,
        const ChannelMapping& mapping,
        TxContext context,
        const std::string& networkInterface = "",
        uint8_t dscp = kDscpRtp,
        double trimDb = 0.0
    );

    ~RTPTransmitter();

    // Prevent copy/move
    RTPTransmitter(const RTPTransmitter&) = delete;
    RTPTransmitter& operator=(const RTPTransmitter&) = delete;

    //
    // Control
    //

    /// @param isReopening A new socket because every send failed (#562). That can
    /// go on for days, so its line isn't kept on disk (#613).
    bool start(bool isReopening = false);

    /// Why the last start() failed, in words for the user. Empty if it didn't,
    /// or if there was no memory for the text. The caller keeps start() from
    /// running meanwhile.
    const std::string& startFailure() const { return startFailure_; }

    void stop();
    bool isRunning() const { return running_.load(); }

    //
    // Status
    //

    StatisticsSnapshot getStatistics() const;
    TransmitStatistics getTransmitStatistics() const;
    /// How long after their due time the thread got to its packets in the last
    /// whole second, in ms. Packets too late to send count too: each skip is
    /// one entry, by its oldest packet.
    std::optional<TimingStats::Second> getLatenessLastSecond() const { return lateness_.lastSecond(); }
    /// The lateness since the last call, for the log.
    TimingRange takeLateness() { return lateness_.take(); }

    /// The name of the interface the last start() found for the packets. Empty
    /// if there was none. The caller keeps start() from running meanwhile.
    const std::string& sendInterface() const { return sendInterface_; }

    /// Frames per packet: the sample rate times ptime.
    uint32_t framesPerPacket() const { return framesPerPacket_; }

    /// Multicast TTL in use (from the SDP; 0 keeps the stream on this host).
    uint8_t multicastTtl() const { return rtpSocket_.multicastTTL(); }

    /// DSCP on sent packets as the kernel reports it (-1 while stopped).
    int dscp() const { return rtpSocket_.dscp(); }

    /// The source identifier in every packet, the same for this object's life.
    uint32_t ssrc() const { return ssrc_; }

    /// The RTP timestamp of a sample played at `hostTime`, for RTCP sender
    /// reports. Empty until a packet is sent on the media clock's current
    /// timeline. Any thread.
    std::optional<uint32_t> rtpTimestampAt(uint64_t hostTime) const;

    //
    // Configuration
    //

    /// Take other device channels. A running transmitter sends on, with no gap.
    bool updateMapping(const ChannelMapping& newMapping);
    const SDPSession& getSDPSession() const { return sdp_; }
    const ChannelMapping& getMapping() const { return mapping_; }

    /// Packets more than this many behind are skipped rather than sent late,
    /// so a descheduled thread leaves a gap instead of a burst.
    /// This is the limit for packets of 1 ms or longer.
    static constexpr int64_t kMaxLatePackets = 4;

    /// The same limit for packets of `framesPerPacket` frames. Packets under
    /// 1 ms get as many as fit in the 4 ms that 1 ms packets have, so a thread
    /// that is 0.5 ms late doesn't cost 125 us packets any audio (#540). At
    /// most 16, so that a receiver that buffers 20 packets still gets the
    /// oldest packet of a burst in time.
    static constexpr int64_t maxLatePackets(uint32_t framesPerPacket, uint32_t sampleRate) {
        constexpr int64_t kMaxLateMs = 4;
        constexpr int64_t kMostLatePackets = 16;
        return std::clamp(kMaxLateMs * sampleRate / (int64_t{1000} * framesPerPacket), kMaxLatePackets,
                          kMostLatePackets);
    }

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    /// Tests only, not compiled into the driver: every start() fails, as on an
    /// interface that has gone. Set under StreamManager's lock.
    bool failStartsForTesting{false};
#endif

#ifdef AES67_LOAD_TEST_HOOK
    /// Load test only (Tests/LoadTest.cpp), not compiled into the driver:
    /// called on the transmit thread each time a packet is due, before it is
    /// sent or skipped, with how far past its due time the thread is, in host
    /// ticks. Then, for each packet it sends (#300): before sendto() with
    /// the packet's RTP timestamp and due time, and after sendto() returns,
    /// whether or not it succeeded, with the host time it returned. All get
    /// sendLatenessContextForTesting. Set all before start().
    void (*sendLatenessObserverForTesting)(void* context, uint64_t lateTicks){nullptr};
    void (*sendingObserverForTesting)(void* context, uint32_t timestamp, uint64_t dueHost){nullptr};
    void (*sentObserverForTesting)(void* context, uint32_t timestamp, uint64_t sentHost){nullptr};
    void* sendLatenessContextForTesting{nullptr};
#endif

private:
    void transmitLoop();
    void sendPosition(int64_t position, uint32_t timestamp);

    // Send RTP packet; false (and counted in sendErrors) if it did not go out
    bool sendPacket(const uint8_t* payload, size_t payloadSize, uint32_t timestamp, bool marker);

    // PTP's offset for this timeline of the media clock, while PTP has the clock
    std::optional<int64_t> ptpOffsetFor(uint32_t clockGeneration) const noexcept;

    // Configuration
    SDPSession sdp_;
    ChannelMapping mapping_;
    TxContext context_;
    std::string networkInterface_;
    std::string sendInterface_;
    std::string startFailure_;
    const uint8_t dscp_;
    const float trimGain_;
    const uint32_t framesPerPacket_;
    const int64_t maxLatePackets_;
    // Next packet's media position and RTP offset; kept across stop and
    // start so a restart does not erase the outage (#146)
    TxTimeline timeline_;

    // Output samples by media position, written by the IO thread
    std::unique_ptr<TimestampedAudioBuffer> buffer_;
    bool published_{false};

    // RTP socket
    RTP::RTPSocket rtpSocket_;

    // Threading
    std::thread transmitThread_;
    std::atomic<bool> running_{false};

    // Statistics (atomic operations, no mutex needed for individual updates)
    Statistics stats_;
    TimingStats lateness_;
    std::atomic<uint64_t> packetsSkipped_{0};
    std::atomic<uint64_t> timelineRestarts_{0};
    std::atomic<uint64_t> timestampSteps_{0};
    std::atomic<int> lastSendError_{0};
    // For rtpTimestampAt(): the clock generation of the last packet in the top
    // half, its RTP timestamp minus its media position in the lower. 0: none
    std::atomic<uint64_t> rtpLine_{0};

    // RTP state (transmit thread only while running)
    uint16_t sequenceNumber_{0};  // the next packet's; the constructor picks the first
    uint32_t nextTimestamp_{0};
    bool timestampSent_{false};  // nextTimestamp_ follows a packet that was sent
    uint32_t ssrc_{0};

    // Reused to avoid allocation on the transmit thread
    std::vector<float> audioBuffer_;
    std::vector<uint8_t> payloadBuffer_;
};

} // namespace AES67
