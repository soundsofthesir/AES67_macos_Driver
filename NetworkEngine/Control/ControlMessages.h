//
// ControlMessages.h
// AES67 macOS Driver
// The driver's messages to the apps, as JSON text (Docs/ControlChannel-Plan.md).
//

#pragma once

#include "../Json.h"
#include "../../Shared/Types.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace AES67::Control {

// Plain values in, text out: nothing here asks the driver for anything.
//
// The text is always valid UTF-8 and valid JSON, whatever the strings hold.
// They can come from the network, so each byte that isn't part of a valid
// UTF-8 character becomes U+FFFD. A number that isn't finite is left out, as
// is any field without a value.
//
// No text is longer than kMaxTextBytes, or kMaxReasonBytes for a reason and
// for PtpStatus's three sentences: the apps read the messages again and again,
// and must not have to read what a sender put in a name of thousands of bytes.
// A longer one is cut between two characters and ends in an ellipsis (U+2026),
// which counts too. So two streams can show the same name: apps tell streams
// apart by ID only. They compare IDs as UUIDs, not as text: an entry edited by
// hand can have its ID in capitals, and "aess" writes the same ID in small
// letters.
//
// Adding a field raises kProtocolMinor. Removing one or changing what it
// means raises kProtocolMajor. The files in Tests/ControlMessages show each
// message in full.
inline constexpr int kProtocolMajor = 1;
inline constexpr int kProtocolMinor = 1;  ///< 1 added ReceiveCounters::smallestMarginMs

/// The AES67 device's custom Core Audio properties that hold the messages, each a CFString.
inline constexpr uint32_t kInfoPropertySelector = 0x61657369;     ///< 'aesi'
inline constexpr uint32_t kStatusPropertySelector = 0x61657373;   ///< 'aess'
inline constexpr uint32_t kStreamsPropertySelector = 0x6165736c;  ///< 'aesl'

/// Longest text in a message, in bytes as they are in the message: after
/// invalid bytes are replaced, and with the backslashes JSON needs.
inline constexpr size_t kMaxTextBytes = 128;
inline constexpr size_t kMaxReasonBytes = 512;  ///< for ListedStream::notRunningReason and PtpStatus's sentences

/// "aesi": what this driver can do.
struct DriverInfo {
    int protocolMajor{kProtocolMajor};
    int protocolMinor{kProtocolMinor};
    std::vector<std::string> commands;  ///< the commands "aesq" takes; none if it takes no changes
    std::string loadID;                 ///< random, made each time Core Audio loads the driver
};

/// What sets the rate of the device's clock.
enum class ClockSource {
    Internal,  ///< nothing: it runs at the Mac's own rate, or at the last one set
    Stream,    ///< a receive stream
    Ptp,
};

struct ClockStatus {
    ClockSource source{ClockSource::Internal};
    double sampleRate{0.0};
    bool stable{false};
    uint32_t domain{0};  ///< Core Audio's clock domain, 0 if unknown
};

enum class PtpState { Acquiring, Locked, Holdover };

struct PtpStatus {
    PtpState state{PtpState::Acquiring};
    uint8_t domain{0};
    bool receiving{false};                   ///< its interface is up and its sockets are open
    std::optional<std::string> grandmaster;  ///< "00-1D-C1-FF-FE-D1-7B-F3"
    bool isGrandmaster{false};               ///< this Mac is the grandmaster
    std::optional<double> offsetSamples;     ///< PTP minus the device's clock, while the clock follows PTP
    std::optional<double> pathDelayNs;
    // Sentences for the user, as aes67ctl status prints them from the log
    /// While not locked: a grandmaster that expectedGrandmasters leaves out,
    /// "grandmaster ... announced from ...: not in expectedGrandmasters"
    std::optional<std::string> ignoredGrandmaster;
    /// While there is no master: another domain that has one (Ptp::OtherDomain)
    std::optional<std::string> otherDomain;
    /// While there is a master: how measuring the path delay goes (Ptp::PathDelayMonitor::Report)
    std::optional<std::string> pathDelayReport;
};

/// A receive stream's counters, from 0 at each start of the stream. They mean
/// what they do in StatisticsSnapshot and RTPReceiver::PlacementStatistics.
struct ReceiveCounters {
    uint64_t packetsReceived{0};
    uint64_t packetsLost{0};
    uint64_t malformedPackets{0};
    uint64_t outOfOrderPackets{0};
    uint64_t bytesReceived{0};
    uint64_t lateDrops{0};
    uint64_t earlyDrops{0};
    uint64_t foreignDrops{0};
    uint64_t missedPlayout{0};
    uint64_t reanchors{0};
    std::optional<uint64_t> lastPacketAgeMs;  ///< none before the first packet
    /// The smallest arrival margin of the last whole second, see
    /// RTPReceiver::getMarginsLastSecond(). At most 0 is too late. None without
    /// packets in it, or while the stream isn't running.
    std::optional<double> smallestMarginMs;
};

/// A send stream's counters, as in StatisticsSnapshot and
/// RTPTransmitter::TransmitStatistics.
struct SendCounters {
    uint64_t packetsSent{0};
    uint64_t sendErrors{0};
    uint64_t bytesSent{0};
    uint64_t packetsSkipped{0};  ///< fell too far behind and were not sent
};

enum class StreamState {
    Running,
    WaitingForIO,  ///< a receive stream while no app uses the device
    StartFailed,   ///< the driver tries again by itself; "aesl" says why it failed
};

/// A stream the driver has loaded. Saved streams that it hasn't are only in "aesl".
struct StreamStatus {
    StreamID id;
    StreamState state{StreamState::WaitingForIO};
    bool connected{false};  ///< packets are arriving, or being sent
    std::variant<ReceiveCounters, SendCounters> counters;  ///< which one gives the direction
};

/// "aess": live status.
struct DriverStatus {
    uint64_t madeAtMs{0};  ///< when it was made, in ms since 1970
    ClockStatus clock;
    std::optional<PtpStatus> ptp;  ///< none while PTP is off
    std::vector<StreamStatus> streams;
};

struct ListedStream {
    /// The stream's entry as it is in streams.json, from
    /// StreamConfigManager::configToJSON() or as the file had it. The message
    /// leaves out "customAttributes" and "otherRefClocks", which can hold any
    /// number of texts from the sender's SDP, and cuts long texts. So an entry
    /// from the message must never be saved: streams.json has the whole one.
    JsonValue entry;
    /// False if the driver can't use the entry: fields may be missing or have
    /// the wrong type, so an app must not expect a whole stream.
    bool readable{true};
    /// Why it isn't running, in words for the user. None if it runs, or only
    /// waits for an app to use the device: that is in "aess", and starting
    /// audio must not change the list.
    std::optional<std::string> notRunningReason;
};

/// "aesl": the streams, running and saved.
struct StreamList {
    uint64_t revision{0};  ///< another number after each change, within one load of the driver
    std::vector<ListedStream> streams;
};

std::string toText(const DriverInfo& info);
std::string toText(const DriverStatus& status);
std::string toText(const StreamList& list);

/// `text` as a message may hold it, cut to kMaxReasonBytes.
std::string safeReason(const std::string& text);

} // namespace AES67::Control
