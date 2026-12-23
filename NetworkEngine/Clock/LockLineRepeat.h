/// @file LockLineRepeat.h
/// @brief Decides when the PTP lock lines go to the log again (#613).

#pragma once

#include <chrono>
#include <optional>

namespace AES67 {

/// aes67ctl reads the lock from the driver's log, and macOS drops old lines.
/// So the lines about a lock that lasts are due again once a day. Not
/// thread-safe.
class LockLineRepeat {
public:
    using Time = std::chrono::steady_clock::time_point;  // goes on while the Mac sleeps
    static constexpr std::chrono::hours kInterval{24};

    explicit LockLineRepeat(std::chrono::milliseconds interval = kInterval) : interval_(interval) {}

    /// The lines were logged, for a new lock or again.
    void logged(Time now) { loggedAt_ = now; }

    /// Call regularly. `isLocked` is whether the lines would be true now. They
    /// are never due before the lock was first logged.
    bool isDue(bool isLocked, Time now) const { return isLocked && loggedAt_ && now - *loggedAt_ >= interval_; }

private:
    std::chrono::milliseconds interval_;
    std::optional<Time> loggedAt_;
};

} // namespace AES67
