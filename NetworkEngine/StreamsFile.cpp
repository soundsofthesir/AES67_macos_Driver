//
// StreamsFile.cpp
// AES67 macOS Driver
// What StreamManager knows about streams.json: what it held, whether it
// may be saved over, and whether the last save worked
//

#include "StreamsFile.h"
#include "ConfigLock.h"
#include "../Driver/DebugLog.h"
#include <exception>
#include <utility>

namespace AES67 {

LoadedStreamConfig StreamsFile::load() {
    LoadedStreamConfig saved = config_.loadConfig();
    notLoaded_ = saved.status != LoadedStreamConfig::Status::Missing &&
                 saved.status != LoadedStreamConfig::Status::Loaded;
    isOurs_ = !notLoaded_;
    heldText_ = std::exchange(saved.text, std::nullopt);
    return saved;
}

bool StreamsFile::save(const std::function<Contents()>& copyStreams) {
    // Failed until the end is reached. Nothing here can throw, so that an
    // exception below never leaves the result of the save before
    lastSave_.status = SaveResult::Status::Failed;
    lastSave_.problem.clear();
    try {
        // From before the file is read until it is replaced (#515). The first
        // save makes the directory; saveConfig() reports it if that fails
        config_.ensureConfigDirectoryExists();
        const ConfigLock lock(config_.getConfigPath(), ConfigLock::kDriverWait);
        if (lock.state() == ConfigLock::State::Busy) {
            AES67_NOTICEF("WARNING: streams are not saved: %s", lock.problem().c_str());
            return saveFailed(lock.problem());
        }
        if (lock.state() == ConfigLock::State::Unavailable) {
            // Not saving would lose the change for certain
            AES67_NOTICEF("WARNING: streams are saved without a lock: %s", lock.problem().c_str());
        }

        if (notLoaded_ && !config_.isFileMissingOrEmpty()) {
            const std::string problem = config_.getConfigPath() + " could not be loaded and may hold others. Fix or "
                                                                  "remove it, then restart Core Audio";
            AES67_NOTICEF("WARNING: streams are not saved, because %s", problem.c_str());
            return saveFailed(problem);
        }

        const Contents contents = copyStreams();
        std::string problem;
        std::string written;
        if (!config_.saveConfig(contents.streams, contents.notLoaded, &problem, &written)) {
            AES67_LOG("StreamManager: Failed to save stream configurations");
            return saveFailed(problem);
        }

        notLoaded_ = false;
        isOurs_ = true;
        heldText_ = std::move(written);
        lastSave_.status = SaveResult::Status::Saved;
        AES67_LOGF("StreamManager: Saved %zu stream configurations to disk", contents.streams.size());
        return true;
    } catch (const std::exception& e) {
        saveFailed(e.what());
        throw;
    }
}

bool StreamsFile::changedSinceUse() const {
    if (!heldText_) return true;
    const auto text = config_.readText();
    return !text || *text != *heldText_;
}

bool StreamsFile::saveFailed(const std::string& problem) {
    lastSave_.problem = problem;
    return false;
}

} // namespace AES67
