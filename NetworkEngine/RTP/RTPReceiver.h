/// @file RTPReceiver.h
/// @brief RTP packet receiver: places decoded L16/L24 audio by RTP timestamp.

#pragma once

#include "../../Shared/Types.h"
#include "../../Driver/SDPParser.h"
#include "../StreamChannelMapper.h"
#include "../NetworkInterfaceDetection.h"
#include "../Clock/HostTime.h"
#include "../Clock/TimestampedAudioBuffer.h"
#include "SimpleRTP.h"
#include "ReanchorLog.h"
#include "RtpPlacement.h"
#include "RtpReception.h"
#include "RtpSequenceTracker.h"
#include "TimingStats.h"
#include "RxContext.h"
#include "TimestampContinuity.h"
#include "../../Driver/AudioThreadPriority.h"
#include <array>
#include <thread>
#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <memory>
#include <vector>
#include <chrono>

namespace AES67 {

enum class MalformedReason : uint8_t { None, Unreadable, Header, Size, TimestampStep };

/// What was wrong with a malformed packet. Small enough for a lock-free atomic.
struct LastMalformed {
    MalformedReason reason{MalformedReason::None};
    uint8_t version{0};
    uint8_t payloadType{0};
    uint32_t payloadSize{0};
};
static_assert(std::atomic<LastMalformed>::is_always_lock_free);

/// Receives one RTP audio stream from a multicast group.
///
/// A single receive thread decodes each packet straight into this stream's
/// TimestampedAudioBuffer at the media position its RTP timestamp gives
/// (RtpPlacement). While running, the buffer is published in the device's
/// RxRouting, where the IO thread reads it at device time minus the link
/// offset. There is no FIFO: loss, outages and restarts keep their place on
/// the timeline. See Docs/Step2-Clocking-Plan.md.
class RTPReceiver {
public:
    /// Placement outcomes, for diagnostics.
    struct PlacementStatistics {
        uint64_t lateDrops{0};     // arrived after their playout time
        uint64_t earlyDrops{0};    // too far ahead of playout
        uint64_t foreignDrops{0};  // from another SSRC on the group
        uint64_t missedPlayout{0}; // on time, but written after the IO thread had read some or all of them
        uint64_t reanchors{0};     // timeline re-anchored (restart or drift)
        uint64_t timestampResyncs{0};  // timestamp jumps accepted (see kProvenSteps)
        uint64_t timestampStepDrops{0};  // timestamp jumps dropped as malformed (counted in malformedPackets too)
    };

    /// Correct timestamp steps after which any jump is followed.
    static constexpr uint32_t kProvenSteps = TimestampContinuity::kProvenSteps;

    /// A stream chosen as the clock source is gone after this long.
    static constexpr double kClockSilenceSeconds = 5.0;

    /// @param sdp SDP session describing the stream to receive.
    /// @param mapping Channel mapping from stream channels to device channels.
    /// @param context Device clock, network time mapping, IO routing and link offset.
    /// @param networkInterface Interface name ("en0") or IP to bind multicast. Empty = INADDR_ANY.
    /// @param trimDb Level correction of the received audio, in dB.
    RTPReceiver(
        const SDPSession& sdp,
        const ChannelMapping& mapping,
        RxContext context,
        const std::string& networkInterface = "",
        double trimDb = 0.0
    );

    ~RTPReceiver();

    RTPReceiver(const RTPReceiver&) = delete;
    RTPReceiver& operator=(const RTPReceiver&) = delete;

    //
    // Control
    //

    /// Open the socket, publish this stream's buffer and start receiving.
    bool start();

    /// Why the last start() failed, in words for the user. Empty if it didn't,
    /// or if there was no memory for the text. The caller keeps start() from
    /// running meanwhile.
    const std::string& startFailure() const { return startFailure_; }

    /// Stop receiving and unpublish the buffer (waits for in-flight IO reads).
    void stop();

    bool isRunning() const { return running_.load(); }

    //
    // Status
    //

    StatisticsSnapshot getStatistics() const;
    PlacementStatistics getPlacementStatistics() const;
    /// What an RTCP receiver report says about the sender. Empty before its
    /// first packet.
    std::optional<RtpReception> getReception() const { return reception_.snapshot(); }
    /// The margins of the packets that arrived in the last whole second: how
    /// long before its playout time each packet's end arrived, in ms. At most
    /// 0 is too late. Late and early packets are in it, another sender's are not.
    std::optional<TimingStats::Second> getMarginsLastSecond() const { return margins_.lastSecond(); }
    /// The margins since the last call, for the log.
    TimingRange takeMargins() { return margins_.take(); }
    /// What was wrong with the last packet counted as malformed, for the log.
    /// Empty if there was none.
    std::string lastMalformedText() const;
    /// The same, for "aess".
    LastMalformed lastMalformed() const { return lastMalformed_.load(std::memory_order_relaxed); }
    /// The name of the interface the last start() joined the group on. Empty if
    /// the kernel chose it, and for a unicast stream, whose packets can come in
    /// on any. The caller keeps start() from running meanwhile.
    const std::string& joinedInterface() const { return joinedInterface_; }
    /// Whether a packet ever came, in this run or an earlier one, also one the
    /// stream couldn't use.
    bool hadPackets() const;
    /// Zero every counter. start() does this too, so they all cover one run.
    void resetStatistics();

    /// Re-anchors kept with what made each, for diagnostics (#315).
    static constexpr size_t kReanchorsKept = 4;

    /// The first re-anchors since start() (up to kReanchorsKept), with what
    /// made each. Only after stop(): the receive thread writes them.
    std::vector<RtpPlacement::Reanchor> reanchorsAfterStop() const;

    bool isConnected() const;
    int64_t getTimeSinceLastPacket() const;

    /// Unicast streams: take only packets sent to the stream's address while
    /// this Mac has it, or else those sent to any of its addresses, so that a
    /// stream still plays after DHCP gave the Mac a new one (#603). Logs a
    /// change. start() calls it, and StreamManager once a second, as addresses
    /// come and go. Not for the receive thread.
    void checkAddress();

    /// The stream's socket, for GroupRejoin. The caller keeps start() and
    /// stop() from running while it uses it.
    RTP::RTPSocket& socket() { return rtpSocket_; }

    /// The socket buffer for a stream: what arrives in kReceiveBufferSeconds,
    /// so that no packet is lost while the receive thread is held up. The
    /// thread was measured waking 32 ms late (Docs/Spikes/S1-PTP-Sandbox.md).
    static int receiveBufferBytes(const SDPSession& sdp);
    static constexpr double kReceiveBufferSeconds = 0.25;
    static constexpr int kMinReceiveBufferBytes = 256 * 1024;
    /// Counted for each packet besides its audio: the headers, and the kernel's
    /// limit on buffer memory (8 times SO_RCVBUF). A small packet can take 5 KB
    /// of it: five 256-byte mbufs and a 4 KB cluster.
    static constexpr int kPacketOverheadBytes = 640;

    //
    // Configuration
    //

    /// Move to other device channels. A running receiver plays on, with no gap.
    bool updateMapping(const ChannelMapping& newMapping);

    const SDPSession& getSDPSession() const { return sdp_; }
    const ChannelMapping& getMapping() const { return mapping_; }

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    /// Tests only, not compiled into the driver: every start() fails, as in RTPTransmitter.
    bool failStartsForTesting{false};
#endif

#ifdef AES67_LOAD_TEST_HOOK
    /// Tests only (LoadTest, TestClockRecovery), not compiled into the driver
    /// (#300): called on the receive thread for each packet placement judged,
    /// with its RTP timestamp, the kernel's arrival time and the verdict. Set
    /// both before start().
    void (*placementObserverForTesting)(void* context, uint32_t rtpTimestamp, uint64_t arrivalHost,
                                        RtpPlacement::Verdict verdict, bool reanchored){nullptr};
    void* placementContextForTesting{nullptr};
#endif

private:
    static constexpr size_t kMaxFramesPerPacket = AES67::kMaxFramesPerPacket;

    // Tests/RTPReceiverTestAccess.h: passes single packets to
    // processPacket(), without a socket or a receive thread (#248)
    friend struct RTPReceiverTestAccess;

    /// Allocate the playout buffer, start this run's state over and publish
    /// the route. May throw (allocation).
    bool prepareStreaming();

    /// prepareStreaming(), then start the thread.
    /// May throw (allocation/thread creation); start() rolls back on failure.
    bool startStreaming();

    /// Undo a failed start: stop the thread if one exists, unpublish, close.
    void cleanupFailedStart() noexcept;

    void receiveLoop();
    void processPacket(const RTP::RTPPacket& packet, uint64_t arrivalHostTime);
    bool validatePacket(const RTP::RTPPacket& packet);

    /// Count a packet this stream cannot use. Never logs: anyone on the
    /// network can send these. StreamManager logs the count.
    void rejectMalformed(const RTP::RTPPacket& packet, MalformedReason reason);
    void countMalformed(LastMalformed what);

    /// Decode into decodeBuffer_ (interleaved floats, with the trim); returns frames, 0 if rejected.
    size_t decode(const uint8_t* payload, size_t payloadSize);

    /// Count a packet of this stream's sender.
    void updateStats(const RTP::RTPPacket& packet);
    void trackLoss(const RTP::RTPPacket& packet);
    void publishPlacementStatistics();
    /// Log the latest re-anchor if ReanchorLog says it is time.
    void logReanchors();

    /// Only if this stream was chosen to steer the clock: let go of the clock
    /// once nothing usable has come for kClockSilenceSeconds, and log it once.
    void checkClockSilence();

    /// The a=mediaclk:direct=<offset> value, or 0.
    static uint32_t parseMediaClockOffset(const std::string& mediaClockType);

    // Configuration
    SDPSession sdp_;
    ChannelMapping mapping_;
    RxContext context_;
    size_t bytesPerSample_;
    const float trimGain_;

    // RTP socket
    RTP::RTPSocket rtpSocket_;

    // Playout buffer (allocated in start(), published in context_.routing while running)
    std::unique_ptr<TimestampedAudioBuffer> buffer_;

    // Receive thread state
    std::unique_ptr<RtpPlacement> placement_;
    uint32_t lastClockGeneration_{0};

    TimestampContinuity continuity_;  // receive thread only
    int64_t lastNetworkOffset_{NetworkTimeMapping::kUnset};  // shared mapping seen by the last packet
    int64_t linkOffsetFrames_{0};                            // fixed for this run (set by start)
    std::vector<float> decodeBuffer_;
    uint8_t receiveBuffer_[2048];

    // For the stream chosen as the clock source (receive thread only)
    uint64_t clockHeardAt_{0};   // host time of the last packet the clock could follow, or of the start
    bool clockSilent_{false};    // logged as gone
    uint32_t clockDomain_{0};    // its sender's; 0 until a packet after the start or a silence
    uint32_t clockDomainSsrc_{0};

    // Threading
    std::thread receiveThread_;
    std::atomic<bool> running_{false};

    // Statistics
    Statistics stats_;
    std::atomic<bool> hadPacketsBefore_{false};  // before the counters were last zeroed
    RtpSequenceTracker sequence_;  // receive thread only
    uint64_t arrivalHostTime_{0};  // of the packet in processPacket(); receive thread only
    RtpReceptionStats reception_;
    TimingStats margins_;
    std::atomic<LastMalformed> lastMalformed_{LastMalformed{}};
    std::atomic<uint64_t> lateDrops_{0};
    std::atomic<uint64_t> earlyDrops_{0};
    std::atomic<uint64_t> foreignDrops_{0};
    std::atomic<uint64_t> missedPlayout_{0};
    std::atomic<uint64_t> reanchors_{0};
    std::atomic<uint64_t> timestampResyncs_{0};
    std::atomic<uint64_t> timestampStepDrops_{0};
    // The first re-anchors since start(): receive thread only while it runs
    std::array<RtpPlacement::Reanchor, kReanchorsKept> reanchorsKept_{};
    size_t reanchorsKeptCount_{0};
    std::string loggedName_;   // the stream's name for reanchorLog_'s lines, set by start()
    ReanchorLog reanchorLog_;  // receive thread only while it runs

    // Connection state
    std::atomic<bool> connected_{false};
    static int64_t steadyNowNs();
    int64_t (*nowNs_)(){steadyNowNs};  // tests set their own, before any packet
    uint64_t (*hostNow_)() noexcept {hostTimeNow};  // likewise; when PTP's new offset was seen

    // Network interface binding
    std::string networkInterface_;      // as configured: name, IPv4 address, or "" (auto)
    std::string interfaceDescription_;  // what the last start() resolved it to (logs)
    std::string joinedInterface_;

    bool addressMissing_{false};  // as checkAddress() last found and logged

    std::string startFailure_;
};

} // namespace AES67
