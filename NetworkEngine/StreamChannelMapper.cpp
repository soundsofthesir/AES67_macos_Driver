//
// StreamChannelMapper.cpp
// AES67 macOS Driver - Build #2
// CRITICAL: Stream-to-Channel mapping with validation and persistence
//

#include "StreamChannelMapper.h"
#include <algorithm>

namespace AES67 {

// ============================================================================
// ChannelMapping Implementation
// ============================================================================

bool ChannelMapping::isValid() const {
    return getValidationError().empty();  // Empty error = valid
}

std::string ChannelMapping::getValidationError() const {
    if (streamID.isNull()) {
        return "Stream ID is null";
    }

    if (streamChannelCount == 0) {
        return "Stream channel count must be non-zero";
    }

    if (deviceChannelCount == 0) {
        return "Device channel count must be non-zero";
    }

    if (deviceChannelStart >= StreamChannelMapper::kMaxDeviceChannels) {
        return "Device channel start out of range (0-" +
               std::to_string(StreamChannelMapper::kMaxDeviceChannels - 1) + ")";
    }

    if (deviceChannelStart + deviceChannelCount > StreamChannelMapper::kMaxDeviceChannels) {
        return "Device channel range exceeds maximum (" +
               std::to_string(StreamChannelMapper::kMaxDeviceChannels) + " channels)";
    }

    return "";  // Valid
}

bool ChannelMapping::containsDeviceChannel(int deviceCh) const {
    return deviceCh >= deviceChannelStart &&
           deviceCh < (deviceChannelStart + deviceChannelCount);
}

// ============================================================================
// StreamChannelMapper Implementation
// ============================================================================

StreamChannelMapper::StreamChannelMapper() {
    // Initialize all device channels as unassigned
    for (auto& owner : deviceChannelOwners_) {
        owner = StreamID::null();
    }
}

StreamChannelMapper::~StreamChannelMapper() = default;

bool StreamChannelMapper::addMapping(const ChannelMapping& mapping) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Validate mapping
    std::string error;
    if (!validateMapping(mapping, &error)) {
        return false;
    }

    // Check for overlaps
    if (isOverlapWithStream(mapping, StreamID::null())) {
        return false;
    }

    // Add mapping
    mappings_[mapping.streamID] = mapping;
    updateDeviceChannelOwners(mapping);

    return true;
}

bool StreamChannelMapper::removeMapping(const StreamID& streamID) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = mappings_.find(streamID);
    if (it == mappings_.end()) {
        return false;
    }

    clearDeviceChannelOwners(streamID);
    mappings_.erase(it);

    return true;
}

bool StreamChannelMapper::updateMapping(const ChannelMapping& mapping) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Validate mapping
    std::string error;
    if (!validateMapping(mapping, &error)) {
        return false;
    }

    // Check for overlaps (excluding this stream)
    if (isOverlapWithStream(mapping, mapping.streamID)) {
        return false;
    }

    // Remove old mapping
    clearDeviceChannelOwners(mapping.streamID);

    // Add new mapping
    mappings_[mapping.streamID] = mapping;
    updateDeviceChannelOwners(mapping);

    return true;
}

std::optional<ChannelMapping> StreamChannelMapper::getMapping(const StreamID& streamID) const {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = mappings_.find(streamID);
    if (it == mappings_.end()) {
        return std::nullopt;
    }

    return it->second;
}

std::vector<ChannelMapping> StreamChannelMapper::getAllMappings() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<ChannelMapping> result;
    result.reserve(mappings_.size());

    for (const auto& [id, mapping] : mappings_) {
        result.push_back(mapping);
    }

    return result;
}

void StreamChannelMapper::clearAll() {
    std::lock_guard<std::mutex> lock(mutex_);

    mappings_.clear();
    for (auto& owner : deviceChannelOwners_) {
        owner = StreamID::null();
    }
}

std::optional<ChannelMapping> StreamChannelMapper::createDefaultMapping(const SDPSession& sdp) {
    return createDefaultMapping(
        StreamID::generate(),
        sdp.sessionName,
        sdp.numChannels
    );
}

std::optional<ChannelMapping> StreamChannelMapper::createDefaultMapping(
    const StreamID& streamID,
    const std::string& streamName,
    uint16_t numChannels
) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Find first available contiguous block
    auto blockStart = findContiguousBlock(numChannels);
    if (!blockStart) {
        return std::nullopt;  // No space available
    }

    ChannelMapping mapping;
    mapping.streamID = streamID;
    mapping.streamName = streamName;
    mapping.streamChannelCount = numChannels;
    mapping.deviceChannelStart = *blockStart;
    mapping.deviceChannelCount = numChannels;

    return mapping;
}

bool StreamChannelMapper::validateMapping(const ChannelMapping& mapping, std::string* errorOut) const {
    std::string error = mapping.getValidationError();

    if (!error.empty()) {
        if (errorOut) {
            *errorOut = error;
        }
        return false;
    }

    return true;
}

std::vector<int> StreamChannelMapper::getUnassignedDeviceChannels() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<int> unassigned;
    for (size_t i = 0; i < kMaxDeviceChannels; i++) {
        if (deviceChannelOwners_[i].isNull()) {
            unassigned.push_back(static_cast<int>(i));
        }
    }

    return unassigned;
}

size_t StreamChannelMapper::getAvailableChannelCount() const {
    return getUnassignedDeviceChannels().size();
}

size_t StreamChannelMapper::getUsedChannelCount() const {
    return kMaxDeviceChannels - getAvailableChannelCount();
}

bool StreamChannelMapper::isChannelAssigned(int deviceCh) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (deviceCh < 0 || deviceCh >= static_cast<int>(kMaxDeviceChannels)) {
        return false;
    }

    return !deviceChannelOwners_[deviceCh].isNull();
}

std::optional<int> StreamChannelMapper::findContiguousBlock(size_t numChannels) const {
    // Note: Caller must hold lock

    int consecutiveCount = 0;
    int blockStart = -1;

    for (size_t i = 0; i < kMaxDeviceChannels; i++) {
        if (deviceChannelOwners_[i].isNull()) {
            if (blockStart == -1) {
                blockStart = static_cast<int>(i);
            }
            consecutiveCount++;

            if (consecutiveCount >= static_cast<int>(numChannels)) {
                return blockStart;
            }
        } else {
            blockStart = -1;
            consecutiveCount = 0;
        }
    }

    return std::nullopt;  // No block found
}

void StreamChannelMapper::updateDeviceChannelOwners(const ChannelMapping& mapping) {
    // Note: Caller must hold lock

    for (uint16_t i = 0; i < mapping.deviceChannelCount; i++) {
        int deviceCh = mapping.deviceChannelStart + i;
        deviceChannelOwners_[deviceCh] = mapping.streamID;
    }
}

void StreamChannelMapper::clearDeviceChannelOwners(const StreamID& streamID) {
    // Note: Caller must hold lock

    for (auto& owner : deviceChannelOwners_) {
        if (owner == streamID) {
            owner = StreamID::null();
        }
    }
}

bool StreamChannelMapper::isRangeValid(uint16_t start, uint16_t count) const {
    return start < kMaxDeviceChannels &&
           (start + count) <= kMaxDeviceChannels;
}

bool StreamChannelMapper::isOverlapWithStream(const ChannelMapping& mapping, const StreamID& excludeStream) const {
    // Note: Caller must hold lock

    for (uint16_t i = 0; i < mapping.deviceChannelCount; i++) {
        int deviceCh = mapping.deviceChannelStart + i;
        const StreamID& owner = deviceChannelOwners_[deviceCh];

        if (!owner.isNull() && owner != excludeStream) {
            return true;  // Overlap detected
        }
    }

    return false;
}

} // namespace AES67
