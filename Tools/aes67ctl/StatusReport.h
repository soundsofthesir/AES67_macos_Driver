/// @file StatusReport.h
/// @brief What `aes67ctl status` prints, from what main.cpp found out.

#pragma once

#include "Checks.h"
#include "LiveStatus.h"
#include "PacketProbe.h"
#include "PlayCheck.h"
#include <chrono>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// Device channels as people count them, from 1: "3" or "1-2".
std::string channelRange(uint16_t first, uint16_t count);

/// Whether PTP needs the log beside the driver's status: that doesn't say why
/// PTP can't start, or that this Mac fails to send as the grandmaster.
bool needsLog(const Control::DriverStatus& status);

/// The driver's own status of PTP in the words of its log lines. `log` is for
/// what the status doesn't say, and only looked at if needsLog().
PtpLog ptpFromDriver(const Control::DriverStatus& status, const PtpLog& log);

/// "48000 Hz, follows PTP"
std::string clockText(const Control::ClockStatus& clock);

/// The rows about the driver, PTP and the clock.
/// @param fileProblem from ptpFileProblem()
void printDriverRows(std::ostream& out, const DriverState& driver, const LiveAnswer& answer, const PtpLog& ptp,
                     const ClockSourceSetting& clockSource, const std::string& fileProblem);

/// A stream of streams.json and what was heard of it.
struct ProbedStream {
    PersistedStreamConfig config;
    ProbeResult result;
};

/// A row for each stream, with one below it for what the driver says of it, if
/// `live` is there. Last the streams that only the driver still has.
void printStreamRows(std::ostream& out, const std::vector<ProbedStream>& streams,
                     const std::optional<LiveStatus>& live, std::chrono::milliseconds probeTime, bool isDriverLoaded,
                     const LookUpInterface& lookUp = NetworkInterfaceDetection::currentState);

}  // namespace Ctl
}  // namespace AES67
