//
// ChannelAllocator.cpp
// AES67 macOS Driver
// Which device channels each stream holds: the running ones, and the saved
// ones that aren't running
//

#include "ChannelAllocator.h"
#include "RTP/StartFailure.h"
#include <algorithm>

namespace AES67 {

std::string rawText(const JsonValue& raw, const char* object, const char* key) {
    const JsonValue* parent = raw.find(object);
    const JsonValue* value = parent ? parent->find(key) : nullptr;
    const std::string* text = value ? value->asString() : nullptr;
    return text ? *text : std::string();
}

StreamID savedStreamID(const SavedStreamEntry& entry) {
    if (entry.config) return entry.config->mapping.streamID;
    return StreamID(rawText(entry.raw, "mapping", "streamID"));
}

ChannelMapping wholeStreamMapping(ChannelMapping mapping, uint16_t numChannels) {
    mapping.streamChannelCount = numChannels;
    mapping.deviceChannelCount = numChannels;
    return mapping;
}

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

ChannelAllocator::Direction keptDirection(const SavedStreamEntry& entry) {
    if (entry.config) return ChannelAllocator::directionOf(entry.config->sdp);
    SDPSession sdp;
    const std::string direction = rawText(entry.raw, "sdp", "direction");
    if (!direction.empty()) sdp.direction = direction;
    return ChannelAllocator::directionOf(sdp);
}

ChannelAllocator::Direction ChannelAllocator::directionOf(const SDPSession& sdp) {
    return (sdp.direction == "sendonly" || sdp.direction == "sendrecv") ? Direction::Transmit : Direction::Receive;
}

bool ChannelAllocator::addMapping(Direction direction, const ChannelMapping& mapping) {
    return mapperFor(direction).addMapping(mapping);
}

bool ChannelAllocator::removeMapping(Direction direction, const StreamID& id) {
    return mapperFor(direction).removeMapping(id);
}

ChannelAllocator::MoveResult ChannelAllocator::moveMapping(Direction direction, const ChannelMapping& previous,
                                                           const ChannelMapping& next,
                                                           const std::function<bool(const ChannelMapping&)>& routeTo) {
    StreamChannelMapper& mapper = mapperFor(direction);
    if (!mapper.updateMapping(next)) return MoveResult::Refused;
    if (routeTo(next)) return MoveResult::Moved;

    // Nothing has taken the old channels while the caller holds the lock: put the stream back on them (#70)
    mapper.updateMapping(previous);
    return routeTo(previous) ? MoveResult::Restored : MoveResult::NotRestored;
}

std::optional<ChannelMapping> ChannelAllocator::createDefaultMapping(Direction direction, const SDPSession& sdp) {
    return mapperFor(direction).createDefaultMapping(sdp);
}

std::vector<ChannelMapping> ChannelAllocator::getAllMappings(Direction direction) const {
    return mapperFor(direction).getAllMappings();
}

size_t ChannelAllocator::getAvailableChannelCount(Direction direction) const {
    return mapperFor(direction).getAvailableChannelCount();
}

bool ChannelAllocator::validateChannelAvailability(uint16_t numChannels, Direction direction,
                                                   std::string* errorOut) const {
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

std::string ChannelAllocator::mappingProblem(Direction direction, const ChannelMapping& mapping) const {
    const char* side = direction == Direction::Transmit ? "output" : "input";
    if (const std::string error = mapping.getValidationError(); !error.empty()) return error;
    const auto channels = [side](size_t first, size_t end) {
        return std::string(side) + " " + StartFailure::channelText(first, end - first);
    };
    const size_t first = mapping.deviceChannelStart;
    const size_t end = first + mapping.deviceChannelCount;
    for (const auto& other : mapperFor(direction).getAllMappings()) {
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

void ChannelAllocator::releaseKeptChannels(KeptStream& kept) {
    if (!kept.channelsReserved) return;
    mapperFor(keptDirection(kept.entry)).removeMapping(savedStreamID(kept.entry));
    kept.channelsReserved = false;
}

void ChannelAllocator::reserveKeptChannels(std::vector<KeptStream>& keptEntries) {
    // In file order, so of two saved streams on the same channels the
    // earlier one holds them
    for (auto& kept : keptEntries) {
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

} // namespace AES67
