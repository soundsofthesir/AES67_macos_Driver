/// @file LockWordLog.h
/// @brief Decides when "locked" and "unlocked" go to the log while the clock follows PTP.

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace AES67 {

/// What people read about a clock that follows PTP
enum class LockWord {
    Unlocked,  // the last packets don't confirm the time (Ptp::TimeCheck), or there are none (holdover)
    Locked,
};

/// A change of the word is logged once, and "unlocked" at once. "Locked" on the
/// same PTP timeline comes at least kBetweenLocked after the one before, so a time
/// that comes and goes writes two lines a minute at most. The log then says
/// "unlocked" for up to that much longer than the driver's status does, never
/// "locked" for longer. Not thread-safe.
class LockWordLog {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr std::chrono::seconds kBetweenLocked{60};

    /// Call regularly while the clock follows PTP. When it starts to, log the word anyway.
    bool isDue(LockWord word, uint32_t generation, Time now) const {
        if (word == last_) return false;
        return word != LockWord::Locked || !lockedAt_ || generation != lockedGeneration_ ||
               now - *lockedAt_ >= kBetweenLocked;
    }
    void logged(LockWord word, uint32_t generation, Time now) {
        last_ = word;
        if (word != LockWord::Locked) return;
        lockedAt_ = now;
        lockedGeneration_ = generation;
    }

private:
    std::optional<LockWord> last_;
    std::optional<Time> lockedAt_;
    uint32_t lockedGeneration_{0};
};

} // namespace AES67
