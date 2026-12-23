/// @file PtpSyncPairer.h
/// @brief Pairs a two-step master's Syncs with their Follow_Ups.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>

namespace AES67 {
namespace Ptp {

/// One Sync's timestamps: t2 (our receive time) and t1 (the master's send
/// time, from the Follow_Up), with both messages' corrections added up.
struct SyncSample {
    uint64_t hostReceiveNs;
    uint64_t preciseOriginNs;
    double correctionNs;
};

/// Matches a Sync and its Follow_Up by sequenceId, in either order.
///
/// The last kHeld of each wait. When the receive thread wakes late it reads
/// every waiting Sync before the first Follow_Up, and with only the latest
/// message held none of them paired (#508). A message whose partner was lost
/// must not wait for the 16-bit sequenceId to come round again and pair with
/// an unrelated one (#56), so a message kHeld or more sequenceIds behind an
/// arriving one is dropped. Samples come out in sequence order: a pair drops
/// everything older. Not thread-safe.
class SyncPairer {
public:
    /// Messages of each kind held: one second of Syncs at 8 a second. With
    /// more than this waiting, the newest kHeld pair.
    static constexpr int kHeld = 8;

    std::optional<SyncSample> onSync(uint16_t sequenceId, uint64_t hostReceiveNs, double correctionNs) {
        const auto followUp = arrive(syncs_, followUps_, Message{sequenceId, hostReceiveNs, correctionNs});
        if (!followUp) return std::nullopt;
        return SyncSample{hostReceiveNs, followUp->ns, correctionNs + followUp->correctionNs};
    }

    std::optional<SyncSample> onFollowUp(uint16_t sequenceId, uint64_t preciseOriginNs, double correctionNs) {
        const auto sync = arrive(followUps_, syncs_, Message{sequenceId, preciseOriginNs, correctionNs});
        if (!sync) return std::nullopt;
        return SyncSample{sync->ns, preciseOriginNs, sync->correctionNs + correctionNs};
    }

    void reset() {
        syncs_ = {};
        followUps_ = {};
    }

private:
    struct Message {
        uint16_t sequenceId;
        uint64_t ns;  // t2 for a Sync, t1 for a Follow_Up
        double correctionNs;
    };
    using Held = std::array<std::optional<Message>, kHeld>;  // by sequenceId modulo kHeld

    /// How far `later` is ahead of `earlier`, across the wrap; negative if behind.
    static int ahead(uint16_t later, uint16_t earlier) {
        return static_cast<int16_t>(static_cast<uint16_t>(later - earlier));
    }

    /// The partner of `message` if it waits in `partners`; otherwise `message` waits in `own`.
    static std::optional<Message> arrive(Held& own, Held& partners, const Message& message) {
        for (auto& held : own) {
            // Either way: far behind the last one, the master started its count again
            if (held && std::abs(ahead(message.sequenceId, held->sequenceId)) >= kHeld) held.reset();
        }
        for (auto& held : partners) {
            // Not those far ahead: after a late wake-up the oldest Follow_Ups
            // come while the newest Syncs wait
            if (held && ahead(message.sequenceId, held->sequenceId) >= kHeld) held.reset();
        }
        const size_t slot = message.sequenceId % kHeld;
        if (!partners[slot] || partners[slot]->sequenceId != message.sequenceId) {
            own[slot] = message;
            return std::nullopt;
        }
        const Message partner = *partners[slot];
        for (Held* const side : {&own, &partners}) {
            for (auto& held : *side) {
                if (held && ahead(message.sequenceId, held->sequenceId) >= 0) held.reset();
            }
        }
        return partner;
    }

    Held syncs_;
    Held followUps_;
};

} // namespace Ptp
} // namespace AES67
