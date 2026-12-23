/// @file ReanchorLog.h
/// @brief Decides when a receive stream's re-anchors go to the log (#554).

#pragma once

#include "../TroubleLog.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>

namespace AES67 {

/// The first re-anchor of a run is logged at once. Later ones are logged at
/// most once every TroubleLog::kInterval, on one line that describes the
/// latest and counts the others. No allocation or locks; receive thread only.
class ReanchorLog {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr size_t kMaxLine = 384;

    struct Line {
        const char* text;  // valid until the next add()
        bool underPtp;     // at least one re-anchor it stands for was
    };

    void add(const char* line, bool underPtp, Time now) {
        length_ = std::snprintf(text_, kMaxLine, "%s", line);
        if (length_ >= static_cast<int>(kMaxLine)) length_ = static_cast<int>(kMaxLine) - 1;
        latestAt_ = now;
        underPtp_ = underPtp_ || underPtp;
        ++count_;
    }

    /// The line to log now, if any.
    std::optional<Line> take(Time now) {
        if (count_ == logged_ || !timing_.isDue({count_}, now)) return std::nullopt;
        const uint64_t since = count_ - logged_;
        logged_ = count_;
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - latestAt_).count();
        if (since > 1 || age > 0) {
            std::snprintf(text_ + length_, sizeof(text_) - static_cast<size_t>(length_),
                          "; %llu since the last such line, this one %lld s ago",
                          static_cast<unsigned long long>(since), static_cast<long long>(age));
        }
        const Line line{text_, underPtp_};
        underPtp_ = false;
        return line;
    }

private:
    char text_[kMaxLine + 96]{};  // room for the count after the longest line
    int length_{0};
    Time latestAt_{};
    bool underPtp_{false};  // any since the last line
    uint64_t count_{0};
    uint64_t logged_{0};
    TroubleLog<1> timing_;
};

}  // namespace AES67
