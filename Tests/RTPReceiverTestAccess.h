//
// RTPReceiverTestAccess.h
// AES67 macOS Driver
// Lets a test or the fuzzer pass single packets to an RTPReceiver, without a
// socket or a receive thread (#248).
//

#pragma once

#include "../NetworkEngine/RTP/RTPReceiver.h"
#include <cstdint>

namespace AES67 {
struct RTPReceiverTestAccess {
    /// What start() does, but for the socket and the receive thread
    static bool prepare(RTPReceiver& r) { return r.prepareStreaming(); }
    static void deliver(RTPReceiver& r, const RTP::RTPPacket& packet, uint64_t arrivalHostTime) {
        r.processPacket(packet, arrivalHostTime);
    }
    static void finish(RTPReceiver& r) { r.cleanupFailedStart(); }
    /// The time isConnected() goes by, in place of the real clock. Never 0.
    static void setClock(RTPReceiver& r, int64_t (*nowNs)()) { r.nowNs_ = nowNs; }
};
}  // namespace AES67
