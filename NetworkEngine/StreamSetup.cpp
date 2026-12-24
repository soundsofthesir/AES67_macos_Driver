/// @file StreamSetup.cpp
/// @brief Builds and merges streams.json entries.

#include "StreamSetup.h"
#include "Discovery/SAPAnnouncer.h"
#include "LogText.h"
#include "PTP/PtpSettings.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cstdio>
#include <random>
#include <string_view>

namespace AES67 {
namespace Setup {

namespace {

constexpr uint32_t kSampleRate = 48000;
/// Room for what the driver adds to a send stream's SDP when it announces it:
/// the clock reference, the media clock and a longer version number
constexpr size_t kAnnouncedExtraBytes = 200;

bool fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

bool isIPv4(const std::string& text) {
    in_addr addr{};
    return inet_pton(AF_INET, text.c_str(), &addr) == 1;
}

bool validate(const StreamRequest& request, const std::string& interfaceAddress, std::string* error) {
    if (!isMulticastIPv4(request.group)) return fail(error, request.group + " is not an IPv4 multicast address");
    if (request.port == 0) return fail(error, "the port must not be 0");
    if (request.channels == 0 || request.channels > kMaxStreamChannels) {
        return fail(error, "a stream carries 1 to " + std::to_string(kMaxStreamChannels) + " channels");
    }
    if (request.firstDeviceChannel + request.channels > StreamChannelMapper::kMaxDeviceChannels) {
        return fail(error, "the device has " + std::to_string(StreamChannelMapper::kMaxDeviceChannels) + " channels");
    }
    if (request.networkInterface.empty()) return fail(error, "an interface is required");
    if (request.direction == Direction::Send && !isIPv4(interfaceAddress)) {
        return fail(error, request.networkInterface + " has no IPv4 address");
    }
    return true;
}

/// Why the driver refuses `sdp` when it loads the stream (StreamManager), or empty
std::string driverProblem(const SDPSession& sdp) {
    const auto errors = sdp.getValidationErrors();
    return errors.empty() ? packetSizeProblem(sdp) : errors.front();
}

uint32_t randomSessionID() {
    std::random_device seed;
    return std::uniform_int_distribution<uint32_t>(1, UINT32_MAX)(seed);
}

std::string rawDirection(const JsonValue& raw) {
    const JsonValue* sdp = raw.find("sdp");
    const JsonValue* direction = sdp ? sdp->find("direction") : nullptr;
    const std::string* text = direction ? direction->asString() : nullptr;
    return text ? *text : "";
}

/// "9-16", or "9" for one channel: 1-based channels of a split stream
std::string rangeText(uint16_t first, uint16_t count) {
    const std::string start = std::to_string(first + 1);
    return count == 1 ? start : start + "-" + std::to_string(first + count);
}

std::optional<uint32_t> hostAddress(const std::string& text) {
    in_addr addr{};
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1) return std::nullopt;
    return ntohl(addr.s_addr);
}

const JsonValue* rawSdp(const SavedStreamEntry& entry, std::string_view key) {
    const JsonValue* sdp = entry.raw.find("sdp");
    return sdp ? sdp->find(key) : nullptr;
}

std::string rawSessionName(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->sdp.sessionName;
    const JsonValue* name = rawSdp(entry, "sessionName");
    const std::string* text = name ? name->asString() : nullptr;
    return text ? *text : "";
}

std::optional<uint32_t> rawSessionID(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->sdp.sessionID;
    const JsonValue* id = rawSdp(entry, "sessionID");
    const auto value = id ? id->asUInt64() : std::nullopt;
    if (!value || *value > UINT32_MAX) return std::nullopt;
    return static_cast<uint32_t>(*value);
}

/// Part `index`'s session ID: on from the first part's, never 0
uint32_t partSessionID(uint32_t first, uint32_t index) {
    const uint32_t id = first + index;
    return id < first ? id + 1 : id;
}

/// The first part's session ID for part `index` with session ID `id`: the
/// inverse of partSessionID(), nullopt if no first ID gives `id`
std::optional<uint32_t> firstPartSessionID(uint32_t id, uint32_t index) {
    for (const uint32_t first : {id - index, id - index - 1u}) {
        if (first != 0 && partSessionID(first, index) == id) return first;
    }
    return std::nullopt;
}

/// The digits of `text` as a number, nullopt unless it is 1 to 3 digits
std::optional<uint32_t> smallNumber(const std::string& text) {
    if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(std::stoul(text));
}

/// What a part of a split send stream has in common with the other parts:
/// the stream's name, the first part's address, the port and the first
/// part's session ID. sendParts() and addSendStream() write part k as
/// "Name 8k+1-8k+8" on the first address + k with the first session ID + k.
struct SplitKey {
    std::string name;
    uint32_t base{0};
    uint64_t port{0};
    uint32_t firstSessionID{0};
    bool operator==(const SplitKey& other) const {
        return name == other.name && base == other.base && port == other.port &&
               firstSessionID == other.firstSessionID;
    }
};

/// `entry`'s split key if it is shaped like a part (any part, the first
/// included), read from the raw entry so an entry this version can't read
/// still has one when those fields are intact
std::optional<SplitKey> splitKeyOf(const SavedStreamEntry& entry) {
    if (directionOf(entry) != Direction::Send) return std::nullopt;
    const std::string session = rawSessionName(entry);
    const size_t space = session.rfind(' ');
    if (space == std::string::npos || space == 0) return std::nullopt;
    const std::string range = session.substr(space + 1);
    const size_t dash = range.find('-');
    const auto first = smallNumber(range.substr(0, dash));
    if (!first || *first == 0 || (*first - 1) % kMaxStreamChannels != 0) return std::nullopt;
    if (dash != std::string::npos) {
        const auto last = smallNumber(range.substr(dash + 1));
        if (!last || *last <= *first || *last >= *first + kMaxStreamChannels) return std::nullopt;
    }
    const uint32_t index = (*first - 1) / kMaxStreamChannels;
    const auto address = hostAddress(groupOf(entry));
    const auto port = portOf(entry);
    const auto id = rawSessionID(entry);
    if (!address || !port || !id || *id == 0 || (*address & 0xFFu) < index) return std::nullopt;
    const auto firstID = firstPartSessionID(*id, index);
    if (!firstID) return std::nullopt;
    return SplitKey{session.substr(0, space), *address - index, *port, *firstID};
}

/// For each entry, the split it is a part of (an index shared by its parts),
/// or nullopt. A split is two or more entries with the same key: one entry
/// alone, or entries whose session IDs don't follow on, are never linked, so
/// streams that are only named like parts stay separate.
std::vector<std::optional<size_t>> splitsOf(const std::vector<SavedStreamEntry>& entries) {
    std::vector<std::optional<SplitKey>> keys;
    keys.reserve(entries.size());
    for (const auto& entry : entries) keys.push_back(splitKeyOf(entry));
    std::vector<std::optional<size_t>> splits(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!keys[i] || splits[i]) continue;
        bool linked = false;
        for (size_t j = i + 1; j < entries.size(); ++j) {
            if (keys[j] && *keys[j] == *keys[i]) {
                splits[j] = i;
                linked = true;
            }
        }
        if (linked) splits[i] = i;
    }
    return splits;
}

/// Why `part`'s address and port can't be used, or empty: an entry there
/// (send, receive or unreadable) that addSendStream() would otherwise replace
/// or send onto
std::string clashAt(const std::vector<SavedStreamEntry>& entries, const StreamRequest& part) {
    for (const auto& entry : entries) {
        if (groupOf(entry) != part.group || portOf(entry) != std::optional<uint64_t>(part.port)) continue;
        const std::string where = part.group + ":" + std::to_string(part.port);
        if (!entry.config) return where + " has an entry that can't be read";
        const char* kind = directionOf(entry) == Direction::Send ? "send" : "receive";
        return where + " has the " + kind + " stream " + forLog(entry.config->sdp.sessionName, 128) +
               ". Use another group for the send stream, or remove that one first";
    }
    return {};
}

/// One flag for each device channel of a direction
using DeviceChannels = std::vector<bool>;

void markChannels(DeviceChannels& channels, const PersistedStreamConfig& config) {
    const size_t first = config.mapping.deviceChannelStart;
    const size_t end = std::min(channels.size(), first + config.sdp.numChannels);
    for (size_t channel = first; channel < end; ++channel) channels[channel] = true;
}

bool isReplacedBy(const SavedStreamEntry& entry, const PersistedStreamConfig& stream, Direction direction) {
    return entry.config && directionOf(entry) == direction &&
           entry.config->sdp.connectionAddress == stream.sdp.connectionAddress &&
           entry.config->sdp.port == stream.sdp.port;
}

/// Whether the receive stream `stream` can keep the source address of the entry
/// `saved` that it replaces: it names no sender of its own, and is on the same
/// network as far as the settings and `interfaceOf` tell. Another network has
/// other addresses, and with the old one the stream would stay silent
bool canKeepSource(const PersistedStreamConfig& saved, const PersistedStreamConfig& stream,
                   const InterfaceOf& interfaceOf) {
    const std::string& source = saved.sdp.sourceAddress;
    if (!stream.sdp.sourceAddress.empty() || !isIPv4(source) || source == "0.0.0.0") return false;
    // A sender's own description that names no source address, from another sender
    if (!stream.sdp.originAddress.empty() && stream.sdp.originAddress != source) return false;
    const std::string& setting = saved.networkInterface;
    if (setting == stream.networkInterface) return true;
    if (!setting.empty() && setting != "auto" && !isIPv4(setting)) return false;
    const std::string now = interfaceOf ? interfaceOf(setting, saved.sdp.connectionAddress) : "";
    return now.empty() || now == stream.networkInterface;
}

/// `stream` with what it keeps of the entry it replaces, if there is one. The
/// trim belongs to the device at the other end, which stays the same (#172).
/// Receivers know a send stream by its session ID, and with a new one could
/// list it twice; its version goes up, as the description can differ (#629)
PersistedStreamConfig withSavedFields(PersistedStreamConfig stream, const std::vector<SavedStreamEntry>& existing,
                                      const InterfaceOf& interfaceOf = {}) {
    const Direction direction = directionOf({stream, {}});
    std::string source = stream.sdp.sourceAddress;
    for (const auto& entry : existing) {
        if (!isReplacedBy(entry, stream, direction)) continue;
        const SDPSession& saved = entry.config->sdp;
        stream.trimDb = entry.config->trimDb;
        if (direction == Direction::Receive) {
            if (canKeepSource(*entry.config, stream, interfaceOf)) source = saved.sourceAddress;
        } else if (saved.sessionID != 0) {
            stream.sdp.sessionID = saved.sessionID;
            stream.sdp.sessionVersion = saved.sessionVersion + 1;
        }
    }
    stream.sdp.sourceAddress = source;
    return stream;
}

/// Whether no send stream in `others`, besides the one that `first` replaces,
/// has the session ID of `first` or of one of the `count` parts it starts
bool areSessionIDsFree(const std::vector<SavedStreamEntry>& others, const PersistedStreamConfig& first, size_t count) {
    const uint64_t id = first.sdp.sessionID;
    if (count > 1 && id > UINT32_MAX) return false;  // the parts count on in 32 bits
    for (const auto& entry : others) {
        if (directionOf(entry) != Direction::Send || isReplacedBy(entry, first, Direction::Send)) continue;
        const auto other = rawSessionID(entry);
        for (uint32_t i = 0; other && i < count; ++i) {
            if (*other == (i == 0 ? id : partSessionID(static_cast<uint32_t>(id), i))) return false;
        }
    }
    return true;
}

/// addStream(), for a stream that also replaces enabled entries already taken
/// out of `existing`, which had the channels `had`
std::optional<std::vector<SavedStreamEntry>> addReplacing(const std::vector<SavedStreamEntry>& existing,
                                                          const PersistedStreamConfig& stream,
                                                          DeviceChannels had,
                                                          std::string* error) {
    const SavedStreamEntry added{stream, StreamConfigManager::configToJSON(stream)};
    const Direction direction = directionOf(added);
    const uint16_t first = stream.mapping.deviceChannelStart;
    const uint16_t end = first + stream.sdp.numChannels;
    for (const auto& entry : existing) {
        if (isReplacedBy(entry, stream, direction) && entry.config->enabled) markChannels(had, *entry.config);
    }

    std::vector<SavedStreamEntry> result;
    result.reserve(existing.size() + 1);
    for (const auto& entry : existing) {
        if (isReplacedBy(entry, stream, direction)) continue;
        if (entry.config && directionOf(entry) == direction) {
            const uint16_t otherFirst = entry.config->mapping.deviceChannelStart;
            const uint16_t otherEnd = otherFirst + entry.config->sdp.numChannels;
            // A disabled stream holds its channels too: the driver reserves
            // them. Older versions didn't check that, so a stream that is
            // already on them can stay there
            bool clash = false;
            for (size_t channel = std::max(first, otherFirst); channel < std::min(end, otherEnd); ++channel) {
                const bool stays = !entry.config->enabled && channel < had.size() && had[channel];
                clash = clash || !stays;
            }
            if (clash) {
                fail(error, "device channels " + std::to_string(first + 1) + "-" + std::to_string(end) +
                                (entry.config->enabled ? " are used by " : " are held by the disabled stream ") +
                                forLog(entry.config->sdp.sessionName, 128));
                return std::nullopt;
            }
        }
        result.push_back(entry);
    }
    result.push_back(added);
    return result;
}

/// "8 ch, L24, 48 kHz, 1 ms packets, payload type 98"
std::string formatText(const SDPSession& sdp) {
    char packetTime[32];
    std::snprintf(packetTime, sizeof(packetTime), "%g ms", sdp.ptime);
    return std::to_string(sdp.numChannels) + " ch, " + forLog(sdp.encoding, 16) + ", " + rateText(sdp.sampleRate) +
           ", " + packetTime + " packets, payload type " + std::to_string(sdp.payloadType);
}

bool hasSameFormat(const SDPSession& a, const SDPSession& b) {
    return a.numChannels == b.numChannels && a.encoding == b.encoding && a.sampleRate == b.sampleRate &&
           a.payloadType == b.payloadType && framesPerPacket(a) == framesPerPacket(b);
}

/// ptp.json's text as a JSON object, or nullopt with `error` set
std::optional<JsonValue> ptpObject(const std::string& text, std::string* error) {
    std::string reason;
    auto object = JsonValue::parse(withoutByteOrderMark(text), &reason);
    if (object && object->asObject()) return object;
    fail(error, object ? "not a JSON object" : "not valid JSON " + reason);
    return std::nullopt;
}

/// The text of a ptp.json with `settings`, or nullopt with `error` set if the
/// driver would refuse it
std::optional<std::string> acceptedPtpText(const JsonValue& settings, std::string* error) {
    const std::string text = settings.dump() + "\n";
    std::string refused;
    Ptp::Settings::parse(text, &refused);
    if (refused.empty()) return text;
    fail(error, refused);
    return std::nullopt;
}

}  // namespace

std::string addressText(uint32_t host) {
    in_addr addr{};
    addr.s_addr = htonl(host);
    char text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr, text, sizeof(text));
    return text;
}

std::string groupOf(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->sdp.connectionAddress;
    const JsonValue* sdp = entry.raw.find("sdp");
    const JsonValue* address = sdp ? sdp->find("connectionAddress") : nullptr;
    const std::string* text = address ? address->asString() : nullptr;
    return text ? *text : "";
}

std::optional<uint64_t> portOf(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->sdp.port;
    const JsonValue* sdp = entry.raw.find("sdp");
    const JsonValue* port = sdp ? sdp->find("port") : nullptr;
    return port ? port->asUInt64() : std::nullopt;
}

bool isMulticastIPv4(const std::string& text) {
    in_addr addr{};
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1) return false;
    return (ntohl(addr.s_addr) >> 28) == 0xE;
}

Direction directionOf(const SavedStreamEntry& entry) {
    const std::string direction = entry.config ? entry.config->sdp.direction : rawDirection(entry.raw);
    return (direction == "sendonly" || direction == "sendrecv") ? Direction::Send : Direction::Receive;
}

bool hasEnabledSend(const std::vector<SavedStreamEntry>& entries) {
    for (const auto& entry : entries) {
        if (entry.config && entry.config->enabled && directionOf(entry) == Direction::Send) return true;
    }
    return false;
}

std::optional<PersistedStreamConfig> buildStream(const StreamRequest& request,
                                                 const std::string& interfaceAddress,
                                                 std::string* error) {
    if (!validate(request, interfaceAddress, error)) return std::nullopt;
    const bool send = request.direction == Direction::Send;

    SDPSession sdp;
    sdp.sessionName = request.name.empty() ? request.group : request.name;
    sdp.connectionAddress = request.group;
    sdp.port = request.port;
    sdp.ttl = request.ttl;
    sdp.encoding = request.encoding;
    sdp.payloadType = request.payloadType;
    sdp.sampleRate = request.sampleRate;
    sdp.numChannels = request.channels;
    sdp.ptime = request.packetTimeMs;
    sdp.direction = send ? "sendonly" : "recvonly";
    if (const std::string problem = driverProblem(sdp); !problem.empty()) {
        fail(error, "the driver refuses it: " + forLog(problem, 256));
        return std::nullopt;
    }
    if (!isDeviceRate(sdp.sampleRate)) {
        fail(error, "the device can't run at " + rateText(sdp.sampleRate));
        return std::nullopt;
    }
    sdp.framecount = framesPerPacket(sdp);
    if (send) {
        sdp.sessionID = randomSessionID();
        sdp.sessionVersion = 1;
        sdp.originAddress = interfaceAddress;
        sdp.sourceAddress = interfaceAddress;
        // The driver wouldn't announce it, so no other device would list it
        if (SDPParser::generate(sdp).size() + kAnnouncedExtraBytes > SAPAnnouncer::kMaxSdpBytes) {
            fail(error, "the name is too long: the stream's announcement must fit in one network packet");
            return std::nullopt;
        }
    }

    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = sdp.sessionName;
    mapping.streamChannelCount = request.channels;
    mapping.deviceChannelStart = request.firstDeviceChannel;
    mapping.deviceChannelCount = request.channels;

    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.networkInterface = request.networkInterface;
    if (!config.isValid()) {
        fail(error, "the stream is not valid");
        return std::nullopt;
    }
    return config;
}

std::optional<PersistedStreamConfig> buildAnnouncedReceive(const SDPSession& announced,
                                                           const std::string& networkInterface,
                                                           uint16_t firstDeviceChannel,
                                                           std::string* error) {
    if (!isMulticastIPv4(announced.connectionAddress)) {
        fail(error, "its address " + forLog(announced.connectionAddress, 64) + " is not IPv4 multicast");
        return std::nullopt;
    }
    return buildReceive(announced, networkInterface, firstDeviceChannel, error);
}

std::optional<PersistedStreamConfig> buildReceive(const SDPSession& announced, const std::string& networkInterface,
                                                  uint16_t firstDeviceChannel, std::string* error) {
    if (networkInterface.empty()) {
        fail(error, "an interface is required");
        return std::nullopt;
    }
    if (announced.numChannels == 0 ||
        firstDeviceChannel + announced.numChannels > StreamChannelMapper::kMaxDeviceChannels) {
        fail(error, "its " + std::to_string(announced.numChannels) + " channels don't fit the device's " +
                        std::to_string(StreamChannelMapper::kMaxDeviceChannels) + " inputs from input " +
                        std::to_string(firstDeviceChannel + 1));
        return std::nullopt;
    }

    // As announced, apart from the direction: the sender's SDP says sendonly
    SDPSession sdp = announced;
    sdp.direction = "recvonly";
    if (sdp.sessionName.empty()) sdp.sessionName = sdp.connectionAddress;
    if (const std::string problem = driverProblem(sdp); !problem.empty()) {
        fail(error, "the driver can't receive it: " + forLog(problem, 256));
        return std::nullopt;
    }

    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = sdp.sessionName;
    mapping.streamChannelCount = sdp.numChannels;
    mapping.deviceChannelStart = firstDeviceChannel;
    mapping.deviceChannelCount = sdp.numChannels;

    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.networkInterface = networkInterface;
    if (!config.isValid()) {
        fail(error, "the stream is not valid");
        return std::nullopt;
    }
    return config;
}

std::optional<std::vector<SavedStreamEntry>> addStream(const std::vector<SavedStreamEntry>& existing,
                                                       const PersistedStreamConfig& stream,
                                                       std::string* error,
                                                       const InterfaceOf& interfaceOf) {
    return addReplacing(existing, withSavedFields(stream, existing, interfaceOf),
                        DeviceChannels(StreamChannelMapper::kMaxDeviceChannels, false), error);
}

std::string replacedReceiveFormat(const std::vector<SavedStreamEntry>& existing, const PersistedStreamConfig& stream) {
    for (const auto& entry : existing) {
        if (!isReplacedBy(entry, stream, Direction::Receive) || hasSameFormat(entry.config->sdp, stream.sdp)) continue;
        const SDPSession& sdp = entry.config->sdp;
        return sdp.connectionAddress + ":" + std::to_string(sdp.port) + " has the receive stream " +
               forLog(sdp.sessionName, 128) + " (" + formatText(sdp) + "), and the new one is " +
               formatText(stream.sdp);
    }
    return {};
}

std::optional<std::vector<StreamRequest>> sendParts(const StreamRequest& request, std::string* error) {
    if (request.channels <= kMaxStreamChannels) return std::vector<StreamRequest>{request};
    const auto base = hostAddress(request.group);
    if (!base || !isMulticastIPv4(request.group)) {
        fail(error, request.group + " is not an IPv4 multicast address");
        return std::nullopt;
    }
    const uint32_t count = (request.channels + kMaxStreamChannels - 1u) / kMaxStreamChannels;
    if ((*base & 0xFFu) + count - 1u > 0xFFu) {
        fail(error, std::to_string(request.channels) + " channels need " + std::to_string(count) +
                        " multicast addresses from " + request.group + ", which go past " +
                        addressText(*base | 0xFFu));
        return std::nullopt;
    }
    const std::string name = request.name.empty() ? request.group : request.name;
    std::vector<StreamRequest> parts;
    for (uint32_t i = 0; i < count; ++i) {
        const auto offset = static_cast<uint16_t>(i * kMaxStreamChannels);
        StreamRequest part = request;
        part.channels = std::min(kMaxStreamChannels, static_cast<uint16_t>(request.channels - offset));
        part.firstDeviceChannel = static_cast<uint16_t>(request.firstDeviceChannel + offset);
        part.group = addressText(*base + i);
        part.name = name + " " + rangeText(offset, part.channels);
        parts.push_back(part);
    }
    return parts;
}

std::optional<std::vector<SavedStreamEntry>> addSendStream(const std::vector<SavedStreamEntry>& existing,
                                                           const StreamRequest& request,
                                                           const std::string& interfaceAddress,
                                                           std::string* error) {
    const auto parts = sendParts(request, error);
    if (!parts) return std::nullopt;
    // The parts of an earlier add of this stream go: splits named `name`
    // whose first part is on the group and port given
    const std::string name = request.name.empty() ? request.group : request.name;
    const auto base = hostAddress(request.group);
    const auto splits = splitsOf(existing);
    std::optional<std::vector<SavedStreamEntry>> result{std::vector<SavedStreamEntry>{}};
    DeviceChannels had(StreamChannelMapper::kMaxDeviceChannels, false);
    for (size_t i = 0; i < existing.size(); ++i) {
        const auto key = splits[i] ? splitKeyOf(existing[i]) : std::optional<SplitKey>{};
        const bool earlierPart = key && key->name == name && base && key->base == *base && key->port == request.port;
        if (!earlierPart) {
            result->push_back(existing[i]);
        } else if (existing[i].config && existing[i].config->enabled) {
            markChannels(had, *existing[i].config);
        }
    }
    // Parts after the first go on addresses nobody typed: they never replace
    // another stream there, or send onto a group this Mac receives
    for (size_t i = 1; i < parts->size(); ++i) {
        if (const std::string clash = clashAt(*result, (*parts)[i]); !clash.empty()) {
            fail(error, clash);
            return std::nullopt;
        }
    }
    uint32_t firstSessionID = 0;
    for (size_t i = 0; i < parts->size(); ++i) {
        auto stream = buildStream((*parts)[i], interfaceAddress, error);
        if (!stream) return std::nullopt;
        *stream = withSavedFields(*stream, existing);
        if (i == 0) {
            while (!areSessionIDsFree(*result, *stream, parts->size())) stream->sdp.sessionID = randomSessionID();
            firstSessionID = static_cast<uint32_t>(stream->sdp.sessionID);
        } else {
            stream->sdp.sessionID = partSessionID(firstSessionID, static_cast<uint32_t>(i));
        }
        result = addReplacing(*result, *stream, had, error);
        if (!result) return std::nullopt;
    }
    return result;
}

ClockSourceSetting clockSourceOf(const std::string& fileText) {
    if (StreamConfigManager::unknownVersion(fileText)) return {};
    // find() takes the last one if the key is repeated, as it does for the driver
    const JsonValue settings = JsonValue::object(StreamConfigManager::fileSettings(fileText));
    const JsonValue* const value = settings.find("clockSource");
    const std::string* const text = value ? value->asString() : nullptr;
    return text ? ClockSourceSetting::parse(*text).value_or(ClockSourceSetting{}) : ClockSourceSetting{};
}

std::optional<uint32_t> startRate(const std::vector<SavedStreamEntry>& entries) {
    std::optional<uint32_t> first;
    for (const auto& entry : entries) {
        if (!entry.config || !entry.config->enabled) continue;
        const uint32_t rate = entry.config->sdp.sampleRate;
        if (rate == kSampleRate) return rate;
        if (!first) first = rate;
    }
    return first;
}

bool isDeviceRate(uint32_t rate) {
    for (const uint32_t base : {44100u, 48000u}) {
        for (const uint32_t times : {1u, 2u, 4u, 8u}) {
            if (rate == base * times) return true;
        }
    }
    return false;
}

std::string rateText(uint32_t sampleRate) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g kHz", sampleRate / 1000.0);
    return text;
}

std::string rateClash(const std::vector<SavedStreamEntry>& entries, uint32_t sampleRate) {
    const auto rate = startRate(entries);
    if (!rate || *rate == sampleRate) return {};
    return "it is " + rateText(sampleRate) + ", and the streams already set up here run the device at " +
           rateText(*rate);
}

std::string silencedByRate(const std::vector<SavedStreamEntry>& before, const std::vector<SavedStreamEntry>& after) {
    const auto now = startRate(before);
    const auto then = startRate(after);
    if (!now || !then || *now == *then || !isDeviceRate(*now)) return {};
    std::string names;
    for (const auto& entry : after) {
        if (!entry.config || !entry.config->enabled || entry.config->sdp.sampleRate != *now) continue;
        const SDPSession& sdp = entry.config->sdp;
        names += (names.empty() ? "" : ", ") + forLog(sdp.sessionName, 128) + " on " +
                 forLog(sdp.connectionAddress, 64) + ":" + std::to_string(sdp.port);
    }
    if (names.empty()) return {};
    return "the device runs at one rate. With this change it would start at " + rateText(*then) +
           ", and these " + rateText(*now) + " streams would no longer play: " + names;
}

std::optional<uint16_t> firstFreeChannel(const std::vector<SavedStreamEntry>& existing,
                                         const StreamRequest& request) {
    const bool send = request.direction == Direction::Send;
    DeviceChannels used(StreamChannelMapper::kMaxDeviceChannels, false);
    for (const auto& entry : existing) {
        if (!entry.config) continue;
        if ((directionOf(entry) == Direction::Send) != send) continue;
        if (entry.config->sdp.connectionAddress == request.group && entry.config->sdp.port == request.port) {
            continue;  // the entry this request replaces
        }
        markChannels(used, *entry.config);
    }
    size_t run = 0;
    for (size_t channel = 0; channel < used.size(); ++channel) {
        run = used[channel] ? 0 : run + 1;
        if (run == request.channels) return static_cast<uint16_t>(channel + 1 - run);
    }
    return std::nullopt;
}

std::vector<SavedStreamEntry> removeStreams(const std::vector<SavedStreamEntry>& existing,
                                            const std::string& group,
                                            size_t* removed) {
    // Every entry on `group` goes, and with a part of a split the rest of
    // that split, wherever its first part is or whether it is there at all
    const auto splits = splitsOf(existing);
    std::vector<bool> drop(existing.size(), false);
    for (size_t i = 0; i < existing.size(); ++i) {
        if (groupOf(existing[i]) != group) continue;
        drop[i] = true;
        if (!splits[i]) continue;
        for (size_t j = 0; j < existing.size(); ++j) {
            if (splits[j] == splits[i]) drop[j] = true;
        }
    }
    std::vector<SavedStreamEntry> result;
    for (size_t i = 0; i < existing.size(); ++i) {
        if (!drop[i]) result.push_back(existing[i]);
    }
    if (removed) *removed = existing.size() - result.size();
    return result;
}

std::string toFileText(const std::vector<SavedStreamEntry>& entries, const std::string& existing,
                       const FileChange& change) {
    std::vector<JsonValue> raw;
    raw.reserve(entries.size());
    for (const auto& entry : entries) {
        raw.push_back(entry.raw);  // as written: fields this version doesn't know survive
    }
    JsonValue::Object settings = StreamConfigManager::fileSettings(existing);
    const auto set = [&settings](const std::string& key, const JsonValue& value) {
        const auto isOld = [&key](const JsonValue::Member& setting) { return setting.key == key; };
        settings.erase(std::remove_if(settings.begin(), settings.end(), isOld), settings.end());
        settings.push_back({key, value});
    };
    if (change.latencyMs) set("latencyMs", JsonValue::number(*change.latencyMs));
    if (change.resetsClockSource) set("clockSource", JsonValue::string("auto"));
    return StreamConfigManager::toJSON({}, raw, settings);
}

std::optional<std::string> ptpFileText(const std::optional<std::string>& existing, const std::string& networkInterface,
                                       uint8_t domain, bool hybrid, std::string* error) {
    std::optional<JsonValue> old;
    if (existing) {
        old = ptpObject(*existing, error);
        if (!old) return std::nullopt;
    }
    JsonValue settings = JsonValue::object();
    settings.add("enabled", JsonValue::boolean(true))
        .add("interface", JsonValue::string(networkInterface))
        .add("domain", JsonValue::number(static_cast<uint64_t>(domain)))
        .add("hybrid", JsonValue::boolean(hybrid));
    for (const char* key : {"dscp", "kernelSendTime", "grandmaster", "peerDelay", "expectedGrandmasters", "servo"}) {
        if (const JsonValue* const kept = old ? old->find(key) : nullptr) settings.add(key, *kept);
    }
    return acceptedPtpText(settings, error);
}

std::optional<std::string> ptpFileTextGrandmaster(const std::optional<std::string>& existing,
                                                  const std::string& networkInterface, std::optional<uint8_t> domain,
                                                  bool hybrid, bool isOn, std::string* error) {
    const auto old = existing ? ptpObject(*existing, error) : std::optional<JsonValue>(JsonValue::object());
    if (!old) return std::nullopt;
    JsonValue settings = JsonValue::object();
    settings.add("enabled", JsonValue::boolean(true)).add("interface", JsonValue::string(networkInterface));
    if (domain || !old->find("domain")) {
        settings.add("domain", JsonValue::number(static_cast<uint64_t>(domain.value_or(0))));
    }
    if (hybrid || !old->find("hybrid")) settings.add("hybrid", JsonValue::boolean(hybrid));
    settings.add("grandmaster", JsonValue::boolean(isOn));
    const JsonValue changed = settings;
    for (const auto& member : *old->asObject()) {
        if (!changed.find(member.key)) settings.add(member.key, member.value);
    }
    return acceptedPtpText(settings, error);
}

std::optional<std::string> ptpFileTextWith(const std::optional<std::string>& existing, const PtpChange& change,
                                           std::string* error) {
    const auto old = existing ? ptpObject(*existing, error) : std::optional<JsonValue>(JsonValue::object());
    if (!old) return std::nullopt;
    JsonValue settings = JsonValue::object();
    if (change.enabled) settings.add("enabled", JsonValue::boolean(*change.enabled));
    if (change.networkInterface) settings.add("interface", JsonValue::string(*change.networkInterface));
    if (change.domain) settings.add("domain", JsonValue::number(static_cast<uint64_t>(*change.domain)));
    if (change.hybrid) settings.add("hybrid", JsonValue::boolean(*change.hybrid));
    if (change.grandmaster) settings.add("grandmaster", JsonValue::boolean(*change.grandmaster));
    const JsonValue changed = settings;
    for (const auto& member : *old->asObject()) {
        if (!changed.find(member.key)) settings.add(member.key, member.value);
    }
    const JsonValue* const enabled = settings.find("enabled");
    // The driver doesn't use the rest while PTP is off, so a wrong value there stops nothing
    if (!enabled || enabled->asBool() == false) return settings.dump() + "\n";
    return acceptedPtpText(settings, error);
}

bool isSamePtpFile(const std::optional<std::string>& existing, const std::string& text) {
    const auto before = existing ? JsonValue::parse(withoutByteOrderMark(*existing)) : std::nullopt;
    const auto after = JsonValue::parse(text);
    return before && after && before->sorted().dump(0) == after->sorted().dump(0);
}

std::optional<std::string> ptpFileTextOff(const std::string& existing, std::string* error) {
    const auto old = ptpObject(existing, error);
    if (!old) return std::nullopt;
    JsonValue settings = JsonValue::object();
    settings.add("enabled", JsonValue::boolean(false));
    for (const auto& member : *old->asObject()) {
        if (member.key != "enabled") settings.add(member.key, member.value);
    }
    return settings.dump() + "\n";
}

}  // namespace Setup
}  // namespace AES67
