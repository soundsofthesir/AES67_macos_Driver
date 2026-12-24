/// @file StreamManager.h
/// @brief Central coordinator for all AES67 RX and TX streams.

#pragma once

#include "../Shared/Types.h"
#include "../Driver/SDPParser.h"
#include "ChannelAllocator.h"
#include "SilenceNotices.h"
#include "StreamAnnouncer.h"
#include "StreamChannelMapper.h"
#include "StreamConfig.h"
#include "StreamLifecycle.h"
#include "StreamsFile.h"
#include "Control/ControlMessages.h"
#include "Control/Refusal.h"
#include "RTP/GroupRejoin.h"
#include "RTP/RTPReceiver.h"
#include "RTP/RtcpReporter.h"
#include "RTP/RxContext.h"
#include "RTP/TxContext.h"
#include "Discovery/SAPAnnouncer.h"
#include "NetworkMonitor.h"
#include "TroubleLog.h"
#include "RTP/RTPTransmitter.h"
#include <chrono>
#include <cstddef>
#include <deque>
#include <map>
#include <set>
#include <optional>
#include <random>
#include <memory>
#include <mutex>
#include <functional>
#include <variant>
#include <vector>

namespace AES67 {

/// Central coordinator for all AES67 streams (receivers, transmitters, channel mapping).
///
/// @warning NOT REAL-TIME SAFE. All public methods acquire a mutex. Never call from
/// the Core Audio IO thread or any RT-constrained thread. Safe to call from
/// initialization, UI/manager app, or control threads.
class StreamManager {
public:
    using StreamCallback = std::function<void(const StreamInfo&)>;

    /// Receive streams map to the device's input channels and transmit streams
    /// to its output channels: separate sets of 128, allocated independently.
    using Direction = ChannelAllocator::Direction;

    /// Transmit for SDPs saying sendonly or sendrecv (how TX streams are stored).
    static Direction directionOf(const SDPSession& sdp) { return ChannelAllocator::directionOf(sdp); }

    /// Where and how far a TX stream is sent.
    struct TxOptions {
        std::string networkInterface;  // name ("en0") or IP; empty = default route
        uint8_t ttl{32};               // multicast TTL; 0 keeps the stream on this host
        uint8_t dscp{kDscpRtp};        // DSCP mark on its packets, 0 to 63
    };

    /// The PTP grandmaster the device clock follows.
    struct PtpGrandmaster {
        std::string identity;  // EUI-64, "00-1D-C1-FF-FE-D1-7B-F3"
        uint8_t domain{0};

        bool operator==(const PtpGrandmaster& o) const { return identity == o.identity && domain == o.domain; }
        bool operator!=(const PtpGrandmaster& o) const { return !(*this == o); }
    };

    /// The device clock follows this grandmaster (and TX timestamps are its
    /// time): TX streams announce it (ts-refclk:ptp) instead of this Mac's own
    /// clock. A change re-announces them with a new session version.
    /// A change also checks every RX stream's ts-refclk against it.
    /// nullopt: PTP let go of the clock. TX streams announce this Mac's own
    /// again, and RX streams are no longer checked.
    void setPtpGrandmaster(const std::optional<PtpGrandmaster>& grandmaster);
    std::optional<PtpGrandmaster> ptpGrandmaster() const;

    /// An RX stream's clock references against the grandmaster followed: see
    /// AES67::compareRefClock() in SDPParser.h, which aes67ctl uses too.
    using RefClockCheck = AES67::RefClockCheck;
    static RefClockCheck compareRefClock(const SDPSession& sdp, const PtpGrandmaster& ours);
    /// The grandmaster a mismatch warning names: the first one the SDP
    /// gives, or nullopt if it names none that can be compared.
    static std::optional<SdpPtpClock> namedGrandmaster(const SDPSession& sdp);

    /// Why compareRefClock() says Uncheckable, for the log.
    static std::string uncheckableRefClockText(const SDPSession& sdp);

    static bool refClockDiffers(const SDPSession& sdp, const PtpGrandmaster& ours) {
        return compareRefClock(sdp, ours) == RefClockCheck::Differs;
    }

    /// RX streams warned of as timed to another grandmaster or domain than
    /// the one followed: once per stream for each grandmaster followed.
    uint64_t getRefClockWarningCount() const { return refClockWarnings_.load(); }

    /// Log lines saying an RX stream's clock reference can't be checked: one
    /// per stream (group and port) and reference while a grandmaster is
    /// followed, also when the stream is removed and added again. At most
    /// kMaxRefClockNotesPerStream for one stream, however often its
    /// reference changes. Streams on the same group and port share them.
    uint64_t getRefClockUncheckableCount() const { return refClockUncheckable_.load(); }
    static constexpr size_t kMaxRefClockNotesPerStream = 4;
    /// Streams remembered for that. One more and all are forgotten, so a
    /// stream may then be logged again.
    static constexpr size_t kMaxRefClockNoteStreams = 256;

    /// @param rxContext Device state receivers place audio against (clock, routing, link offset).
    /// @param txContext Device state transmitters send from (clock, routing the IO thread writes).
    ///
    /// @param sapConfig Where TX streams are announced (SAP, RFC 2974).
    ///
    /// Receivers run only while Core Audio IO is active (setIOActive). Transmitters
    /// run whenever their stream is configured: AES67 senders send continuously,
    /// silence included, and each is announced over SAP while it runs.
    /// @param networkConfig How interface changes are watched (default: real
    ///        interfaces, checked every second).
    StreamManager(RxContext rxContext, TxContext txContext,
                  SAPAnnouncer::Config sapConfig = SAPAnnouncer::Config{},
                  NetworkMonitor::Config networkConfig = NetworkMonitor::Config{});
    ~StreamManager();

    // Prevent copy/move
    StreamManager(const StreamManager&) = delete;
    StreamManager& operator=(const StreamManager&) = delete;

    //
    // Stream Management - RX
    //

    /// Add an RX stream with automatic channel assignment. Returns the new StreamID.
    StreamID addStream(const SDPSession& sdp);

    /// Add an RX stream with explicit channel mapping.
    StreamID addStream(const SDPSession& sdp, const ChannelMapping& mapping);

    /// As above, received on a given interface ("en0", an IPv4 address, or ""
    /// for the one that routes its group), resolved each time the stream starts.
    StreamID addStream(const SDPSession& sdp, const ChannelMapping& mapping, const std::string& networkInterface);

    /// Remove a stream, running or only saved (see getStreamsNotLoaded()).
    bool removeStream(const StreamID& id);

    /// Remove all running streams, from the saved file too (with auto-save).
    /// Saved streams that aren't running stay (see getStreamsNotLoaded()).
    void removeAllStreams();

    //
    // Stream Management - TX
    //

    /// Create a TX stream that reads from device output channels and sends RTP.
    StreamID createTxStream(
        const std::string& name,
        const std::string& multicastIP,
        uint16_t port,
        uint16_t numChannels,
        const ChannelMapping& mapping,
        const TxOptions& options
    );

    /// As above with default options (default route, TTL 32). An overload, as
    /// a nested struct's initialisers are not usable in a default argument.
    StreamID createTxStream(
        const std::string& name,
        const std::string& multicastIP,
        uint16_t port,
        uint16_t numChannels,
        const ChannelMapping& mapping
    );

    //
    // Channel Mapping
    //

    /// Move a loaded stream to the channels from newMapping.deviceChannelStart
    /// on. It plays on meanwhile. False if they are taken or out of range; the
    /// stream then stays where it was.
    bool updateMapping(const StreamID& id, const ChannelMapping& newMapping);

    /// A running stream's mapping (a saved stream's is in getStreamsNotLoaded()).
    std::optional<ChannelMapping> getMapping(const StreamID& id) const;

    /// A name for each of the device's channels in one direction: the running
    /// stream's name and the channel's number in it ("Stage box 1"), or only
    /// the name for a 1-channel stream. A channel no running stream uses, or
    /// whose stream has no name, has its device channel number, from 1.
    std::vector<std::string> channelNames(Direction direction) const;

    /// The running streams' mappings in one direction.
    std::vector<ChannelMapping> getAllMappings(Direction direction) const;

    //
    // Query
    //

    // Get all active streams
    std::vector<StreamInfo> getActiveStreams() const;

    // Get stream info
    std::optional<StreamInfo> getStreamInfo(const StreamID& id) const;

    /// Live statistics of a stream's receiver or transmitter.
    std::optional<StatisticsSnapshot> getStreamStatistics(const StreamID& id) const;

    /// A stream's RTCP reports. nullopt if it has none: RTCP is off, or the
    /// stream isn't running.
    std::optional<RtcpSession::Status> getRtcpStatus(const StreamID& id) const;

    /// Streams restarted because their interface changed (address, link,
    /// index, or which interface "auto" means).
    uint64_t getNetworkRestartCount() const { return networkRestarts_.load(); }

    /// Tries to start again a stream whose last start failed, made on a
    /// timer: 1 s after the failure, then twice as long after each failed
    /// try, up to 30 s. A receiver is tried only while IO runs.
    uint64_t getStartRetryCount() const { return startRetries_.load(); }

    /// Times a send stream was given a new socket because all its sends failed
    /// (see SendFailureWatch).
    uint64_t getSendReopenCount() const { return sendReopens_.load(); }

    /// Whether a receive stream with this ClockSourceSetting::streamKey() is loaded.
    bool hasReceiveStream(const std::string& streamKey) const;

    /// Times receive streams left a silent multicast group and joined it
    /// again (GroupRejoin), over all groups.
    uint64_t getGroupRejoinCount() const {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        return groupRejoin_.rejoins();
    }

    // Check if stream exists
    bool hasStream(const StreamID& id) const;

    // Get stream count
    size_t getStreamCount() const;

    //
    // Validation
    //

    // Check if stream can be added. Caller holds streamsMutex_ (it reads the
    // running and saved streams); getAddStreamError() takes the lock itself.
    bool canAddStream(const SDPSession& sdp, std::string* errorOut = nullptr) const;

    // Get detailed error message for why stream can't be added
    std::string getAddStreamError(const SDPSession& sdp) const;

    //
    // Device State
    //

    /// Notify that Core Audio IO has started or stopped.
    /// When active, starts all dormant receivers; when inactive, stops them and
    /// waits for their threads. Transmitters run on either way.
    void setIOActive(bool active);

    /// The one IO gate: true between the first client's StartIO and the last
    /// client's StopIO (or a failed StartIO's rollback).
    bool isIOActive() const { return ioActive_.load(); }

    // Set current device sample rate (validates against streams)
    bool setDeviceSampleRate(double sampleRate);

    /// Load the enabled saved streams not running that are at the device's
    /// rate now, as loadSavedStreams() would: those refused at the rate the
    /// device had (#101). The rest stay as they are.
    /// @return how many loaded.
    size_t loadSavedStreamsAtDeviceRate();

    /// Samples in the longest packet any send stream sends (0 with none).
    uint32_t longestSendPacketFrames() const;

    /// The rate of the first enabled saved stream not running (in file
    /// order) that is at another rate than the device. nullopt if none is.
    std::optional<double> otherRateOfSavedStreams() const;

    /// True if every active stream runs at this rate (always true with no
    /// streams). Never waits. During a reload it gives the answer from before.
    bool isSampleRateCompatible(double sampleRate) const;

    // Get current device sample rate
    double getDeviceSampleRate() const { return currentDeviceSampleRate_; }

    /// Channels free for a new stream: neither running streams nor saved
    /// ones (getStreamsNotLoaded()) hold them.
    size_t getAvailableChannelCount(Direction direction) const;

    //
    // Configuration Persistence
    //

    /// Load the saved streams (streams.json, see StreamConfigManager).
    /// Entries not loaded (disabled, unreadable, or failing to start) are
    /// kept and written back on every save.
    /// @return true if at least one stream was loaded.
    bool loadSavedStreams();

    /// What reloadSavedStreams() did.
    struct ReloadResult {
        std::optional<std::string> problem;  ///< why the file can't be used, in words for the user. Nothing changed then
        size_t kept{0};       ///< streams that are the same in the file, and weren't touched
        size_t stopped{0};    ///< streams that are gone from the file, turned off or different in it
        size_t started{0};    ///< streams loaded from the file, waiting for IO or for a retry too
        size_t notLoaded{0};  ///< streams turned on in the file that couldn't be loaded, and entries that can't be read
        size_t unreadable{0};  ///< how many of those can't be read
    };

    /// Read streams.json again and run what it has now. Only streams that are
    /// gone or different stop, before the others start, so that a new stream
    /// can have an old one's channels or port. All others play on, also when
    /// only a description or a date changed. A file that can't be used changes
    /// nothing. The device's settings in the file aren't read here. Other calls
    /// get their turn between two streams, but no save.
    ReloadResult reloadSavedStreams();

    /// What addStreams(), replaceStream(), removeStreams() or moveStream() did.
    struct ChangeResult {
        std::optional<Control::Refusal> refusal;  ///< nothing changed then
        size_t kept{0};        ///< loaded streams that play on, also one that moved
        size_t stopped{0};     ///< loaded streams that were removed
        size_t started{0};     ///< streams loaded now, also a receiver that waits for IO
        size_t notLoaded{0};   ///< as in ReloadResult, now
        size_t unreadable{0};
        std::vector<PersistedStreamConfig> added;
        bool saved{false};
        std::string saveProblem;  ///< why streams.json doesn't have the change
    };

    /// The streams to add beside those that run or are saved, for a device at
    /// `deviceRate`, or why not. Called with no streams lock held.
    using StreamPlanner = std::function<std::variant<std::vector<PersistedStreamConfig>, Control::Refusal>(
        const std::vector<SavedStreamEntry>& existing, double deviceRate)>;

    /// Adds the streams that `planner` gives, all or none, and saves them. One
    /// that doesn't start is refused with the others. Nothing is started if
    /// streams.json can't be saved over, or was changed since the driver read
    /// or wrote it. If only the write fails, the streams run and `saved` is
    /// false. Others get their turn between two streams, but no save.
    ChangeResult addStreams(const StreamPlanner& planner);

    /// Puts the one stream that `planner` gives in the place of the one with its
    /// ID, and saves that, with the same checks. If it doesn't start, the old one
    /// is started again and the new one refused. The streams stay locked from
    /// the stop to the start. If the old one is turned off, only its entry changes.
    ChangeResult replaceStream(const StreamPlanner& planner);

    /// Removes these streams, all or none, and saves that, with the same
    /// checks. A stream that isn't loaded (disabled, failed or unreadable)
    /// goes from the file and lets go of its channels. If two have the same
    /// ID, the loaded one goes, else the first in the file.
    ChangeResult removeStreams(const std::vector<StreamID>& ids);

    /// Moves a stream to the device channels from `firstDeviceChannel` on, and
    /// saves that, with the same checks. A loaded one plays on without a gap.
    /// One that isn't loaded moves in the file. If it is turned on, it is then
    /// loaded if it can be, as its old channels may be why it wasn't. The
    /// channels may be some of its own, but none that another stream has,
    /// loaded or not. Of two with the same ID it takes the one that
    /// removeStreams() would.
    ChangeResult moveStream(const StreamID& id, uint16_t firstDeviceChannel);

    /// A saved stream that isn't running: disabled, failed to start, or
    /// unreadable. An unreadable entry has whatever could be read (the ID
    /// may be null).
    ///
    /// It holds its channels whenever no running stream uses them, so new
    /// streams are not placed there. Where channels clash, running streams
    /// win, then saved ones in file order; channelsReserved says whether this
    /// one holds its channels now. An entry whose ID or channels can't be
    /// read holds none.
    struct SavedStreamInfo {
        StreamID id;
        std::string name;
        bool enabled{false};
        bool readable{false};
        bool channelsReserved{false};
        Direction direction{Direction::Receive};
        uint16_t deviceChannelStart{0};
        uint16_t deviceChannelCount{0};
        std::string reason;  ///< why it isn't running, in words for the user
    };

    /// The saved streams that aren't running. removeStream() takes their IDs.
    std::vector<SavedStreamInfo> getStreamsNotLoaded() const;

    /// Every stream, for the "aesl" message: the loaded ones, then the saved
    /// ones not loaded in file order. One that isn't running says why, with
    /// the reason of its last try. A receiver that only waits for IO has none.
    std::vector<Control::ListedStream> listStreams() const;

    /// The loaded streams' states and counters, for the "aess" message.
    std::vector<Control::StreamStatus> streamStatuses() const;

    /// What each send stream is announced with now, for the "aesd" message.
    Control::StreamDescriptions streamDescriptions() const;

    /// Persist all current streams to disk.
    bool saveAllStreams();

    /// How the last save ended, and why if it failed. With auto-save on, a
    /// call that changed streams has been saved or has failed to be once it
    /// returns, so this then says whether the file has that change. (Another
    /// thread's later save, which writes that change too, may have replaced
    /// the result.) Waits for a save that is being written.
    StreamsFile::SaveResult lastSave() const {
        std::lock_guard<std::mutex> file(fileMutex_);
        return streamsFile_.lastSave();
    }

    // Enable/disable auto-save (automatically save after add/remove/update).
    // Those calls return once the save is done, but other threads can use the
    // manager while the disk is written
    void setAutoSave(bool enabled) { autoSaveEnabled_ = enabled; }

    // Get auto-save state
    bool isAutoSaveEnabled() const { return autoSaveEnabled_; }

    //
    // Callbacks
    //
    // The added, removed, status, reason and description callbacks run without the streams lock,
    // one at a time and in the order of the changes. Each gets a copy of the
    // stream's info from when it changed; the manager may have moved on since.
    //
    // A callback may call any method here, also to change streams or to set
    // callbacks. Changes it makes are reported after it returns.
    //
    // It runs before the call that made the change returns, on that thread
    // (Core Audio StartIO, the network monitor's thread and PTP's are three of them),
    // so it must not take long. If another callback is running at that time,
    // it runs after that one instead, on that one's thread, and the call may
    // return first. A callback must not wait for another callback, or
    // destroy the manager. An exception it throws is logged and dropped.
    //
    // Callbacks may be set or cleared (nullptr) from any thread at any time.
    // The old one isn't started again after that, but one already running on
    // another thread may still be finishing: what it uses must live until
    // then. The destructor waits only for one on the network monitor's thread:
    // as with any method, no other thread may still be in a call that runs a
    // callback. It reports nothing itself.

    /// Set the callback for a stream added, or loaded from the saved ones.
    void setStreamAddedCallback(StreamCallback callback) {
        setStreamCallback(streamAddedCallback_, std::move(callback));
    }

    /// Set the callback for a running stream removed.
    void setStreamRemovedCallback(StreamCallback callback) {
        setStreamCallback(streamRemovedCallback_, std::move(callback));
    }

    /// Register a callback for when the rates isSampleRateCompatible() allows
    /// have changed: the first stream was added or the last one removed. It
    /// runs on the thread that made the change, without the streams lock, so
    /// it may call back into StreamManager. Not called from the destructor.
    /// Set it before other threads use the manager.
    void setCompatibleRatesChangedCallback(std::function<void()> callback) {
        compatibleRatesChangedCallback_ = std::move(callback);
    }

    /// Register a callback for after streams were added, removed or moved to
    /// other channels, when channelNames() may have changed. It runs as the
    /// one above does, and must not throw.
    void setStreamsEditedCallback(std::function<void()> callback) {
        streamsEditedCallback_ = std::move(callback);
    }

    /// Set the callback for a stream that started, failed to start or moved to
    /// other channels.
    void setStreamStatusCallback(StreamCallback callback) {
        setStreamCallback(streamStatusCallback_, std::move(callback));
    }

    /// Set the callback for a loaded stream that has another reason in
    /// listStreams() than before, or none any more. With the callback for
    /// edited streams, this covers every change to what listStreams() gives.
    void setStreamReasonCallback(StreamCallback callback) {
        setStreamCallback(streamReasonCallback_, std::move(callback));
    }

    /// Set the callback for a send stream that is announced, or announced with
    /// another description than before. With the callbacks for edited
    /// streams and for reasons, this covers every change to what streamDescriptions() gives.
    void setStreamDescriptionCallback(StreamCallback callback) {
        setStreamCallback(streamDescriptionCallback_, std::move(callback));
    }

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    /// Tests only, not compiled into the driver: replace the interface
    /// address lookup TX announcements use (empty: no address) and the NTP
    /// clock their versions use, stop a transmitter or make its starts (or
    /// those of transmitters made from now on, after the next `after`) fail,
    /// and report an interface change.
    void setAnnounceAddressForTesting(std::function<std::string(const std::string&)> resolve);
    void setNtpSecondsForTesting(std::function<uint64_t()> now);
    bool stopTransmitterForTesting(const StreamID& id);
    bool failTransmitterStartsForTesting(const StreamID& id, bool fail = true);
    void failNewTransmitterStartsForTesting(bool fail, size_t after = 0);
    /// The next `count` receivers that are made never start.
    void failNextReceiversForTesting(size_t count);
    void setRejoinTimesForTesting(const GroupRejoin::Times& times) {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        groupRejoin_ = GroupRejoin(times);
    }
    std::mutex& streamsMutexForTesting() { return streamsMutex_; }
    void interfaceChangedForTesting(const std::string& networkInterface) { onInterfaceChanged(networkInterface, {}); }
#endif

private:
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    // Transmitters that still start before the starts of new ones fail. Guarded by streamsMutex_
    std::optional<size_t> transmittersBeforeFailingForTesting_;
    size_t failingReceiversForTesting_{0};  // guarded by streamsMutex_
#endif
    using Lifecycle = StreamLifecycle<RTPReceiver, RTPTransmitter>;

    // Internal stream state
    struct ManagedStream {
        SDPSession sdp;
        ChannelMapping mapping;
        Lifecycle lifecycle;           // starts and stops its receiver or transmitter
        RTPReceiver* receiver() const { return lifecycle.receiver(); }
        RTPTransmitter* transmitter() const { return lifecycle.transmitter(); }
        StreamInfo info;
        bool isTransmit{false};
        std::string networkInterface;  // as configured (saved with the stream)
        uint8_t dscp{kDscpRtp};        // TX only: DSCP mark (saved with the stream)
        PersistedStreamConfig saved;   // the stream's entry in the file: its description, times and unknown fields
        std::optional<std::string> reportedReason;  // why it isn't running, as last told to streamReasonCallback_
        std::optional<PtpGrandmaster> refClockWarnedFor;  // RX: followed grandmaster last warned of
        // RX: lost, malformed, late, early, foreign, missed playout, and RTCP
        // reports of packets that never came.
        // TX: send errors, skipped
        TroubleLog<7> troubleLog;
        TroubleLog<1> sentElsewhereLog;  // RX only
        ReasonLog reasonLog;
        FirstPacketWatch firstPacketWatch;  // RX only
    };

    // Holds streamsMutex_ while streams are added, removed or moved. After
    // unlocking it saves the edit if autoSaveIfEnabled() asked for that, calls
    // compatibleRatesChangedCallback_ if the edit changed the rates, then
    // calls streamsEditedCallback_.
    class StreamsEditLock {
    public:
        // updateMapping() uses it too. Last of all, after unlocking, the
        // destructor delivers the queued stream events.
        explicit StreamsEditLock(StreamManager& manager);
        StreamsEditLock(StreamManager& manager, std::unique_lock<std::mutex> held);  // streamsMutex_, locked
        ~StreamsEditLock();
        StreamsEditLock(const StreamsEditLock&) = delete;
        StreamsEditLock& operator=(const StreamsEditLock&) = delete;

        // Unlocks for a moment, for StartIO and the rest (#71). What the caller
        // knows of the streams can be wrong afterwards.
        void letOthersIn();

    private:
        StreamManager& manager_;
        std::unique_lock<std::mutex> lock_;
    };

    // What every addStream() does. Without a mapping it takes the first free
    // channels in a row. Takes streamsMutex_ itself.
    StreamID addReceiveStream(const SDPSession& announced, std::optional<ChannelMapping> mapping,
                              const std::string& networkInterface);

    // The rate every stream runs at, nullopt with no streams (caller holds streamsMutex_)
    std::optional<uint32_t> streamsSampleRate() const;

    // Validation helpers
    bool validateSampleRate(const SDPSession& sdp, std::string* errorOut) const;
    bool validateNetworkConfig(const SDPSession& sdp, std::string* errorOut) const;
    bool validateUniqueGroup(const SDPSession& sdp, std::string* errorOut) const;  // Caller must hold streamsMutex_
    bool streamsSupportSampleRate(double sampleRate) const;  // Caller must hold streamsMutex_

    // Stream creation helpers
    std::unique_ptr<RTPReceiver> createReceiver(
        const SDPSession& sdp,
        const ChannelMapping& mapping,
        const std::string& networkInterface,
        double trimDb
    );

    std::unique_ptr<RTPTransmitter> createTransmitter(
        const SDPSession& sdp,
        const ChannelMapping& mapping,
        const std::string& networkInterface,
        uint8_t dscp,
        double trimDb
    );

    // A change to report, and which callback to report it to
    struct StreamEvent {
        StreamCallback StreamManager::*callback;
        StreamInfo info;
    };
    void setStreamCallback(StreamCallback& current, StreamCallback callback) {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        current.swap(callback);  // the old one is destroyed after unlocking
    }
    void queueStreamEvent(StreamCallback StreamManager::*callback, const StreamInfo& info);  // caller holds streamsMutex_
    void deliverStreamEvents();  // caller must not hold streamsMutex_

    // Queue an event for its callback (all: caller holds streamsMutex_, and
    // calls deliverStreamEvents() after unlocking; StreamsEditLock does)
    void notifyStreamAdded(const StreamInfo& info);
    void notifyStreamRemoved(const StreamInfo& info);
    void reportLastStart(ManagedStream& managed);  // caller holds streamsMutex_
    void reportReason(ManagedStream& managed);     // caller holds streamsMutex_
    static StreamInfo liveInfo(const ManagedStream& managed);  // caller holds streamsMutex_
    void checkRefClock(ManagedStream& managed);                      // caller holds streamsMutex_
    void noteUncheckableRefClock(const SDPSession& sdp);             // caller holds streamsMutex_
    void notifyStreamStatusChanged(const StreamInfo& info);

    // Have a TX stream announced while it runs, or withdrawn when it doesn't,
    // and its RTCP reports sent (caller holds streamsMutex_)
    void announceTx(const StreamID& id, ManagedStream& managed, bool interfaceChanged = false);

    // Send RTCP reports for a stream while it runs, if RTCP is on. The reporter
    // reads the transmitter or receiver: call stopRtcp() before deleting it
    // (both: caller holds streamsMutex_)
    void followRtcp(const StreamID& id, const ManagedStream& managed);
    void stopRtcp(const StreamID& id);
    // Reports again for a stream that gave its RTCP port up to one on `port`
    void followRtcpBefore(uint16_t port);  // caller holds streamsMutex_

    // An interface streams use changed: restart those streams on it as it
    // is now (called on the network monitor's thread). With auto only those on
    // `group`, whose route it is; empty for every stream with that setting
    void onInterfaceChanged(const std::string& networkInterface, const std::string& group);

    // Unicast receive streams: whether this Mac still has their address (on
    // the network monitor's thread)
    void checkReceiveAddresses();

    // Start again the streams whose retry is due (on the network monitor's thread)
    void retryFailedStarts();

    // Open the sockets of send streams again whose every send fails (on the
    // network monitor's thread)
    void reopenFailingSenders();

    // Leave the groups that have gone silent and join them again (on the
    // network monitor's thread)
    void rejoinSilentGroups();

    // Log why a stream isn't running, once for each reason (on the network
    // monitor's thread). Streams that only wait for IO are left out
    void logStreamsNotRunning();

    // Log the counters of each stream in trouble, and a receive stream that
    // has never had a packet (on the network monitor's thread; see TroubleLog
    // and FirstPacketWatch for how often)
    void logTroubledStreams();

    std::string notRunningReason(const KeptStream& kept) const;  // caller holds streamsMutex_

    // Configuration helpers (all: caller holds streamsMutex_)
    bool loadSavedStream(const PersistedStreamConfig& config, std::string* reasonOut = nullptr);
    // Load one that a request asks for. Why it doesn't start, and then it isn't there
    std::string loadNewStream(const PersistedStreamConfig& config);
    // Load `config`, or keep it if it is turned off, in the place of the stream with its ID
    std::optional<Control::Refusal> putInPlace(const PersistedStreamConfig& config, ChangeResult& result);
    // Load `entries` and keep those that aren't loaded
    struct LoadCounts {
        int loaded{0};
        int failed{0};
    };
    LoadCounts loadEntries(std::vector<SavedStreamEntry> entries);
    void loadEntry(SavedStreamEntry entry, LoadCounts& counts);  // one of them
    void reserveChannelsOfKept();                                // after the last one
    void dropKeptStreams();
    // Stop a stream and forget it, with its channels and its announcement
    void stopAndErase(std::map<StreamID, ManagedStream>::iterator stream);
    // Whether `config` is the stream that runs, apart from what doesn't change its packets or its sound
    static bool isUnchanged(const ManagedStream& managed, const PersistedStreamConfig& config);
    void countNotLoaded(size_t& notLoaded, size_t& unreadable) const;
    bool eraseStream(const StreamID& id);  // running or kept. False if there is none
    bool moveLoaded(ManagedStream& managed, uint16_t firstDeviceChannel);  // false: it stays where it is
    // Move a kept stream, and load it if it is turned on. Whether it is loaded now
    bool moveKept(std::vector<KeptStream>::iterator kept, uint16_t firstDeviceChannel);
    std::vector<KeptStream>::iterator findKept(const StreamID& id);
    void dropKeptCopiesOf(const SDPSession& sdp);
    void releaseKeptCopiesOf(const SDPSession& sdp);  // their channels, for the stream replacing them
    void autoSaveIfEnabled();  // the StreamsEditLock saves after unlocking

    // What the changes for a request do before the first stream is touched
    using StreamPlan = std::function<std::optional<Control::Refusal>(const std::vector<SavedStreamEntry>&)>;
    StreamPlan planInto(std::vector<PersistedStreamConfig>& wanted, const StreamPlanner& planner) const;

    // What addStreams(), replaceStream(), removeStreams() and moveStream() have in common: the checks, `plan`
    // without the streams lock, `apply` with it, and the save (takes both locks)
    ChangeResult changeStreams(
        const StreamPlan& plan,
        const std::function<std::optional<Control::Refusal>(StreamsEditLock&, ChangeResult&)>& apply);

    // Saving (both: caller holds fileMutex_ and not streamsMutex_)
    void savePendingEdits();
    bool saveAllStreamsInternal();
    static PersistedStreamConfig persistedConfig(const ManagedStream& managed);  // caller holds streamsMutex_

    // Data members
    RxContext rxContext_;                   // RTP receivers place audio here (Network → Core Audio)
    TxContext txContext_;                   // RTP transmitters send from here (Core Audio → Network)
    StreamAnnouncer announcer_;             // announces TX streams while they run; guarded by streamsMutex_
    const std::unique_ptr<RtcpReporter> rtcp_;  // reports on streams while they run; null unless streams.json asks
    std::mt19937 sessionIdRandom_{std::random_device{}()};  // guarded by streamsMutex_
    ChannelAllocator channels_;  // guarded by streamsMutex_
    static Direction directionOf(const ManagedStream& managed) {
        return managed.isTransmit ? Direction::Transmit : Direction::Receive;
    }
    std::map<StreamID, ManagedStream> streams_;
    TroubleLog<1> inputUnderrunLog_;  // guarded by streamsMutex_
    mutable std::mutex streamsMutex_;

    // Configuration management
    // Held while streams.json is read or written, so that a slow disk doesn't
    // hold up threads that need streamsMutex_ (#120). Lock it before
    // streamsMutex_, never while holding that. A save copies the streams only
    // once it has this lock, so the last of several saves writes the newest.
    mutable std::mutex fileMutex_;
    StreamsFile streamsFile_;              // guarded by fileMutex_
    bool autoSaveEnabled_{true};
    std::vector<KeptStream> keptEntries_;  // saved entries not loaded, in file order; guarded by streamsMutex_
    bool loadingSavedStreams_{false};     // guarded by streamsMutex_
    bool reloading_{false};               // guarded by streamsMutex_
    // The rate the device is held to by its streams, 0 for none. A
    // StreamsEditLock sets it before it unlocks; a reload holds it until its end
    std::atomic<uint32_t> streamsRate_{0};
    bool savePending_{false};             // an edit no save has copied yet; guarded by streamsMutex_

    // IO lifecycle state — true when Core Audio IO is active (StartIO/StopIO)
    std::atomic<bool> ioActive_{false};
    std::atomic<uint64_t> networkRestarts_{0};
    std::atomic<uint64_t> startRetries_{0};
    std::atomic<uint64_t> sendReopens_{0};
    GroupRejoin groupRejoin_;  // guarded by streamsMutex_
    std::atomic<uint64_t> refClockWarnings_{0};
    std::atomic<uint64_t> refClockUncheckable_{0};
    // By "group:port", hashes of the references logged as uncheckable. Kept
    // after a stream is removed; guarded by streamsMutex_
    std::map<std::string, std::set<size_t>> refClockNotes_;

    // Last member: destroyed first, so no change is handled mid-destruction
    std::unique_ptr<NetworkMonitor> networkMonitor_;

    // Device state
    std::atomic<double> currentDeviceSampleRate_{48000.0};
    std::optional<PtpGrandmaster> ptpGrandmaster_;  // guarded by streamsMutex_

    // Callbacks (the stream ones and their events: guarded by streamsMutex_)
    StreamCallback streamAddedCallback_;
    StreamCallback streamRemovedCallback_;
    StreamCallback streamStatusCallback_;
    StreamCallback streamReasonCallback_;
    StreamCallback streamDescriptionCallback_;
    std::deque<StreamEvent> streamEvents_;  // not delivered yet, oldest first
    bool deliveringStreamEvents_{false};    // a thread is, and takes new ones too
    std::atomic<bool> hasStreamEvents_{false};  // from the first one queued until all are delivered
    std::function<void()> compatibleRatesChangedCallback_;
    std::function<void()> streamsEditedCallback_;
};

} // namespace AES67
