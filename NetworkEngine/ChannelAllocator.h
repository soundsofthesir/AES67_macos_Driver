//
// ChannelAllocator.h
// AES67 macOS Driver
// Which device channels each stream holds: the running ones, and the saved
// ones that aren't running
//

#pragma once

#include "SilenceNotices.h"
#include "StreamChannelMapper.h"
#include "StreamConfig.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {

/// A saved entry not loaded, and whether its channels are held in its
/// direction's mapper (under its saved ID)
struct KeptStream {
    SavedStreamEntry entry;
    bool channelsReserved{false};
    std::string reason;  // why it didn't load, if that was tried
    ReasonLog reasonLog{};
};

/// The device channels of a StreamManager's streams, one StreamChannelMapper
/// for each direction. Running streams come first; a saved stream that isn't
/// running holds its channels while no other stream does.
///
/// It doesn't lock: StreamManager's streamsMutex_ guards it, because a change
/// here goes with one to the streams or the kept entries. Hold it from
/// createDefaultMapping(), which reserves nothing, to addMapping().
class ChannelAllocator {
public:
    /// Receive streams map to the device's input channels and transmit streams
    /// to its output channels: separate sets of 128, allocated independently.
    enum class Direction { Receive, Transmit };

    /// Transmit for SDPs saying sendonly or sendrecv (how TX streams are stored).
    static Direction directionOf(const SDPSession& sdp);

    /// The same as in StreamChannelMapper, for the channels of `direction`.
    bool addMapping(Direction direction, const ChannelMapping& mapping);
    bool removeMapping(Direction direction, const StreamID& id);
    std::optional<ChannelMapping> createDefaultMapping(Direction direction, const SDPSession& sdp);
    std::vector<ChannelMapping> getAllMappings(Direction direction) const;  ///< also those of kept entries
    size_t getAvailableChannelCount(Direction direction) const;

    enum class MoveResult {
        Moved,
        Refused,      ///< the new channels are taken or out of range; `routeTo` wasn't called
        Restored,     ///< `routeTo` failed, and the stream is back on its old channels
        NotRestored,  ///< it failed for the old channels too, which the stream still holds
    };

    /// Moves a stream from the channels of `previous` to those of `next`, which
    /// has the same ID. `routeTo` puts its receiver or transmitter on the
    /// channels it is given, and returns whether that worked.
    MoveResult moveMapping(Direction direction, const ChannelMapping& previous, const ChannelMapping& next,
                           const std::function<bool(const ChannelMapping&)>& routeTo);

    /// Whether `numChannels` are free, in one block or not. If not, `errorOut` says why.
    bool validateChannelAvailability(uint16_t numChannels, Direction direction, std::string* errorOut) const;

    /// Why addMapping() refused `mapping`.
    std::string mappingProblem(Direction direction, const ChannelMapping& mapping) const;

    /// Gives up the channels a kept entry holds, if it holds any.
    void releaseKeptChannels(KeptStream& kept);

    /// Every kept entry whose channels are free takes them.
    void reserveKeptChannels(std::vector<KeptStream>& keptEntries);

private:
    StreamChannelMapper inputMapper_;   // RX streams -> device input channels
    StreamChannelMapper outputMapper_;  // TX streams <- device output channels
    StreamChannelMapper& mapperFor(Direction direction) {
        return direction == Direction::Transmit ? outputMapper_ : inputMapper_;
    }
    const StreamChannelMapper& mapperFor(Direction direction) const {
        return direction == Direction::Transmit ? outputMapper_ : inputMapper_;
    }
};

/// A string member of a member of an entry's raw JSON ("" if absent or not a string).
std::string rawText(const JsonValue& raw, const char* object, const char* key);

/// A saved entry's ID, read from the raw JSON if the entry couldn't be read
/// as a whole (null if it has none).
StreamID savedStreamID(const SavedStreamEntry& entry);

/// `mapping` for a stream of `numChannels` channels, covering all of them:
/// its receiver or transmitter routes every channel, whatever count the
/// caller or the file gives (#69).
ChannelMapping wholeStreamMapping(ChannelMapping mapping, uint16_t numChannels);

/// The channels a saved entry holds while it isn't running: its mapping, or
/// for an entry that couldn't be read as a whole, the ID and channel range
/// read from its raw JSON. nullopt if the range can't be read; the mapper
/// rejects the rest (a null ID, a range past the device).
std::optional<ChannelMapping> keptMapping(const SavedStreamEntry& entry);

/// A saved entry's direction (an unreadable entry's as written, recvonly
/// if it has none, as when it is read whole).
ChannelAllocator::Direction keptDirection(const SavedStreamEntry& entry);

} // namespace AES67
