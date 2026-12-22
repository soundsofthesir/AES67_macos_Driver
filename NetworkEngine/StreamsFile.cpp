//
// StreamsFile.cpp
// AES67 macOS Driver
// What StreamManager knows about streams.json: whether it may be saved over
//

#include "StreamsFile.h"
#include "../Driver/DebugLog.h"

namespace AES67 {

LoadedStreamConfig StreamsFile::load() {
    LoadedStreamConfig saved = config_.loadConfig();
    notLoaded_ = saved.status != LoadedStreamConfig::Status::Missing &&
                 saved.status != LoadedStreamConfig::Status::Loaded;
    isOurs_ = !notLoaded_;
    return saved;
}

bool StreamsFile::save(const std::function<Contents()>& copyStreams) {
    if (notLoaded_ && !config_.isFileMissingOrEmpty()) {
        AES67_NOTICEF("WARNING: streams are not saved, because %s could not be loaded and may hold others. Fix or "
                      "remove it, then restart Core Audio", config_.getConfigPath().c_str());
        return false;
    }

    const Contents contents = copyStreams();
    const bool success = config_.saveConfig(contents.streams, contents.notLoaded);

    if (success) {
        notLoaded_ = false;
        isOurs_ = true;
        AES67_LOGF("StreamManager: Saved %zu stream configurations to disk", contents.streams.size());
    } else {
        AES67_LOG("StreamManager: Failed to save stream configurations");
    }

    return success;
}

} // namespace AES67
