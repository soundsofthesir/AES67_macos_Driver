/// @file PtpOwnMaster.h
/// @brief This Mac's clock as the PTP grandmaster, when the network has none (#380).

#pragma once

#include "PtpBestMaster.h"
#include "PtpMessages.h"
#include "PtpServo.h"
#include <cmath>
#include <cstdint>

namespace AES67 {
namespace Ptp {

/// The time this Mac gives out as grandmaster, and when its next Announce and
/// Sync are due. The TimeReceiver decides when to begin and end, and sends.
///
/// The time starts at the system clock's and then runs at host time's rate. It
/// doesn't follow later changes of the system clock, which can step. Its
/// Announces leave ptpTimescale unset, as it is not TAI.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class OwnMaster {
public:
    static constexpr int8_t kLogSyncInterval = -3;     // 8 a second, the AES67 media profile's default
    static constexpr int8_t kLogDelayReqInterval = 0;  // asks for one Delay_Req a second, in multicast answers

    explicit OwnMaster(int8_t logAnnounceInterval) : logAnnounceInterval_(logAnnounceInterval) {}

    bool active() const { return active_; }

    /// Be the grandmaster from hostNs on, with wallNs as the time then.
    void begin(uint64_t hostNs, uint64_t wallNs) {
        active_ = true;
        clock_ = Servo::Estimate{hostNs, wallNs, 1.0};
        nextAnnounceNs_ = nextSyncNs_ = hostNs;
    }
    void end() { active_ = false; }

    /// Our time as a line in host time, as the servo gives a master's
    const Servo::Estimate& clock() const { return clock_; }

    Timestamp timeAt(uint64_t hostNs) const {
        constexpr uint64_t kNanosPerSecond = 1000000000ULL;
        const uint64_t time = clock_.masterAt(hostNs);
        return Timestamp{time / kNanosPerSecond, static_cast<uint32_t>(time % kNanosPerSecond)};
    }

    /// This Mac as its Announces describe it. Every field the best master
    /// algorithm compares has the worst value a grandmaster may have, so any
    /// other grandmaster wins. Between two Macs that both send, the lower identity does.
    Candidate candidate(const PortIdentity& self) const {
        Candidate own;
        own.sender = self;
        own.logAnnounceInterval = logAnnounceInterval_;
        own.announce.grandmasterPriority1 = 255;
        own.announce.grandmasterClockClass = 248;  // a default clock, not traceable to any reference
        own.announce.grandmasterClockAccuracy = 0xFE;
        own.announce.grandmasterOffsetScaledLogVariance = 0xFFFF;
        own.announce.grandmasterPriority2 = 255;
        own.announce.grandmasterIdentity = self.clock;
        return own;
    }

    /// @return true if one is to be sent now; the next is due an interval later.
    bool announceDue(uint64_t nowNs) { return due(nextAnnounceNs_, nowNs, logAnnounceInterval_); }
    bool syncDue(uint64_t nowNs) { return due(nextSyncNs_, nowNs, kLogSyncInterval); }

private:
    static bool due(uint64_t& nextNs, uint64_t nowNs, int8_t logInterval) {
        if (nowNs < nextNs) return false;
        const auto intervalNs = static_cast<uint64_t>(std::ldexp(1e9, logInterval));
        nextNs += intervalNs;
        if (nextNs <= nowNs) nextNs = nowNs + intervalNs;  // held up: skip those missed
        return true;
    }

    int8_t logAnnounceInterval_;
    bool active_{false};
    Servo::Estimate clock_;
    uint64_t nextAnnounceNs_{0};
    uint64_t nextSyncNs_{0};
};

} // namespace Ptp
} // namespace AES67
