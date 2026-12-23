//
// StreamManagerChange.cpp
// AES67 macOS Driver
// Adding, removing and moving streams for a request (#27)
//

#include "StreamManager.h"
#include "NewStreams.h"
#include "../Driver/DebugLog.h"
#include <algorithm>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace AES67 {

namespace {

/// The entry with `id`: of two, the first.
const SavedStreamEntry* entryWith(const std::vector<SavedStreamEntry>& entries, const StreamID& id) {
    const auto found = std::find_if(entries.begin(), entries.end(),
                                    [&id](const SavedStreamEntry& entry) { return savedStreamID(entry) == id; });
    return found == entries.end() ? nullptr : &*found;
}

Control::Refusal noStreamWith(const StreamID& id) {
    return {Control::RefusalCode::kNotFound, "There is no stream with the ID " + id.toString()};
}

} // namespace

StreamManager::ChangeResult StreamManager::changeStreams(
    const std::function<std::optional<Control::Refusal>(const std::vector<SavedStreamEntry>&)>& plan,
    const std::function<std::optional<Control::Refusal>(StreamsEditLock&, ChangeResult&)>& apply) {
    ChangeResult result;
    {
        // Held to the end, so no save writes a list that is only half changed
        std::unique_lock<std::mutex> file(fileMutex_);
        savePendingEdits();
        Control::Refusal refusal;
        auto fileLock = streamsFile_.lockToChange(&refusal);
        if (!fileLock) {
            result.refusal = std::move(refusal);
            return result;
        }
        // The planning is done without the streams lock, which StartIO needs too
        std::vector<SavedStreamEntry> existing;
        {
            std::lock_guard<std::mutex> streams(streamsMutex_);
            for (const auto& [id, managed] : streams_) existing.push_back({persistedConfig(managed), {}});
            for (const auto& kept : keptEntries_) existing.push_back(kept.entry);
        }
        result.refusal = plan(existing);
        if (result.refusal) return result;

        StreamsEditLock lock(*this);
        // These two go first, as ~StreamsEditLock() may save another thread's edit
        const std::unique_lock<std::mutex> heldFile(std::move(file));
        std::unique_ptr<ConfigLock> heldFileLock(std::move(fileLock));
        result.refusal = apply(lock, result);
        channels_.reserveKeptChannels(keptEntries_);
        if (result.refusal) return result;
        result.kept = streams_.size() - result.started;
        countNotLoaded(result.notLoaded, result.unreadable);
        if (autoSaveEnabled_) streamsFile_.saveWith(std::move(heldFileLock));
        autoSaveIfEnabled();
    }
    // ~StreamsEditLock() has saved it
    const StreamsFile::SaveResult save = lastSave();
    result.saved = save.status == StreamsFile::SaveResult::Status::Saved;
    if (!result.saved) result.saveProblem = save.problem;
    return result;
}

StreamManager::ChangeResult StreamManager::addStreams(const StreamPlanner& planner) {
    std::vector<PersistedStreamConfig> wanted;
    const auto plan = [&](const std::vector<SavedStreamEntry>& existing) -> std::optional<Control::Refusal> {
        auto planned = planner(existing, currentDeviceSampleRate_.load());
        if (auto* refusal = std::get_if<Control::Refusal>(&planned)) return std::move(*refusal);
        wanted = std::move(std::get<std::vector<PersistedStreamConfig>>(planned));
        return std::nullopt;
    };
    const auto apply = [&](StreamsEditLock& lock, ChangeResult& result) -> std::optional<Control::Refusal> {
        std::string problem;
        for (const auto& config : wanted) {
            if (!result.added.empty()) lock.letOthersIn();
            if (!loadSavedStream(config, &problem)) {
                if (problem.empty()) problem = "The driver couldn't load the stream";
                break;
            }
            result.added.push_back(config);
            // One that was there before is tried again. A new one is refused, so that who asked hears of it
            problem = streams_.at(config.mapping.streamID).lifecycle.startFailure();
            if (!problem.empty()) break;
        }
        if (problem.empty()) {
            result.started = result.added.size();
            return std::nullopt;
        }

        // All or none
        for (const auto& config : result.added) {
            lock.letOthersIn();
            const auto stream = streams_.find(config.mapping.streamID);
            if (stream != streams_.end()) stopAndErase(stream);
        }
        result.added.clear();
        AES67_NOTICEF("A new stream was refused: %s", problem.c_str());
        return Control::Refusal{Control::RefusalCode::kNotStarted, problem};
    };
    return changeStreams(plan, apply);
}

StreamManager::ChangeResult StreamManager::removeStreams(const std::vector<StreamID>& ids) {
    const auto plan = [&](const std::vector<SavedStreamEntry>& existing) -> std::optional<Control::Refusal> {
        for (const StreamID& id : ids) {
            if (!entryWith(existing, id)) return noStreamWith(id);
        }
        return std::nullopt;
    };
    const auto apply = [&](StreamsEditLock& lock, ChangeResult& result) -> std::optional<Control::Refusal> {
        for (const StreamID& id : ids) {
            if (&id != &ids.front()) lock.letOthersIn();
            const bool isLoaded = streams_.count(id) != 0;
            if (eraseStream(id) && isLoaded) ++result.stopped;
        }
        return std::nullopt;
    };
    return changeStreams(plan, apply);
}

StreamManager::ChangeResult StreamManager::moveStream(const StreamID& id, uint16_t firstDeviceChannel) {
    const auto plan = [&](const std::vector<SavedStreamEntry>& existing) -> std::optional<Control::Refusal> {
        const SavedStreamEntry* const entry = entryWith(existing, id);
        return entry ? whyNotMove(existing, *entry, firstDeviceChannel) : noStreamWith(id);
    };
    const auto apply = [&](StreamsEditLock&, ChangeResult& result) -> std::optional<Control::Refusal> {
        if (const auto stream = streams_.find(id); stream != streams_.end()) {
            if (moveLoaded(stream->second, firstDeviceChannel)) return std::nullopt;
            // Another thread changed the streams since the plan
            return Control::Refusal{Control::RefusalCode::kChannels, "The channels can't be used now. Try again"};
        }
        const auto kept = findKept(id);
        if (kept == keptEntries_.end()) return noStreamWith(id);
        if (moveKept(kept, firstDeviceChannel)) result.started = 1;
        return std::nullopt;
    };
    return changeStreams(plan, apply);
}

} // namespace AES67
