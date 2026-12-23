//
// StreamManager.cpp
// AES67 macOS Driver - Build #9
// Unified management of all AES67 streams with validation
//

#include "StreamManager.h"
#include "Clock/HostTime.h"
#include "LogText.h"
#include "NetworkInterfaceDetection.h"
#include "RTP/StartFailure.h"
#include "../Driver/DebugLog.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <iterator>
#include <thread>
#include <utility>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <arpa/inet.h>
#include <netinet/in.h>

namespace AES67 {

namespace {

/// The stream address as an IPv4 address in host order, if it is a whole
/// dotted-quad address. inet_pton refuses "239.1" and "239.1.1.300", which
/// inet_addr would turn into 239.0.0.1 and INADDR_NONE (#106).
std::optional<uint32_t> parseStreamAddress(const std::string& text) {
    in_addr address{};
    if (inet_pton(AF_INET, text.c_str(), &address) != 1) {
        return std::nullopt;
    }
    return ntohl(address.s_addr);
}

/// A unicast address a stream can use: not 0.0.0.0/8, and not the reserved
/// 240.0.0.0/4 block, which includes the broadcast address
bool isUnicastHostAddress(uint32_t address) {
    return (address >> 24) != 0 && !IN_MULTICAST(address) && !IN_EXPERIMENTAL(address);
}

bool isUnicastStream(const SDPSession& sdp) {
    const auto address = parseStreamAddress(sdp.connectionAddress);
    return address && !IN_MULTICAST(*address);
}

/// Whether a stream here is a unicast receiver whose RTCP comes to `port`.
bool usesForRtcp(const SDPSession& sdp, bool isTransmit, uint16_t port) {
    return !isTransmit && isUnicastStream(sdp) && sdp.port + 1 == port;
}

/// Dante receivers only subscribe to AES67 multicast inside the prefix in
/// their AES67 settings (default 239.69.0.0/16). Outside it a stream is
/// listed in Dante Controller but never subscribes (seen with a Behringer
/// WING); other AES67 receivers have no such limit, so warn, don't refuse.
void warnIfOutsideDanteRange(const SDPSession& sdp) {
    const auto address = parseStreamAddress(sdp.connectionAddress);
    if (address && IN_MULTICAST(*address) && (*address >> 16) != 0xEF45) {
        AES67_LOGF("StreamManager: %s is outside 239.69.0.0/16; Dante receivers with the default "
                   "AES67 prefix will list '%s' but not subscribe to it",
                   sdp.connectionAddress.c_str(), sdp.sessionName.c_str());
    }
}

constexpr size_t kMaxLoggedName = 64;
constexpr size_t kMaxLoggedRefClock = 96;

/// Receive margins for the log. `last` is the last whole second.
std::string marginText(const TimingRange& sinceLogged, const std::optional<TimingStats::Second>& last) {
    if (sinceLogged.empty()) return "no margins measured";
    char text[128];
    const int used = std::snprintf(text, sizeof(text), "margin %.2f to %.2f ms since last logged",
                                   static_cast<double>(sinceLogged.smallest), static_cast<double>(sinceLogged.largest));
    if (last) {
        std::snprintf(text + used, sizeof(text) - static_cast<size_t>(used), ", %.2f to %.2f ms in the last second",
                      static_cast<double>(last->range.smallest), static_cast<double>(last->range.largest));
    }
    return text;
}

/// What a receive stream's sender says over RTCP, for the log.
std::string senderText(const std::optional<RtcpSession::Status>& rtcp) {
    if (!rtcp || (!rtcp->sender && rtcp->unheardReports == 0)) return "";
    std::string text = ", RTCP: ";
    if (rtcp->sender) {
        text += "its sender counts " + std::to_string(rtcp->sender->packets) + " packets, ";
    }
    return text + std::to_string(rtcp->unheardReports) + " reports of packets sent while none came";
}

/// Send lateness for the log.
std::string latenessText(const TimingRange& sinceLogged, const std::optional<TimingStats::Second>& last) {
    if (sinceLogged.empty()) return "no lateness measured";
    char text[128];
    const int used = std::snprintf(text, sizeof(text), "at worst %.2f ms late since last logged",
                                   static_cast<double>(sinceLogged.largest));
    if (last) {
        std::snprintf(text + used, sizeof(text) - static_cast<size_t>(used),
                      ", mean %.2f and worst %.2f ms in the last second", static_cast<double>(last->mean),
                      static_cast<double>(last->range.largest));
    }
    return text;
}

/// A string member of a member of an entry's raw JSON ("" if absent or not a string).
std::string rawText(const JsonValue& raw, const char* object, const char* key) {
    const JsonValue* parent = raw.find(object);
    const JsonValue* value = parent ? parent->find(key) : nullptr;
    const std::string* text = value ? value->asString() : nullptr;
    return text ? *text : std::string();
}

/// A saved entry's ID, read from the raw JSON if the entry couldn't be read
/// as a whole (null if it has none).
StreamID savedStreamID(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->mapping.streamID;
    return StreamID(rawText(entry.raw, "mapping", "streamID"));
}

/// `mapping` for a stream of `numChannels` channels, covering all of them:
/// its receiver or transmitter routes every channel, whatever count the
/// caller or the file gives (#69).
ChannelMapping wholeStreamMapping(ChannelMapping mapping, uint16_t numChannels) {
    mapping.streamChannelCount = numChannels;
    mapping.deviceChannelCount = numChannels;
    return mapping;
}

/// The channels a saved entry holds while it isn't running: its mapping, or
/// for an entry that couldn't be read as a whole, the ID and channel range
/// read from its raw JSON. nullopt if the range can't be read; the mapper
/// rejects the rest (a null ID, a range past the device).
std::optional<ChannelMapping> keptMapping(const SavedStreamEntry& entry) {
    if (entry.config) return wholeStreamMapping(entry.config->mapping, entry.config->sdp.numChannels);

    const JsonValue* mapping = entry.raw.find("mapping");
    const JsonValue* start = mapping ? mapping->find("deviceChannelStart") : nullptr;
    const JsonValue* count = mapping ? mapping->find("deviceChannelCount") : nullptr;
    const std::optional<uint64_t> first = start ? start->asUInt64() : std::nullopt;
    const std::optional<uint64_t> channels = count ? count->asUInt64() : std::nullopt;
    if (!first || !channels || *first > StreamChannelMapper::kMaxDeviceChannels ||
        *channels > StreamChannelMapper::kMaxDeviceChannels) {
        return std::nullopt;
    }

    ChannelMapping held;
    held.streamID = savedStreamID(entry);
    held.streamName = rawText(entry.raw, "sdp", "sessionName");
    held.deviceChannelStart = static_cast<uint16_t>(*first);
    held.deviceChannelCount = static_cast<uint16_t>(*channels);
    held.streamChannelCount = held.deviceChannelCount;
    return held;
}

/// A saved entry's direction (an unreadable entry's as written, recvonly
/// if it has none, as when it is read whole).
StreamManager::Direction keptDirection(const SavedStreamEntry& entry) {
    if (entry.config) return StreamManager::directionOf(entry.config->sdp);
    SDPSession sdp;
    const std::string direction = rawText(entry.raw, "sdp", "direction");
    if (!direction.empty()) sdp.direction = direction;
    return StreamManager::directionOf(sdp);
}

/// The same group, port and direction.
bool isSameStream(const SDPSession& a, const SDPSession& b) {
    return a.connectionAddress == b.connectionAddress && a.port == b.port &&
           StreamManager::directionOf(a) == StreamManager::directionOf(b);
}

/// A saved entry, enabled but not loaded, that a new stream on the same
/// group, port and direction replaces.
bool isFailedCopyOf(const SavedStreamEntry& entry, const SDPSession& sdp) {
    return entry.config && entry.config->enabled && isSameStream(entry.config->sdp, sdp);
}

/// Why `mapper` refused `mapping`.
std::string mappingProblem(const StreamChannelMapper& mapper, const ChannelMapping& mapping, const char* side) {
    if (const std::string error = mapping.getValidationError(); !error.empty()) return error;
    const auto channels = [side](size_t first, size_t end) {
        return std::string(side) + " " + StartFailure::channelText(first, end - first);
    };
    const size_t first = mapping.deviceChannelStart;
    const size_t end = first + mapping.deviceChannelCount;
    for (const auto& other : mapper.getAllMappings()) {
        // The channels both want
        const size_t sharedFirst = std::max<size_t>(first, other.deviceChannelStart);
        const size_t sharedEnd =
            std::min<size_t>(end, static_cast<size_t>(other.deviceChannelStart) + other.deviceChannelCount);
        if (sharedFirst < sharedEnd) {
            return "'" + other.streamName + "' was using its " + channels(sharedFirst, sharedEnd) +
                   " when it was loaded";
        }
    }
    return "Its " + channels(first, end) + " could not be reserved";
}

/// Calls a function on leaving scope, unless dismissed first.
class UndoOnExit {
public:
    explicit UndoOnExit(std::function<void()> undo) : undo_(std::move(undo)) {}
    ~UndoOnExit() { if (undo_) undo_(); }
    UndoOnExit(const UndoOnExit&) = delete;
    UndoOnExit& operator=(const UndoOnExit&) = delete;
    void dismiss() { undo_ = nullptr; }

private:
    std::function<void()> undo_;
};

} // namespace

StreamManager::StreamManager(RxContext rxContext, TxContext txContext, SAPAnnouncer::Config sapConfig,
                             NetworkMonitor::Config networkConfig)
    : rxContext_(rxContext)
    , txContext_(txContext)
    , announcer_(std::move(sapConfig))
    , rtcp_(StreamConfigManager::loadRtcpEnabled() ? std::make_unique<RtcpReporter>() : nullptr)
{
    networkMonitor_ = std::make_unique<NetworkMonitor>(
        std::move(networkConfig),
        [this](const std::string& networkInterface, const std::string& group) {
            onInterfaceChanged(networkInterface, group);
        },
        [this] {
            retryFailedStarts();
            reopenFailingSenders();
            rejoinSilentGroups();
            logTroubledStreams();
        });
}

StreamManager::~StreamManager() {
    // A callback still running on the monitor's thread may use the manager
    // until it returns, so wait for it while everything is in place
    const auto clearStreamCallbacks = [this] {
        setStreamAddedCallback(nullptr);
        setStreamRemovedCallback(nullptr);
        setStreamStatusCallback(nullptr);
    };
    clearStreamCallbacks();
    networkMonitor_->stop();
    clearStreamCallbacks();  // that callback may have set one again
    networkMonitor_.reset();  // no interface change may be handled from here on
    streamsEditedCallback_ = nullptr;
    compatibleRatesChangedCallback_ = nullptr;  // its owner is being torn down
    {
        // Wait for a save that is still being written, and save an edit that
        // isn't yet: after removeAllStreams() there is nothing left to save
        std::lock_guard<std::mutex> file(fileMutex_);
        savePendingEdits();
    }
    removeAllStreams();
}

//
// Stream Management - RX
//

StreamID StreamManager::addStream(const SDPSession& sdp) {
    // Auto-create channel mapping
    auto optMapping = inputMapper_.createDefaultMapping(sdp);
    if (!optMapping) {
        AES67_LOGF("StreamManager::addStream: failed to create default mapping for '%s' (%u channels)",
                   sdp.sessionName.c_str(), sdp.numChannels);
        return StreamID::null();
    }

    return addStream(sdp, *optMapping);
}

StreamID StreamManager::addStream(const SDPSession& announced, const ChannelMapping& mapping) {
    return addStream(announced, mapping, std::string{});
}

StreamID StreamManager::addStream(const SDPSession& announced, const ChannelMapping& mapping,
                                  const std::string& networkInterface) {
    StreamsEditLock lock(*this);

    // A stored stream's direction is our role: the sender's SDP may say
    // sendonly (its own view), which would otherwise make this a transmitter
    // on reload, sending to the sender's group
    SDPSession sdp = announced;
    sdp.direction = "recvonly";

    // A saved copy of this stream that failed to load lends it its channels,
    // and holds them again if this add fails
    releaseKeptCopiesOf(sdp);
    UndoOnExit reserveAgain([this] { reserveKeptChannels(); });

    // Validate stream can be added
    std::string error;
    if (!canAddStream(sdp, &error)) {
        AES67_LOGF("StreamManager::addStream: validation failed for '%s': %s",
                   sdp.sessionName.c_str(), error.c_str());
        return StreamID::null();
    }

    // Generate unique stream ID
    StreamID id = StreamID::generate();

    // Check if stream already exists (shouldn't happen with UUIDs but be safe)
    if (streams_.find(id) != streams_.end()) {
        AES67_LOGF("StreamManager::addStream: duplicate stream ID for '%s'",
                   sdp.sessionName.c_str());
        return StreamID::null();
    }

    // Create complete mapping with stream ID
    ChannelMapping completeMapping = wholeStreamMapping(mapping, sdp.numChannels);
    completeMapping.streamID = id;
    completeMapping.streamName = sdp.sessionName;

    // Add mapping to mapper
    if (!inputMapper_.addMapping(completeMapping)) {
        AES67_LOGF("StreamManager::addStream: mapper rejected mapping for '%s' (devCh=%d, count=%d)",
                   sdp.sessionName.c_str(), mapping.deviceChannelStart, sdp.numChannels);
        return StreamID::null();
    }

    // Create managed stream
    ManagedStream managed;
    managed.sdp = sdp;
    managed.mapping = completeMapping;
    managed.isTransmit = false;
    managed.networkInterface = networkInterface;
    managed.saved = StreamConfigManager::createConfig(sdp, completeMapping, sdp.sessionInfo);

    // Create RTP receiver
    managed.receiver = createReceiver(sdp, completeMapping, networkInterface);
    if (!managed.receiver) {
        AES67_LOGF("StreamManager::addStream: failed to create RTP receiver for '%s'",
                   sdp.sessionName.c_str());
        inputMapper_.removeMapping(id);
        return StreamID::null();
    }

    // Watched from before the start, so that a change meanwhile is seen. A
    // change is handled once the caller lets go of the streams lock
    networkMonitor_->watch(networkInterface, sdp.connectionAddress);
    UndoOnExit unwatch([&] { networkMonitor_->unwatch(networkInterface, sdp.connectionAddress); });

    // Only start receiver if IO is active (a Core Audio client has called StartIO).
    // Otherwise the stream is created dormant and will be started by setIOActive(true).
    // A start that fails here refuses the new stream, so the caller hears of
    // it. A stream that already exists and fails at a later IO start is kept
    // and reported inactive instead (setIOActive).
    if (ioActive_.load()) {
        if (!managed.receiver->start()) {
            AES67_LOGF("StreamManager::addStream: failed to start RTP receiver for '%s' (%s:%u)",
                       sdp.sessionName.c_str(), sdp.connectionAddress.c_str(), sdp.port);
            inputMapper_.removeMapping(id);
            followRtcpBefore(sdp.port);
            return StreamID::null();
        }
    }

    // Build stream info
    managed.info.id = id;
    managed.info.name = sdp.sessionName;
    managed.info.description = sdp.sessionInfo;

    // Network addresses
    managed.info.source.ip = sdp.sourceAddress;
    managed.info.source.port = sdp.port;
    managed.info.multicast.ip = sdp.connectionAddress;
    managed.info.multicast.port = sdp.port;
    managed.info.multicast.ttl = sdp.ttl;

    // Audio format
    if (sdp.encoding == "L16") {
        managed.info.encoding = AudioEncoding::L16;
    } else if (sdp.encoding == "L24") {
        managed.info.encoding = AudioEncoding::L24;
    } else {
        managed.info.encoding = AudioEncoding::Unknown;
    }

    managed.info.sampleRate = sdp.sampleRate;
    managed.info.numChannels = sdp.numChannels;
    managed.info.payloadType = sdp.payloadType;

    // Timing
    managed.info.ptime = static_cast<uint32_t>(std::llround(sdp.ptime * 1000.0));  // microseconds
    managed.info.framecount = sdp.framecount;

    // PTP
    managed.info.ptp.domain = sdp.ptpDomain;

    // State
    managed.info.isActive = true;
    managed.info.isConnected = false;
    managed.info.startTime = std::chrono::steady_clock::now();

    // Store stream
    streams_[id] = std::move(managed);
    unwatch.dismiss();
    followRtcp(id, streams_[id]);
    checkRefClock(streams_[id]);

    // Notify callback
    notifyStreamAdded(streams_[id].info);

    // Auto-save configuration
    reserveAgain.dismiss();
    dropKeptCopiesOf(streams_[id].sdp);
    autoSaveIfEnabled();

    return id;
}

bool StreamManager::removeStream(const StreamID& id) {
    StreamsEditLock lock(*this);

    auto it = streams_.find(id);
    if (it == streams_.end()) {
        // A saved stream that isn't running: remove it from the file
        const auto kept = std::find_if(keptEntries_.begin(), keptEntries_.end(),
                                       [&](const KeptStream& kept) { return savedStreamID(kept.entry) == id; });
        if (id.isNull() || kept == keptEntries_.end()) {
            return false;
        }
        releaseKeptChannels(*kept);
        keptEntries_.erase(kept);
        reserveKeptChannels();
        autoSaveIfEnabled();
        return true;
    }

    // Save info for callback before deletion
    StreamInfo info = it->second.info;

    // Stop receiver/transmitter
    if (it->second.receiver) {
        it->second.receiver->stop();
    }
    if (it->second.transmitter) {
        it->second.transmitter->stop();
        announcer_.withdraw(id);
    }
    stopRtcp(id);

    // Remove from mapper; a saved stream may now take the freed channels
    mapperFor(it->second).removeMapping(id);

    // Remove from map
    networkMonitor_->unwatch(it->second.networkInterface, it->second.sdp.connectionAddress);
    streams_.erase(it);
    followRtcpBefore(info.multicast.port);
    reserveKeptChannels();

    // Notify callback
    notifyStreamRemoved(info);

    // Auto-save configuration
    autoSaveIfEnabled();

    return true;
}

void StreamManager::removeAllStreams() {
    StreamsEditLock lock(*this);
    if (streams_.empty()) return;

    // Stop all streams
    for (auto& pair : streams_) {
        if (pair.second.receiver) {
            pair.second.receiver->stop();
        }
        if (pair.second.transmitter) {
            pair.second.transmitter->stop();
            announcer_.withdraw(pair.first);
        }
        stopRtcp(pair.first);
        mapperFor(pair.second).removeMapping(pair.first);
        if (networkMonitor_) {  // already gone in the destructor
            networkMonitor_->unwatch(pair.second.networkInterface, pair.second.sdp.connectionAddress);
        }

        notifyStreamRemoved(pair.second.info);
    }

    // Saved streams not running keep their channels
    streams_.clear();
    reserveKeptChannels();

    // Auto-save configuration, but not from the destructor (which has no
    // monitor left): the streams must be in the file at the next start
    if (networkMonitor_) {
        autoSaveIfEnabled();
    }
}

//
// Stream Management - TX
//

StreamID StreamManager::createTxStream(
    const std::string& name,
    const std::string& multicastIP,
    uint16_t port,
    uint16_t numChannels,
    const ChannelMapping& mapping
) {
    return createTxStream(name, multicastIP, port, numChannels, mapping, TxOptions{});
}

StreamID StreamManager::createTxStream(
    const std::string& name,
    const std::string& multicastIP,
    uint16_t port,
    uint16_t numChannels,
    const ChannelMapping& mapping,
    const TxOptions& options
) {
    StreamsEditLock lock(*this);

    // Build SDP session for transmit stream
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = multicastIP;
    sdp.port = port;
    sdp.numChannels = numChannels;
    sdp.sampleRate = currentDeviceSampleRate_.load();
    sdp.encoding = "L24"; // Use L24 for best quality
    sdp.payloadType = 97; // Dynamic payload type
    sdp.direction = "sendonly"; // loadSavedStreams() relies on this to recreate a transmitter
    // A random session ID, saved with the stream: unique even for streams
    // created in the same second, and stable across reloads, so SAP receivers
    // list each stream exactly once
    sdp.sessionID = std::uniform_int_distribution<uint32_t>(1, UINT32_MAX)(sessionIdRandom_);
    sdp.sessionVersion = 1;
    sdp.ttl = options.ttl;
    sdp.ptime = standardPacketTimeMs(sdp.sampleRate);
    sdp.framecount = framesPerPacket(sdp);

    warnIfOutsideDanteRange(sdp);

    // As in addStream: a failed saved copy lends its channels until this succeeds
    releaseKeptCopiesOf(sdp);
    UndoOnExit reserveAgain([this] { reserveKeptChannels(); });

    // Validate
    std::string error;
    if (!canAddStream(sdp, &error)) {
        AES67_LOGF("StreamManager::createTxStream: validation failed for '%s': %s",
                   name.c_str(), error.c_str());
        return StreamID::null();
    }

    // Generate stream ID
    StreamID id = StreamID::generate();

    // Create complete mapping with stream ID
    ChannelMapping completeMapping = wholeStreamMapping(mapping, numChannels);
    completeMapping.streamID = id;
    completeMapping.streamName = name;

    // Add mapping
    if (!outputMapper_.addMapping(completeMapping)) {
        AES67_LOGF("StreamManager::createTxStream: mapper rejected mapping for '%s' (devCh=%d, count=%d)",
                   name.c_str(), mapping.deviceChannelStart, numChannels);
        return StreamID::null();
    }

    // Create managed stream
    ManagedStream managed;
    managed.sdp = sdp;
    managed.mapping = completeMapping;
    managed.isTransmit = true;
    managed.networkInterface = options.networkInterface;
    managed.dscp = options.dscp;
    managed.saved = StreamConfigManager::createConfig(sdp, completeMapping);

    // Create RTP transmitter
    managed.transmitter = createTransmitter(sdp, completeMapping, options.networkInterface, options.dscp);
    if (!managed.transmitter) {
        AES67_LOGF("StreamManager::createTxStream: failed to create RTP transmitter for '%s'",
                   name.c_str());
        outputMapper_.removeMapping(id);
        return StreamID::null();
    }

    // Watched from before the start, so that a change meanwhile is seen. A
    // change is handled once the caller lets go of the streams lock
    networkMonitor_->watch(options.networkInterface, sdp.connectionAddress);
    UndoOnExit unwatch([&] { networkMonitor_->unwatch(options.networkInterface, sdp.connectionAddress); });

    // Transmit continuously from now on, whether or not Core Audio IO runs
    if (!managed.transmitter->start()) {
        AES67_LOGF("StreamManager::createTxStream: failed to start RTP transmitter for '%s' (%s:%u)",
                   name.c_str(), multicastIP.c_str(), port);
        outputMapper_.removeMapping(id);
        return StreamID::null();
    }

    // Build stream info
    managed.info.id = id;
    managed.info.name = name;
    managed.info.multicast.ip = multicastIP;
    managed.info.multicast.port = port;
    managed.info.encoding = AudioEncoding::L24;
    managed.info.sampleRate = sdp.sampleRate;
    managed.info.numChannels = numChannels;
    managed.info.payloadType = sdp.payloadType;
    managed.info.isActive = true;
    managed.info.startTime = std::chrono::steady_clock::now();

    // Store stream
    streams_[id] = std::move(managed);
    unwatch.dismiss();
    announceTx(id, streams_[id]);

    // Notify callback
    notifyStreamAdded(streams_[id].info);

    // Auto-save configuration
    reserveAgain.dismiss();
    dropKeptCopiesOf(streams_[id].sdp);
    autoSaveIfEnabled();

    return id;
}

//
// Channel Mapping
//

bool StreamManager::updateMapping(const StreamID& id, const ChannelMapping& newMapping) {
    StreamsEditLock lock(*this);

    auto it = streams_.find(id);
    if (it == streams_.end()) {
        return false;
    }
    ManagedStream& managed = it->second;
    if (!managed.receiver && !managed.transmitter) {
        return false;
    }

    const ChannelMapping previous = managed.mapping;
    ChannelMapping completeMapping = wholeStreamMapping(newMapping, managed.sdp.numChannels);
    completeMapping.streamID = id;
    completeMapping.streamName = previous.streamName;

    StreamChannelMapper& mapper = mapperFor(managed);
    if (!mapper.updateMapping(completeMapping)) {
        return false;
    }

    // Move the receiver or transmitter, running again afterwards if it ran before
    const bool wasRunning = managed.receiver ? managed.receiver->isRunning() : managed.transmitter->isRunning();
    const auto routeTo = [&managed, wasRunning](const ChannelMapping& mapping) {
        managed.sendFailures.restarted();
        const auto route = [&](auto& endpoint) {
            return endpoint.updateMapping(mapping) && (!wasRunning || endpoint.isRunning() || endpoint.start());
        };
        return managed.receiver ? route(*managed.receiver) : route(*managed.transmitter);
    };

    if (!routeTo(completeMapping)) {
        // Nothing has taken the old channels while we hold the lock: put the stream back on them (#70)
        mapper.updateMapping(previous);
        if (!routeTo(previous)) {
            AES67_LOGF("StreamManager::updateMapping: '%s' could not restart on its old channels",
                       previous.streamName.c_str());
            setStreamRunning(managed, false);
        }
        if (managed.transmitter) {
            announceTx(id, managed);  // withdrawn if it did not restart
        } else {
            followRtcp(id, managed);
        }
        return false;
    }

    // Not started on its new channels yet, so a reason naming the old ones no
    // longer holds. Any other reason (no interface, say) still does
    if (managed.startFailure == StartFailure::noRoute(managed.isTransmit ? "output" : "input",
                                                      previous.deviceChannelStart, managed.sdp.numChannels)) {
        managed.startFailure = "The stream was moved to other channels and hasn't been started on them yet";
    }

    // A saved stream may take the channels it left
    managed.mapping = completeMapping;
    managed.saved.modifiedTimestamp = StreamConfigManager::getCurrentTimestamp();
    if (managed.transmitter) {
        announceTx(id, managed);  // withdrawn if it did not restart
    } else {
        followRtcp(id, managed);
    }
    reserveKeptChannels();
    notifyStreamStatusChanged(managed.info);

    // Auto-save configuration
    autoSaveIfEnabled();
    return true;
}

std::optional<ChannelMapping> StreamManager::getMapping(const StreamID& id) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    const auto it = streams_.find(id);
    if (it == streams_.end()) {
        return std::nullopt;
    }
    return it->second.mapping;
}

std::vector<std::string> StreamManager::channelNames(Direction direction) const {
    std::vector<std::string> names;
    names.reserve(StreamChannelMapper::kMaxDeviceChannels);
    for (size_t channel = 1; channel <= StreamChannelMapper::kMaxDeviceChannels; ++channel) {
        names.push_back(std::to_string(channel));
    }

    std::lock_guard<std::mutex> lock(streamsMutex_);
    for (const auto& [id, managed] : streams_) {
        if (managed.isTransmit != (direction == Direction::Transmit)) continue;
        // The name can come from the network. SDP writes " " or "-" for none
        const std::string name = forLog(managed.sdp.sessionName, kMaxLoggedName);
        if (name.find_first_not_of(" -") == std::string::npos) continue;
        const size_t start = managed.mapping.deviceChannelStart;
        const size_t count = managed.mapping.deviceChannelCount;
        for (size_t i = 0; i < count && start + i < names.size(); ++i) {
            names[start + i] = count == 1 ? name : name + " " + std::to_string(i + 1);
        }
    }
    return names;
}

std::vector<ChannelMapping> StreamManager::getAllMappings(Direction direction) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    // The mappers also hold saved streams' channels (getStreamsNotLoaded())
    std::vector<ChannelMapping> mappings = mapperFor(direction).getAllMappings();
    mappings.erase(std::remove_if(mappings.begin(), mappings.end(),
                                  [&](const ChannelMapping& m) { return streams_.count(m.streamID) == 0; }),
                   mappings.end());
    return mappings;
}

//
// Query
//

std::vector<StreamInfo> StreamManager::getActiveStreams() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);

    std::vector<StreamInfo> activeStreams;
    for (const auto& pair : streams_) {
        if (pair.second.info.isActive) {
            activeStreams.push_back(liveInfo(pair.second));
        }
    }

    return activeStreams;
}

std::optional<StreamInfo> StreamManager::getStreamInfo(const StreamID& id) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);

    auto it = streams_.find(id);
    if (it != streams_.end()) {
        return liveInfo(it->second);
    }

    return std::nullopt;
}

bool StreamManager::hasReceiveStream(const std::string& streamKey) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return std::any_of(streams_.begin(), streams_.end(), [&](const auto& entry) {
        const ManagedStream& managed = entry.second;
        return !managed.isTransmit &&
               ClockSourceSetting::streamKey(managed.sdp.connectionAddress, managed.sdp.port) == streamKey;
    });
}

bool StreamManager::hasStream(const StreamID& id) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return streams_.find(id) != streams_.end();
}

size_t StreamManager::getStreamCount() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return streams_.size();
}

//
// Validation
//

bool StreamManager::canAddStream(const SDPSession& sdp, std::string* errorOut) const {
    // A line break in a field would add lines to the SDP announced over SAP
    // (#118), such as a c= line sending receivers elsewhere
    if (const char* field = fieldWithLineBreak(sdp)) {
        if (errorOut) {
            *errorOut = std::string("Field ") + field + " must not contain CR, LF or NUL";
        }
        return false;
    }

    // Only what the RTP path implements (#117): AM824 is not, and the RTP
    // header takes 7-bit payload types, of which 96-127 are dynamic
    if (sdp.encoding != "L16" && sdp.encoding != "L24") {
        if (errorOut) {
            *errorOut = "Unsupported encoding: " + sdp.encoding + " (must be L16 or L24)";
        }
        return false;
    }

    if (sdp.payloadType < 96 || sdp.payloadType > 127) {
        if (errorOut) {
            *errorOut = "Payload type must be 96-127: " + std::to_string(sdp.payloadType);
        }
        return false;
    }

    if (!validateSampleRate(sdp, errorOut)) {
        return false;
    }

    if (!validateChannelAvailability(sdp.numChannels, directionOf(sdp), errorOut)) {
        return false;
    }

    // A packet bigger than one network packet is fragmented or not sent at
    // all, and the receiver drops it (#100)
    if (const std::string problem = packetSizeProblem(sdp); !problem.empty()) {
        if (errorOut) {
            *errorOut = problem;
        }
        return false;
    }

    // After the packet size, which still limits sends at higher rates.
    // Receive streams aren't held to this: other devices send wider ones.
    if (directionOf(sdp) == Direction::Transmit && sdp.numChannels > kMaxSendStreamChannels) {
        if (errorOut) {
            *errorOut = "A send stream carries at most " + std::to_string(kMaxSendStreamChannels) +
                        " channels and this one has " + std::to_string(sdp.numChannels) +
                        ". Split it into streams of up to " + std::to_string(kMaxSendStreamChannels) +
                        " channels, each on its own multicast address and device channels: aes67ctl setup "
                        "--send-channels " + std::to_string(sdp.numChannels) + " writes them.";
        }
        return false;
    }

    if (!validateNetworkConfig(sdp, errorOut)) {
        return false;
    }

    return true;
}

std::string StreamManager::getAddStreamError(const SDPSession& sdp) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    std::string error;
    canAddStream(sdp, &error);
    return error;
}

//
// Device State
//

void StreamManager::setIOActive(bool active) {
    UndoOnExit deliver([this] { deliverStreamEvents(); });  // after unlocking
    std::lock_guard<std::mutex> lock(streamsMutex_);

    bool wasActive = ioActive_.exchange(active);
    if (wasActive == active) {
        return; // No state change
    }

    // Receivers follow Core Audio IO; transmitters run whenever configured
    if (active) {
        AES67_LOGF("StreamManager::setIOActive: Starting receivers (%zu stream(s))", streams_.size());
        for (auto& [id, managed] : streams_) {
            if (!managed.receiver) continue;
            const bool started = managed.receiver->start();
            if (!started) {
                AES67_LOGF("StreamManager::setIOActive: failed to start the receiver for '%s'; it is tried again "
                           "on a timer, when IO next starts and when its interface changes",
                           managed.sdp.sessionName.c_str());
            }
            followRtcp(id, managed);
            setStreamRunning(managed, started);
        }
    } else {
        AES67_LOGF("StreamManager::setIOActive: Stopping receivers (%zu stream(s))", streams_.size());
        for (auto& [id, managed] : streams_) {
            if (managed.receiver) {
                managed.receiver->stop();
                stopRtcp(id);
            }
        }
    }
}

bool StreamManager::setDeviceSampleRate(double sampleRate) {
    if (sampleRate < 44100 || sampleRate > 384000) {
        return false;
    }

    std::lock_guard<std::mutex> lock(streamsMutex_);

    if (!streamsSupportSampleRate(sampleRate)) {
        return false;
    }

    currentDeviceSampleRate_.store(sampleRate);
    return true;
}

bool StreamManager::isSampleRateCompatible(double sampleRate) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return streamsSupportSampleRate(sampleRate);
}

std::optional<uint32_t> StreamManager::streamsSampleRate() const {
    // Streams are only added at the device's rate, so they all share one
    if (streams_.empty()) return std::nullopt;
    return streams_.begin()->second.sdp.sampleRate;
}

bool StreamManager::streamsSupportSampleRate(double sampleRate) const {
    for (const auto& pair : streams_) {
        if (std::abs(pair.second.sdp.sampleRate - sampleRate) > 0.1) {
            return false;
        }
    }
    return true;
}

namespace {
/// A saved entry's config if loadSavedStreams() would load it (readable and
/// enabled), at `rate` or (`atRate` false) at another rate. nullptr if not.
const PersistedStreamConfig* enabledConfig(const SavedStreamEntry& entry, double rate, bool atRate) {
    if (!entry.config || !entry.config->enabled) return nullptr;
    const bool sameRate = std::abs(entry.config->sdp.sampleRate - rate) <= 0.1;
    return sameRate == atRate ? &*entry.config : nullptr;
}
} // namespace

size_t StreamManager::loadSavedStreamsAtDeviceRate() {
    StreamsEditLock lock(*this);

    const double rate = currentDeviceSampleRate_.load();
    if (std::none_of(keptEntries_.begin(), keptEntries_.end(),
                     [&](const KeptStream& kept) { return enabledConfig(kept.entry, rate, true) != nullptr; })) {
        return 0;
    }

    // As at load: the streams that start take their channels before saved
    // entries hold theirs again, in file order
    loadingSavedStreams_ = true;
    UndoOnExit loaded([this] { loadingSavedStreams_ = false; });
    for (auto& kept : keptEntries_) {
        releaseKeptChannels(kept);
    }
    size_t loadedCount = 0;
    for (auto kept = keptEntries_.begin(); kept != keptEntries_.end();) {
        const PersistedStreamConfig* config = enabledConfig(kept->entry, rate, true);
        if (!config || streams_.count(config->mapping.streamID) != 0) {
            ++kept;
            continue;
        }
        std::string reason;
        if (!loadSavedStream(*config, &reason)) {
            kept->reason = std::move(reason);
            ++kept;
            continue;
        }
        AES67_LOGF("StreamManager: Loaded saved stream '%s' at %.0f Hz", config->sdp.sessionName.c_str(), rate);
        kept = keptEntries_.erase(kept);
        ++loadedCount;
    }
    reserveKeptChannels();
    return loadedCount;
}

uint32_t StreamManager::longestSendPacketFrames() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    uint32_t longest = 0;
    for (const auto& pair : streams_) {
        if (pair.second.transmitter) longest = std::max(longest, pair.second.transmitter->framesPerPacket());
    }
    return longest;
}

std::optional<double> StreamManager::otherRateOfSavedStreams() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    const double rate = currentDeviceSampleRate_.load();
    for (const auto& kept : keptEntries_) {
        if (const PersistedStreamConfig* config = enabledConfig(kept.entry, rate, false)) {
            return config->sdp.sampleRate;
        }
    }
    return std::nullopt;
}

size_t StreamManager::getAvailableChannelCount(Direction direction) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return mapperFor(direction).getAvailableChannelCount();
}

StreamManager::Direction StreamManager::directionOf(const SDPSession& sdp) {
    return (sdp.direction == "sendonly" || sdp.direction == "sendrecv") ? Direction::Transmit : Direction::Receive;
}

//
// Validation Helpers
//

bool StreamManager::validateSampleRate(const SDPSession& sdp, std::string* errorOut) const {
    const double deviceRate = currentDeviceSampleRate_.load();

    if (std::abs(sdp.sampleRate - deviceRate) > 0.1) {
        if (errorOut) {
            *errorOut = "Sample rate mismatch: stream=" + std::to_string(static_cast<int>(sdp.sampleRate)) +
                       " Hz, device=" + std::to_string(static_cast<int>(deviceRate)) + " Hz";
        }
        return false;
    }

    return true;
}

bool StreamManager::validateChannelAvailability(uint16_t numChannels, Direction direction, std::string* errorOut) const {
    if (numChannels == 0 || numChannels > DeviceConfig::kMaxChannels) {
        if (errorOut) {
            *errorOut = "Invalid channel count: " + std::to_string(numChannels) + " (must be 1-" +
                       std::to_string(DeviceConfig::kMaxChannels) + ")";
        }
        return false;
    }

    size_t available = mapperFor(direction).getAvailableChannelCount();
    if (numChannels > available) {
        if (errorOut) {
            *errorOut = "Insufficient channels: need " + std::to_string(numChannels) +
                       ", have " + std::to_string(available);
        }
        return false;
    }

    return true;
}

bool StreamManager::validateNetworkConfig(const SDPSession& sdp, std::string* errorOut) const {
    if (sdp.connectionAddress.empty()) {
        if (errorOut) {
            *errorOut = "Missing stream IP address";
        }
        return false;
    }

    // Any IPv4 multicast group (224.0.0.0/4, including SSM 232/8) or a
    // unicast host address. IPv6 is not supported.
    const auto address = parseStreamAddress(sdp.connectionAddress);
    if (!address) {
        if (errorOut) {
            *errorOut = "Invalid IP address: " + sdp.connectionAddress +
                       " (expected a dotted IPv4 address such as 239.69.1.1)";
        }
        return false;
    }
    const bool isMulticast = IN_MULTICAST(*address);
    if (!isMulticast && !isUnicastHostAddress(*address)) {
        if (errorOut) {
            *errorOut = "Invalid IP address: " + sdp.connectionAddress +
                       " (expected an IPv4 multicast group or a unicast host address)";
        }
        return false;
    }

    if (sdp.port == 0) {
        if (errorOut) {
            *errorOut = "Invalid port: 0";
        }
        return false;
    }

    if (!validateUniqueGroup(sdp, errorOut)) {
        return false;
    }

    return true;
}

bool StreamManager::validateUniqueGroup(const SDPSession& sdp, std::string* errorOut) const {
    // NOTE: Caller must hold streamsMutex_ lock

    // Two receivers on one group:port mix the same audio twice; two senders
    // to it garble it. A sender to a group a receiver here joins is allowed
    // (the receiver may be on another interface) but can feed back.
    const bool transmit = directionOf(sdp) == Direction::Transmit;
    const std::string group = sdp.connectionAddress + ":" + std::to_string(sdp.port);
    const auto clashes = [&](const SDPSession& other, bool otherTransmit, const std::string& name) {
        // macOS hands a unicast datagram on a port shared with SO_REUSEPORT
        // to the first socket bound to it, so a unicast receiver needs a port
        // no other receiver here uses (#106)
        if (!transmit && !otherTransmit && other.port == sdp.port &&
            (isUnicastStream(sdp) || isUnicastStream(other))) {
            if (errorOut) {
                *errorOut = "Port " + std::to_string(sdp.port) + " is already used by RX stream '" + name +
                            "'; a unicast RX stream needs a port no other RX stream uses";
            }
            return true;
        }
        if (other.connectionAddress != sdp.connectionAddress || other.port != sdp.port) return false;
        if (otherTransmit != transmit) {
            AES67_LOGF("WARNING: '%s' %s %s, which %s stream '%s' also uses; on one interface this host "
                       "receives its own transmission",
                       sdp.sessionName.c_str(), transmit ? "sends to" : "receives", group.c_str(),
                       otherTransmit ? "TX" : "RX", name.c_str());
            return false;
        }
        if (errorOut) {
            *errorOut = "Multicast group " + group + " is already used by " + (transmit ? "TX" : "RX") +
                        " stream '" + name + "'";
        }
        return true;
    };

    for (const auto& pair : streams_) {
        if (clashes(pair.second.sdp, pair.second.isTransmit, pair.second.sdp.sessionName)) return false;
    }

    // Saved streams that aren't running. A failed copy of this stream is
    // replaced by it, not a clash. While loading, entries earlier in the
    // file are not checked: a disabled one must not stop an enabled one.
    if (loadingSavedStreams_) return true;
    for (const auto& kept : keptEntries_) {
        if (!kept.entry.config || isFailedCopyOf(kept.entry, sdp)) continue;
        const SDPSession& saved = kept.entry.config->sdp;
        if (clashes(saved, directionOf(saved) == Direction::Transmit, saved.sessionName)) return false;
    }
    return true;
}

//
// Stream Creation Helpers
//

std::unique_ptr<RTPReceiver> StreamManager::createReceiver(
    const SDPSession& sdp,
    const ChannelMapping& mapping,
    const std::string& networkInterface
) {
    // This stream's packets would go to the RTCP socket of a unicast stream on
    // the port before, which has its port to itself
    for (const auto& [id, managed] : streams_) {
        if (isUnicastStream(sdp) && usesForRtcp(managed.sdp, managed.isTransmit, sdp.port)) stopRtcp(id);
    }
    // Receivers place decoded network audio by timestamp (Network → Core Audio)
    return std::make_unique<RTPReceiver>(sdp, mapping, rxContext_, networkInterface);
}

namespace {
// RFC 8866 recommends an NTP timestamp for the o= session version. In seconds
// since the NTP epoch (1900) it keeps a version announced after a restart
// above any from before, and stays in the 32-bit range of our session IDs
// until 2036.
uint64_t ntpSeconds() {
    constexpr uint64_t kNtpEpochToUnix = 2208988800ull;
    const auto unixSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return kNtpEpochToUnix + static_cast<uint64_t>(std::max<int64_t>(unixSeconds, 0));
}
} // namespace

void StreamManager::followRtcp(const StreamID& id, const ManagedStream& managed) {
    if (!rtcp_) {
        return;
    }
    const RTPTransmitter* transmitter = managed.transmitter.get();
    const RTPReceiver* receiver = managed.receiver.get();
    if (!(transmitter && transmitter->isRunning()) && !(receiver && receiver->isRunning())) {
        stopRtcp(id);
        return;
    }
    const SDPSession& sdp = managed.sdp;
    for (const auto& [otherId, other] : streams_) {
        if (other.isTransmit || !isUnicastStream(other.sdp) ||
            !usesForRtcp(sdp, managed.isTransmit, other.sdp.port)) continue;
        AES67_LOGF("RTCP: no reports for '%s': '%s' receives on the port after its own", sdp.sessionName.c_str(),
                   other.sdp.sessionName.c_str());
        stopRtcp(id);
        return;
    }
    constexpr double kHeaderBytes = 40.0;  // IP, UDP and RTP
    const double frames = framesPerPacket(sdp);
    const double packetBytes = kHeaderBytes + frames * sdp.numChannels * (sdp.encoding == "L16" ? 2 : 3);

    RtcpReporter::Stream stream;
    stream.name = sdp.sessionName;
    stream.address = sdp.connectionAddress;
    stream.port = sdp.port;
    stream.networkInterface = managed.networkInterface;
    stream.ttl = sdp.ttl;
    stream.rtpBytesPerSecond = packetBytes * sdp.sampleRate / frames;
    if (transmitter) {
        stream.ssrc = transmitter->ssrc();
        stream.counters = [transmitter](uint64_t hostTime) {
            const StatisticsSnapshot stats = transmitter->getStatistics();
            return RtcpReporter::Counters{stats.packetsSent, stats.bytesSent, transmitter->rtpTimestampAt(hostTime),
                                          std::nullopt};
        };
    } else {
        stream.role = RtcpSession::Role::Receiver;
        stream.ssrc = static_cast<uint32_t>(sessionIdRandom_());
        inet_pton(AF_INET, sdp.sourceAddress.c_str(), &stream.source);  // any if it isn't an address, as for RTP
        stream.counters = [receiver](uint64_t) {
            return RtcpReporter::Counters{0, 0, std::nullopt, receiver->getReception()};
        };
    }
    rtcp_->start(id, stream);
}

void StreamManager::stopRtcp(const StreamID& id) {
    if (rtcp_) rtcp_->stop(id);
}

void StreamManager::followRtcpBefore(uint16_t port) {
    for (const auto& [id, managed] : streams_) {
        if (usesForRtcp(managed.sdp, managed.isTransmit, port)) followRtcp(id, managed);
    }
}

std::optional<RtcpSession::Status> StreamManager::getRtcpStatus(const StreamID& id) const {
    return rtcp_ ? rtcp_->status(id) : std::nullopt;
}

void StreamManager::announceTx(const StreamID& id, ManagedStream& managed, bool interfaceChanged) {
    followRtcp(id, managed);  // on unicast streams too
    // SAP announces multicast sessions; a unicast stream goes to one receiver
    if (isUnicastStream(managed.sdp)) {
        return;
    }
    // A transmitter that failed to start sends nothing
    if (!managed.transmitter || !managed.transmitter->isRunning()) {
        announcer_.withdraw(id);
        return;
    }
    std::string address = NetworkInterfaceDetection::resolveIPv4Address(managed.networkInterface,
                                                                        managed.sdp.connectionAddress);
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    if (announceAddressForTesting_) {
        address = announceAddressForTesting_(managed.networkInterface);
    }
#endif
    if (address.empty()) {
        // An earlier announcement names an address the stream no longer has
        AES67_LOGF("StreamManager: no IPv4 address for interface '%s'; '%s' is withdrawn",
                   managed.networkInterface.c_str(), managed.sdp.sessionName.c_str());
        announcer_.withdraw(id);
        return;
    }

    // The description receivers subscribe from
    SDPSession sdp = managed.sdp;
    sdp.direction = "recvonly";  // AES67: what a receiver does with the stream
    sdp.originNetworkType = "IN";
    sdp.originAddressType = "IP4";
    sdp.originAddress = address;
    // Receivers filter on the source (a=source-filter), so name it only when
    // it is known: a named interface sends from its current address (a saved
    // one goes stale when that changes). With auto the stream moves when the
    // route does, and a filter would cut off receivers that still have the
    // old description, so there is none.
    sdp.sourceAddress = NetworkInterfaceDetection::isAuto(managed.networkInterface) ? std::string{} : address;
    sdp.framecount = managed.transmitter->framesPerPacket();

    // Our own clock reference only, whatever the saved stream held
    sdp.customAttributes.erase("ts-refclk");
    sdp.otherRefClocks.clear();
    sdp.ptpVersion = SDPSession{}.ptpVersion;
    if (ptpGrandmaster_) {
        // RTP timestamps are the grandmaster's time plus the mediaclk offset
        sdp.ptpMasterMAC = ptpGrandmaster_->identity;
        sdp.ptpDomain = ptpGrandmaster_->domain;
        if (sdp.mediaClockType.empty()) {
            sdp.mediaClockType = "direct=0";
        }
    } else {
        // No PTP: the media clock is this Mac's own. Say so (RFC 7273
        // localmac) rather than claim a PTP reference
        sdp.ptpDomain = -1;
        sdp.ptpMasterMAC.clear();
        const std::string mac = NetworkInterfaceDetection::getInterfaceMACAddress(
            NetworkInterfaceDetection::getInterfaceForIPAddress(address));
        if (!mac.empty()) {
            sdp.otherRefClocks.push_back("localmac=" + mac);
        }
        // Without PTP the RTP timestamps start at a random value, so no
        // media clock offset can be announced (#118)
        sdp.mediaClockType.clear();
    }

    // RFC 8866: a changed description gets a new version
    sdp.sessionVersion = 0;
    const std::string unversioned = SDPParser::generate(sdp);
    if (unversioned != managed.announcedSdp) {
        uint64_t versionFloor = ntpSeconds();
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
        if (ntpSecondsForTesting_) {
            versionFloor = ntpSecondsForTesting_();
        }
#endif
        managed.sdp.sessionVersion = std::max(managed.sdp.sessionVersion + 1, versionFloor);
        managed.announcedSdp = unversioned;
    }
    sdp.sessionVersion = managed.sdp.sessionVersion;

    const std::string description = SDPParser::generate(sdp);
    if (!announcer_.announce(id, description, address, sdp.ttl, interfaceChanged)) {
        AES67_NOTICEF("WARNING: '%s' is sent but not announced over SAP, so other devices don't list it: its "
                      "description is %zu bytes and the limit is %zu. Shorten its name, information or attributes",
                      forLog(sdp.sessionName, 64).c_str(), description.size(), SAPAnnouncer::kMaxSdpBytes);
    }
}

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
void StreamManager::setAnnounceAddressForTesting(std::function<std::string(const std::string&)> resolve) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    announceAddressForTesting_ = std::move(resolve);
}

void StreamManager::setNtpSecondsForTesting(std::function<uint64_t()> now) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    ntpSecondsForTesting_ = std::move(now);
}

bool StreamManager::stopTransmitterForTesting(const StreamID& id) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    auto it = streams_.find(id);
    if (it == streams_.end() || !it->second.transmitter) {
        return false;
    }
    it->second.transmitter->stop();
    return true;
}

bool StreamManager::failTransmitterStartsForTesting(const StreamID& id, bool fail) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    auto it = streams_.find(id);
    if (it == streams_.end() || !it->second.transmitter) {
        return false;
    }
    it->second.transmitter->failStartsForTesting = fail;
    return true;
}

void StreamManager::failNewTransmitterStartsForTesting(bool fail) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    failNewTransmitterStartsForTesting_ = fail;
}
#endif

void StreamManager::setPtpGrandmaster(const std::optional<PtpGrandmaster>& grandmaster) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    if (ptpGrandmaster_ == grandmaster) {
        return;
    }
    ptpGrandmaster_ = grandmaster;
    if (grandmaster) {
        AES67_LOGF("StreamManager: PTP grandmaster %s, domain %u: re-announcing TX streams",
                   grandmaster->identity.c_str(), static_cast<unsigned>(grandmaster->domain));
    } else {
        AES67_LOG("StreamManager: PTP let go of the clock: re-announcing TX streams without a grandmaster");
    }
    for (auto& [id, managed] : streams_) {
        // One that failed to restart stays withdrawn
        if (managed.transmitter && managed.transmitter->isRunning()) {
            announceTx(id, managed);  // with a new version
        }
        checkRefClock(managed);
    }
}

std::optional<SdpPtpClock> StreamManager::namedGrandmaster(const SDPSession& sdp) {
    return AES67::namedGrandmaster(sdp);
}

StreamManager::RefClockCheck StreamManager::compareRefClock(const SDPSession& sdp, const PtpGrandmaster& ours) {
    return AES67::compareRefClock(sdp, ours.identity, ours.domain);
}

// An RX stream timed to another grandmaster or domain is placed wrongly, so
// say so. It is never refused: SDPs are often stale or wrong about the clock.
void StreamManager::checkRefClock(ManagedStream& managed) {
    if (managed.isTransmit || !ptpGrandmaster_) {
        return;  // not following PTP yet
    }
    const RefClockCheck check = compareRefClock(managed.sdp, *ptpGrandmaster_);
    if (check != RefClockCheck::Differs) {
        managed.refClockWarnedFor.reset();
        if (check == RefClockCheck::Uncheckable) {
            noteUncheckableRefClock(managed.sdp);
        }
        return;
    }
    if (managed.refClockWarnedFor == ptpGrandmaster_) {
        return;  // warned already for this grandmaster
    }
    managed.refClockWarnedFor = ptpGrandmaster_;
    refClockWarnings_.fetch_add(1);
    const SdpPtpClock named = namedGrandmaster(managed.sdp).value_or(SdpPtpClock{});  // it has one if it differs
    AES67_LOGF("StreamManager: warning: RX stream '%s' is timed to PTP grandmaster %s, domain %d, but the device "
               "follows grandmaster %s, domain %u; its audio may play at the wrong latency or not at all",
               forLog(managed.sdp.sessionName, kMaxLoggedName).c_str(),
               forLog(named.identity, kMaxLoggedName).c_str(), named.domain,
               ptpGrandmaster_->identity.c_str(), static_cast<unsigned>(ptpGrandmaster_->domain));
}

std::string StreamManager::uncheckableRefClockText(const SDPSession& sdp) {
    const std::string against = " against the PTP grandmaster the device follows";
    const auto& others = sdp.otherRefClocks;
    const bool mayBeIncomplete = others.size() >= kMaxOtherRefClocks;
    if (others.empty()) return {};  // nothing uncheckable
    if (mayBeIncomplete && namedGrandmaster(sdp)) {
        // It names grandmasters that can be compared, but ours may be among
        // those the parser dropped
        const size_t listed = others.size() + (sdp.ptpMasterMAC.empty() ? 0 : 1);
        return "it lists too many clock references (" + std::to_string(listed) + " or more) to check" + against;
    }
    std::string text = "its clock reference (ts-refclk:" + forLog(others.front(), kMaxLoggedRefClock);
    if (others.size() > 1) {
        text += std::string(", and ") + (mayBeIncomplete ? "at least " : "") + std::to_string(others.size() - 1) + " more";
    }
    return text + ") can't be checked" + against;
}

void StreamManager::noteUncheckableRefClock(const SDPSession& sdp) {
    const std::string stream = sdp.connectionAddress + ":" + std::to_string(sdp.port);
    if (refClockNotes_.size() >= kMaxRefClockNoteStreams && refClockNotes_.count(stream) == 0) {
        refClockNotes_.clear();
    }

    std::string references = sdp.ptpMasterMAC + ":" + std::to_string(sdp.ptpDomain) + "\n";
    for (const auto& value : sdp.otherRefClocks) {
        references += value + "\n";
    }
    auto& logged = refClockNotes_[stream];
    if (logged.size() >= kMaxRefClockNotesPerStream || !logged.insert(std::hash<std::string>{}(references)).second) {
        return;
    }
    refClockUncheckable_.fetch_add(1);
    AES67_LOGF("StreamManager: RX stream '%s' (%s): %s", forLog(sdp.sessionName, kMaxLoggedName).c_str(),
               forLog(stream, kMaxLoggedName).c_str(), uncheckableRefClockText(sdp).c_str());
}

std::optional<StreamManager::PtpGrandmaster> StreamManager::ptpGrandmaster() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return ptpGrandmaster_;
}

namespace {
// Between streams restarted on an interface change: long enough for a thread
// woken on the streams lock to take it
constexpr auto kInterfaceRestartPause = std::chrono::microseconds(500);
}

void StreamManager::onInterfaceChanged(const std::string& networkInterface, const std::string& group) {
    const auto isAffected = [&](const ManagedStream& managed) {
        return managed.networkInterface == networkInterface &&
               (group.empty() || managed.sdp.connectionAddress == group);
    };
    std::vector<StreamID> affected;
    {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        for (const auto& [id, managed] : streams_) {
            if (isAffected(managed)) {
                affected.push_back(id);
            }
        }
    }

    // One stream at a time under the lock, so StartIO and the rest wait for
    // one stream's thread joins at most, not every stream's (#71). The mutex
    // isn't fair: without a pause between streams this thread takes it back
    // before a woken waiter runs. Also before the first: with auto each
    // stream's group is reported on its own, one call after another
    for (const StreamID& id : affected) {
        std::this_thread::sleep_for(kInterfaceRestartPause);
        UndoOnExit deliver([this] { deliverStreamEvents(); });  // after unlocking
        std::lock_guard<std::mutex> lock(streamsMutex_);
        auto it = streams_.find(id);
        if (it == streams_.end() || !isAffected(it->second)) {
            continue;  // removed or moved meanwhile
        }
        ManagedStream& managed = it->second;
        // Join and send on the interface as it is now
        if (managed.receiver && ioActive_.load()) {
            managed.receiver->stop();
            const bool started = managed.receiver->start();
            if (!started) {
                AES67_LOGF("StreamManager: '%s' could not rejoin on interface '%s'; it is tried again",
                           managed.sdp.sessionName.c_str(), networkInterface.c_str());
            }
            followRtcp(id, managed);
            // The restart alone may send no report, for one because an RTCP
            // socket stayed in the group (#489)
            if (started) groupRejoin_.interfaceChanged(managed.receiver->socket());
            setStreamRunning(managed, started);
            networkRestarts_.fetch_add(1);
        }
        if (managed.transmitter) {
            managed.transmitter->stop();
            const bool started = managed.transmitter->start();
            setStreamRunning(managed, started);
            if (started) {
                announceTx(id, managed, true);  // its address may have changed
            } else {
                announcer_.withdraw(id);
                stopRtcp(id);
                AES67_LOGF("StreamManager: '%s' could not restart on interface '%s'; it is tried again",
                           managed.sdp.sessionName.c_str(), networkInterface.c_str());
            }
            networkRestarts_.fetch_add(1);
        }
    }
    AES67_LOGF("StreamManager: interface '%s'%s%s changed; its streams restarted",
               networkInterface.empty() ? "auto" : networkInterface.c_str(), group.empty() ? "" : " for ",
               group.c_str());
}

void StreamManager::reopenFailingSenders() {
    std::vector<StreamID> failing;
    {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        const auto now = std::chrono::steady_clock::now();
        for (auto& [id, managed] : streams_) {
            if (!managed.transmitter || !managed.info.isActive) continue;
            const StatisticsSnapshot stats = managed.transmitter->getStatistics();
            if (managed.sendFailures.shouldReopen(stats.packetsSent, stats.sendErrors, now)) failing.push_back(id);
        }
    }

    // One stream at a time under the lock, as in onInterfaceChanged()
    for (const StreamID& id : failing) {
        std::this_thread::sleep_for(kInterfaceRestartPause);
        UndoOnExit deliver([this] { deliverStreamEvents(); });  // after unlocking
        std::lock_guard<std::mutex> lock(streamsMutex_);
        auto it = streams_.find(id);
        if (it == streams_.end() || !it->second.info.isActive) {
            continue;  // removed meanwhile, or waiting for its next start
        }
        ManagedStream& managed = it->second;
        // The same transmitter, so its SSRC, packet numbers and timeline go on
        managed.transmitter->stop();
        const bool started = managed.transmitter->start();
        setStreamRunning(managed, started);
        if (!started) {
            announcer_.withdraw(id);
            stopRtcp(id);
        }
        sendReopens_.fetch_add(1);
        AES67_LOGF("StreamManager: every packet of '%s' failed to send; %s", managed.sdp.sessionName.c_str(),
                   started ? "it has a new socket now" : "a new socket could not be opened and is tried again");
    }
}

std::optional<StatisticsSnapshot> StreamManager::getStreamStatistics(const StreamID& id) const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    auto it = streams_.find(id);
    if (it == streams_.end()) {
        return std::nullopt;
    }
    if (it->second.receiver) {
        return it->second.receiver->getStatistics();
    }
    if (it->second.transmitter) {
        return it->second.transmitter->getStatistics();
    }
    return std::nullopt;
}

std::unique_ptr<RTPTransmitter> StreamManager::createTransmitter(
    const SDPSession& sdp,
    const ChannelMapping& mapping,
    const std::string& networkInterface,
    uint8_t dscp
) {
    // Transmitters read audio from OUTPUT buffers (Core Audio → Network)
    auto transmitter = std::make_unique<RTPTransmitter>(sdp, mapping, txContext_, networkInterface, dscp);
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    transmitter->failStartsForTesting = failNewTransmitterStartsForTesting_;
#endif
    return transmitter;
}

//
// Callback Invocation
//

StreamManager::StreamsEditLock::StreamsEditLock(StreamManager& manager)
    : StreamsEditLock(manager, std::unique_lock<std::mutex>(manager.streamsMutex_)) {}

StreamManager::StreamsEditLock::StreamsEditLock(StreamManager& manager, std::unique_lock<std::mutex> held)
    : manager_(manager), lock_(std::move(held)), rateBefore_(manager.streamsSampleRate()) {}

StreamManager::StreamsEditLock::~StreamsEditLock() {
    const bool changed = manager_.streamsSampleRate() != rateBefore_;
    const bool save = manager_.savePending_;
    lock_.unlock();
    if (save) {
        std::lock_guard<std::mutex> file(manager_.fileMutex_);
        manager_.savePendingEdits();
    }
    if (changed && manager_.compatibleRatesChangedCallback_) {
        manager_.compatibleRatesChangedCallback_();
    }
    if (manager_.streamsEditedCallback_) {
        manager_.streamsEditedCallback_();
    }
    manager_.deliverStreamEvents();
}

void StreamManager::queueStreamEvent(StreamCallback StreamManager::*callback, const StreamInfo& info) {
    if (this->*callback) {
        streamEvents_.push_back({callback, info});
        hasStreamEvents_ = true;
    }
}

void StreamManager::deliverStreamEvents() {
    // Usually none: then StartIO and the rest needn't wait for the lock again
    if (!hasStreamEvents_) return;
    {
        // One thread at a time, so that the events stay in order. It also
        // delivers what is queued meanwhile, by a callback or another thread
        std::lock_guard<std::mutex> lock(streamsMutex_);
        if (deliveringStreamEvents_) return;
        deliveringStreamEvents_ = true;
    }
    while (true) {
        // Called from destructors, which no exception may leave
        try {
            // A copy, as the callback may be replaced or cleared while it runs
            StreamCallback callback;
            StreamInfo info;
            {
                std::lock_guard<std::mutex> lock(streamsMutex_);
                if (streamEvents_.empty()) {
                    deliveringStreamEvents_ = false;
                    hasStreamEvents_ = false;
                    return;
                }
                const StreamEvent event = std::move(streamEvents_.front());
                streamEvents_.pop_front();
                info = event.info;
                callback = this->*event.callback;
            }
            if (callback) callback(info);
        } catch (const std::exception& e) {
            AES67_LOGF("StreamManager: a stream callback failed: %s", e.what());
        } catch (...) {
            AES67_LOG("StreamManager: a stream callback failed");
        }
    }
}

void StreamManager::notifyStreamAdded(const StreamInfo& info) {
    queueStreamEvent(&StreamManager::streamAddedCallback_, info);
}

void StreamManager::notifyStreamRemoved(const StreamInfo& info) {
    queueStreamEvent(&StreamManager::streamRemovedCallback_, info);
}

void StreamManager::setStreamRunning(ManagedStream& managed, bool running) {
    // isActive says the stream is configured and its last start did not
    // fail. It stays true for a receiver that is stopped because IO is, or
    // that was added while IO was stopped. A stream that could not start is
    // kept (and saved), but is not reported as active (#151)
    if (running) {
        managed.sendFailures.restarted();
        managed.retryDelay = std::chrono::milliseconds(0);
        managed.startFailure.clear();
    } else {
        managed.startFailure = startFailureOf(managed);
        scheduleStartRetry(managed);
    }
    if (managed.info.isActive == running) return;
    managed.info.isActive = running;
    notifyStreamStatusChanged(liveInfo(managed));
}

namespace {
constexpr std::chrono::milliseconds kFirstStartRetry{1000};
constexpr std::chrono::milliseconds kMaxStartRetry{30000};
} // namespace

void StreamManager::scheduleStartRetry(ManagedStream& managed) {
    // A transient failure (a busy port, no free route, an interface not up
    // yet) must not stop the stream for good, and one that keeps failing
    // must not be tried every second
    managed.retryDelay = managed.retryDelay.count() == 0 ? kFirstStartRetry
                                                         : std::min(managed.retryDelay * 2, kMaxStartRetry);
    managed.retryAt = std::chrono::steady_clock::now() + managed.retryDelay;
}

std::string StreamManager::startFailureOf(const ManagedStream& managed) {
    std::string reason;
    if (managed.receiver) {
        reason = managed.receiver->startFailure();
    } else if (managed.transmitter) {
        reason = managed.transmitter->startFailure();
    }
    return reason.empty() ? "The driver couldn't start the stream" : reason;
}

StreamInfo StreamManager::liveInfo(const ManagedStream& managed) {
    // Connection and statistics as the receiver or transmitter has them now
    StreamInfo info = managed.info;
    if (managed.receiver) {
        info.isConnected = managed.receiver->isConnected();
        info.stats = managed.receiver->getStatistics();
    } else if (managed.transmitter) {
        info.isConnected = managed.transmitter->isRunning();
        info.stats = managed.transmitter->getStatistics();
    }
    return info;
}

void StreamManager::rejoinSilentGroups() {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    std::vector<GroupRejoin::Member> members;
    for (auto& [id, managed] : streams_) {
        if (!managed.receiver || !managed.receiver->isRunning()) continue;
        const StatisticsSnapshot stats = managed.receiver->getStatistics();
        // Packets the stream cannot use still show that the network sends the group
        const uint64_t unusable = stats.malformedPackets + managed.receiver->getPlacementStatistics().foreignDrops;
        members.push_back({&managed.receiver->socket(), stats.packetsReceived, unusable});
    }
    groupRejoin_.poll(members, HostTimebase::current().ticksToNanos(hostTimeNow()), rtcp_.get());
}

void StreamManager::retryFailedStarts() {
    UndoOnExit deliver([this] { deliverStreamEvents(); });  // after unlocking
    std::lock_guard<std::mutex> lock(streamsMutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto& [id, managed] : streams_) {
        if (managed.info.isActive || now < managed.retryAt) continue;
        bool started = false;
        if (managed.transmitter) {
            managed.transmitter->stop();
            started = managed.transmitter->start();
            if (started) {
                announceTx(id, managed);
            }
        } else if (managed.receiver && ioActive_.load()) {
            managed.receiver->stop();
            started = managed.receiver->start();
            followRtcp(id, managed);
        } else {
            continue;  // a receiver is tried when IO next starts
        }
        startRetries_.fetch_add(1);
        setStreamRunning(managed, started);
        if (started) {
            AES67_LOGF("StreamManager: '%s' started on a retry", managed.sdp.sessionName.c_str());
        } else {
            AES67_LOGF("StreamManager: '%s' still could not start; tried again in %lld s",
                       managed.sdp.sessionName.c_str(), static_cast<long long>(managed.retryDelay.count() / 1000));
        }
    }
}

void StreamManager::logTroubledStreams() {
    const auto count = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    std::lock_guard<std::mutex> lock(streamsMutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto& [id, managed] : streams_) {
        // Notices: kept on disk, so a dropout can be explained afterwards
        if (managed.receiver) {
            const StatisticsSnapshot stats = managed.receiver->getStatistics();
            const auto placed = managed.receiver->getPlacementStatistics();
            const auto rtcp = getRtcpStatus(id);
            if (managed.troubleLog.isDue({stats.packetsLost, stats.malformedPackets, placed.lateDrops,
                                          placed.earlyDrops, placed.foreignDrops, placed.missedPlayout,
                                          rtcp ? rtcp->unheardReports : 0}, now)) {
                const std::string malformed = managed.receiver->lastMalformedText();
                AES67_NOTICEF("Stream counters: receiving '%s': %llu received, %llu lost, %llu late, "
                              "%llu read too late to play, %llu early, %llu from another sender, %llu malformed%s, "
                              "%llu out of order, %s%s",
                              forLog(managed.sdp.sessionName, kMaxLoggedName).c_str(), count(stats.packetsReceived),
                              count(stats.packetsLost), count(placed.lateDrops), count(placed.missedPlayout),
                              count(placed.earlyDrops), count(placed.foreignDrops), count(stats.malformedPackets),
                              malformed.empty() ? "" : (" (last: " + malformed + ")").c_str(),
                              count(stats.outOfOrderPackets),
                              marginText(managed.receiver->takeMargins(),
                                         managed.receiver->getMarginsLastSecond()).c_str(),
                              senderText(rtcp).c_str());
            }
        } else if (managed.transmitter) {
            const StatisticsSnapshot stats = managed.transmitter->getStatistics();
            const auto transmit = managed.transmitter->getTransmitStatistics();
            const uint64_t skipped = transmit.packetsSkipped;
            const std::string lastError =
                transmit.lastSendError == 0 ? "" : std::string(" (last: ") + std::strerror(transmit.lastSendError) + ")";
            if (managed.troubleLog.isDue({stats.sendErrors, skipped}, now)) {
                AES67_NOTICEF("Stream counters: sending '%s': %llu sent, %llu failed to send%s, %llu skipped, %s",
                              forLog(managed.sdp.sessionName, kMaxLoggedName).c_str(), count(stats.packetsSent),
                              count(stats.sendErrors), lastError.c_str(), count(skipped),
                              latenessText(managed.transmitter->takeLateness(),
                                           managed.transmitter->getLatenessLastSecond()).c_str());
            }
        }
    }
    if (rxContext_.inputUnderruns != nullptr) {
        const uint64_t underruns = rxContext_.inputUnderruns->load(std::memory_order_relaxed);
        if (inputUnderrunLog_.isDue({underruns}, now)) {
            AES67_NOTICEF("Stream counters: input had audio missing in %llu IO cycles", count(underruns));
        }
    }
}

void StreamManager::notifyStreamStatusChanged(const StreamInfo& info) {
    queueStreamEvent(&StreamManager::streamStatusCallback_, info);
}

//
// Configuration Persistence
//

bool StreamManager::loadSavedStreams() {
    // Read the file without the streams lock. Edits are saved first, and the
    // file is read again if one was made meanwhile: a stream just removed must
    // not come back from the file. But if the file holds streams we haven't
    // loaded, a save now would drop them (#447). Then the edit is saved after
    // the load, together with them
    std::unique_lock<std::mutex> file(fileMutex_);
    std::unique_lock<std::mutex> streams(streamsMutex_, std::defer_lock);
    LoadedStreamConfig saved;
    const bool wasOurs = streamsFile_.isOurs();
    do {
        if (streams.owns_lock()) streams.unlock();
        if (wasOurs) savePendingEdits();
        saved = streamsFile_.load();
        streams.lock();
    } while (wasOurs && savePending_);
    const bool noFile = saved.status == LoadedStreamConfig::Status::Missing;
    const bool notLoaded = !noFile && saved.status != LoadedStreamConfig::Status::Loaded;

    // Unlocked only now that we hold the streams lock: a save that waited for
    // the file then copies the streams after this load
    StreamsEditLock lock(*this, std::move(streams));
    file.unlock();

    loadingSavedStreams_ = true;
    UndoOnExit loaded([this] { loadingSavedStreams_ = false; });
    for (auto& kept : keptEntries_) {
        releaseKeptChannels(kept);
    }
    keptEntries_.clear();
    if (noFile) {
        AES67_LOG("StreamManager: No saved stream configurations found");
        return false;
    }
    if (notLoaded) {
        return false;  // loadConfig() logged why
    }

    AES67_LOGF("StreamManager: Loading %zu saved stream configurations", saved.entries.size());

    int loadedCount = 0;
    int failedCount = 0;

    // Whatever isn't loaded is written back on the next save, so the file
    // keeps it: only a second copy of a stream already running is dropped
    for (auto& entry : saved.entries) {
        if (!entry.config) {
            AES67_LOG("StreamManager: Keeping an unreadable stream entry as it is");
            keptEntries_.push_back({std::move(entry)});
            failedCount++;
            continue;
        }

        const PersistedStreamConfig& config = *entry.config;
        if (!config.enabled) {
            AES67_LOGF("StreamManager: Skipping disabled stream: %s", config.sdp.sessionName.c_str());
            keptEntries_.push_back({std::move(entry)});
            continue;
        }

        const auto running = streams_.find(config.mapping.streamID);
        if (running != streams_.end()) {
            failedCount++;
            if (isSameStream(config.sdp, running->second.sdp)) {
                AES67_LOGF("StreamManager: Stream already exists: %s", config.sdp.sessionName.c_str());
                continue;
            }
            // Another stream, copied without a new ID (#517)
            AES67_LOGF("StreamManager: Not loading '%s': it has the same streamID as '%s'",
                       config.sdp.sessionName.c_str(), running->second.sdp.sessionName.c_str());
            keptEntries_.push_back({std::move(entry), false, "Another stream had the same ID when it was loaded"});
            continue;
        }

        std::string reason;
        if (!loadSavedStream(config, &reason)) {
            keptEntries_.push_back({std::move(entry), false, std::move(reason)});
            failedCount++;
            continue;
        }

        loadedCount++;
        AES67_LOGF("StreamManager: Loaded stream: %s (%s)",
                  config.sdp.sessionName.c_str(),
                  config.mapping.streamID.toString().c_str());
    }

    AES67_LOGF("StreamManager: Loaded %d streams successfully, %d failed",
              loadedCount, failedCount);

    // After every enabled stream, so a running stream keeps channels a
    // disabled one also lists (as files written before reservations can)
    reserveKeptChannels();
    for (const auto& kept : keptEntries_) {
        if (!kept.channelsReserved) {
            AES67_LOGF("StreamManager: Saved stream '%s' holds no channels: they or its ID are in use or unreadable",
                       rawText(kept.entry.raw, "sdp", "sessionName").c_str());
        }
    }

    return loadedCount > 0;
}

std::vector<StreamManager::SavedStreamInfo> StreamManager::getStreamsNotLoaded() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);

    std::vector<SavedStreamInfo> result;
    result.reserve(keptEntries_.size());
    for (const auto& kept : keptEntries_) {
        const SavedStreamEntry& entry = kept.entry;
        SavedStreamInfo info;
        info.id = savedStreamID(entry);
        info.channelsReserved = kept.channelsReserved;
        info.reason = notRunningReason(kept);
        info.direction = keptDirection(entry);
        if (const auto mapping = keptMapping(entry)) {
            info.deviceChannelStart = mapping->deviceChannelStart;
            info.deviceChannelCount = mapping->deviceChannelCount;
        }
        if (entry.config) {
            info.name = entry.config->sdp.sessionName;
            info.enabled = entry.config->enabled;
            info.readable = true;
        } else {
            info.name = rawText(entry.raw, "sdp", "sessionName");
            const JsonValue* enabled = entry.raw.find("enabled");
            info.enabled = enabled && enabled->asBool().value_or(false);
        }
        result.push_back(std::move(info));
    }
    return result;
}

std::string StreamManager::notRunningReason(const KeptStream& kept) const {
    // NOTE: Caller must hold streamsMutex_ lock
    const auto& config = kept.entry.config;
    if (!config) {
        return "Its entry in streams.json can't be read: a field is missing, has the wrong type or doesn't fit";
    }
    if (!config->enabled) return "Turned off in streams.json";
    if (streams_.count(config->mapping.streamID) != 0) return "A running stream has the same ID in streams.json";
    // The device's rate may have changed since the load
    std::string error;
    if (!validateSampleRate(config->sdp, &error)) return error;
    return kept.reason.empty() ? "The driver couldn't load the stream" : kept.reason;
}

std::vector<Control::ListedStream> StreamManager::listStreams() const {
    // Copy under the lock and make the JSON without it: StartIO needs the lock too
    std::vector<std::pair<PersistedStreamConfig, std::optional<std::string>>> loaded;
    std::vector<Control::ListedStream> kept;
    {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        loaded.reserve(streams_.size());
        for (const auto& [id, managed] : streams_) {
            // Without IO a receiver only waits for it. Nothing tries its
            // start again until then, so an earlier failure may no longer hold
            const bool waitsForIO = managed.receiver && !ioActive_.load();
            loaded.emplace_back(persistedConfig(managed), managed.info.isActive || waitsForIO
                                                              ? std::nullopt
                                                              : std::optional<std::string>(managed.startFailure));
        }
        kept.reserve(keptEntries_.size());
        for (const auto& entry : keptEntries_) {
            kept.push_back({entry.entry.raw, entry.entry.config.has_value(), notRunningReason(entry)});
        }
    }

    std::vector<Control::ListedStream> result;
    result.reserve(loaded.size() + kept.size());
    for (auto& [config, reason] : loaded) {
        result.push_back({StreamConfigManager::configToJSON(config), true, std::move(reason)});
    }
    std::move(kept.begin(), kept.end(), std::back_inserter(result));
    return result;
}

void StreamManager::dropKeptCopiesOf(const SDPSession& sdp) {
    // NOTE: Caller must hold streamsMutex_ lock

    // A saved stream that failed to start, added again: the new one replaces
    // it. Disabled entries stay; they are the user's to remove.
    keptEntries_.erase(std::remove_if(keptEntries_.begin(), keptEntries_.end(),
                                      [&](KeptStream& kept) {
                                          if (!isFailedCopyOf(kept.entry, sdp)) return false;
                                          AES67_LOGF("StreamManager: '%s' replaces its saved copy that failed to load",
                                                     sdp.sessionName.c_str());
                                          releaseKeptChannels(kept);
                                          return true;
                                      }),
                       keptEntries_.end());
}

void StreamManager::releaseKeptCopiesOf(const SDPSession& sdp) {
    // NOTE: Caller must hold streamsMutex_ lock
    for (auto& kept : keptEntries_) {
        if (isFailedCopyOf(kept.entry, sdp)) {
            releaseKeptChannels(kept);
        }
    }
}

void StreamManager::releaseKeptChannels(KeptStream& kept) {
    // NOTE: Caller must hold streamsMutex_ lock
    if (!kept.channelsReserved) return;
    mapperFor(keptDirection(kept.entry)).removeMapping(savedStreamID(kept.entry));
    kept.channelsReserved = false;
}

void StreamManager::reserveKeptChannels() {
    // NOTE: Caller must hold streamsMutex_ lock

    // In file order, so of two saved streams on the same channels the
    // earlier one holds them
    for (auto& kept : keptEntries_) {
        if (kept.channelsReserved) continue;
        const auto mapping = keptMapping(kept.entry);
        if (!mapping) continue;
        // The mapper is keyed by ID: never displace a running stream's (or
        // another entry's) mapping saved under the same ID
        StreamChannelMapper& mapper = mapperFor(keptDirection(kept.entry));
        if (mapping->streamID.isNull() || mapper.getMapping(mapping->streamID)) continue;
        kept.channelsReserved = mapper.addMapping(*mapping);
    }
}

bool StreamManager::loadSavedStream(const PersistedStreamConfig& config, std::string* reasonOut) {
    // NOTE: Caller must hold streamsMutex_ lock

    // Validate config
    if (!config.isValid()) {
        const std::vector<std::string> errors = config.sdp.getValidationErrors();
        const std::string error = errors.empty() ? config.mapping.getValidationError() : errors.front();
        AES67_LOGF("StreamManager: Invalid stream config: %s: %s", config.sdp.sessionName.c_str(), error.c_str());
        if (reasonOut) {
            *reasonOut = error;
        }
        return false;
    }

    // Check if stream can be added (validate sample rate, channels, etc.)
    std::string error;
    if (!canAddStream(config.sdp, &error)) {
        AES67_LOGF("StreamManager: Cannot add stream '%s': %s",
                  config.sdp.sessionName.c_str(), error.c_str());
        if (reasonOut) {
            *reasonOut = error;
        }
        return false;
    }

    if (directionOf(config.sdp) == Direction::Transmit) {
        warnIfOutsideDanteRange(config.sdp);
    }

    // Use the StreamID from the saved mapping
    const ChannelMapping mapping = wholeStreamMapping(config.mapping, config.sdp.numChannels);
    const StreamID id = mapping.streamID;

    // Add mapping to mapper
    StreamChannelMapper& mapper = mapperFor(directionOf(config.sdp));
    if (!mapper.addMapping(mapping)) {
        error = mappingProblem(mapper, mapping, directionOf(config.sdp) == Direction::Transmit ? "output" : "input");
        AES67_LOGF("StreamManager: Failed to add mapping for stream: %s: %s",
                  config.sdp.sessionName.c_str(), error.c_str());
        if (reasonOut) {
            *reasonOut = error;
        }
        return false;
    }

    // Create managed stream
    ManagedStream managed;
    managed.sdp = config.sdp;
    managed.mapping = mapping;
    managed.isTransmit = (config.sdp.direction == "sendonly" || config.sdp.direction == "sendrecv");
    managed.networkInterface = config.networkInterface;
    managed.dscp = config.dscp;
    managed.saved = config;

    // Watched from before the start, so that a change meanwhile is seen. A
    // change is handled once the caller lets go of the streams lock
    networkMonitor_->watch(config.networkInterface, config.sdp.connectionAddress);
    UndoOnExit unwatch([&] { networkMonitor_->unwatch(config.networkInterface, config.sdp.connectionAddress); });

    // Transmitters start now; receivers start only if IO is active. A
    // transmitter that can't start (its interface isn't up yet) is kept
    // stopped, and a retry or its interface's next change starts it (#102, #158)
    bool started = true;
    if (managed.isTransmit) {
        managed.transmitter = createTransmitter(config.sdp, mapping, config.networkInterface, config.dscp);
        if (!managed.transmitter) {
            mapper.removeMapping(id);
            return false;
        }
        started = managed.transmitter->start();
        if (!started) {
            AES67_LOGF("StreamManager: '%s' could not start on interface '%s'; it is tried again",
                       config.sdp.sessionName.c_str(), config.networkInterface.c_str());
        }
    } else {
        managed.receiver = createReceiver(config.sdp, mapping, config.networkInterface);
        if (!managed.receiver || (ioActive_.load() && !managed.receiver->start())) {
            if (reasonOut) {
                *reasonOut = startFailureOf(managed);
            }
            mapper.removeMapping(id);
            followRtcpBefore(config.sdp.port);
            return false;
        }
    }

    // Build stream info (same as in addStream)
    managed.info.id = id;
    managed.info.name = config.sdp.sessionName;
    managed.info.description = config.sdp.sessionInfo;
    managed.info.source.ip = config.sdp.sourceAddress;
    managed.info.source.port = config.sdp.port;
    managed.info.multicast.ip = config.sdp.connectionAddress;
    managed.info.multicast.port = config.sdp.port;
    managed.info.multicast.ttl = config.sdp.ttl;

    if (config.sdp.encoding == "L16") {
        managed.info.encoding = AudioEncoding::L16;
    } else if (config.sdp.encoding == "L24") {
        managed.info.encoding = AudioEncoding::L24;
    } else {
        managed.info.encoding = AudioEncoding::Unknown;
    }

    managed.info.sampleRate = config.sdp.sampleRate;
    managed.info.numChannels = config.sdp.numChannels;
    managed.info.payloadType = config.sdp.payloadType;
    managed.info.ptime = static_cast<uint32_t>(std::llround(config.sdp.ptime * 1000.0));  // microseconds
    managed.info.framecount = config.sdp.framecount;
    managed.info.ptp.domain = config.sdp.ptpDomain;
    managed.info.isActive = started;
    managed.info.isConnected = false;
    managed.info.startTime = std::chrono::steady_clock::now();
    if (!started) {
        managed.startFailure = startFailureOf(managed);
        scheduleStartRetry(managed);
    }

    // Store stream
    streams_[id] = std::move(managed);
    unwatch.dismiss();
    if (streams_[id].transmitter) {
        announceTx(id, streams_[id]);
    } else {
        followRtcp(id, streams_[id]);
    }
    checkRefClock(streams_[id]);

    // Notify callback
    notifyStreamAdded(streams_[id].info);
    return true;
}

bool StreamManager::saveAllStreams() {
    std::lock_guard<std::mutex> file(fileMutex_);
    return saveAllStreamsInternal();
}

void StreamManager::savePendingEdits() {
    // NOTE: Caller must hold fileMutex_ and not streamsMutex_

    // Called from destructors, which no exception may leave
    try {
        {
            // Not set: a save that began after the edit has written it
            std::lock_guard<std::mutex> lock(streamsMutex_);
            if (!std::exchange(savePending_, false)) return;
        }
        saveAllStreamsInternal();
    } catch (const std::exception& e) {
        AES67_NOTICEF("WARNING: streams are not saved: %s", e.what());
    }
}

PersistedStreamConfig StreamManager::persistedConfig(const ManagedStream& managed) {
    PersistedStreamConfig config = managed.saved;
    config.sdp = managed.sdp;
    config.mapping = managed.mapping;
    config.networkInterface = managed.networkInterface;
    config.dscp = managed.dscp;
    return config;
}

bool StreamManager::saveAllStreamsInternal() {
    // NOTE: Caller must hold fileMutex_ and not streamsMutex_

    return streamsFile_.save([this] {
        // Copy what to save. The file is written without the streams lock
        StreamsFile::Contents contents;
        std::lock_guard<std::mutex> lock(streamsMutex_);
        savePending_ = false;

        // Convert all streams to persisted configs
        contents.streams.reserve(streams_.size());
        for (const auto& pair : streams_) {
            contents.streams.push_back(persistedConfig(pair.second));
        }

        contents.notLoaded.reserve(keptEntries_.size());
        for (const auto& entry : keptEntries_) {
            contents.notLoaded.push_back(entry.entry.raw);
        }
        return contents;
    });
}

void StreamManager::autoSaveIfEnabled() {
    // NOTE: Caller must hold streamsMutex_ through a StreamsEditLock, which
    // writes the file after unlocking
    if (autoSaveEnabled_) {
        savePending_ = true;
    }
}

} // namespace AES67
