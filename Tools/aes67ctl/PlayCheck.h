/// @file PlayCheck.h
/// @brief What would stop an announced stream from playing on this Mac
/// (#383), for browse and add receive --session. Only listens.

#pragma once

#include "PacketProbe.h"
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
};

/// What a stream is checked against. No value: the file can't be read.
struct ThisMac {
    std::string networkInterface;
    std::optional<PtpHere> ptp;
    std::optional<std::vector<SavedStreamEntry>> streams;  ///< streams.json
};

/// Counts the packets arriving on a stream's group. Tests pass their own.
using PacketCounter = std::function<ProbeResult(const SDPSession&)>;

/// Counts for a second with probe(), joined on `interfaceAddress`.
PacketCounter countOn(const std::string& interfaceAddress);

/// Each thing that would stop `announced` from playing here, as a line to
/// print; empty if nothing would. Packets are counted only for a stream the
/// driver can take.
std::vector<std::string> playProblems(const SDPSession& announced, const ThisMac& mac, const PacketCounter& count);

/// "48 kHz", "44.1 kHz"
std::string rateText(uint32_t sampleRate);

}  // namespace Ctl
}  // namespace AES67
