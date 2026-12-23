//
// StreamManagerReload.cpp
// AES67 macOS Driver
// Reading streams.json again while its streams run (#27)
//

#include "StreamManager.h"
#include "../Driver/DebugLog.h"
#include <map>
#include <set>
#include <utility>
#include <vector>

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
    config.sdp.sessionVersionText.clear();
    config.mapping = wholeStreamMapping(config.mapping, config.sdp.numChannels);
    config.mapping.streamName.clear();  // the name in use is the one in the SDP
    return StreamConfigManager::configToJSON(config).dump(0);
}

} // namespace

bool StreamManager::isUnchanged(const ManagedStream& managed, const PersistedStreamConfig& config) {
    return comparable(persistedConfig(managed)) == comparable(config);
}

void StreamManager::countNotLoaded(size_t& notLoaded, size_t& unreadable) const {
    // NOTE: Caller must hold streamsMutex_ lock
    for (const auto& kept : keptEntries_) {
        if (!kept.entry.config) ++unreadable;
        if (!kept.entry.config || kept.entry.config->enabled) ++notLoaded;
    }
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

    // Between two streams the lock is free for a moment, as in
    // onInterfaceChanged(): StartIO and the rest wait for one stream at most.
    // Until the end no save may write a list that is only half loaded, and the
    // device's rate stays if streams held it before. The file is let go first,
    // as ~StreamsEditLock() may need it
    struct WholeReload {
        WholeReload(StreamManager& m, std::unique_lock<std::mutex> f) : manager(m), file(std::move(f)) {
            manager.reloading_ = true;
        }
        ~WholeReload() { manager.reloading_ = manager.loadingSavedStreams_ = false; }
        WholeReload(const WholeReload&) = delete;
        WholeReload& operator=(const WholeReload&) = delete;
        StreamManager& manager;
        const std::unique_lock<std::mutex> file;
    } whole(*this, std::move(file));

    // The old ones: a rate change meanwhile must not load one of them
    dropKeptStreams();

    // The first entry with an ID is the one that a load takes
    std::map<StreamID, SavedStreamEntry*> wanted;
    for (auto& entry : saved->entries) {
        if (entry.config && entry.config->enabled) wanted.emplace(entry.config->mapping.streamID, &entry);
    }
    std::vector<StreamID> stopping;
    std::set<const SavedStreamEntry*> unchanged;
    for (auto& [id, managed] : streams_) {
        const auto entry = wanted.find(id);
        if (entry != wanted.end() && isUnchanged(managed, *entry->second->config)) {
            managed.saved = *entry->second->config;
            unchanged.insert(entry->second);
            wanted.erase(entry);
        } else {
            stopping.push_back(id);
        }
    }
    result.kept = unchanged.size();

    // Everything that goes stops first, so that what comes finds its channels and ports free
    for (const StreamID& id : stopping) {
        lock.letOthersIn();
        const auto stream = streams_.find(id);
        if (stream == streams_.end()) continue;  // removed meanwhile
        stopAndErase(stream);
        ++result.stopped;
    }

    LoadCounts counts;
    for (auto& entry : saved->entries) {
        if (unchanged.count(&entry) != 0) continue;
        if (entry.config && entry.config->enabled) lock.letOthersIn();
        // As at a load, entries earlier in the file must not stop later ones.
        // Each time, as an edit meanwhile reserves their channels again
        for (auto& kept : keptEntries_) channels_.releaseKeptChannels(kept);
        loadingSavedStreams_ = true;
        loadEntry(std::move(entry), counts);
        loadingSavedStreams_ = false;
    }
    reserveChannelsOfKept();

    // Not from `counts`: a rate change meanwhile can have loaded one too
    for (const auto& [id, entry] : wanted) result.started += streams_.count(id);
    countNotLoaded(result.notLoaded, result.unreadable);
    AES67_NOTICEF("Reloaded streams.json: %zu streams unchanged, %zu stopped, %zu started, %zu not loaded, of which "
                  "%zu can't be read", result.kept, result.stopped, result.started, result.notLoaded,
                  result.unreadable);
    return result;
}

} // namespace AES67
