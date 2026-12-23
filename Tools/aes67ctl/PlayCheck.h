/// @file PlayCheck.h
/// @brief What would stop an announced stream from playing on this Mac
/// (#383), for browse and add receive --session. Only listens.

#pragma once

#include "Checks.h"
#include "PacketProbe.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How the driver follows PTP on this Mac.
struct PtpHere {
    bool enabled{false};      ///< ptp.json turns it on
    int domain{0};
    std::string grandmaster;  ///< the one the driver is locked to, or ""
    ClockSourceSetting clockSource{};  ///< from streams.json; it can keep PTP off
    bool lockKnown{true};     ///< false: the log with the lock can't be read
    bool isLogCutOff{false};  ///< PtpLog::isCutOff
};

/// Sets what `log` says of the lock.
void readLock(const PtpLog& log, PtpHere& ptp);

/// What a stream is checked against. No value: the file can't be read.
struct ThisMac {
    std::string networkInterface;
    std::optional<PtpHere> ptp;
    std::optional<std::vector<SavedStreamEntry>> streams;  ///< streams.json
    std::vector<std::string> addresses;                    ///< IPv4, of all interfaces
};

/// Counts the packets arriving on a stream's group. Tests pass their own.
using PacketCounter = std::function<ProbeResult(const SDPSession&)>;

/// Counts for a second with probe(), joined on `interfaceAddress`.
PacketCounter countOn(const std::string& interfaceAddress);

/// Each thing that would stop `announced` from playing here, as a line to
/// print; empty if nothing would. Packets are counted only for a stream the
/// driver can take.
std::vector<std::string> playProblems(const SDPSession& announced, const ThisMac& mac, const PacketCounter& count);

/// Whether `announced`, which came from the address `sender`, is a send stream
/// of this Mac: the same group, port and session ID as one in streams.json. The
/// sender counts because streams.json can be a copy from another Mac.
bool isSentHere(const SDPSession& announced, const std::string& sender, const ThisMac& mac);

/// The one sender the driver takes a receive stream from, or "" for any: its
/// source address is empty, 0.0.0.0 or not an IPv4 address (#107).
std::string onlySender(const SDPSession& sdp);

/// "  from 10.0.0.5" for a receive stream with a source address, to follow the
/// stream in list and status; "" without one, or if it is 0.0.0.0.
std::string fromText(const PersistedStreamConfig& stream);

/// Whether status can count a saved stream's packets: it is enabled, names an
/// interface ("auto" too) and goes to a multicast group. A second socket on a unicast
/// stream's port could take the driver's packets.
bool canProbe(const PersistedStreamConfig& stream);

/// NetworkInterfaceDetection::currentState(). Tests pass their own.
using LookUpInterface = std::function<std::optional<NetworkInterfaceDetection::InterfaceState>(
    const std::string& setting, const std::string& destination)>;

/// The end of a saved stream's line in status: its interface, its source
/// address and, if it canProbe(), what describeProbe() says. If the driver isn't
/// loaded, status has said so, and a silent send stream gives no reason.
std::string statusText(const PersistedStreamConfig& stream, const ProbeResult& result,
                       std::chrono::milliseconds duration, bool isDriverLoaded = true,
                       const LookUpInterface& lookUp = NetworkInterfaceDetection::currentState);

/// What setup, add and status say if a receive stream takes this Mac's own send
/// stream: the same group, port and interface, and no source address that
/// names another device (#637). "" if none does. With `added`, only for
/// streams on the groups and ports of those requests.
std::string ownSoundText(const std::vector<SavedStreamEntry>& streams,
                         const std::vector<Setup::StreamRequest>& added = {},
                         const LookUpInterface& lookUp = NetworkInterfaceDetection::currentState);

/// Whether status fails for a saved stream that canProbe(): a send stream that
/// sent nothing, or a receive stream whose packets the driver can't play.
bool isFailing(const PersistedStreamConfig& stream, const ProbeResult& result);

/// The packets that count for a saved stream in status. For a send stream
/// those from this Mac, whose IPv4 addresses are `macAddresses`: which of
/// them the system sends from isn't certain if the interface has several. If
/// there are none, any sender's count. For a receive stream, those the
/// driver would play.
PacketFilter filterFor(const PersistedStreamConfig& stream, const std::vector<std::string>& macAddresses);

/// The packets of a receive stream that the driver would play.
PacketFilter filterFor(const SDPSession& sdp);

/// What status says of a saved stream, from probe() over `duration` with its
/// filterFor().
std::string describeProbe(const PersistedStreamConfig& stream, const ProbeResult& result,
                          std::chrono::milliseconds duration);

}  // namespace Ctl
}  // namespace AES67
