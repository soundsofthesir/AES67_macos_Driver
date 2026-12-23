/// @file PtpSettings.h
/// @brief Whether and how the driver runs PTP (ptp.json).

#pragma once

#include "../Dscp.h"
#include "PtpMessages.h"
#include "PtpServo.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ptp {

/// The driver's PTP settings. PTP is off unless a settings file turns it
/// on: a time receiver sends Delay_Req packets onto the network, so it
/// never starts unasked. Anything malformed leaves it off.
///
/// ptp.json, next to streams.json:
///   { "enabled": true, "interface": "en0", "domain": 0, "hybrid": false, "dscp": 46 }
/// "interface" is a name, an address, or "" for the one that routes the PTP group;
/// "hybrid" sends Delay_Req unicast to the master; "dscp" (optional, 0 to
/// 63) marks every PTP packet sent; "kernelSendTime" (optional, default
/// false) takes t3 from our own looped-back Delay_Req's kernel stamp, which
/// is not yet measured on hardware (#122, #143); "grandmaster" (optional,
/// default false) lets the Mac be the grandmaster when its domain has none (#380);
/// "peerDelay" (optional, default false) measures the delay peer to peer
/// instead of end to end, and can't be on together with "hybrid" (#349).
/// "expectedGrandmasters" (optional) names the only grandmasters to follow
/// (#150). Left out, the driver follows any:
///   "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"]
/// "servo" (optional) changes the servo's tuning. Each setting in it is
/// optional, and one left out keeps its Servo::Config default:
///   "servo": { "windowSeconds": 64, "lockThresholdNs": 100000,
///              "holdoverLimitSeconds": 60, "maxRateErrorPpm": 500 }
/// The ranges are in PtpSettings.cpp. "holdoverLimitSeconds" must be below
/// "windowSeconds"; left out with a window of 60 s or less, it is 4 s below it.
struct Settings {
    bool enabled{false};
    std::string networkInterface;
    uint8_t domain{0};
    bool unicastDelayRequests{false};
    uint8_t dscp{kDscpPtp};
    bool kernelSendTime{false};
    bool grandmaster{false};
    bool peerDelay{false};
    std::vector<ClockIdentity> expectedGrandmasters;  // empty: any
    Servo::Config servo;
    /// Keys in the file that this version doesn't know, one in "servo" as
    /// "servo.key". They change nothing, but one may be a misspelled setting,
    /// so the driver logs them (#419)
    std::vector<std::string> unknownKeys;

    /// Largest ptp.json that is read (#160). One with every setting is under 1 KB.
    static constexpr size_t kMaxFileBytes = 64u << 10;

    /// Parse a settings file's contents. Off (defaults) if malformed.
    static Settings parse(const std::string& json, std::string* error = nullptr);

    /// Read the first settings file found: AES67_PTP_CONFIG_PATH if set (and
    /// then only that), otherwise the user's and then the system's
    /// Application Support/AES67Driver/ptp.json.
    /// Off if there is none, or if it is malformed or over kMaxFileBytes (`error` says why).
    static Settings load(std::string* foundAt = nullptr, std::string* error = nullptr);

    static std::vector<std::string> searchPaths();

    /// For tests: AES67_PTP_EVENT_PORT moves the event port off 319, and the
    /// general port to the one after it, so a test master on lo0 doesn't
    /// meet a PTP daemon on the host. Unset, or not a port from 1024 to
    /// 65534: no override. Not a setting: 1588 fixes the ports at 319 and 320.
    static std::optional<uint16_t> eventPortOverride();
};

} // namespace Ptp
} // namespace AES67
