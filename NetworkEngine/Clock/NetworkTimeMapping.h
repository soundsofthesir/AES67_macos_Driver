/// @file NetworkTimeMapping.h
/// @brief The device-wide offset from network media time to local media position.
///
/// An AES67 RTP timestamp, minus the stream's SDP mediaclk offset, is network
/// media time. With PTP the offset is fixed at PTP's; until then, and after PTP
/// lets go, it is anchored to packet arrival and re-anchored when the clocks
/// drift (RTP/RtpPlacement.h). An offset is for one timeline of the media clock.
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
/// When PTP lets go the offset stays, but placement may move it again (#564).
class NetworkTimeMapping {
public:
    static constexpr int64_t kUnset = INT64_MIN;
    /// Not tied to a media clock generation: every timeline accepts the
    /// mapping. For tests without a media clock; the device always names the
    /// generation, or the checks below would pass for any timeline.
    static constexpr uint32_t kAnyTimeline = 0;

    bool anchored() const noexcept { return offset() != kUnset; }
    int64_t offset() const noexcept { return offsetIn(word_.load(std::memory_order_acquire)); }

    /// Anchor if no stream has yet; returns the offset in force afterwards.
    int64_t anchorIfUnset(int64_t offset) noexcept {
        int64_t expected = kUnset;
        word_.compare_exchange_strong(expected, arrivalWord(offset), std::memory_order_acq_rel);
        return this->offset();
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
    /// stream's re-anchor got there first: theirs is newer (#112). Also when
    /// fix() sets the very offset that is expected, as when PTP locks again
    /// soon after it let go.
    /// @return The mapping moved.
    bool reanchorIf(int64_t expected, int64_t offset) noexcept {
#ifdef AES67_NETWORK_TIME_MAPPING_TEST_HOOK
        if (beforeReanchorIf) {
            const auto hook = std::move(beforeReanchorIf);
            beforeReanchorIf = nullptr;
            hook(*this);
        }
#endif
        int64_t word = arrivalWord(expected);
        return word_.compare_exchange_strong(word, arrivalWord(offset), std::memory_order_acq_rel);
    }

    /// Take back an arrival anchor that turned out to be made with a clock
    /// snapshot from before a timeline restart. Never PTP's offset.
    void unanchorIf(int64_t offset) noexcept {
        int64_t word = arrivalWord(offset);
        word_.compare_exchange_strong(word, kUnset, std::memory_order_acq_rel);
    }

    /// PTP's offset (media position minus PTP time in samples): network
    /// time's true place, which placement never moves.
    /// @param clockGeneration The media clock timeline the offset is for.
    void fix(int64_t offset, uint32_t clockGeneration) noexcept {
        timeline_.store(kWriting, std::memory_order_release);
        ptpOffset_.store(offset, std::memory_order_release);
        word_.store(arrivalWord(offset) | kFixedBit, std::memory_order_release);
        timeline_.store(clockGeneration, std::memory_order_release);
    }

    /// PTP let go of the clock: the offset stays as it is, so nothing jumps,
    /// but is an arrival anchor from here on, which streams move together
    /// (#564). Does nothing if the mapping isn't PTP's. Only from the threads
    /// that call fix() and reset(), under the same lock.
    void release() noexcept {
        const int64_t word = word_.load(std::memory_order_acquire);
        if (isFixed(word)) {
            word_.store(word & ~kFixedBit, std::memory_order_release);
        }
    }

    /// The mapping is PTP's (until the next release() or reset()).
    bool fixed() const noexcept { return isFixed(word_.load(std::memory_order_acquire)); }

    /// The mapping is where PTP put it: fixed, or let go and not moved since.
    bool atPtpOffset() const noexcept {
        const int64_t word = word_.load(std::memory_order_acquire);
        return isFixed(word) || (word != kUnset && offsetIn(word) == ptpOffset_.load(std::memory_order_acquire));
    }

    /// The offset PTP last fixed, if it is for this timeline of the media
    /// clock. It stays after release(), whatever receive streams then do to
    /// the mapping: transmitters stamp by it and must not follow them (#564).
    /// The device writes the mapping for a new timeline before
    /// it publishes that timeline, so a reader holding a snapshot of the new
    /// clock never gets the old timeline's offset, or the reverse.
    std::optional<int64_t> fixedOffsetFor(uint32_t clockGeneration) const noexcept {
        const uint32_t before = timeline_.load(std::memory_order_acquire);
        if (before == kWriting || (before != kAnyTimeline && before != clockGeneration)) return std::nullopt;
        const int64_t value = ptpOffset_.load(std::memory_order_acquire);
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
        ptpOffset_.store(kUnset, std::memory_order_release);
        word_.store(kUnset, std::memory_order_release);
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

    // The offset and whether it is PTP's, in one word: a re-anchor's exchange
    // then fails on both. Twice the offset, plus the bit; kUnset is itself.
    // An offset is a sample count, far below 2^62
    static constexpr int64_t kFixedBit = 1;
    static constexpr int64_t arrivalWord(int64_t offset) noexcept { return offset == kUnset ? kUnset : offset * 2; }
    static constexpr bool isFixed(int64_t word) noexcept { return (word & kFixedBit) != 0; }
    static constexpr int64_t offsetIn(int64_t word) noexcept {
        return word == kUnset ? kUnset : (word - (word & kFixedBit)) / 2;
    }

    std::atomic<int64_t> word_{kUnset};
    std::atomic<int64_t> ptpOffset_{kUnset};  // as of the last fix(); only fix() and reset() write it
    std::atomic<int64_t> suggested_{kUnset};
    std::atomic<uint32_t> timeline_{kAnyTimeline};  // one writer at a time (the device, under its clock lock)
};

} // namespace AES67
