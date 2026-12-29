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
#include <string_view>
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
/// 1 added ReceiveCounters::smallestMarginMs. 2 added "aesd" and, in "aess",
/// PtpStatus::networkInterface, fixedInterface and domainWithClock, StreamStatus's
/// networkInterface, runningForMs and nextTryInMs, and
/// ReceiveCounters::wrongFormat, the commands "add" and "remove", and
/// DriverStatus::outputLatencySamples. 3 added PtpStatus::timeConfirmed and
/// largestPossibleErrorNs.
inline constexpr int kProtocolMinor = 3;

/// The AES67 device's custom Core Audio properties that hold the messages, each a CFString.
inline constexpr uint32_t kInfoPropertySelector = 0x61657369;     ///< 'aesi'
inline constexpr uint32_t kStatusPropertySelector = 0x61657373;   ///< 'aess'
inline constexpr uint32_t kStreamsPropertySelector = 0x6165736c;  ///< 'aesl'
inline constexpr uint32_t kDescriptionsPropertySelector = 0x61657364;  ///< 'aesd'

/// Longest text in a message, in bytes as they are in the message: after
/// invalid bytes are replaced, and with the backslashes JSON needs.
inline constexpr size_t kMaxTextBytes = 128;
inline constexpr size_t kMaxReasonBytes = 512;  ///< for ListedStream::notRunningReason and PtpStatus's sentences
/// For StreamDescription::sdp. A longer one is left out, as part of one is of
/// no use. So is one that isn't valid UTF-8, which JSON can't hold unchanged. The driver announces at most SAPAnnouncer::kMaxSdpBytes, so only
/// one full of bytes that JSON writes longer can reach this.
inline constexpr size_t kMaxDescriptionBytes = 4096;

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
    PtpState state{PtpState::Acquiring};     ///< the servo's, which decides whether the clock follows PTP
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
    std::optional<uint8_t> domainWithClock;       ///< the domain that otherDomain names
    std::optional<std::string> networkInterface;  ///< "en0": the one it uses now, also if ptp.json names none
    /// ptp.json names the interface. Without it PTP can move to another one, so
    /// the last networkInterface isn't surely the one that failed.
    bool fixedInterface{false};
    /// The last packets confirm the servo's time (Ptp::TimeCheck). Only with
    /// Locked; the Mac's own time as the grandmaster always is. Without it, apps
    /// say "unlocked" and not "locked". None from a driver before 1.3.
    std::optional<bool> timeConfirmed;
    /// How far off the time can be, while timeConfirmed: Ptp::TimeCheck::largestErrorNs().
    /// None with peer delay, and while this Mac is the grandmaster.
    std::optional<double> largestPossibleErrorNs;
};

/// A packet that isn't in the stream's format. A packet doesn't say how many
/// channels or bits it has, so this is all that is certain.
struct WrongFormat {
    uint8_t payloadType{0};
    uint32_t payloadBytes{0};  ///< bytes of audio in the packet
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
    /// The last packet that malformedPackets counts, if its payload type or its
    /// size was wrong. It can be an old one: only a rising malformedPackets
    /// says that such packets arrive now. None while the stream isn't running.
    std::optional<WrongFormat> wrongFormat;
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
    /// "en0": the one it uses now, also if its entry names none. None while it
    /// isn't running, and for a unicast receive stream, which takes its packets
    /// from every interface.
    std::optional<std::string> networkInterface;
    /// Since its last start, also one the driver made by itself, as after a
    /// change of the network or a move to other channels. None while it isn't running.
    std::optional<uint64_t> runningForMs;
    /// Until the driver tries a failed start again: 0 if it is about to. It
    /// looks once a second, so the try can come that much later.
    std::optional<uint64_t> nextTryInMs;
};

/// "aess": live status.
struct DriverStatus {
    uint64_t madeAtMs{0};  ///< when it was made, in ms since 1970
    ClockStatus clock;
    std::optional<PtpStatus> ptp;  ///< none while PTP is off
    /// What the device tells apps about its output, from the longest packets it
    /// sends. The driver raises it for a new send stream with longer ones, and
    /// the device's sound can then stop for a moment.
    std::optional<uint32_t> outputLatencySamples;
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

struct StreamDescription {
    StreamID id;
    std::string sdp;  ///< as it is announced now, with its line ends
};

/// "aesd": the SDP of each send stream that is announced. A unicast stream
/// isn't, nor is one that doesn't run. The Manager app reads it once a second
/// while its advanced view shows a send stream. It isn't part of "aess", which
/// is read all the time that the window is open, nor of "aesl", which could
/// then pass the 1 MB that Core Audio is known to carry.
struct StreamDescriptions {
    std::vector<StreamDescription> descriptions;
};

std::string toText(const DriverInfo& info);
std::string toText(const DriverStatus& status);
std::string toText(const StreamList& list);
std::string toText(const StreamDescriptions& descriptions);

/// `text` as a message may hold it, cut to kMaxReasonBytes.
std::string safeReason(const std::string& text);
/// The same for a name, cut to kMaxTextBytes.
std::string safeName(const std::string& text);

/// Whether all of `text` is valid UTF-8.
bool isUtf8(std::string_view text);

} // namespace AES67::Control
