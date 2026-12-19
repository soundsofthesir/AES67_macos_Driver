/// @file Browse.h
/// @brief aes67ctl browse: the streams announced over SAP, and finding one by
/// name for add receive --session (#376). Only listens.

#pragma once

#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long add receive --session listens. Our own announcer repeats every
/// 20 to 40 s, and AES67 devices about every 30 s.
constexpr std::chrono::seconds kSessionWait{45};

/// One line of browse output, in the style of list:
/// "239.69.12.1:5004  8 ch  L24  48 kHz  1 ms  10.46.70.20  Stage Box 1-8".
/// The name comes from the network, so control characters print as '?'.
std::string sessionLine(const DiscoveredSession& session);

/// The sessions named exactly `name`, and on `group` unless it is empty.
std::vector<DiscoveredSession> sessionsNamed(const std::vector<DiscoveredSession>& sessions, const std::string& name,
                                             const std::string& group = "");

/// Print each session as it is first heard or changes, for `duration`, or
/// until interrupted when `duration` is zero. Returns an exit code.
int browse(const std::string& interfaceAddress, std::chrono::seconds duration);

/// The session named `name` on `interfaceAddress`. With `group`, the first
/// one heard on it, within `timeout`. Without, the one heard in the whole
/// of `timeout`, since another device may announce the same name later.
/// nullopt with `error` set if none is heard, or more than one matches.
std::optional<DiscoveredSession> findSession(const std::string& name, const std::string& group,
                                             const std::string& interfaceAddress, std::chrono::seconds timeout,
                                             std::string* error);

}  // namespace Ctl
}  // namespace AES67
