/// @file DriverChange.cpp
/// @brief The driver's own commands for a change to streams.json.

#include "DriverChange.h"
#include "../../Driver/SDPParser.h"
#include "../../NetworkEngine/ChannelAllocator.h"
#include "../../NetworkEngine/Control/ChangeRequests.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <map>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

using Entries = std::vector<SavedStreamEntry>;

/// The entries of `all` that aren't in `others`, as they are written.
std::vector<const SavedStreamEntry*> notIn(const Entries& all, const Entries& others) {
    std::map<std::string, int> known;
    for (const auto& entry : others) ++known[entry.raw.dump(0)];
    std::vector<const SavedStreamEntry*> result;
    for (const auto& entry : all) {
        if (known[entry.raw.dump(0)]-- <= 0) result.push_back(&entry);
    }
    return result;
}

/// What the driver has to save of a stream, without what is new each time.
std::string fixedPart(PersistedStreamConfig config) {
    config.createdTimestamp = config.modifiedTimestamp = 0;
    config.mapping.streamID = StreamID::null();
    config.sdp.sessionID = config.sdp.sessionVersion = 0;
    config.sdp.originAddress.clear();
    return StreamConfigManager::configToJSON(config).dump(0);
}

/// The SDP that makes the driver save `config`, or nullopt if none does.
std::optional<std::string> sdpFor(const PersistedStreamConfig& config) {
    SDPSession sdp = config.sdp;
    // A stream added by its group has none, and an SDP must
    if (sdp.originAddress.empty()) sdp.originAddress = "0.0.0.0";
    const std::string text = SDPParser::generate(sdp);
    const auto read = SDPParser::parseString(text);
    const auto saved = read ? Setup::buildReceive(*read, config.networkInterface, config.mapping.deviceChannelStart,
                                                  nullptr)
                            : std::nullopt;
    if (!saved || fixedPart(*saved) != fixedPart(config)) return std::nullopt;
    return text;
}

std::optional<DriverCommand> addCommand(const SavedStreamEntry& entry, uint64_t revision) {
    if (!entry.config) return std::nullopt;
    const PersistedStreamConfig& config = *entry.config;
    const SDPSession& sdp = config.sdp;
    Control::AddRequest request;
    request.revision = revision;
    request.networkInterface = config.networkInterface;
    request.firstDeviceChannel = config.mapping.deviceChannelStart;
    if (Setup::directionOf(entry) == Setup::Direction::Send) {
        request.stream = Control::NewSend{sdp.sessionName, sdp.numChannels, sdp.connectionAddress, sdp.port,
                                          sdp.ptime, sdp.sampleRate, sdp.ttl};
    } else {
        auto text = sdpFor(config);
        if (!text) return std::nullopt;
        request.stream = Control::NewReceive{std::move(*text)};
    }
    return DriverCommand{Control::kAddCommand, Control::toJSON(request)};
}

std::optional<DriverCommand> removeCommand(const std::vector<const SavedStreamEntry*>& removed, const Entries& before,
                                           uint64_t revision) {
    Control::RemoveRequest request;
    request.revision = revision;
    for (const SavedStreamEntry* entry : removed) {
        const StreamID id = savedStreamID(*entry);
        const auto withID = std::count_if(before.begin(), before.end(),
                                          [&id](const SavedStreamEntry& other) { return savedStreamID(other) == id; });
        if (id.isNull() || withID != 1) return std::nullopt;
        request.streams.push_back(id);
    }
    return DriverCommand{Control::kRemoveCommand, Control::toJSON(request)};
}

}  // namespace

std::optional<uint64_t> listRevision(const ReloadSources& sources) {
    const PropertyText info = sources.read(Control::kInfoPropertySelector);
    if (!whyNoCommand(info, Control::kAddCommand).empty() || !whyNoCommand(info, Control::kRemoveCommand).empty()) {
        return std::nullopt;
    }
    const PropertyText list = sources.read(Control::kStreamsPropertySelector);
    const auto json = list.state == PropertyText::State::Read ? JsonValue::parse(list.text) : std::nullopt;
    const JsonValue* const revision = json ? json->find("revision") : nullptr;
    return revision ? revision->asUInt64() : std::nullopt;
}

std::optional<DriverCommand> commandFor(const Entries& before, const Entries& after, uint64_t revision) {
    const auto added = notIn(after, before);
    const auto removed = notIn(before, after);
    if (added.size() == 1 && removed.empty()) return addCommand(*added.front(), revision);
    if (added.empty() && !removed.empty()) return removeCommand(removed, before, revision);
    return std::nullopt;
}

}  // namespace Ctl
}  // namespace AES67
