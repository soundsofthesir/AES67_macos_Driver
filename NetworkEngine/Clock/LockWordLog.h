/// @file LockWordLog.h
/// @brief Decides when "locked" and "unlocked" go to the log while the clock follows PTP.

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace AES67 {

/// What people read about a clock that follows PTP: locked, or unlocked and why
enum class LockWord {
    Unconfirmed,  // the last packets don't confirm the time (Ptp::TimeCheck)
    NoSync,       // there are none (holdover)
    Locked,
};

/// A change is logged once, and from locked to unlocked at once. Another reason
/// for unlocked comes at least kBetween after the last line. "Locked" on the same
/// PTP timeline comes at least kBetween after the one before and after the last
/// change of the reason. So a clock that keeps changing writes no more than two
/// lines for each kBetween. The log can then say "unlocked", or an old reason,
/// for up to that much longer than the driver's status does, never "locked" for
/// longer. Not thread-safe.
class LockWordLog {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr std::chrono::seconds kBetween{60};

    /// Call regularly while the clock follows PTP. When it starts to, log the word anyway.
    bool isDue(LockWord word, uint32_t generation, Time now) const {
        if (word == last_) return false;
        if (word == LockWord::Locked) {
            return !waitsSince_ || generation != lockedGeneration_ || now - *waitsSince_ >= kBetween;
        }
        return !isUnlocked() || now - loggedAt_ >= kBetween;
    }
    void logged(LockWord word, uint32_t generation, Time now) {
        const bool isLocked = word == LockWord::Locked;
        if (isLocked || (isUnlocked() && word != last_)) waitsSince_ = now;
        if (isLocked) lockedGeneration_ = generation;
        last_ = word;
        loggedAt_ = now;
    }

private:
    bool isUnlocked() const { return last_ && *last_ != LockWord::Locked; }

    std::optional<LockWord> last_;
    Time loggedAt_{};                 // of last_
    std::optional<Time> waitsSince_;  // "locked" on the same timeline waits from here
    uint32_t lockedGeneration_{0};
};

} // namespace AES67
