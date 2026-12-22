//
// RTSafeStreamInterface.h
// AES67 macOS Driver
// Compile-time RT-safe boundary for audio IO thread access
//
// ============================================================================
// RT-SAFE BOUNDARY
// ============================================================================
//
// This struct is the ONLY interface the Core Audio IO thread (AES67IOHandler)
// should use to access shared audio data. It holds exclusively lock-free
// data structures:
//
//   - The receive routing table and media clock (input is read by timestamp)
//   - The transmit routing table (output is written by timestamp)
//   - Atomic counter for input underruns
//
// RULES:
//   1. This struct must NEVER hold a reference or pointer to StreamManager.
//   2. All methods must be noexcept and lock-free.
//   3. No method may allocate, lock, or perform blocking syscalls.
//   4. AES67IOHandler must access audio data ONLY through this interface.
//
// RTPReceivers write timestamped buffers published through RxRouting, which
// the IO thread reads; the IO thread writes the output mix into the buffers
// RTPTransmitters publish through TxRouting. Both are lock-free for the IO
// thread.
//
// ============================================================================

#pragma once

#include "Clock/MediaClock.h"
#include "RTP/RxRouting.h"
#include <array>
#include <atomic>
#include <cstdint>

namespace AES67 {

// ============================================================================
// RT-Safe Stream Interface
// ============================================================================
//
// Lightweight, non-owning view into the lock-free audio data shared between
// the Core Audio IO thread and the network engine. Created by AES67Device
// during initialization and passed to AES67IOHandler.
//
// LIFETIME: The referenced buffers and atomics must outlive this struct.
// AES67Device owns the underlying storage and guarantees this.
//
struct RTSafeStreamInterface {
    static constexpr size_t kNumChannels = 128;


    // -----------------------------------------------------------------------
    // Construction
    // -----------------------------------------------------------------------

    // Construct from device-owned buffers and atomic counters.
    // All parameters are non-owning references -- caller must ensure they
    // outlive this interface.
    RTSafeStreamInterface(
        const RxRouting& rxRouting,
        const MediaClock& mediaClock,
        const std::atomic<int64_t>& linkOffsetFrames,
        TxRouting& txRouting,
        std::atomic<uint64_t>& inputUnderruns
    ) noexcept
        : rxRouting_(rxRouting)
        , mediaClock_(mediaClock)
        , linkOffsetFrames_(linkOffsetFrames)
        , txRouting_(txRouting)
        , inputUnderruns_(inputUnderruns)
    {}

    // Non-copyable, non-movable (references cannot be reseated)
    RTSafeStreamInterface(const RTSafeStreamInterface&) = delete;
    RTSafeStreamInterface& operator=(const RTSafeStreamInterface&) = delete;
    RTSafeStreamInterface(RTSafeStreamInterface&&) = delete;
    RTSafeStreamInterface& operator=(RTSafeStreamInterface&&) = delete;

    // -----------------------------------------------------------------------
    // Ring Buffer Access (RT-SAFE)
    // -----------------------------------------------------------------------

    // Input: receive buffers by media position, the clock that maps device
    // time to media position, and how far behind now playout reads.
    const RxRouting& rxRouting() const noexcept { return rxRouting_; }
    const MediaClock& mediaClock() const noexcept { return mediaClock_; }
    int64_t linkOffsetFrames() const noexcept { return linkOffsetFrames_.load(std::memory_order_relaxed); }

    // Output: transmit buffers by media position (Core Audio writes, network reads).
    TxRouting& txRouting() noexcept { return txRouting_; }

    // -----------------------------------------------------------------------
    // Statistics (RT-SAFE, lock-free atomics)
    // -----------------------------------------------------------------------

    // Count one IO cycle in which a stream had no audio for part of the buffer.
    void recordInputUnderrun() noexcept {
        inputUnderruns_.fetch_add(1, std::memory_order_relaxed);
    }

private:
    // Non-owning references to device-owned data.
    // All are lock-free / wait-free and safe for RT access.
    const RxRouting& rxRouting_;
    const MediaClock& mediaClock_;
    const std::atomic<int64_t>& linkOffsetFrames_;
    TxRouting& txRouting_;
    std::atomic<uint64_t>& inputUnderruns_;
};

} // namespace AES67
