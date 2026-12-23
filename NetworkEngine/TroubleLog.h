/// @file TroubleLog.h
/// @brief Decides when counters that should stay at zero are worth a log line.

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace AES67 {

/// Watches a set of counters of things going wrong (packets lost, late,
/// refused). A stream without trouble logs nothing. One with trouble logs as
/// soon as it starts, then at most once every kInterval while it goes on.
/// Not thread-safe, and not for the audio thread. No allocation or locks.
template <size_t N>
class TroubleLog {
public:
    using Counters = std::array<uint64_t, N>;
    static constexpr std::chrono::seconds kInterval{60};

    /// Call regularly. True when the counters should be logged now: one has
    /// gone up since they were last logged, and that is long enough ago.
    bool isDue(const Counters& counters, std::chrono::steady_clock::time_point now) {
        bool grew = false;
        for (size_t i = 0; i < N; ++i) {
            // Down after a restart, or when a packet counted as lost turns up
            logged_[i] = std::min(logged_[i], counters[i]);
            grew = grew || counters[i] > logged_[i];
        }
        if (!grew || (loggedAt_ && now - *loggedAt_ < kInterval)) {
            return false;
        }
        logged_ = counters;
        loggedAt_ = now;
        return true;
    }

private:
    Counters logged_{};
    std::optional<std::chrono::steady_clock::time_point> loggedAt_;
};

} // namespace AES67
