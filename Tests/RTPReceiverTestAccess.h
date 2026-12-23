//
// RTPReceiverTestAccess.h
// AES67 macOS Driver
// Lets a test or the fuzzer pass single packets to an RTPReceiver, without a
// socket or a receive thread (#248).
//

#pragma once

#include "../NetworkEngine/RTP/RTPReceiver.h"
#include <chrono>
#include <cstdint>
#include <optional>

namespace AES67 {
struct RTPReceiverTestAccess {
    /// What start() does, but for the socket and the receive thread
    static bool prepare(RTPReceiver& r) {
        r.hostNow_ = []() noexcept { return seenHostTime; };
        return r.prepareStreaming();
    }
    static void deliver(RTPReceiver& r, const RTP::RTPPacket& packet, uint64_t arrivalHostTime) {
        deliver(r, packet, arrivalHostTime, arrivalHostTime);
    }
    /// As if the receive thread was held up, and looks at the packet and at
    /// PTP's offset at `seenAt`
    static void deliver(RTPReceiver& r, const RTP::RTPPacket& packet, uint64_t arrivalHostTime, uint64_t seenAt) {
        seenHostTime = seenAt;
        r.processPacket(packet, arrivalHostTime);
    }
    /// The re-anchor line the receive thread would log now, if any
    static std::optional<ReanchorLog::Line> takeReanchorLine(RTPReceiver& r) {
        return r.reanchorLog_.take(ReanchorLog::Time(std::chrono::nanoseconds(r.nowNs_())));
    }
    static void finish(RTPReceiver& r) { r.cleanupFailedStart(); }
    /// The time isConnected() goes by, in place of the real clock. Never 0.
    static void setClock(RTPReceiver& r, int64_t (*nowNs)()) { r.nowNs_ = nowNs; }

private:
    inline static uint64_t seenHostTime{0};  // host time as deliver() gave it last
};
}  // namespace AES67
