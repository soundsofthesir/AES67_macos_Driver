/// @file AnnouncedGrandmaster.h
/// @brief Which PTP grandmaster the send streams name in their SDP.

#pragma once

#include "../PTP/PtpMessages.h"
#include <optional>

namespace AES67 {

/// The grandmaster to announce next, or nullopt for none: the streams then
/// name this Mac's own clock.
///
/// It goes exactly when PTP lets go of the clock, as another clock may steer
/// the streams from then on. A shorter loss of lock keeps it: PTP's offset
/// still holds, and relocking must not announce the streams again.
/// @param active PTP has the clock (PtpClockControl::active()).
/// @param following The servo is locked or in holdover.
/// @param followed The selected master's grandmaster, if there is a master.
/// @param current The one announced now.
inline std::optional<Ptp::ClockIdentity> nextAnnouncedGrandmaster(
    bool active, bool following, const std::optional<Ptp::ClockIdentity>& followed,
    const std::optional<Ptp::ClockIdentity>& current) {
    if (!active) {
        return std::nullopt;
    }
    return following && followed ? followed : current;
}

} // namespace AES67
