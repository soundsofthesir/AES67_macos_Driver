/// @file SendSdp.h
/// @brief `aes67ctl sdp`: prints the description (SDP) of a send stream, to
/// paste into equipment that asks for one (#581).

#pragma once

#include "Args.h"
#include "../../NetworkEngine/SendDescription.h"
#include "../../NetworkEngine/StreamConfig.h"
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// The running driver, as far as its descriptions depend on it.
struct DriverNow {
    bool isHanging{false};                   ///< Core Audio doesn't answer; true: nothing below is known
    bool isLoaded{false};
    std::optional<double> sampleRate;        ///< the device's, if it can be read
    bool isStartKnown{false};                ///< when coreaudiod started; false: nothing below is known
    bool isFileNewer{false};                 ///< streams.json changed since then, or in the same second
    bool isLogReadable{false};               ///< false: nothing below is known
    bool isClockKnown{false};                ///< the log says what `grandmaster` is, also if it is none
    std::optional<SdpPtpClock> grandmaster;  ///< the one its descriptions name now
    std::optional<bool> isLocked;            ///< by its last line about the lock; nullopt: the log has none
    bool isFollowing{false};                 ///< by that line the clock follows PTP, locked or not
};

/// Sets `isClockKnown`, `grandmaster`, `isLocked` and `isFollowing` from the driver's lines in
/// `log show` output. macOS drops old lines, so a log without a line about the
/// clock doesn't mean that the driver follows none.
void readClockLog(const std::string& logShowOutput, DriverNow& driver);

/// What the command asks this Mac. Tests pass their own.
struct SdpSources {
    std::function<DriverNow()> driver;
    /// The IPv4 address that an interface setting sends to `destination` from, or ""
    std::function<std::string(const std::string& setting, const std::string& destination)> address;
    /// The MAC address of the interface with an IPv4 address, or ""
    std::function<std::string(const std::string& address)> mac;
};

/// Prints to `out` the description of the one send stream of `streams` that
/// the argument names by its name, address or address:port. It is the text
/// that the driver announces, but for the o= version, which is the time now.
/// If the driver doesn't send the stream, or what it says isn't known, there
/// is only a reason on `err`. Remarks go to `err` too, so `out` can be pasted.
/// @return the exit status
int printSdp(const Args& args, const std::vector<SavedStreamEntry>& streams, const SdpSources& mac, std::ostream& out,
             std::ostream& err);

}  // namespace Ctl
}  // namespace AES67
