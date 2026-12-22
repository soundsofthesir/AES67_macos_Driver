/// @file RtpReception.h
/// @brief How a receive stream hears its sender, for RTCP receiver reports
/// (RFC 3550 6.4.1, A.3 and A.8).

#pragma once

#include "RtpSequenceTracker.h"
#include "SimpleRTP.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace AES67 {

/// The counts at one moment, since tracking of this sender started.
struct RtpReception {
    uint32_t ssrc{0};             // the sender
    uint32_t restarts{0};         // changes when the counts below start over
    uint64_t firstSequence{0};
    uint64_t highestSequence{0};  // extended with the count of wraps
    uint64_t received{0};         // late packets and duplicates too, as the RFC has it
    uint32_t jitter{0};           // in RTP timestamp units
    /// Where its packets come from: IPv4, network byte order. A new address
    /// counts only after a second of packets from it alone, so a few made-up
    /// ones can't change it, and a sender that moved is followed.
    uint32_t address{0};
};

/// Written by the receive thread, read by any other. Neither waits for the
/// other: two copies, published as in MediaClock.
class RtpReceptionStats {
public:
    /// Receive thread, once for each packet of the stream.
    /// @param update what the stream's RtpSequenceTracker said of the packet
    void onPacket(const RtpSequenceTracker::Update& update, const RTP::RTPPacket& packet, uint64_t arrivalNs,
                  uint32_t sampleRate) noexcept {
        if (!update.counted) return;
        const RTP::RTPHeader& header = packet.header;
        if (update.restarted) {
            current_ = {header.ssrc, current_.restarts + 1, header.sequenceNumber, header.sequenceNumber, 0, 0,
                        packet.source.s_addr};
            jitter_ = 0.0;
            newAddressPackets_ = 0;
        } else {
            if (!update.outOfOrder) current_.highestSequence += static_cast<uint64_t>(update.lostDelta + 1);
            addJitter(header.timestamp, arrivalNs, sampleRate);
            followAddress(packet.source.s_addr);
        }
        lastTimestamp_ = header.timestamp;
        lastArrivalNs_ = arrivalNs;
        ++current_.received;
        current_.jitter = static_cast<uint32_t>(jitter_);
        publish();
    }

    /// Forget what was received. Only while no receive thread runs.
    /// @param packetsPerSecond the stream's
    void reset(uint32_t packetsPerSecond) noexcept {
        packetsPerSecond_ = packetsPerSecond;
        const uint32_t restarts = current_.restarts;  // so that the next counts are seen to start over
        current_ = {};
        current_.restarts = restarts;
        publish();
    }

    /// Any thread. Empty before the first packet.
    std::optional<RtpReception> snapshot() const noexcept {
        for (;;) {
            const uint32_t before = version_.load(std::memory_order_acquire);
            const RtpReception copy = slots_[before & 1u].load();
            std::atomic_thread_fence(std::memory_order_acquire);
            if (version_.load(std::memory_order_relaxed) != before) continue;
            if (copy.received == 0) return std::nullopt;
            return copy;
        }
    }

private:
    void followAddress(uint32_t address) noexcept {
        if (address == current_.address || address != newAddress_) newAddressPackets_ = 0;
        if (address == current_.address) return;
        newAddress_ = address;
        if (++newAddressPackets_ >= packetsPerSecond_) current_.address = address;
    }

    void addJitter(uint32_t timestamp, uint64_t arrivalNs, uint32_t sampleRate) noexcept {
        const double arrived = static_cast<double>(static_cast<int64_t>(arrivalNs - lastArrivalNs_)) * sampleRate / 1e9;
        const double apart = std::abs(arrived - static_cast<double>(static_cast<int32_t>(timestamp - lastTimestamp_)));
        // Over a second is a jump in the timestamps, not the network's jitter
        if (apart <= sampleRate) jitter_ += (apart - jitter_) / 16.0;
    }

    void publish() noexcept {
        const uint32_t version = version_.load(std::memory_order_relaxed);
        version_.store(version + 1, std::memory_order_release);  // readers move to slot 1
        std::atomic_thread_fence(std::memory_order_release);
        slots_[0].store(current_);
        version_.store(version + 2, std::memory_order_release);  // and back to slot 0
        std::atomic_thread_fence(std::memory_order_release);
        slots_[1].store(current_);
    }

    struct Slot {
        std::atomic<uint32_t> ssrc{0};
        std::atomic<uint32_t> restarts{0};
        std::atomic<uint64_t> firstSequence{0};
        std::atomic<uint64_t> highestSequence{0};
        std::atomic<uint64_t> received{0};
        std::atomic<uint32_t> jitter{0};
        std::atomic<uint32_t> address{0};

        RtpReception load() const noexcept {
            constexpr auto relaxed = std::memory_order_relaxed;
            return {ssrc.load(relaxed),            restarts.load(relaxed), firstSequence.load(relaxed),
                    highestSequence.load(relaxed), received.load(relaxed), jitter.load(relaxed),
                    address.load(relaxed)};
        }

        void store(const RtpReception& from) noexcept {
            constexpr auto relaxed = std::memory_order_relaxed;
            ssrc.store(from.ssrc, relaxed);
            restarts.store(from.restarts, relaxed);
            firstSequence.store(from.firstSequence, relaxed);
            highestSequence.store(from.highestSequence, relaxed);
            received.store(from.received, relaxed);
            jitter.store(from.jitter, relaxed);
            address.store(from.address, relaxed);
        }
    };

    // Receive thread only
    RtpReception current_;
    double jitter_{0.0};
    uint32_t lastTimestamp_{0};
    uint64_t lastArrivalNs_{0};
    uint32_t packetsPerSecond_{1000};
    uint32_t newAddress_{0};         // other than current_.address
    uint32_t newAddressPackets_{0};  // from it, with none from elsewhere between them

    std::atomic<uint32_t> version_{0};
    Slot slots_[2];
};

} // namespace AES67
