//
// StreamsFile.cpp
// AES67 macOS Driver
// What StreamManager knows about streams.json: whether it may be saved over,
// and whether the last save worked
//

#include "StreamsFile.h"
#include "../Driver/DebugLog.h"
#include <exception>

namespace AES67 {

LoadedStreamConfig StreamsFile::load() {
    LoadedStreamConfig saved = config_.loadConfig();
    notLoaded_ = saved.status != LoadedStreamConfig::Status::Missing &&
                 saved.status != LoadedStreamConfig::Status::Loaded;
    isOurs_ = !notLoaded_;
    return saved;
}

bool StreamsFile::save(const std::function<Contents()>& copyStreams) {
    // Failed until the end is reached. Nothing here can throw, so that an
    // exception below never leaves the result of the save before
    lastSave_.status = SaveResult::Status::Failed;
    lastSave_.problem.clear();
    try {
        if (notLoaded_ && !config_.isFileMissingOrEmpty()) {
            const std::string problem = config_.getConfigPath() + " could not be loaded and may hold others. Fix or "
                                                                  "remove it, then restart Core Audio";
            AES67_NOTICEF("WARNING: streams are not saved, because %s", problem.c_str());
            return saveFailed(problem);
        }

        const Contents contents = copyStreams();
        std::string problem;
        if (!config_.saveConfig(contents.streams, contents.notLoaded, &problem)) {
            AES67_LOG("StreamManager: Failed to save stream configurations");
            return saveFailed(problem);
        }

        notLoaded_ = false;
        isOurs_ = true;
        lastSave_.status = SaveResult::Status::Saved;
        AES67_LOGF("StreamManager: Saved %zu stream configurations to disk", contents.streams.size());
        return true;
    } catch (const std::exception& e) {
        saveFailed(e.what());
        throw;
    }
}

bool StreamsFile::saveFailed(const std::string& problem) {
    lastSave_.problem = problem;
    return false;
}

} // namespace AES67
