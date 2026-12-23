/// @file SendDescription.h
/// @brief The description (SDP) of a send stream, for the driver, which
/// announces it over SAP, and for `aes67ctl sdp`, which prints it.

#pragma once

#include "../Driver/SDPParser.h"
#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {

/// The description receivers subscribe from. SDPParser::generate() writes it.
/// The o= version is the one in `saved`.
/// @param saved The stream as it is in streams.json.
/// @param networkInterface The stream's interface setting.
/// @param address The IPv4 address the stream is sent from now.
/// @param grandmaster The one the driver's clock follows, or nullopt for none.
/// @param localMac The MAC address of the interface with `address`, or "".
///        Named as the clock if there is no grandmaster.
SDPSession describeSend(const SDPSession& saved, const std::string& networkInterface, const std::string& address,
                        const std::optional<SdpPtpClock>& grandmaster, const std::string& localMac);

/// RFC 8866 recommends an NTP timestamp for the o= session version. In seconds
/// since the NTP epoch (1900) it keeps a version announced after a restart
/// above any from before, and stays in the 32-bit range of our session IDs
/// until 2036.
uint64_t ntpSeconds();

/// What the driver logs when the grandmaster in its descriptions changes, or
/// goes (nullopt). `aes67ctl sdp` reads it back.
/// @param isRepeat Nothing changed, and the line is only logged again (#613).
std::string grandmasterLogLine(const std::optional<SdpPtpClock>& grandmaster, bool isRepeat = false);

/// Reads a line of the log that holds a grandmasterLogLine().
/// @return false, with `grandmaster` unchanged, if `line` holds none.
bool readGrandmasterLogLine(const std::string& line, std::optional<SdpPtpClock>& grandmaster);

} // namespace AES67
