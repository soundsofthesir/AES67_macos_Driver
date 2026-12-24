//
// StreamManagerChange.cpp
// AES67 macOS Driver
// Adding, replacing, removing and moving streams for a request (#27)
//

#include "StreamManager.h"
#include "LogText.h"
#include "NewStreams.h"
#include "UndoOnExit.h"
#include "../Driver/DebugLog.h"
#include <algorithm>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace AES67 {

namespace {
constexpr size_t kMaxShownName = 128;
constexpr size_t kMaxShownProblem = 512;  // it can have the name of another stream in it

// The planner refuses such an entry already, but the streams weren't locked between the two
Control::Refusal unreadable() {
    return {Control::RefusalCode::kStream, "The stream can't be changed: its entry in streams.json can't be read"};
}
} // namespace

StreamManager::ChangeResult StreamManager::changeStreams(
    const StreamPlan& plan,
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

std::string StreamManager::loadNewStream(const PersistedStreamConfig& config) {
    // NOTE: Caller must hold streamsMutex_ lock, and reserve the kept entries' channels afterwards
    std::string problem;
    if (!loadSavedStream(config, &problem)) return problem.empty() ? "The driver couldn't load the stream" : problem;
    // One that was there before is tried again. A new one is refused, so that who asked hears of it
    const auto stream = streams_.find(config.mapping.streamID);
    problem = stream->second.lifecycle.startFailure();
    if (!problem.empty()) stopAndErase(stream);
    return problem;
}

StreamManager::ChangeResult StreamManager::addStreams(const StreamPlanner& planner) {
    std::vector<PersistedStreamConfig> wanted;
    const auto apply = [&](StreamsEditLock& lock, ChangeResult& result) -> std::optional<Control::Refusal> {
        std::string problem;
        for (const auto& config : wanted) {
            if (!result.added.empty()) lock.letOthersIn();
            problem = loadNewStream(config);
            if (!problem.empty()) break;
            result.added.push_back(config);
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
        return Control::Refusal{Control::RefusalCode::kNotStarted, forUser(problem, kMaxShownProblem)};
    };
    return changeStreams(planInto(wanted, planner), apply);
}

StreamManager::StreamPlan StreamManager::planInto(std::vector<PersistedStreamConfig>& wanted,
                                                  const StreamPlanner& planner) const {
    return [this, &wanted, &planner](const std::vector<SavedStreamEntry>& existing) -> std::optional<Control::Refusal> {
        auto planned = planner(existing, currentDeviceSampleRate_.load());
        if (auto* refusal = std::get_if<Control::Refusal>(&planned)) return std::move(*refusal);
        wanted = std::move(std::get<std::vector<PersistedStreamConfig>>(planned));
        return std::nullopt;
    };
}

StreamManager::ChangeResult StreamManager::replaceStream(const StreamPlanner& planner) {
    std::vector<PersistedStreamConfig> wanted;
    const auto apply = [&](StreamsEditLock&, ChangeResult& result) {
        auto refusal = putInPlace(wanted.front(), result);
        if (refusal) {
            AES67_NOTICEF("A stream was not replaced: %s", refusal->reason.c_str());
        } else {
            result.added = wanted;
        }
        return refusal;
    };
    return changeStreams(planInto(wanted, planner), apply);
}

std::optional<Control::Refusal> StreamManager::putInPlace(const PersistedStreamConfig& config, ChangeResult& result) {
    // NOTE: Caller must hold streamsMutex_ lock, and reserve the kept entries'
    // channels afterwards. It is held from the stop to the end, so nobody can
    // take the address or the channels that the old one may need again
    const StreamID id = config.mapping.streamID;
    const auto kept = findKept(id);
    std::optional<PersistedStreamConfig> before;
    KeptStream notLoaded;
    // On each way out, also if something throws, the list has the stream once.
    // A save would lose it otherwise. Nothing in here allocates
    UndoOnExit listed([&] {
        const bool isLoaded = streams_.count(id) > 0;
        if (before && !isLoaded) {
            channels_.removeMapping(Direction::Receive, id);
            keptEntries_.push_back(std::move(notLoaded));
        } else if (!before && isLoaded) {
            keptEntries_.erase(kept);
        }
    });
    if (const auto stream = streams_.find(id); stream != streams_.end()) {
        PersistedStreamConfig running = persistedConfig(stream->second);
        notLoaded.entry = {running, StreamConfigManager::configToJSON(running)};
        keptEntries_.reserve(keptEntries_.size() + 1);
        before = std::move(running);
        stopAndErase(stream);
    } else if (kept == keptEntries_.end()) {
        return noStreamWith(id);
    } else if (!kept->entry.config) {
        return unreadable();
    } else {
        channels_.releaseKeptChannels(*kept);
        if (!config.enabled) {
            *kept = KeptStream{{config, StreamConfigManager::configToJSON(config)}};
            return std::nullopt;
        }
    }

    // As at a load, a stream that is turned off isn't in the way of the old one.
    // The planner has checked them for the new one
    loadingSavedStreams_ = true;
    UndoOnExit loaded([this] { loadingSavedStreams_ = false; });
    const std::string problem = loadNewStream(config);
    if (problem.empty()) {
        result.stopped = before ? 1 : 0;
        result.started = 1;
        return std::nullopt;
    }

    std::string stillWrong;
    const PersistedStreamConfig& old = before ? *before : *kept->entry.config;
    if (before) {
        if (loadSavedStream(*before, &stillWrong)) {
            stillWrong = streams_.at(id).lifecycle.startFailure();
        } else {
            notLoaded.reason = stillWrong;
        }
    }
    const std::string name = "\"" + forUser(old.sdp.sessionName, kMaxShownName) + "\"";
    return Control::Refusal{Control::RefusalCode::kNotStarted,
                            (stillWrong.empty() ? name + " is as it was before"
                                                : name + " is back, but doesn't run now: " + forUser(stillWrong, kMaxShownProblem)) +
                                ". The new one didn't start: " + forUser(problem, kMaxShownProblem)};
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
        if (!kept->entry.config) return unreadable();
        if (moveKept(kept, firstDeviceChannel)) result.started = 1;
        return std::nullopt;
    };
    return changeStreams(plan, apply);
}

} // namespace AES67
