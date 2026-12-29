/// @file PlayCheck.cpp
/// @brief What would stop an announced stream from playing on this Mac.

#include "PlayCheck.h"
#include "Checks.h"
#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cstdio>

namespace AES67 {
namespace Ctl {

namespace {

constexpr auto kCountTime = std::chrono::milliseconds(1000);
constexpr size_t kMaxClockText = 96;

std::string clockText(const std::string& grandmaster, int domain) {
    return forLog(grandmaster, kMaxClockText) + " domain " + std::to_string(domain);
}

std::string ptpProblem(const SDPSession& sdp, const std::optional<PtpHere>& ptp) {
    const auto named = namedGrandmaster(sdp);
    if (!named && sdp.otherRefClocks.empty()) return "";  // it names no clock
    if (!named) {
        return "PTP: its clock (" + forLog(sdp.otherRefClocks.front(), kMaxClockText) + ") can't be checked";
    }
    if (!ptp) return "PTP: not checked, ptp.json can't be read";
    const std::string theirs = "PTP: it follows " + clockText(named->identity, named->domain);
    if (const std::string off = ptpOffText(ptp->clockSource); !off.empty()) {
        // The device follows the chosen stream itself, so it needs no PTP
        const std::string key = ClockSourceSetting::streamKey(sdp.connectionAddress, sdp.port);
        return ptp->clockSource.stream == key ? "" : theirs + ", and PTP here is " + off;
    }
    if (!ptp->enabled) return theirs + ", and PTP is off here";
    if (!ptp->lockKnown) return theirs + ", and the lock of this Mac is unknown: can't read the log";
    if (ptp->isLogCutOff) return theirs + ", and the lock of this Mac is unknown: the log no longer has it";
    if (ptp->grandmaster.empty()) {
        return theirs + ", and this Mac has no PTP lock on domain " + std::to_string(ptp->domain);
    }
    switch (compareRefClock(sdp, ptp->grandmaster, ptp->domain)) {
        case RefClockCheck::Differs:
            return theirs + ", and this Mac follows " + clockText(ptp->grandmaster, ptp->domain);
        case RefClockCheck::Uncheckable:
            return "PTP: it lists too many clocks to check";
        case RefClockCheck::None:
        case RefClockCheck::Same:
            break;
    }
    return "";
}

/// `streams` without the entry `sdp` would replace
std::vector<SavedStreamEntry> besides(std::vector<SavedStreamEntry> streams, const SDPSession& sdp) {
    const auto replaced = [&sdp](const SavedStreamEntry& entry) {
        return entry.config && Setup::directionOf(entry) == Setup::Direction::Receive &&
               entry.config->sdp.connectionAddress == sdp.connectionAddress && entry.config->sdp.port == sdp.port;
    };
    streams.erase(std::remove_if(streams.begin(), streams.end(), replaced), streams.end());
    return streams;
}

/// Whether the stream runs on its sender's own clock and the device would
/// follow it, so there is no PTP clock to compare (#637). With "auto" and no
/// lock the device follows the first receive stream it hears. That may be
/// another saved one, unless all of them run on that same clock.
bool isFollowedHere(const SDPSession& sdp, const ThisMac& mac) {
    const auto& clocks = sdp.otherRefClocks;
    const bool isSendersOwn = !clocks.empty() && !namedGrandmaster(sdp) &&
                              std::all_of(clocks.begin(), clocks.end(), [](const std::string& clock) {
                                  return clock.rfind("localmac=", 0) == 0;
                              });
    if (!isSendersOwn || !mac.ptp || !mac.streams) return false;
    const PtpHere& ptp = *mac.ptp;
    if (ptp.clockSource.kind == ClockSourceSetting::Kind::Stream) {
        return ptp.clockSource.stream == ClockSourceSetting::streamKey(sdp.connectionAddress, sdp.port);
    }
    if (ptp.clockSource.kind != ClockSourceSetting::Kind::Automatic) return false;
    if (ptp.enabled && (!ptp.grandmaster.empty() || !ptp.lockKnown || ptp.isLogCutOff)) return false;
    const auto others = besides(*mac.streams, sdp);
    return std::none_of(others.begin(), others.end(), [&clocks](const SavedStreamEntry& entry) {
        return entry.config && entry.config->enabled && Setup::directionOf(entry) == Setup::Direction::Receive &&
               entry.config->sdp.otherRefClocks != clocks;
    });
}

/// What stops the driver from taking the stream at all: its address, format
/// or packet time, as add receive --session would refuse it, or its rate.
std::string formatProblem(const SDPSession& sdp, const ThisMac& mac) {
    std::string error;
    if (!Setup::buildAnnouncedReceive(sdp, mac.networkInterface, 0, &error)) return error;
    if (!Setup::isDeviceRate(sdp.sampleRate)) return "the device can't run at " + Setup::rateText(sdp.sampleRate);
    return mac.streams ? Setup::rateClash(besides(*mac.streams, sdp), sdp.sampleRate) : "";
}

std::string inputsProblem(const SDPSession& sdp, const ThisMac& mac) {
    if (!mac.streams) return "free inputs: not checked, streams.json can't be read";
    Setup::StreamRequest request;
    request.direction = Setup::Direction::Receive;
    request.group = sdp.connectionAddress;
    request.port = sdp.port;
    request.channels = sdp.numChannels;
    if (Setup::firstFreeChannel(*mac.streams, request)) return "";
    return "no " + std::to_string(sdp.numChannels) + " free device inputs in a row";
}

/// The probe joins the group itself, so whether the driver has joined isn't
/// the reason (#575)
std::string noPacketsText(std::chrono::milliseconds duration) {
    return "no packets in " + std::to_string(duration.count() / 1000) +
           " s: check the sender and the address, then the switch's IGMP querier, the firewall and this terminal's "
           "Local Network permission";
}

/// The driver drops every packet that came from the stream's sender
std::string cannotPlayText(const ProbeResult& result) { return result.refused + ": the driver can't play it"; }

/// Only another device than the stream's source address sends to its group (#107)
std::string otherSenderText(const SDPSession& sdp, const ProbeResult& result) {
    return "no packets from " + onlySender(sdp) + ", but " + result.otherSender + " is sending";
}

std::string packetsProblem(const SDPSession& sdp, const ProbeResult& result) {
    if (!result.joined) return "can't listen on its group (does this terminal have Local Network permission?)";
    if (result.packets > 0) return "";
    if (!result.refused.empty()) return cannotPlayText(result);
    if (!result.otherSender.empty()) return otherSenderText(sdp, result);
    return noPacketsText(kCountTime);
}

/// Why nothing can listen on a stream's interface now, or ""
std::string interfaceProblem(const PersistedStreamConfig& stream, const LookUpInterface& lookUp) {
    const auto state = lookUp(stream.networkInterface, stream.sdp.connectionAddress);
    if (state) return state->ipv4.empty() ? "interface has no IPv4 address" : "";
    return NetworkInterfaceDetection::isAuto(stream.networkInterface) ? "" : "interface not found";
}

/// Whether the receive stream `in` plays the packets of this Mac's send stream
/// `out`: the system gives a Mac its own multicast packets on the interface it
/// sends them on
bool playsOwn(const PersistedStreamConfig& in, const PersistedStreamConfig& out, const LookUpInterface& lookUp) {
    const std::string& group = in.sdp.connectionAddress;
    if (!Setup::isMulticastIPv4(group)) return false;
    if (out.sdp.connectionAddress != group || out.sdp.port != in.sdp.port) return false;
    const size_t bytesPerSample = out.sdp.encoding == "L16" ? 2 : 3;
    const size_t payloadSize = bytesPerSample * out.sdp.numChannels * framesPerPacket(out.sdp);
    if (!refusedText(in.sdp, out.sdp.payloadType, payloadSize).empty()) return false;

    const auto inOn = lookUp(in.networkInterface, group);
    const auto outOn = lookUp(out.networkInterface, group);
    if (!inOn || !outOn || inOn->name != outOn->name) return false;
    const std::string sender = onlySender(in.sdp);
    if (sender.empty()) return true;
    // Set to an address, the send stream uses that one. Otherwise which of the
    // interface's addresses the system sends from isn't certain
    if (NetworkInterfaceDetection::sendAddress(out.networkInterface).s_addr != 0) return sender == out.networkInterface;
    const auto senderOn = lookUp(sender, group);
    return senderOn && senderOn->name == outOn->name;
}

}  // namespace

void readLock(const PtpLog& log, PtpHere& ptp) {
    ptp.grandmaster = followedGrandmaster(log.lock);
    ptp.lockKnown = log.readable;
    ptp.isLogCutOff = log.isCutOff;
}

bool isSentHere(const SDPSession& announced, const std::string& sender, const ThisMac& mac) {
    if (!mac.streams || announced.sessionID == 0) return false;
    if (std::find(mac.addresses.begin(), mac.addresses.end(), sender) == mac.addresses.end()) return false;
    return std::any_of(mac.streams->begin(), mac.streams->end(), [&announced](const SavedStreamEntry& entry) {
        return entry.config && entry.config->enabled && Setup::directionOf(entry) == Setup::Direction::Send &&
               entry.config->sdp.connectionAddress == announced.connectionAddress &&
               entry.config->sdp.port == announced.port && entry.config->sdp.sessionID == announced.sessionID;
    });
}

std::string onlySender(const SDPSession& sdp) {
    in_addr sender{};
    if (inet_pton(AF_INET, sdp.sourceAddress.c_str(), &sender) != 1 || sender.s_addr == INADDR_ANY) return "";
    return sdp.sourceAddress;
}

std::string fromText(const PersistedStreamConfig& stream) {
    const std::string& source = stream.sdp.sourceAddress;
    if (Setup::directionOf({stream, {}}) == Setup::Direction::Send || source.empty()) return "";
    if (source == "0.0.0.0") return "";  // any sender, as the driver reads it; alpha.5's test stream has it (#554)
    if (!onlySender(stream.sdp).empty()) return "  from " + source;
    return "  from any sender (its source address, " + forLog(source, 64) + ", can't be used)";
}

std::string describeProbe(const PersistedStreamConfig& stream, const ProbeResult& result,
                          std::chrono::milliseconds duration) {
    const bool send = Setup::directionOf({stream, {}}) == Setup::Direction::Send;
    if (!result.joined) return "can't listen on the group";
    if (result.packets == 0) {
        if (!result.refused.empty()) return cannotPlayText(result);
        if (!result.otherSender.empty()) {
            return send ? "no packets from this Mac, but " + result.otherSender + " is sending"
                        : otherSenderText(stream.sdp, result);
        }
        return send ? "no packets (driver not loaded, or this terminal lacks Local Network permission)"
                    : noPacketsText(duration);
    }
    const double perSecond = result.packets * 1000.0 / static_cast<double>(duration.count());
    char text[96];
    if (stream.sdp.encoding == "L24" && result.peakDbfs) {
        std::snprintf(text, sizeof(text), "%.0f packets/s, peak %.1f dBFS", perSecond, *result.peakDbfs);
    } else if (stream.sdp.encoding == "L24") {
        std::snprintf(text, sizeof(text), "%.0f packets/s, silent", perSecond);
    } else {
        std::snprintf(text, sizeof(text), "%.0f packets/s", perSecond);
    }
    // Receivers without a source address play both
    if (send && !result.otherSender.empty()) return text + (", but " + result.otherSender + " sends to this group too");
    return text;
}

bool canProbe(const PersistedStreamConfig& stream) {
    return stream.enabled && !stream.networkInterface.empty() && Setup::isMulticastIPv4(stream.sdp.connectionAddress);
}

std::string statusText(const PersistedStreamConfig& stream, const ProbeResult& result,
                       std::chrono::milliseconds duration, bool isDriverLoaded, const LookUpInterface& lookUp) {
    if (!stream.enabled) return "disabled";
    if (stream.networkInterface.empty()) return "default interface" + fromText(stream) + ", not probed";
    const std::string start = forLog(stream.networkInterface, 64) + fromText(stream);
    if (canProbe(stream) && !result.joined) {
        if (const std::string problem = interfaceProblem(stream, lookUp); !problem.empty()) return start + "  " + problem;
    }
    const bool isSilent = result.joined && result.packets == 0 && result.otherSender.empty();
    if (!isDriverLoaded && isSilent && canProbe(stream) &&
        Setup::directionOf({stream, {}}) == Setup::Direction::Send) {
        return start + "  no packets";
    }
    return canProbe(stream) ? start + "  " + describeProbe(stream, result, duration) : start + "  unicast, not probed";
}

bool isFailing(const PersistedStreamConfig& stream, const ProbeResult& result) {
    if (!canProbe(stream) || result.packets > 0) return false;
    return Setup::directionOf({stream, {}}) == Setup::Direction::Send || !result.refused.empty();
}

std::string ownSoundText(const std::vector<SavedStreamEntry>& streams, const std::vector<Setup::StreamRequest>& added,
                         const LookUpInterface& lookUp) {
    const auto isEnabled = [](const SavedStreamEntry& entry, Setup::Direction direction) {
        return entry.config && entry.config->enabled && Setup::directionOf(entry) == direction;
    };
    std::string groups;
    for (const auto& in : streams) {
        if (!isEnabled(in, Setup::Direction::Receive)) continue;
        const SDPSession& sdp = in.config->sdp;
        const bool isAsked = added.empty() || std::any_of(added.begin(), added.end(), [&sdp](const auto& request) {
                                 return request.group == sdp.connectionAddress && request.port == sdp.port;
                             });
        const bool isOwn = isAsked && std::any_of(streams.begin(), streams.end(), [&](const SavedStreamEntry& out) {
                               return isEnabled(out, Setup::Direction::Send) &&
                                      playsOwn(*in.config, *out.config, lookUp);
                           });
        if (isOwn) groups += (groups.empty() ? "" : ", ") + sdp.connectionAddress + ":" + std::to_string(sdp.port);
    }
    if (groups.empty()) return "";
    return "this Mac also receives what it sends to " + groups + ", so its inputs can have its own sound";
}

PacketFilter filterFor(const SDPSession& sdp) {
    PacketFilter filter;
    if (const std::string sender = onlySender(sdp); !sender.empty()) filter.senders.push_back(sender);
    filter.session = sdp;
    return filter;
}

PacketFilter filterFor(const PersistedStreamConfig& stream, const std::vector<std::string>& macAddresses) {
    if (Setup::directionOf({stream, {}}) == Setup::Direction::Send) return {macAddresses, std::nullopt};
    return filterFor(stream.sdp);
}

PacketCounter countOn(const std::string& interfaceAddress) {
    return [interfaceAddress](const SDPSession& sdp) {
        return probe(sdp.connectionAddress, sdp.port, interfaceAddress, kCountTime, filterFor(sdp));
    };
}

std::vector<std::string> playProblems(const SDPSession& announced, const ThisMac& mac, const PacketCounter& count) {
    std::vector<std::string> problems;
    const auto note = [&problems](const std::string& problem) {
        if (!problem.empty()) problems.push_back(problem);
    };
    const std::string format = formatProblem(announced, mac);
    note(format);
    if (!isFollowedHere(announced, mac)) note(ptpProblem(announced, mac.ptp));
    if (!format.empty()) return problems;
    note(inputsProblem(announced, mac));
    note(packetsProblem(announced, count(announced)));
    return problems;
}

}  // namespace Ctl
}  // namespace AES67
