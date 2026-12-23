//
// StreamsFile.h
// AES67 macOS Driver
// What StreamManager knows about streams.json: what it held, whether it
// may be saved over, and whether the last save worked
//

#pragma once

#include "StreamConfig.h"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {

/// The streams.json that a StreamManager loads and saves. It doesn't lock:
/// StreamManager's fileMutex_ guards it.
class StreamsFile {
public:
    /// What a save writes: the running streams, then the entries of the file
    /// that aren't loaded, unchanged.
    struct Contents {
        std::vector<PersistedStreamConfig> streams;
        std::vector<JsonValue> notLoaded;
    };

    struct SaveResult {
        enum class Status { None, Saved, Failed };
        Status status{Status::None};  ///< None: nothing was saved yet
        std::string problem;          ///< why it failed, worded to follow "streams are not saved: "
    };

    /// Read the file (StreamConfigManager::loadConfig()).
    LoadedStreamConfig load();

    /// Replace the file with what `copyStreams` returns
    /// (StreamConfigManager::saveConfig()). Refused, without calling it, while
    /// the file holds streams that the last load couldn't read. An exception
    /// from `copyStreams` goes on to the caller, and counts as a failed save.
    /// Waits up to ConfigLock::kDriverWait for another process that is changing
    /// the file, then fails without calling it. So don't hold a lock here that
    /// an audio thread needs.
    bool save(const std::function<Contents()>& copyStreams);

    /// Whether we loaded or wrote the file, so that we hold every stream in
    /// it. False until the first load or save.
    bool isOurs() const { return isOurs_; }

    /// Whether the file no longer holds what the last load read or the last
    /// save that worked wrote, so that someone else has changed it since. Reads
    /// the file. True too if it can't be read, and before the first load or save.
    bool changedSinceUse() const;

    /// How the last save ended. A load doesn't change it.
    const SaveResult& lastSave() const { return lastSave_; }

private:
    bool saveFailed(const std::string& problem);

    StreamConfigManager config_;
    // The last load found a file it couldn't use, so we don't hold what is in
    // it: no save may replace it, even once it is repaired (#157)
    bool notLoaded_{false};
    bool isOurs_{false};
    std::optional<std::string> heldText_;  // what it held then; nullopt if that isn't known
    SaveResult lastSave_;
};

} // namespace AES67
