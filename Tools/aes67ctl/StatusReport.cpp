/// @file StatusReport.cpp
/// @brief What `aes67ctl status` prints.

#include "StatusReport.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <cstdio>
#include <variant>

namespace AES67 {
namespace Ctl {

namespace LogLines = Ptp::LogLines;

namespace {

constexpr size_t kMaxAddressText = 128;
constexpr const char* kUnreadableLog = "unknown: can't read the log (is this an administrator account?)";

std::string withoutPrefix(const char* line) { return std::string(line).substr(std::string(LogLines::kPrefix).size()); }

std::string numberText(const char* format, double value) {
    char text[64];
    std::snprintf(text, sizeof(text), format, value);
    return text;
}

std::string sentence(const std::optional<std::string>& text) {
    return text ? forLog(*text, Control::kMaxReasonBytes) : "";
}

std::string lockFromDriver(const Control::PtpStatus& ptp) {
    if (!ptp.receiving) return withoutPrefix(LogLines::kInterfaceNotUsable);
    if (ptp.state == Control::PtpState::Acquiring) {
        return withoutPrefix(ptp.grandmaster ? LogLines::kAcquiring : LogLines::kNoMaster);
    }
    // A driver that doesn't say whether its time is confirmed is from before it checked
    const bool isConfirmed = ptp.state == Control::PtpState::Locked && ptp.timeConfirmed.value_or(true);
    const bool isHeldOver = ptp.state == Control::PtpState::Holdover;
    std::string text = withoutPrefix(isConfirmed  ? LogLines::kLocked
                                     : isHeldOver ? LogLines::kNoSync
                                                  : LogLines::kUnconfirmed);
    if (ptp.grandmaster) {
        const std::string grandmaster = forLog(*ptp.grandmaster, Control::kMaxTextBytes);
        text = isConfirmed ? withoutPrefix(LogLines::kLockedTo) + " " + grandmaster
                           : text + LogLines::kFollowing + grandmaster;
    }
    if (ptp.isGrandmaster) {
        return text + LogLines::kViaThisMac + ", which is the grandmaster: domain " + std::to_string(ptp.domain) +
               " had none";
    }
    if (isHeldOver) return text;
    if (ptp.pathDelayNs) text += numberText(", path delay %.1f us", *ptp.pathDelayNs / 1000.0);
    // The offset is from the driver's own idea of the time, so without a confirmed one it proves nothing
    if (!isConfirmed) return text;
    if (ptp.largestPossibleErrorNs) {
        text += numberText(", largest possible error %.1f us", *ptp.largestPossibleErrorNs / 1000.0);
    }
    if (ptp.offsetSamples) text += numberText(", offset %+.2f samples", *ptp.offsetSamples);
    return text;
}

struct Counter {
    uint64_t count;
    const char* words;
};

/// ", 3 lost, 4 late", without those that are 0
std::string countersText(const std::vector<Counter>& counters) {
    std::string text;
    for (const auto& [count, words] : counters) {
        if (count > 0) text += ", " + std::to_string(count) + " " + words;
    }
    return text;
}

// The words of the driver's "Stream counters:" lines, which HardwareTesting.md explains
std::string runningText(const Control::ReceiveCounters& counters, bool isConnected) {
    std::string text = "running, " + std::to_string(counters.packetsReceived) + " packets received";
    if (!isConnected && counters.lastPacketAgeMs) {
        text += ", the last one " + std::to_string(*counters.lastPacketAgeMs / 1000) + " s ago";
    }
    return text + countersText({{counters.packetsLost, "lost"},
                                {counters.lateDrops, "late"},
                                {counters.missedPlayout, "read too late to play"},
                                {counters.earlyDrops, "early"},
                                {counters.foreignDrops, "from another sender"},
                                {counters.malformedPackets, "malformed"},
                                {counters.outOfOrderPackets, "out of order"},
                                {counters.reanchors, counters.reanchors == 1 ? "timing restart" : "timing restarts"}});
}

std::string runningText(const Control::SendCounters& counters, bool /*isConnected*/) {
    return "running, " + std::to_string(counters.packetsSent) + " packets sent" +
           countersText({{counters.sendErrors, "failed to send"}, {counters.packetsSkipped, "skipped"}});
}

/// A stream the driver has, from both of its messages.
struct DriverStream {
    std::optional<PersistedStreamConfig> config;  ///< none if the driver can't read the entry
    std::optional<std::string> reason;            ///< why it isn't running
    const Control::StreamStatus* status{nullptr};  ///< none if it isn't loaded
    bool isShown{false};
};

bool isRunning(const DriverStream& stream) {
    return stream.status && stream.status->state == Control::StreamState::Running;
}

std::string driverText(const DriverStream& stream) {
    // One with a reason isn't running, whatever a stream with the same ID does
    if (stream.reason) return "not running: " + forLog(*stream.reason, Control::kMaxReasonBytes);
    if (!stream.status) return "unknown: the driver doesn't say whether it runs";
    switch (stream.status->state) {
        case Control::StreamState::StartFailed: return "not running: it could not start";
        case Control::StreamState::WaitingForIO: return "waiting for an app to use the device";
        case Control::StreamState::Running: break;
    }
    const bool isConnected = stream.status->connected;
    return std::visit([isConnected](const auto& counters) { return runningText(counters, isConnected); },
                      stream.status->counters);
}

std::vector<DriverStream> driverStreams(const LiveStatus& live) {
    std::vector<DriverStream> streams;
    for (const auto& listed : live.list.streams) {
        DriverStream stream;
        if (listed.readable) stream.config = StreamConfigManager::configFromJSON(listed.entry);
        stream.reason = listed.notRunningReason;
        if (stream.config) {
            const auto& all = live.status.streams;
            const auto status = std::find_if(all.begin(), all.end(), [&stream](const Control::StreamStatus& s) {
                return s.id == stream.config->mapping.streamID;
            });
            // The driver keeps a second stream with the ID of a loaded one, but doesn't load it
            const bool isTaken = std::any_of(streams.begin(), streams.end(), [&](const DriverStream& other) {
                return status != all.end() && other.status == &*status;
            });
            if (status != all.end() && !isTaken) stream.status = &*status;
        }
        streams.push_back(std::move(stream));
    }
    return streams;
}

bool isSend(const PersistedStreamConfig& stream) {
    return Setup::directionOf({stream, {}}) == Setup::Direction::Send;
}

/// Whether the two are the same in all that decides what is sent or played.
bool hasSameSettings(const PersistedStreamConfig& a, const PersistedStreamConfig& b) {
    return isSend(a) == isSend(b) && a.enabled == b.enabled && a.networkInterface == b.networkInterface &&
           a.sdp.connectionAddress == b.sdp.connectionAddress && a.sdp.port == b.sdp.port &&
           a.sdp.numChannels == b.sdp.numChannels && a.sdp.encoding == b.sdp.encoding &&
           a.sdp.sampleRate == b.sdp.sampleRate && a.sdp.payloadType == b.sdp.payloadType &&
           a.sdp.ptime == b.sdp.ptime && a.sdp.sourceAddress == b.sdp.sourceAddress && a.sdp.ttl == b.sdp.ttl &&
           a.dscp == b.dscp && a.trimDb == b.trimDb &&
           a.mapping.deviceChannelStart == b.mapping.deviceChannelStart;
}

/// The driver's stream with the ID of a saved one. Two can have the same: the one with its settings first.
DriverStream* findStream(std::vector<DriverStream>& streams, const PersistedStreamConfig& saved) {
    DriverStream* found = nullptr;
    for (auto& stream : streams) {
        if (stream.isShown || !stream.config || stream.config->mapping.streamID != saved.mapping.streamID) continue;
        if (hasSameSettings(*stream.config, saved)) return &stream;
        if (!found) found = &stream;
    }
    return found;
}

/// Whether the driver sends the stream without an error so far.
bool isSending(const DriverStream& stream) {
    const auto* sent = stream.status ? std::get_if<Control::SendCounters>(&stream.status->counters) : nullptr;
    return sent && isRunning(stream) && sent->packetsSent > 0 && sent->sendErrors == 0;
}

/// What the driver says of a saved stream, or "" if the row above has it all.
/// @param isCopy a row above has the driver's stream with the same ID
/// @param loadAdvice the command that has the driver read streams.json
std::string rowFor(const ProbedStream& saved, const DriverStream* stream, bool isCopy, const std::string& loadAdvice) {
    const bool mayRun = stream && stream->status && stream->config->enabled;
    if (!saved.config.enabled && !mayRun) return "";
    if (!stream && isCopy) {
        return "not loaded: a stream above has the same streamID in streams.json. Remove one of the two entries, or give "
               "one another streamID";
    }
    if (!stream) return "not loaded: run " + loadAdvice;
    std::string text = driverText(*stream);
    if (!hasSameSettings(*stream->config, saved.config)) {
        return text + ". This is with its settings from before streams.json changed: run " + loadAdvice;
    }
    const bool isHeard = saved.result.packets > 0 || !saved.result.otherSender.empty();
    if (isSending(*stream) && saved.result.joined && !isHeard) {
        text += ", but none is heard here. Does this terminal have Local Network permission?";
    }
    return text;
}

std::string startOfRow(const PersistedStreamConfig& stream) {
    const bool send = isSend(stream);
    return (send ? "send     " : "receive  ") + forLog(stream.sdp.connectionAddress, kMaxAddressText) + "  " +
           std::to_string(stream.sdp.numChannels) + " ch  " + (send ? "outputs " : "inputs ") +
           channelRange(stream.mapping.deviceChannelStart, stream.sdp.numChannels) + "  ";
}

void printRow(std::ostream& out, const char* label, const std::string& text) {
    if (!text.empty()) out << label << text << std::endl;
}

constexpr const char* kBelow = "         ";  // as wide as a label

}  // namespace

std::string channelRange(uint16_t first, uint16_t count) {
    return count == 1 ? std::to_string(first + 1) : std::to_string(first + 1) + "-" + std::to_string(first + count);
}

bool needsLog(const Control::DriverStatus& status) {
    return status.ptp && (!status.ptp->receiving || status.ptp->isGrandmaster);
}

PtpLog ptpFromDriver(const Control::DriverStatus& status, const PtpLog& log) {
    PtpLog ptp;
    ptp.isLive = true;
    ptp.isOff = !status.ptp;
    if (ptp.isOff) return ptp;
    ptp.lock = lockFromDriver(*status.ptp);
    ptp.pathDelay = sentence(status.ptp->pathDelayReport);
    ptp.otherDomain = sentence(status.ptp->otherDomain);
    ptp.ignored = sentence(status.ptp->ignoredGrandmaster);
    if (!status.ptp->receiving) ptp.cannotStart = log.readable ? log.cannotStart : kUnreadableLog;
    if (status.ptp->isGrandmaster) ptp.sendFailure = log.readable ? log.sendFailure : kUnreadableLog;
    return ptp;
}

std::string clockText(const Control::ClockStatus& clock) {
    std::string text = clock.sampleRate > 0.0 ? numberText("%.0f Hz, ", clock.sampleRate) : "";
    switch (clock.source) {
        case Control::ClockSource::Internal: return text + "follows neither PTP nor a stream";
        case Control::ClockSource::Stream: text += "follows a receive stream"; break;
        case Control::ClockSource::Ptp: text += "follows PTP"; break;
    }
    return clock.stable ? text : text + ", not stable yet";
}

void printDriverRows(std::ostream& out, const DriverState& driver, const LiveAnswer& answer, const PtpLog& ptp,
                     const ClockSourceSetting& clockSource, const std::string& fileProblem) {
    printRow(out, "driver   ", driverProblem(driver));
    printRow(out, "driver   ", answer.problem);
    printRow(out, "ptp      ", lockText(ptp, clockSource, fileProblem));
    printRow(out, "start    ", ptp.cannotStart);
    printRow(out, "sending  ", ptp.sendFailure);
    printRow(out, "ignored  ", ptp.ignored);
    printRow(out, "domain   ", ptp.otherDomain);
    printRow(out, "delay    ", ptp.pathDelay);
    if (answer.live) printRow(out, "clock    ", clockText(answer.live->status.clock));
}

void printStreamRows(std::ostream& out, const std::vector<ProbedStream>& streams,
                     const std::optional<LiveStatus>& live, std::chrono::milliseconds probeTime, bool isDriverLoaded,
                     const LookUpInterface& lookUp) {
    std::vector<DriverStream> loaded = live ? driverStreams(*live) : std::vector<DriverStream>{};
    const std::string loadAdvice = live && live->canReload ? "sudo aes67ctl reload"
                                                           : "sudo aes67ctl restart (it interrupts all sound)";
    for (const auto& saved : streams) {
        std::string row;
        if (live) {
            DriverStream* const stream = findStream(loaded, saved.config);
            if (stream) stream->isShown = true;
            const bool isCopy = std::any_of(loaded.begin(), loaded.end(), [&saved](const DriverStream& other) {
                return other.isShown && other.config && other.config->mapping.streamID == saved.config.mapping.streamID;
            });
            row = rowFor(saved, stream, isCopy, loadAdvice);
        }
        // With a row of its own below, "driver not loaded, or ..." would be a guess against what is known
        out << startOfRow(saved.config)
            << statusText(saved.config, saved.result, probeTime, isDriverLoaded && row.empty(), lookUp) << std::endl;
        printRow(out, kBelow, row);
    }
    for (const auto& stream : loaded) {
        if (stream.isShown || !stream.config || !stream.status) continue;
        out << startOfRow(*stream.config) << "no longer in streams.json" << std::endl;
        printRow(out, kBelow, driverText(stream));
    }
}

}  // namespace Ctl
}  // namespace AES67
