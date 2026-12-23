//
// ConfigLock.h
// AES67 macOS Driver
// A lock between processes for a change to a config file.
//

#pragma once

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/file.h>
#include <thread>
#include <unistd.h>

namespace AES67 {

/// Held while a process reads a config file, changes what it read and writes
/// it back, so that no other process does so in between (#515). The driver
/// and aes67ctl both take it. Reading alone needs no lock: a save replaces
/// the file in one step.
///
/// It is flock() on the file's directory. The file itself can't be locked,
/// as a save replaces it: whoever waits would then get a lock on the old
/// file. A lock file of its own would have to be made by root in a directory
/// that _coreaudiod owns, and be opened by both. The directory is there
/// already, both can open it, and it leaves nothing to clean up. The kernel
/// lets go of the lock when the process that holds it ends, however it ends.
///
/// Any local user who can read the directory can hold the lock too. aes67ctl
/// then gives up with an error, and whoever ran it can try again. The driver
/// saves without the lock, as nobody would repeat its change.
///
/// The constructor can wait for `wait`. Don't call it on an audio thread or
/// with a lock that one needs. A second ConfigLock in the same process waits
/// for the first as another process would.
class ConfigLock {
public:
    enum class State {
        Held,
        Busy,         ///< someone else held it all that time
        Unavailable,  ///< it can't be locked at all, so nobody is known to be writing
    };

    /// How long the driver waits. A change takes well under a second.
    static constexpr std::chrono::milliseconds kDriverWait{2000};

    ConfigLock(const std::string& filePath, std::chrono::milliseconds wait) {
        std::string dir = std::filesystem::path(filePath).parent_path().string();
        if (dir.empty()) dir = ".";
        fd_ = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd_ < 0) {
            problem_ = "can't open " + dir + " to lock it: " + std::strerror(errno);
            return;
        }
        const auto deadline = std::chrono::steady_clock::now() + wait;
        while (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            if (errno != EWOULDBLOCK && errno != EINTR) {
                problem_ = "can't lock " + dir + ": " + std::strerror(errno);
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                state_ = State::Busy;
                problem_ = "another program is changing " + filePath + " and wasn't done after " +
                           std::to_string(wait.count() / 1000) + " s";
                return;
            }
            std::this_thread::sleep_for(kRetryInterval);
        }
        state_ = State::Held;
    }

    ~ConfigLock() {
        if (fd_ >= 0) close(fd_);
    }

    ConfigLock(const ConfigLock&) = delete;
    ConfigLock& operator=(const ConfigLock&) = delete;

    State state() const { return state_; }
    /// Why it isn't held; "" if it is.
    const std::string& problem() const { return problem_; }

private:
    static constexpr std::chrono::milliseconds kRetryInterval{10};

    int fd_{-1};
    State state_{State::Unavailable};
    std::string problem_;
};

} // namespace AES67
