/// @file SendFailureWatch.h
/// @brief Decides when a send stream opens its socket again (#562).

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace AES67 {

/// The system can leave a socket on an interface that is gone, and every send
/// then fails, though the interface is back and looks unchanged. A new socket
/// helps there. It doesn't help while a cable is out, so tries are kept apart:
/// 2 s after the first, then twice as long after each, up to 30 s.
///
/// Not thread-safe, and not for the audio or packet threads.
class SendFailureWatch {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kFirstPause{2};
    static constexpr std::chrono::seconds kLongestPause{30};

    /// Call about once a second with the stream's counters. True when it
    /// should open its socket again now: every send since the last call
    /// failed, and the last try is long enough ago. The first call only notes
    /// the counters.
    bool shouldReopen(uint64_t sent, uint64_t failed, Clock::time_point now) {
        const bool allFailed = last_ && sent == last_->sent && failed > last_->failed;
        last_ = Counters{sent, failed};
        if (!allFailed) return false;

        // Sends that work now and then don't end the pauses, or a socket that
        // keeps failing after a few packets would be opened every 2 s
        if (failedAt_ && now - *failedAt_ > kLongestPause) pause_ = std::chrono::seconds{0};
        failedAt_ = now;
        if (reopenedAt_ && now - *reopenedAt_ < pause_) return false;
        reopenedAt_ = now;
        pause_ = pause_.count() == 0 ? kFirstPause : std::min(pause_ * 2, kLongestPause);
        return true;
    }

    /// The stream was started again: the failures before that were another
    /// socket's. The next call only notes the counters. The pauses stay.
    void restarted() { last_.reset(); }

private:
    struct Counters {
        uint64_t sent;
        uint64_t failed;
    };
    std::optional<Counters> last_;               // at the last call
    std::optional<Clock::time_point> failedAt_;  // the last call that found only failures
    std::optional<Clock::time_point> reopenedAt_;
    std::chrono::seconds pause_{0};  // from the last try to the next
};

} // namespace AES67
