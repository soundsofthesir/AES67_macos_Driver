//
// StreamManagerReload.cpp
// AES67 macOS Driver
// Reading streams.json again while its streams run (#27)
//

#include "StreamManager.h"
#include "../Driver/DebugLog.h"
#include <map>
#include <utility>

namespace AES67 {

namespace {

/// `config` as text without what can change while the stream plays on.
std::string comparable(PersistedStreamConfig config) {
    config.enabled = true;
    config.description.clear();
    config.createdTimestamp = 0;
    config.modifiedTimestamp = 0;
    config.otherFields.clear();
    config.otherSdpFields.clear();
    config.otherMappingFields.clear();
    config.sdp.sessionVersion = 0;  // announcing a send stream raises it, and the file has the old one
    config.mapping = wholeStreamMapping(config.mapping, config.sdp.numChannels);
    config.mapping.streamName.clear();  // the name in use is the one in the SDP
    return StreamConfigManager::configToJSON(config).dump(0);
}

} // namespace

bool StreamManager::isUnchanged(const ManagedStream& managed, const PersistedStreamConfig& config) {
    return comparable(persistedConfig(managed)) == comparable(config);
}

StreamManager::ReloadResult StreamManager::reloadSavedStreams() {
    ReloadResult result;

    // As in loadSavedStreams(): the file is read without the streams lock, and
    // again if an edit was made meanwhile
    std::unique_lock<std::mutex> file(fileMutex_);
    std::unique_lock<std::mutex> streams(streamsMutex_, std::defer_lock);
    std::optional<LoadedStreamConfig> saved;
    const bool wasOurs = streamsFile_.isOurs();
    do {
        if (streams.owns_lock()) streams.unlock();
        if (wasOurs) savePendingEdits();
        std::string problem;
        saved = streamsFile_.reload(&problem);
        if (!saved) {
            AES67_NOTICEF("WARNING: streams.json %s: the reload changes nothing", problem.c_str());
            result.problem = "streams.json " + problem;
            return result;
        }
        streams.lock();
    } while (wasOurs && savePending_);
    StreamsEditLock lock(*this, std::move(streams));
    file.unlock();

    // The first entry with an ID is the one that a load takes
    std::map<StreamID, const PersistedStreamConfig*> wanted;
    for (const auto& entry : saved->entries) {
        if (entry.config && entry.config->enabled) wanted.emplace(entry.config->mapping.streamID, &*entry.config);
    }

    // Everything that goes stops first, so that what comes finds its channels and ports free
    for (auto it = streams_.begin(); it != streams_.end();) {
        const auto current = it++;
        const auto entry = wanted.find(current->first);
        if (entry != wanted.end() && isUnchanged(current->second, *entry->second)) {
            current->second.saved = *entry->second;
            ++result.kept;
            continue;
        }
        stopAndErase(current);
        ++result.stopped;
    }

    // Entries earlier in the file must not stop later ones, as at a load
    loadingSavedStreams_ = true;
    dropKeptStreams();
    try {
        result.started = static_cast<size_t>(loadEntries(std::move(saved->entries)).loaded);
    } catch (...) {
        loadingSavedStreams_ = false;
        throw;
    }
    loadingSavedStreams_ = false;

    for (const auto& kept : keptEntries_) {
        if (kept.entry.config && kept.entry.config->enabled) ++result.notLoaded;
    }
    AES67_NOTICEF("Reloaded streams.json: %zu streams unchanged, %zu stopped, %zu started, %zu not loaded",
                  result.kept, result.stopped, result.started, result.notLoaded);
    return result;
}

} // namespace AES67
