/// @file TimingStats.h
/// @brief How close one stream's packets come to their deadlines, second by second.

#pragma once

#include "../Clock/HostTime.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>

namespace AES67 {

/// The smallest and largest of some times, in ms. Empty until one is added.
struct alignas(8) TimingRange {
    float smallest{std::numeric_limits<float>::infinity()};
    float largest{-std::numeric_limits<float>::infinity()};

    bool empty() const noexcept { return smallest > largest; }
    TimingRange with(float ms) const noexcept { return {std::min(smallest, ms), std::max(largest, ms)}; }
};

/// Collects one time per packet on the stream's own thread, without locks or
/// allocation, for any other thread to read.
class TimingStats {
public:
    struct Second {
        TimingRange range;
        float mean{0.0f};
    };

    // The stream's thread only.

    /// The thread starts at host time `now`: forget everything before.
    void begin(uint64_t now) noexcept {
        clear();
        secondStart_ = now;
        startSecond();
    }

    /// Call at least every few ms, with or without packets, so that a second
    /// ends on time and one without packets shows as empty.
    void advance(uint64_t now) noexcept {
        if (now - secondStart_ < ticksPerSecond_) {
            return;
        }
        lastMean_.store(count_ > 0 ? static_cast<float>(sum_ / count_) : 0.0f, std::memory_order_relaxed);
        lastRange_.store(current_, std::memory_order_relaxed);
        secondStart_ = now;
        startSecond();
    }

    void add(double ms) noexcept {
        const auto value = static_cast<float>(ms);
        current_ = current_.with(value);
        sum_ += ms;
        ++count_;
        // Tried again only if a reader took the range in between
        TimingRange seen = sinceTaken_.load(std::memory_order_relaxed);
        while (!sinceTaken_.compare_exchange_weak(seen, seen.with(value), std::memory_order_relaxed)) {
        }
    }

    // Any thread.

    /// The last whole second (nullopt if it had no packets).
    std::optional<Second> lastSecond() const noexcept {
        const Second second{lastRange_.load(std::memory_order_relaxed), lastMean_.load(std::memory_order_relaxed)};
        return second.range.empty() ? std::nullopt : std::optional<Second>(second);
    }

    /// Everything since the last take(), up to the latest packet. For one
    /// reader: the log.
    TimingRange take() noexcept { return sinceTaken_.exchange(TimingRange{}, std::memory_order_relaxed); }

    void clear() noexcept {
        lastRange_.store(TimingRange{}, std::memory_order_relaxed);
        lastMean_.store(0.0f, std::memory_order_relaxed);
        sinceTaken_.store(TimingRange{}, std::memory_order_relaxed);
    }

private:
    void startSecond() noexcept {
        current_ = TimingRange{};
        sum_ = 0.0;
        count_ = 0;
    }

    static_assert(std::atomic<TimingRange>::is_always_lock_free, "written on the packet threads");

    // The stream's thread only
    const uint64_t ticksPerSecond_{HostTimebase::current().nanosToTicks(1000000000)};
    uint64_t secondStart_{0};
    TimingRange current_;
    double sum_{0.0};
    uint32_t count_{0};

    std::atomic<TimingRange> lastRange_{TimingRange{}};
    std::atomic<float> lastMean_{0.0f};
    std::atomic<TimingRange> sinceTaken_{TimingRange{}};
};

} // namespace AES67
