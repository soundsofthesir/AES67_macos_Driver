//
// StreamsFile.h
// AES67 macOS Driver
// What StreamManager knows about streams.json: what it held, whether it
// may be saved over, and whether the last save worked
//

#pragma once

#include "ConfigLock.h"
#include "Control/Refusal.h"
#include "StreamConfig.h"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AES67 {

/// The streams.json that a StreamManager loads and saves. A save locks the
/// file against other processes (ConfigLock), not this object against other
/// threads: StreamManager's fileMutex_ does that.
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

    /// @param lockWait how long a save waits for another process to finish
    explicit StreamsFile(std::chrono::milliseconds lockWait = ConfigLock::kDriverWait) : lockWait_(lockWait) {}

    /// Read the file (StreamConfigManager::loadConfig()).
    LoadedStreamConfig load();

    /// Read the file while its streams run. nullopt if it can't be used:
    /// `problem` then says why, worded to follow "streams.json ", and nothing
    /// here changes. Without a file, or with an empty one, there are no entries.
    std::optional<LoadedStreamConfig> reload(std::string* problem);

    /// Replace the file with what `copyStreams` returns
    /// (StreamConfigManager::saveConfig()). Refused, without calling it, while
    /// the file holds streams that the last load couldn't read. An exception
    /// from `copyStreams` goes on to the caller, and counts as a failed save.
    /// Waits up to `lockWait` for another process that is changing the file,
    /// then saves without the lock. So don't hold a lock here that an audio
    /// thread needs. Logged once, until a save gets the lock again.
    bool save(const std::function<Contents()>& copyStreams);

    /// Whether we loaded or wrote the file, so that we hold every stream in
    /// it. False until the first load or save.
    bool isOurs() const { return isOurs_; }

    /// Whether the file no longer holds what the last load read or the last
    /// save that worked wrote, so that someone else has changed it since. Reads
    /// the file. True too if it can't be read, and before the first load or save.
    bool changedSinceUse() const;

    /// Whether a change can be saved, asked before anything is changed. If so,
    /// it returns the lock on the file, for saveWith(). No other program that
    /// takes the lock changes the file until then. If not, there is no lock,
    /// and `refusal` says why. Waits up to `lockWait` for another program.
    std::unique_ptr<ConfigLock> lockToChange(Control::Refusal* refusal) const;

    /// Has the next save use this lock instead of one of its own.
    void saveWith(std::unique_ptr<ConfigLock> lock) { lockForSave_ = std::move(lock); }

    /// How the last save ended. A load doesn't change it.
    const SaveResult& lastSave() const { return lastSave_; }

private:
    void use(LoadedStreamConfig& saved);
    bool saveFailed(const std::string& problem);

    StreamConfigManager config_;
    const std::chrono::milliseconds lockWait_;
    bool lockProblemLogged_{false};  // the last save had no lock
    // The last load found a file it couldn't use, so we don't hold what is in
    // it: no save may replace it, even once it is repaired (#157)
    bool notLoaded_{false};
    bool isOurs_{false};
    std::optional<std::string> heldText_;  // what it held then; nullopt if that isn't known
    SaveResult lastSave_;
    std::unique_ptr<ConfigLock> lockForSave_;
};

} // namespace AES67
