//
// StreamsFile.cpp
// AES67 macOS Driver
// What StreamManager knows about streams.json: what it held, whether it
// may be saved over, and whether the last save worked
//

#include "StreamsFile.h"
#include "../Driver/DebugLog.h"
#include <exception>
#include <utility>

namespace AES67 {

LoadedStreamConfig StreamsFile::load() {
    LoadedStreamConfig saved = config_.loadConfig();
    use(saved);
    return saved;
}

std::optional<LoadedStreamConfig> StreamsFile::reload(std::string* problem) {
    const auto text = config_.readText();
    if (!text) {
        *problem = "can't be read";
        return std::nullopt;
    }
    // Asked first: loadConfig() logs that no streams are loaded, which isn't so here
    if (const auto why = StreamConfigManager::whyNotLoad(*text)) {
        *problem = *why;
        return std::nullopt;
    }
    LoadedStreamConfig saved = config_.loadConfig();
    if (saved.status != LoadedStreamConfig::Status::Missing && saved.status != LoadedStreamConfig::Status::Loaded) {
        *problem = "was changed while it was read";
        return std::nullopt;
    }
    use(saved);
    return saved;
}

void StreamsFile::use(LoadedStreamConfig& saved) {
    notLoaded_ = saved.status != LoadedStreamConfig::Status::Missing &&
                 saved.status != LoadedStreamConfig::Status::Loaded;
    isOurs_ = !notLoaded_;
    heldText_ = std::exchange(saved.text, std::nullopt);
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
        std::unique_ptr<ConfigLock> held = std::exchange(lockForSave_, nullptr);
        if (!held) held = std::make_unique<ConfigLock>(config_.getConfigPath(), lockWait_);
        const ConfigLock& lock = *held;
        // Save without it too: not saving would lose the change for certain,
        // and any local user can hold the lock
        const bool locked = lock.state() == ConfigLock::State::Held;
        if (!locked && !lockProblemLogged_) {
            AES67_NOTICEF("WARNING: streams are saved without a lock: %s", lock.problem().c_str());
        }
        lockProblemLogged_ = !locked;

        if (notLoaded_ && !config_.isFileMissingOrEmpty()) {
            const std::string problem = config_.getConfigPath() + " could not be loaded and may hold others. Fix or "
                                                                  "remove it, then run \"sudo aes67ctl reload\"";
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

std::unique_ptr<ConfigLock> StreamsFile::lockToChange(Control::Refusal* refusal) const {
    const auto refuse = [refusal](const char* code, std::string reason) {
        *refusal = {code, std::move(reason)};
        return nullptr;
    };
    // Without its directory there is no lock, and the save makes it
    auto lock = std::make_unique<ConfigLock>(config_.getConfigPath(), lockWait_);
    if (lock->state() == ConfigLock::State::Busy) {
        return refuse(Control::RefusalCode::kFileBusy, "Another program is changing streams.json. Try again");
    }
    const auto text = config_.readText();
    if (!text) return refuse(Control::RefusalCode::kFileNotReplaceable, "streams.json can't be read");
    if (const auto why = StreamConfigManager::whyNotReplace(*text)) {
        return refuse(Control::RefusalCode::kFileNotReplaceable,
                      "streams.json " + *why + ", so no change can be saved in it");
    }
    // Also a file that was repaired after a load that couldn't use it
    if (!heldText_ || *text != *heldText_) {
        return refuse(Control::RefusalCode::kFileChanged,
                      "streams.json was changed, and the driver hasn't read it since. Have it read the file first, "
                      "for example with \"sudo aes67ctl reload\"");
    }
    return lock;
}

bool StreamsFile::saveFailed(const std::string& problem) {
    lastSave_.problem = problem;
    return false;
}

} // namespace AES67
