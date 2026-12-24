/// @file StreamSetup.h
/// @brief Builds streams.json entries from a few choices (aes67ctl, Manager).
///
/// The driver reads streams.json only at load. These helpers turn "send the
/// Mac's output to this group on this interface" into an entry the driver
/// accepts, and merge it into the file's existing entries without losing any.
/// They never touch the network or the file system.

#pragma once

#include "StreamConfig.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Setup {

enum class Direction { Send, Receive };

/// The most channels in one stream this tool writes, send or receive:
/// AES67 (and ST 2110-30) streams carry at most 8 (#171). The driver holds
/// send streams to the same limit (kMaxSendStreamChannels) but accepts wider
/// receive streams, which can be written by hand.
constexpr uint16_t kMaxStreamChannels = kMaxSendStreamChannels;
constexpr uint16_t kDefaultPort = 5004;

struct StreamRequest {
    Direction direction{Direction::Send};
    std::string group;               ///< IPv4 multicast address
    uint16_t port{kDefaultPort};
    uint16_t channels{2};            ///< 2: the Mac's stereo output
    uint16_t firstDeviceChannel{0};  ///< 0-based; outputs 0-1 carry the Mac's stereo
    std::string networkInterface;    ///< "en10"; required
    std::string name;                ///< session name; empty = a default from the group
    uint8_t ttl{32};
    // The format. aes67ctl changes it only for a receive stream (#580)
    uint8_t payloadType{97};
    std::string encoding{"L24"};
    uint32_t sampleRate{48000};
    double packetTimeMs{1.0};
};

/// A complete entry for `request`: its format, a new stream ID and, for a
/// send stream, a random session ID and `interfaceAddress` as its source.
/// nullopt with `error` set if the request can't be a stream, or the driver
/// would refuse its format.
std::optional<PersistedStreamConfig> buildStream(const StreamRequest& request,
                                                 const std::string& interfaceAddress,
                                                 std::string* error);

/// A receive entry for a session announced on the network (aes67ctl add
/// receive --session, #376): its address, port, format and clock as
/// announced, on `networkInterface` from device input `firstDeviceChannel`
/// (0-based). nullopt with `error` set if the address isn't IPv4 multicast,
/// the channels don't fit the device, or the driver couldn't receive it.
std::optional<PersistedStreamConfig> buildAnnouncedReceive(const SDPSession& announced,
                                                           const std::string& networkInterface,
                                                           uint16_t firstDeviceChannel,
                                                           std::string* error);

/// The same for any address the driver can receive: it takes unicast too, from
/// an SDP that someone gives it. The driver checks the address itself.
std::optional<PersistedStreamConfig> buildReceive(const SDPSession& announced, const std::string& networkInterface,
                                                  uint16_t firstDeviceChannel, std::string* error);

/// The interface that the driver uses now for a stream's setting and address,
/// or "" if that isn't known.
using InterfaceOf = std::function<std::string(const std::string& setting, const std::string& destination)>;

/// `stream` with what it keeps of the entry in `existing` that it replaces, one
/// with the same group, port and direction, if there is one: see addStream().
PersistedStreamConfig withSavedFields(PersistedStreamConfig stream, const std::vector<SavedStreamEntry>& existing,
                                      const InterfaceOf& interfaceOf = {});

/// `existing` with `stream` added. An entry on the same group, port and
/// direction is replaced (as the driver does); every other entry, readable
/// or not, is kept as written. nullopt with `error` set if `stream`'s
/// device channels overlap another entry of the same direction, disabled
/// ones included. Only channels that an enabled entry it replaces already
/// shares with a disabled one may stay shared. The new entry keeps the
/// "trimDb" of the one it replaces. A send stream also keeps its session ID,
/// with a higher version. A receive stream keeps its source address, unless
/// `stream` has one, comes from another sender's description, or is on
/// another interface (#629). `interfaceOf` tells that for an old entry without
/// an interface or with an address as its setting; if it can't, the source
/// address stays.
std::optional<std::vector<SavedStreamEntry>> addStream(const std::vector<SavedStreamEntry>& existing,
                                                       const PersistedStreamConfig& stream,
                                                       std::string* error,
                                                       const InterfaceOf& interfaceOf = {});

/// The receive stream in `existing` that addStream() would replace with
/// `stream` although its format or channel count differs, with both formats
/// (#590). Empty if there is none.
std::string replacedReceiveFormat(const std::vector<SavedStreamEntry>& existing, const PersistedStreamConfig& stream);

/// The send streams `request` is written as (#171): `request` itself when it
/// has at most kMaxStreamChannels channels, otherwise parts of that many (the
/// last may have fewer). For a stream named "Desk" the parts are "Desk 1-8",
/// "Desk 9-16" and so on; each takes the next block of device channels and
/// the next multicast address, on the same port. nullopt with `error` set if
/// an address would go past .255.
std::optional<std::vector<StreamRequest>> sendParts(const StreamRequest& request, std::string* error);

/// `existing` with the send stream `request` added as its sendParts(). Parts
/// after the first take session IDs on from the first's, which is how later
/// calls tell a split's parts from streams that are only named like them: a
/// split is two or more send entries named "Name A-B" (or "Name A" for one
/// channel) with A = 8k + 1 on the first part's address + k, one port, and
/// session IDs the first's + k. The driver keeps session IDs when it saves
/// the file, so files written before this rule follow it too. An entry that
/// can't be read is part of a split only if those fields can still be read.
///
/// The first part keeps the session ID of the send stream it replaces, and the
/// others count on from it. All get new ones if another send stream has one
/// of those.
///
/// The parts of an earlier add of the same name with its first part on the
/// same address and port are replaced, every part of it; another entry on
/// the first part's address and port is replaced too, as addStream() does.
/// So a request with another name, or on a later part's address, replaces
/// only the entry on its own address. nullopt with `error` set, and nothing
/// added, if a part can't be built or added, or a later part's address and
/// port hold any other entry: send, receive, or one that can't be read.
std::optional<std::vector<SavedStreamEntry>> addSendStream(const std::vector<SavedStreamEntry>& existing,
                                                           const StreamRequest& request,
                                                           const std::string& interfaceAddress,
                                                           std::string* error);

/// "clockSource" in the text of a streams.json, as
/// StreamConfigManager::loadClockSource() reads it: automatic if there is
/// none, or one the driver ignores.
ClockSourceSetting clockSourceOf(const std::string& fileText);

/// The rate the driver starts the device at for these entries: 48 kHz if an
/// enabled one has it, else the first enabled one's. nullopt without any.
std::optional<uint32_t> startRate(const std::vector<SavedStreamEntry>& entries);

/// Whether the device can run at `rate`: AES67Device::kSupportedSampleRates.
bool isDeviceRate(uint32_t rate);

/// "48 kHz", "44.1 kHz"
std::string rateText(uint32_t sampleRate);

/// Why a stream at `sampleRate` wouldn't play beside `entries`: they start the
/// device at another rate. Empty if they don't.
std::string rateClash(const std::vector<SavedStreamEntry>& entries, uint32_t sampleRate);

/// Why the driver would no longer play streams of `before` once the file holds
/// `after`: the device would start at another rate (#515). It names those
/// streams. Empty if all that play now still do, or are no longer in the file.
std::string silencedByRate(const std::vector<SavedStreamEntry>& before, const std::vector<SavedStreamEntry>& after);

/// The lowest device channel (0-based) from which `request.channels`
/// channels are free in `request`'s direction, ignoring the entry `request`
/// would replace. A disabled entry holds its channels. nullopt if no such
/// run is left.
std::optional<uint16_t> firstFreeChannel(const std::vector<SavedStreamEntry>& existing,
                                         const StreamRequest& request);

/// `existing` without the entries on `group` (any port, both directions).
/// When one of them is a part of a split send stream (see addSendStream()),
/// every other part goes too, whichever part `group` names and even when the
/// first part is missing or can't be read. `removed` counts them.
std::vector<SavedStreamEntry> removeStreams(const std::vector<SavedStreamEntry>& existing,
                                            const std::string& group,
                                            size_t* removed = nullptr);

/// The settings of streams.json, besides its streams, that change
struct FileChange {
    std::optional<double> latencyMs;
    /// "clockSource" becomes "auto", with which PTP can steer the device
    bool resetsClockSource{false};

    bool isEmpty() const { return !latencyMs && !resetsClockSource; }
};

/// The file text for `entries`, in their order, with the settings that
/// `existing`, the file's text now, has besides its streams ("latencyMs").
/// `change` is made to those settings.
std::string toFileText(const std::vector<SavedStreamEntry>& entries, const std::string& existing = "",
                       const FileChange& change = {});

/// ptp.json text for following PTP on `networkInterface`, with "dscp",
/// "kernelSendTime", "grandmaster", "peerDelay", "expectedGrandmasters" and "servo" as
/// `existing`, the file's text now (nullopt if there is no file), has
/// them: the same values, and in "servo" the same order, but not the same
/// spacing. nullopt with `error` set if `existing` isn't a JSON object, so
/// those settings would be lost, or if the driver would refuse one of them
/// and leave PTP off.
std::optional<std::string> ptpFileText(const std::optional<std::string>& existing, const std::string& networkInterface,
                                       uint8_t domain, bool hybrid, std::string* error);

/// ptp.json text that turns PTP on for `networkInterface`, with "grandmaster"
/// as `isOn` and every other field as `existing` has it, also those this
/// version doesn't know (#591). "domain" and "hybrid" change only if `domain`
/// has a value and `hybrid` is true. nullopt with `error` set as for ptpFileText().
std::optional<std::string> ptpFileTextGrandmaster(const std::optional<std::string>& existing,
                                                  const std::string& networkInterface, std::optional<uint8_t> domain,
                                                  bool hybrid, bool isOn, std::string* error);

/// The fields of a ptp.json to change. One without a value stays as it is.
struct PtpChange {
    std::optional<bool> enabled;
    std::optional<std::string> networkInterface;
    std::optional<uint8_t> domain;
    std::optional<bool> hybrid;
    std::optional<bool> grandmaster;

    bool isEmpty() const { return !enabled && !networkInterface && !domain && !hybrid && !grandmaster; }
};

/// `existing`, the text of a ptp.json (nullopt if there is no file), with only
/// `change` made, and every other field as it is, also those this version
/// doesn't know. nullopt with `error` set if `existing` isn't a JSON object, or
/// if PTP is on in the result and the driver would refuse one of the values.
std::optional<std::string> ptpFileTextWith(const std::optional<std::string>& existing, const PtpChange& change,
                                           std::string* error);

/// Whether two texts of a ptp.json have the same members. Their order and the
/// spaces don't count. False if there was no file or it isn't JSON.
bool isSamePtpFile(const std::optional<std::string>& existing, const std::string& text);

/// `existing`, the text of a ptp.json, with "enabled" false and every other
/// field as it is, also those this version doesn't know (#590). nullopt with
/// `error` set if it isn't a JSON object.
std::optional<std::string> ptpFileTextOff(const std::string& existing, std::string* error);

/// A dotted-quad IPv4 multicast address (224.0.0.0/4), nothing looser.
bool isMulticastIPv4(const std::string& text);

/// "239.69.1.1" for an address in host byte order.
std::string addressText(uint32_t host);

/// An entry's address and port, as far as they can be read: "" and nullopt if not.
std::string groupOf(const SavedStreamEntry& entry);
std::optional<uint64_t> portOf(const SavedStreamEntry& entry);

/// "send"/"receive" for an entry, as the driver will treat it.
Direction directionOf(const SavedStreamEntry& entry);

/// Whether the driver will run a send stream from these entries: an enabled
/// one it can read. aes67ctl keepalive keeps the device's IO running only then.
bool hasEnabledSend(const std::vector<SavedStreamEntry>& entries);

}  // namespace Setup
}  // namespace AES67
