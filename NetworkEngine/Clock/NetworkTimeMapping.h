/// @file NetworkTimeMapping.h
/// @brief The device-wide offset from network media time to local media position.
///
/// An AES67 RTP timestamp, minus the stream's SDP mediaclk offset, is network
/// media time. With PTP the offset is fixed at PTP's; until then it is
/// anchored to packet arrival and re-anchored when the clocks drift
/// (RTP/RtpPlacement.h). An offset is for one timeline of the media clock.
/// See Docs/Step2-Clocking-Plan.md.

#pragma once

#include "MediaClock.h"
#include <atomic>
#include <cstdint>
#include <optional>
#ifdef AES67_NETWORK_TIME_MAPPING_TEST_HOOK
#include <functional>
#include <utility>
#endif

namespace AES67 {

/// Device-wide offset from network media time to local media position.
/// Read by every stream's receive thread; written rarely (anchor, re-anchor).
/// With PTP the device fixes it at PTP's offset: network time (RTP minus the
/// stream's mediaclk offset) is then PTP time, and placement never moves it.
class NetworkTimeMapping {
public:
    static constexpr int64_t kUnset = INT64_MIN;
    /// Not tied to a media clock generation: every timeline accepts the
    /// mapping. For tests without a media clock; the device always names the
    /// generation, or the checks below would pass for any timeline.
    static constexpr uint32_t kAnyTimeline = 0;

    bool anchored() const noexcept { return offset() != kUnset; }
    int64_t offset() const noexcept { return offset_.load(std::memory_order_acquire); }

    /// Anchor if no stream has yet; returns the offset in force afterwards.
    int64_t anchorIfUnset(int64_t offset) noexcept {
        int64_t expected = kUnset;
        offset_.compare_exchange_strong(expected, offset, std::memory_order_acq_rel);
        return offset_.load(std::memory_order_acquire);
    }

    /// Suggest an anchor for streams that start together. Nothing is placed by
    /// it but a stream whose sender is not confirmed yet, and only if its own
    /// packets fit: it spares streams on one network timeline a jump when the
    /// first of them anchors the mapping (#107).
    /// @return The suggestion in force: `offset`, or an earlier stream's.
    int64_t suggestAnchor(int64_t offset) noexcept {
        int64_t current = kUnset;
        return suggested_.compare_exchange_strong(current, offset, std::memory_order_acq_rel) ? offset : current;
    }

    /// Move an arrival anchor to `offset`, if it is still `expected` (the
    /// offset the caller placed by) and not PTP's. Fails when fix() or another
    /// stream's re-anchor got there first: theirs is newer (#112). One gap, as
    /// for unanchorIf(): fix() landing between the check and the exchange with
    /// an offset equal to `expected` is overwritten. PTP's offset and an
    /// arrival anchor are unrelated numbers, so they do not meet in practice.
    /// @return The mapping moved.
    bool reanchorIf(int64_t expected, int64_t offset) noexcept {
#ifdef AES67_NETWORK_TIME_MAPPING_TEST_HOOK
        if (beforeReanchorIf) {
            const auto hook = std::move(beforeReanchorIf);
            beforeReanchorIf = nullptr;
            hook(*this);
        }
#endif
        if (fixed_.load(std::memory_order_acquire)) {
            return false;
        }
        return offset_.compare_exchange_strong(expected, offset, std::memory_order_acq_rel);
    }

    /// Take back an arrival anchor that turned out to be made with a clock
    /// snapshot from before a timeline restart. Not PTP's offset, with one
    /// gap: fix() can land between the check and the exchange, and its offset
    /// is then cleared if it equals `offset`. The stale anchor is for the old
    /// timeline, 2^20 frames from any offset for the new one, so they do not
    /// meet in practice.
    void unanchorIf(int64_t offset) noexcept {
        if (!fixed_.load(std::memory_order_acquire)) {
            offset_.compare_exchange_strong(offset, kUnset, std::memory_order_acq_rel);
        }
    }

    /// PTP's offset (media position minus PTP time in samples): network
    /// time's true place, which placement never moves.
    /// @param clockGeneration The media clock timeline the offset is for.
    void fix(int64_t offset, uint32_t clockGeneration) noexcept {
        timeline_.store(kWriting, std::memory_order_release);
        // fixed_ first, so a reader that sees the new offset sees it fixed (#112)
        fixed_.store(true, std::memory_order_release);
        offset_.store(offset, std::memory_order_release);
        timeline_.store(clockGeneration, std::memory_order_release);
    }

    /// The mapping is PTP's (until the next reset()).
    bool fixed() const noexcept { return fixed_.load(std::memory_order_acquire) && anchored(); }

    /// PTP's offset, if the mapping is PTP's and is for this timeline of the
    /// media clock. The device writes the mapping for a new timeline before
    /// it publishes that timeline, so a reader holding a snapshot of the new
    /// clock never gets the old timeline's offset, or the reverse.
    std::optional<int64_t> fixedOffsetFor(uint32_t clockGeneration) const noexcept {
        const uint32_t before = timeline_.load(std::memory_order_acquire);
        if (before == kWriting || (before != kAnyTimeline && before != clockGeneration)) return std::nullopt;
        if (!fixed_.load(std::memory_order_acquire)) return std::nullopt;
        const int64_t value = offset_.load(std::memory_order_acquire);
        if (value == kUnset || timeline_.load(std::memory_order_acquire) != before) return std::nullopt;
        return value;
    }

    /// The mapping (anchored or not) is for this timeline of the media clock.
    bool belongsTo(uint32_t clockGeneration) const noexcept {
        const uint32_t timeline = timeline_.load(std::memory_order_acquire);
        return timeline == kAnyTimeline || timeline == clockGeneration;
    }

    /// Forget the anchor (the local timeline restarted).
    /// @param clockGeneration The timeline the next anchor will be for.
    void reset(uint32_t clockGeneration) noexcept {
        timeline_.store(kWriting, std::memory_order_release);
        fixed_.store(false, std::memory_order_release);
        offset_.store(kUnset, std::memory_order_release);
        suggested_.store(kUnset, std::memory_order_release);
        timeline_.store(clockGeneration, std::memory_order_release);
    }

#ifdef AES67_NETWORK_TIME_MAPPING_TEST_HOOK
    /// Tests only: runs once, at the start of the next reanchorIf(), as
    /// another thread's fix() or re-anchor would between a placement reading
    /// the offset and writing its re-anchor. Not compiled into the driver.
    std::function<void(NetworkTimeMapping&)> beforeReanchorIf;
#endif

private:
    // fix() or reset() is part-way through. Never a real generation
    static constexpr uint32_t kWriting = MediaClock::kReservedGeneration;

    std::atomic<int64_t> offset_{kUnset};
    std::atomic<int64_t> suggested_{kUnset};
    std::atomic<bool> fixed_{false};
    std::atomic<uint32_t> timeline_{kAnyTimeline};  // one writer at a time (the device, under its clock lock)
};

} // namespace AES67
