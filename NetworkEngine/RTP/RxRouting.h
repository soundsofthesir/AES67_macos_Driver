/// @file RxRouting.h
/// @brief The IO thread's lock-free view of which stream buffers map to which device channels.

#pragma once

#include "../../Shared/Types.h"
#include "../Clock/TimestampedAudioBuffer.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace AES67 {

/// Fixed table of routes between a stream's TimestampedAudioBuffer and a
/// block of device channels. The IO thread reads it without locks; streams
/// publish and unpublish their buffer from non-real-time threads.
///
/// RxRouting maps receive buffers to input channels (the IO thread reads
/// them); TxRouting maps transmit buffers to output channels (the IO thread
/// writes the output mix into them).
///
/// Reclamation: unpublish() returns only once no read that could have seen
/// the route is still running, so the caller may then free the buffer. move()
/// waits in the same way, so another stream may then have the old channels.
/// Publishers must be serialised by the caller (StreamManager's mutex).
template<typename Buffer>
class AudioRouting {
public:
    static constexpr uint32_t kDeviceChannels = DeviceConfig::kMaxChannels;
    // One route per device channel: every stream holds at least one channel
    // of its own, so the table cannot fill while the channels can still take
    // a stream (#151)
    static constexpr size_t kMaxRoutes = kDeviceChannels;

    struct Route {
        Buffer* buffer;
        uint32_t deviceChannelStart;
    };

    /// The caller must give each route device channels no other route uses
    /// (StreamChannelMapper does): the table has a slot per channel, so
    /// overlapping routes could fill it while channels are still free.
    /// @return false if the table is full or the channels do not fit the device.
    bool publish(Buffer* buffer, uint32_t deviceChannelStart) noexcept {
        if (!buffer || deviceChannelStart + buffer->channels() > kDeviceChannels) {
            return false;
        }
        for (auto& slot : slots_) {
            if (slot.buffer.load(std::memory_order_relaxed) == nullptr) {
                slot.deviceChannelStart.store(deviceChannelStart, std::memory_order_relaxed);
                slot.buffer.store(buffer, std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    /// Remove `buffer`'s route and wait until no in-flight read can use it.
    void unpublish(const Buffer* buffer) noexcept {
        for (auto& slot : slots_) {
            if (slot.buffer.load(std::memory_order_relaxed) == buffer) {
                slot.buffer.store(nullptr, std::memory_order_seq_cst);
            }
        }
        waitForReads();
    }

    /// Put `buffer`'s route on other device channels, and wait until no
    /// in-flight read uses the old ones. Each read has the buffer on the old
    /// channels or on the new ones, so no sample is lost. The new channels may
    /// overlap the old ones, but no other route's.
    /// @return false if it has no route or the channels do not fit the device.
    bool move(const Buffer* buffer, uint32_t deviceChannelStart) noexcept {
        if (!buffer || deviceChannelStart + buffer->channels() > kDeviceChannels) {
            return false;
        }
        for (auto& slot : slots_) {
            if (slot.buffer.load(std::memory_order_relaxed) == buffer) {
                slot.deviceChannelStart.store(deviceChannelStart, std::memory_order_seq_cst);
                waitForReads();
                return true;
            }
        }
        return false;
    }

    /// Real-time safe: visit every published route.
    template<typename Visitor>
    void read(Visitor&& visit) const noexcept {
        readsStarted_.fetch_add(1, std::memory_order_seq_cst);
        for (const auto& slot : slots_) {
            Buffer* buffer = slot.buffer.load(std::memory_order_seq_cst);
            if (buffer) {
                visit(Route{buffer, slot.deviceChannelStart.load(std::memory_order_seq_cst)});
            }
        }
        readsFinished_.fetch_add(1, std::memory_order_seq_cst);
    }

private:
    // Reads that started before a change finish within one IO cycle
    void waitForReads() const noexcept {
        const uint64_t started = readsStarted_.load(std::memory_order_seq_cst);
        while (readsFinished_.load(std::memory_order_seq_cst) < started) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    struct Slot {
        std::atomic<Buffer*> buffer{nullptr};
        std::atomic<uint32_t> deviceChannelStart{0};
    };

    std::array<Slot, kMaxRoutes> slots_;
    mutable std::atomic<uint64_t> readsStarted_{0};
    mutable std::atomic<uint64_t> readsFinished_{0};
};

using RxRouting = AudioRouting<const TimestampedAudioBuffer>;
using TxRouting = AudioRouting<TimestampedAudioBuffer>;

} // namespace AES67
