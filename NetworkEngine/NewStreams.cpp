//
// NewStreams.cpp
// AES67 macOS Driver
//

#include "NewStreams.h"
#include "ChannelAllocator.h"
#include "LogText.h"
#include "NetworkInterfaceDetection.h"
#include "StreamAddress.h"
#include "StreamSetup.h"
#include "../Driver/SDPParser.h"
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <set>
#include <utility>

namespace AES67 {

namespace {

using Control::Refusal;
namespace Code = Control::RefusalCode;
using Direction = ChannelAllocator::Direction;

constexpr size_t kMaxShownName = 128;
constexpr size_t kMaxShownProblem = 256;  // of the parser's, which quotes the SDP

std::string shownName(const SavedStreamEntry& entry) {
    const std::string name = entry.config ? entry.config->sdp.sessionName : rawText(entry.raw, "sdp", "sessionName");
    return name.empty() ? "a stream without a name" : "\"" + forUser(name, kMaxShownName) + "\"";
}

/// The address in its usual form. macOS reads "239.069.1.1" as 239.69.1.1, and
/// the streams' addresses are compared as text. `text` itself if it is no address.
std::string plainAddress(const std::string& text) {
    const auto address = parseStreamAddress(text);
    return address ? Setup::addressText(*address) : text;
}

/// "Input 3", "Inputs 1 to 8"
std::string channelsText(Direction direction, size_t first, size_t count) {
    const std::string kind = direction == Direction::Transmit ? "Output" : "Input";
    if (count == 1) return kind + " " + std::to_string(first + 1);
    return kind + "s " + std::to_string(first + 1) + " to " + std::to_string(first + count);
}

struct Place {
    uint16_t first{0};
    std::optional<Refusal> refusal;
};

/// Where `count` channels go: from `wanted`, or in the first gap they fit in.
/// The channels that `own` holds, the entry that moves or is replaced, are free.
Place placeFor(const std::vector<SavedStreamEntry>& existing, Direction direction, uint16_t count,
               std::optional<uint16_t> wanted, const SavedStreamEntry* own = nullptr) {
    constexpr size_t kAll = StreamChannelMapper::kMaxDeviceChannels;
    std::vector<const SavedStreamEntry*> holders(kAll, nullptr);
    for (const auto& entry : existing) {
        const auto held = keptDirection(entry) == direction ? keptMapping(entry) : std::nullopt;
        if (!held) continue;
        const size_t end = std::min(kAll, size_t{held->deviceChannelStart} + held->deviceChannelCount);
        for (size_t channel = held->deviceChannelStart; channel < end; ++channel) {
            if (!holders[channel]) holders[channel] = &entry;
        }
    }
    const auto isFree = [own](const SavedStreamEntry* holder) { return !holder || holder == own; };
    const std::string kind = direction == Direction::Transmit ? "outputs" : "inputs";
    if (wanted) {
        const size_t end = size_t{*wanted} + count;
        if (end > kAll) {
            return {0, Refusal{Code::kChannels, channelsText(direction, *wanted, count) + " aren't all there: the device has " +
                                                    std::to_string(kAll) + " " + kind}};
        }
        for (size_t channel = *wanted; channel < end; ++channel) {
            const SavedStreamEntry* const holder = holders[channel];
            if (isFree(holder)) continue;
            const ChannelMapping held = *keptMapping(*holder);
            return {0, Refusal{Code::kChannels,
                               channelsText(direction, held.deviceChannelStart, held.deviceChannelCount) +
                                   (held.deviceChannelCount == 1 ? " is" : " are") + " in use by " + shownName(*holder)}};
        }
        return {*wanted, std::nullopt};
    }
    size_t run = 0;
    for (size_t channel = 0; channel < kAll; ++channel) {
        run = isFree(holders[channel]) ? run + 1 : 0;
        if (run == count) return {static_cast<uint16_t>(channel + 1 - run), std::nullopt};
    }
    const auto free = static_cast<size_t>(std::count_if(holders.begin(), holders.end(), isFree));
    return {0, Refusal{Code::kChannels, "The stream needs " + std::to_string(count) + " " + kind + " in a row, and " +
                                            (free < count ? "only " + std::to_string(free) + " are free"
                                                          : "the free ones aren't next to each other")}};
}

/// Why a new stream can't be at this address and port, if a stream there is in
/// its way. A send stream and a receive stream can share them, unless `eitherWay`.
/// `replaced` isn't in the way.
std::optional<Refusal> takenBy(const std::vector<SavedStreamEntry>& existing, Direction direction,
                               const std::string& group, uint16_t port, bool eitherWay = false,
                               const SavedStreamEntry* replaced = nullptr) {
    const bool receives = direction == Direction::Receive;
    for (const auto& entry : existing) {
        if (&entry == replaced) continue;
        const bool sameWay = keptDirection(entry) == direction;
        if ((!sameWay && !eitherWay) || Setup::portOf(entry) != std::optional<uint64_t>(port)) continue;
        const std::string other = plainAddress(Setup::groupOf(entry));
        if (other == group) {
            return Refusal{Code::kExists, group + ":" + std::to_string(port) + " already has the " +
                                              (keptDirection(entry) == Direction::Receive ? "receive" : "send") +
                                              " stream " + shownName(entry)};
        }
        // One socket gets all unicast packets of a port (StreamManager::validateUniqueGroup())
        if (receives && sameWay && (isUnicastAddress(group) || isUnicastAddress(other))) {
            return Refusal{Code::kExists, "Port " + std::to_string(port) + " is in use by " + shownName(entry) +
                                              ", and a unicast stream needs one of its own"};
        }
    }
    return std::nullopt;
}

std::optional<Refusal> otherRate(uint32_t streamRate, uint32_t deviceRate) {
    if (streamRate == deviceRate) return std::nullopt;
    return Refusal{Code::kRate, "The stream is " + Setup::rateText(streamRate) + ", and the device runs at " +
                                    Setup::rateText(deviceRate)};
}

Refusal noInterface(const std::string& setting) {
    if (NetworkInterfaceDetection::isAuto(setting)) {
        return {Code::kInterface, "This Mac has no network interface with an IPv4 address for the stream"};
    }
    return {Code::kInterface, "The network interface " + forUser(setting, kMaxShownName) + " isn't there or has no IPv4 address"};
}

/// Why the receive stream in `old` can't have the description `sdp` in its place.
std::optional<Refusal> whyNotReplace(const SavedStreamEntry& old, const SDPSession& sdp) {
    const std::string cannot = shownName(old) + " can't be replaced: ";
    if (keptDirection(old) != Direction::Receive) return Refusal{Code::kStream, cannot + "it is a send stream"};
    if (!old.config) return Refusal{Code::kStream, cannot + "its entry in streams.json can't be read"};
    const std::string group = plainAddress(old.config->sdp.connectionAddress);
    if (group == sdp.connectionAddress && old.config->sdp.port == sdp.port) return std::nullopt;
    return Refusal{Code::kStream, "The SDP is for " + sdp.connectionAddress + ":" + std::to_string(sdp.port) + ", and " +
                                      shownName(old) + " is on " + forUser(group, kMaxShownName) + ":" +
                                      std::to_string(old.config->sdp.port)};
}

/// `old` with the description and the channels of `added`, on the interface `setting`.
PersistedStreamConfig inPlaceOf(PersistedStreamConfig old, const PersistedStreamConfig& added,
                                const std::string& setting, const Setup::InterfaceOf& interfaceOf) {
    old.sdp.connectionAddress = added.sdp.connectionAddress;  // the same one, perhaps in another form
    PersistedStreamConfig stream = old;
    stream.sdp = added.sdp;
    stream.mapping = added.mapping;
    stream.mapping.streamID = old.mapping.streamID;
    stream.networkInterface = setting;
    stream.modifiedTimestamp = added.modifiedTimestamp;
    return Setup::withSavedFields(std::move(stream), {{std::move(old), {}}}, interfaceOf);
}

using Plan = std::variant<std::vector<PersistedStreamConfig>, Refusal>;

Plan planReceive(const Control::AddRequest& request, const Control::NewReceive& stream,
                 const std::vector<SavedStreamEntry>& existing, const AddSite& site) {
    const SavedStreamEntry* const old = stream.replaced ? entryWith(existing, *stream.replaced) : nullptr;
    if (stream.replaced && !old) return noStreamWith(*stream.replaced);
    std::string problem;
    auto sdp = SDPParser::parseString(stream.sdp, &problem);
    if (!sdp) return Refusal{Code::kStream, "The SDP can't be used: " + forUser(problem, kMaxShownProblem)};
    const auto address = parseStreamAddress(sdp->connectionAddress);
    if (!address || (!IN_MULTICAST(*address) && !isUnicastHostAddress(*address))) {
        return Refusal{Code::kStream, "The driver can't receive a stream at the address " +
                                          forUser(sdp->connectionAddress, kMaxShownName)};
    }
    sdp->connectionAddress = plainAddress(sdp->connectionAddress);
    if (old) {
        if (auto refusal = whyNotReplace(*old, *sdp)) return *refusal;
    }
    const std::string setting =
        old && request.networkInterface.empty() ? old->config->networkInterface : request.networkInterface;
    if (site.addressFor(setting, sdp->connectionAddress).empty()) return noInterface(setting);
    if (auto refusal = otherRate(sdp->sampleRate, site.deviceRate)) return *refusal;
    if (auto refusal = takenBy(existing, Direction::Receive, sdp->connectionAddress, sdp->port, false, old)) {
        return *refusal;
    }
    const auto placeAt = [&](std::optional<uint16_t> first) {
        return placeFor(existing, Direction::Receive, sdp->numChannels, first, old);
    };
    Place place = placeAt(request.firstDeviceChannel || !old ? request.firstDeviceChannel
                                                             : std::make_optional(old->config->mapping.deviceChannelStart));
    if (place.refusal && old && !request.firstDeviceChannel) place = placeAt(std::nullopt);
    if (place.refusal) return *place.refusal;
    auto config = Setup::buildReceive(*sdp, setting.empty() ? "auto" : setting, place.first, &problem);
    if (!config) return Refusal{Code::kStream, "The stream can't be added: " + forUser(problem, kMaxShownProblem)};
    if (old) config = inPlaceOf(*old->config, *config, setting, site.interfaceOf);
    return std::vector<PersistedStreamConfig>{std::move(*config)};
}

Plan planSend(const Control::AddRequest& request, const Control::NewSend& stream,
              const std::vector<SavedStreamEntry>& existing, const AddSite& site) {
    if (auto refusal = otherRate(stream.sampleRate.value_or(site.deviceRate), site.deviceRate)) return *refusal;
    const Place place = placeFor(existing, Direction::Transmit, stream.channels, request.firstDeviceChannel);
    if (place.refusal) return *place.refusal;

    constexpr uint32_t kPart = Setup::kMaxStreamChannels;
    Setup::StreamRequest whole;
    whole.direction = Setup::Direction::Send;
    whole.group = stream.group ? plainAddress(*stream.group)
                               : freeSendGroup(existing, (stream.channels + kPart - 1) / kPart,
                                               site.addressFor(request.networkInterface, ""));
    if (whole.group.empty()) return Refusal{Code::kExists, "No multicast address is free for the stream"};
    const std::string interfaceAddress = site.addressFor(request.networkInterface, whole.group);
    if (interfaceAddress.empty()) return noInterface(request.networkInterface);
    whole.port = stream.port;
    whole.channels = stream.channels;
    whole.firstDeviceChannel = place.first;
    whole.networkInterface = request.networkInterface;
    whole.name = stream.name;
    whole.ttl = stream.ttl;
    whole.sampleRate = site.deviceRate;
    whole.packetTimeMs = stream.packetTimeMs.value_or(standardPacketTimeMs(site.deviceRate));

    std::string problem;
    const auto parts = Setup::sendParts(whole, &problem);
    if (!parts) return Refusal{Code::kStream, "The stream can't be added: " + forUser(problem, kMaxShownProblem)};
    for (const auto& part : *parts) {
        // Nobody chose the later parts' addresses, so they don't go where this Mac receives either
        const bool eitherWay = &part != &parts->front();
        if (auto refusal = takenBy(existing, Direction::Transmit, part.group, part.port, eitherWay)) return *refusal;
    }
    // Nothing is replaced, so the new ones are at the end
    const auto all = Setup::addSendStream(existing, whole, interfaceAddress, &problem);
    if (!all) return Refusal{Code::kStream, "The stream can't be added: " + forUser(problem, kMaxShownProblem)};
    std::vector<PersistedStreamConfig> added;
    std::transform(all->end() - static_cast<std::ptrdiff_t>(parts->size()), all->end(), std::back_inserter(added),
                   [](const SavedStreamEntry& entry) { return *entry.config; });
    return added;
}

} // namespace

std::string freeSendGroup(const std::vector<SavedStreamEntry>& existing, uint32_t count,
                          const std::string& interfaceAddress) {
    constexpr uint32_t kRange = (239u << 24) | (69u << 16);
    constexpr uint32_t kLast = 254;  // not 0 or 255, which some equipment doesn't take
    std::set<uint32_t> taken;
    for (const auto& entry : existing) {
        if (const auto address = parseStreamAddress(Setup::groupOf(entry))) taken.insert(*address);
    }
    const uint32_t start = parseStreamAddress(interfaceAddress).value_or(0) & 0xFFu;
    for (uint32_t i = 0; i <= 0xFFu; ++i) {
        const uint32_t base = kRange | (((start + i) & 0xFFu) << 8);
        uint32_t run = 0;
        for (uint32_t last = 1; last <= kLast; ++last) {
            run = taken.count(base | last) ? 0 : run + 1;
            if (run == count) return Setup::addressText(base | (last + 1 - count));
        }
    }
    return "";
}

const SavedStreamEntry* entryWith(const std::vector<SavedStreamEntry>& existing, const StreamID& id) {
    const auto found = std::find_if(existing.begin(), existing.end(),
                                    [&id](const SavedStreamEntry& entry) { return savedStreamID(entry) == id; });
    return found == existing.end() ? nullptr : &*found;
}

Control::Refusal noStreamWith(const StreamID& id) {
    return {Code::kNotFound, "There is no stream with the ID " + id.toString()};
}

std::optional<Control::Refusal> whyNotMove(const std::vector<SavedStreamEntry>& existing, const SavedStreamEntry& moved,
                                           uint16_t firstDeviceChannel) {
    if (!moved.config) {
        return Refusal{Code::kStream, shownName(moved) + " can't be moved: its entry in streams.json can't be read"};
    }
    return placeFor(existing, keptDirection(moved), moved.config->sdp.numChannels, firstDeviceChannel, &moved).refusal;
}

std::variant<std::vector<PersistedStreamConfig>, Control::Refusal> planStreams(
    const Control::AddRequest& request, const std::vector<SavedStreamEntry>& existing, const AddSite& site) {
    if (const auto* const send = std::get_if<Control::NewSend>(&request.stream)) {
        return planSend(request, *send, existing, site);
    }
    return planReceive(request, std::get<Control::NewReceive>(request.stream), existing, site);
}

} // namespace AES67
