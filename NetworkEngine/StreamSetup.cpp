/// @file StreamSetup.cpp
/// @brief Builds and merges streams.json entries.

#include "StreamSetup.h"
#include <algorithm>
#include <arpa/inet.h>
#include <random>

namespace AES67 {
namespace Setup {

namespace {

constexpr uint32_t kSampleRate = 48000;
constexpr double kPacketTimeMs = 1.0;
constexpr uint8_t kPayloadType = 97;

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

std::string addressText(uint32_t host) {
    in_addr addr{};
    addr.s_addr = htonl(host);
    char text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr, text, sizeof(text));
    return text;
}

/// Whether `entry` is a part (or the unsplit stream) that sendParts() writes
/// for `request`: a send stream named `name` or `name` and a channel range,
/// on the same port, within the most parts from the base address on.
bool isPartOf(const SavedStreamEntry& entry, const StreamRequest& request, const std::string& name) {
    if (!entry.config || directionOf(entry) != Direction::Send || entry.config->sdp.port != request.port) return false;
    const auto base = hostAddress(request.group);
    const auto address = hostAddress(entry.config->sdp.connectionAddress);
    constexpr uint32_t kMostParts = StreamChannelMapper::kMaxDeviceChannels / kMaxStreamChannels;
    if (!base || !address || *address < *base || *address - *base >= kMostParts) return false;
    const std::string& sessionName = entry.config->sdp.sessionName;
    if (sessionName == name) return true;
    if (sessionName.size() <= name.size() + 1 || sessionName.compare(0, name.size() + 1, name + " ") != 0) {
        return false;
    }
    const std::string range = sessionName.substr(name.size() + 1);
    return range.find_first_not_of("0123456789-") == std::string::npos;
}

std::string rawGroup(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->sdp.connectionAddress;
    const JsonValue* sdp = entry.raw.find("sdp");
    const JsonValue* address = sdp ? sdp->find("connectionAddress") : nullptr;
    const std::string* text = address ? address->asString() : nullptr;
    return text ? *text : "";
}

}  // namespace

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
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadType;
    sdp.sampleRate = kSampleRate;
    sdp.numChannels = request.channels;
    sdp.ptime = kPacketTimeMs;
    sdp.framecount = static_cast<uint32_t>(kSampleRate * kPacketTimeMs / 1000.0);
    sdp.direction = send ? "sendonly" : "recvonly";
    if (send) {
        sdp.sessionID = randomSessionID();
        sdp.sessionVersion = 1;
        sdp.originAddress = interfaceAddress;
        sdp.sourceAddress = interfaceAddress;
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

std::optional<std::vector<SavedStreamEntry>> addStream(const std::vector<SavedStreamEntry>& existing,
                                                       const PersistedStreamConfig& stream,
                                                       std::string* error) {
    const SavedStreamEntry added{stream, StreamConfigManager::configToJSON(stream)};
    const Direction direction = directionOf(added);
    const uint16_t first = stream.mapping.deviceChannelStart;
    const uint16_t end = first + stream.sdp.numChannels;

    std::vector<SavedStreamEntry> result;
    result.reserve(existing.size() + 1);
    for (const auto& entry : existing) {
        if (entry.config && directionOf(entry) == direction &&
            entry.config->sdp.connectionAddress == stream.sdp.connectionAddress &&
            entry.config->sdp.port == stream.sdp.port) {
            continue;  // replaced
        }
        if (entry.config && entry.config->enabled && directionOf(entry) == direction) {
            const uint16_t otherFirst = entry.config->mapping.deviceChannelStart;
            const uint16_t otherEnd = otherFirst + entry.config->sdp.numChannels;
            if (first < otherEnd && otherFirst < end) {
                fail(error, "device channels " + std::to_string(first + 1) + "-" + std::to_string(end) +
                                " are used by " + entry.config->sdp.sessionName);
                return std::nullopt;
            }
        }
        result.push_back(entry);
    }
    result.push_back(added);
    return result;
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
    const std::string name = request.name.empty() ? request.group : request.name;
    std::optional<std::vector<SavedStreamEntry>> result{std::vector<SavedStreamEntry>{}};
    for (const auto& entry : existing) {
        if (!isPartOf(entry, request, name)) result->push_back(entry);
    }
    for (const auto& part : *parts) {
        const auto stream = buildStream(part, interfaceAddress, error);
        if (!stream) return std::nullopt;
        result = addStream(*result, *stream, error);
        if (!result) return std::nullopt;
    }
    return result;
}

std::optional<uint16_t> firstFreeChannel(const std::vector<SavedStreamEntry>& existing,
                                         const StreamRequest& request) {
    const bool send = request.direction == Direction::Send;
    std::vector<bool> used(StreamChannelMapper::kMaxDeviceChannels, false);
    for (const auto& entry : existing) {
        if (!entry.config || !entry.config->enabled) continue;
        if ((directionOf(entry) == Direction::Send) != send) continue;
        if (entry.config->sdp.connectionAddress == request.group && entry.config->sdp.port == request.port) {
            continue;  // the entry this request replaces
        }
        const size_t first = entry.config->mapping.deviceChannelStart;
        const size_t end = std::min(used.size(), first + entry.config->sdp.numChannels);
        for (size_t channel = first; channel < end; ++channel) used[channel] = true;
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
    std::vector<SavedStreamEntry> result;
    for (const auto& entry : existing) {
        if (rawGroup(entry) != group) result.push_back(entry);
    }
    if (removed) *removed = existing.size() - result.size();
    return result;
}

std::string toFileText(const std::vector<SavedStreamEntry>& entries) {
    std::vector<JsonValue> raw;
    raw.reserve(entries.size());
    for (const auto& entry : entries) {
        raw.push_back(entry.raw);  // as written: fields this version doesn't know survive
    }
    return StreamConfigManager::toJSON({}, raw);
}

std::string ptpFileText(const std::string& networkInterface, uint8_t domain, bool hybrid) {
    JsonValue settings = JsonValue::object();
    settings.add("enabled", JsonValue::boolean(true))
        .add("interface", JsonValue::string(networkInterface))
        .add("domain", JsonValue::number(static_cast<uint64_t>(domain)))
        .add("hybrid", JsonValue::boolean(hybrid));
    return settings.dump() + "\n";
}

}  // namespace Setup
}  // namespace AES67
