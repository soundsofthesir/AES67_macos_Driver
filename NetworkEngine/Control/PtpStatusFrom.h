/// @file PtpStatusFrom.h
/// @brief What "aess" says about PTP, from the PTP clock's status (#27).

#pragma once

#include "ControlMessages.h"
#include "../Clock/PtpClockSource.h"
#include <cstdint>

namespace AES67::Control {

/// @param receiving PtpClockSource::receiving()
/// @param peerDelay Whether the path delay is measured to the neighbour. PathDelayMonitor doesn't watch that.
/// @param fixedInterface PtpClockSource::hasFixedInterface()
/// @param nowNs Host time in ns
inline PtpStatus ptpStatusFrom(const PtpClockSource::Status& status, uint8_t domain, bool receiving, bool peerDelay,
                               bool fixedInterface, uint64_t nowNs) {
    PtpStatus result;
    result.timeConfirmed = false;
    result.domain = domain;
    result.receiving = receiving;
    result.fixedInterface = fixedInterface;
    if (!receiving) return result;  // `status` has what was true before the interface went

    const Ptp::TimeReceiver::Status& received = status.receiver;
    if (!received.networkInterface.empty()) result.networkInterface = received.networkInterface;
    switch (received.state) {
        case Ptp::Servo::State::Acquiring: result.state = PtpState::Acquiring; break;
        case Ptp::Servo::State::Locked: result.state = PtpState::Locked; break;
        case Ptp::Servo::State::Holdover: result.state = PtpState::Holdover; break;
    }
    result.timeConfirmed = result.state == PtpState::Locked && received.isTimeConfirmed;
    if (*result.timeConfirmed) result.largestPossibleErrorNs = received.largestErrorNs;
    result.isGrandmaster = received.isGrandmaster;
    if (received.grandmaster) {
        result.grandmaster = received.grandmaster->toString();
    } else if (received.master) {
        result.grandmaster = received.master->announce.grandmasterIdentity.toString();
    }
    if (status.active) result.offsetSamples = status.phaseErrorSamples;
    if (received.master && !received.isGrandmaster) {
        if (received.pathDelayNs > 0.0) result.pathDelayNs = received.pathDelayNs;
        if (!peerDelay) {
            result.pathDelayReport = Ptp::describe(received.pathDelayReport, received.master->sender.clock.toString(),
                                                   received.pathDelayNs, nowNs);
        }
    }
    if (result.state != PtpState::Locked) result.ignoredGrandmaster = received.ignoredGrandmaster;
    if (received.otherDomain) {
        result.otherDomain = Ptp::describe(received.otherDomain, domain, received.isGrandmaster);
        result.domainWithClock = received.otherDomain->domain;
    }
    return result;
}

} // namespace AES67::Control
