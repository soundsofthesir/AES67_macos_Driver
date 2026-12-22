/// @file PlayCheck.cpp
/// @brief What would stop an announced stream from playing on this Mac.

#include "PlayCheck.h"
#include "../../NetworkEngine/LogText.h"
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
    if (!ptp->enabled) return theirs + ", and PTP is off here";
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

/// The rates of AES67Device::kSupportedSampleRates
bool isDeviceRate(uint32_t rate) {
    for (const uint32_t base : {44100u, 48000u}) {
        for (const uint32_t times : {1u, 2u, 4u, 8u}) {
            if (rate == base * times) return true;
        }
    }
    return false;
}

/// The rate the driver starts at for `streams`, leaving out the entry `sdp`
/// would replace: 48 kHz if one has it, else the first one's. nullopt if
/// there are none, as then the new stream's own rate is used.
std::optional<uint32_t> rateInUse(const std::vector<SavedStreamEntry>& streams, const SDPSession& sdp) {
    std::optional<uint32_t> first;
    for (const auto& entry : streams) {
        if (!entry.config || !entry.config->enabled) continue;
        const SDPSession& other = entry.config->sdp;
        if (Setup::directionOf(entry) == Setup::Direction::Receive &&
            other.connectionAddress == sdp.connectionAddress && other.port == sdp.port) {
            continue;
        }
        if (other.sampleRate == 48000) return other.sampleRate;
        if (!first) first = other.sampleRate;
    }
    return first;
}

/// What stops the driver from taking the stream at all: its address, format
/// or packet time, as add receive --session would refuse it, or its rate.
std::string formatProblem(const SDPSession& sdp, const ThisMac& mac) {
    std::string error;
    if (!Setup::buildAnnouncedReceive(sdp, mac.networkInterface, 0, &error)) return error;
    if (!isDeviceRate(sdp.sampleRate)) return "the device can't run at " + rateText(sdp.sampleRate);
    const auto rate = mac.streams ? rateInUse(*mac.streams, sdp) : std::nullopt;
    if (rate && *rate != sdp.sampleRate) {
        return "it is " + rateText(sdp.sampleRate) + ", and the streams already set up here run the device at " +
               rateText(*rate);
    }
    return "";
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

/// Only another device than the stream's source address sends to its group (#107)
std::string otherSenderText(const SDPSession& sdp, const ProbeResult& result) {
    return "no packets from " + onlySender(sdp) + ", but " + result.otherSender + " is sending";
}

std::string packetsProblem(const SDPSession& sdp, const ProbeResult& result) {
    if (!result.joined) return "can't listen on its group (does this terminal have Local Network permission?)";
    if (result.packets > 0) return "";
    if (!result.otherSender.empty()) return otherSenderText(sdp, result);
    return "no packets in " + std::to_string(kCountTime.count() / 1000) +
           " s: usually the switch has no IGMP querier, or multicast is routed out another interface";
}

}  // namespace

std::string onlySender(const SDPSession& sdp) {
    in_addr sender{};
    if (inet_pton(AF_INET, sdp.sourceAddress.c_str(), &sender) != 1 || sender.s_addr == INADDR_ANY) return "";
    return sdp.sourceAddress;
}

std::string fromText(const PersistedStreamConfig& stream) {
    const std::string& source = stream.sdp.sourceAddress;
    if (Setup::directionOf({stream, {}}) == Setup::Direction::Send || source.empty()) return "";
    if (!onlySender(stream.sdp).empty()) return "  from " + source;
    return "  from any sender (its source address, " + forLog(source, 64) + ", can't be used)";
}

std::string describeProbe(const PersistedStreamConfig& stream, const ProbeResult& result,
                          std::chrono::milliseconds duration) {
    const bool send = Setup::directionOf({stream, {}}) == Setup::Direction::Send;
    if (!result.joined) return "can't listen on the group";
    if (!send && result.packets == 0 && !result.otherSender.empty()) return otherSenderText(stream.sdp, result);
    if (result.packets == 0) {
        return send ? "no packets (driver not loaded, or this terminal lacks Local Network permission)"
                    : "no packets (the driver joins only while an app uses the device; check the sender)";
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
    return text;
}

std::string rateText(uint32_t sampleRate) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g kHz", sampleRate / 1000.0);
    return text;
}

PacketCounter countOn(const std::string& interfaceAddress) {
    return [interfaceAddress](const SDPSession& sdp) {
        return probe(sdp.connectionAddress, sdp.port, interfaceAddress, kCountTime, onlySender(sdp));
    };
}

std::vector<std::string> playProblems(const SDPSession& announced, const ThisMac& mac, const PacketCounter& count) {
    std::vector<std::string> problems;
    const auto note = [&problems](const std::string& problem) {
        if (!problem.empty()) problems.push_back(problem);
    };
    const std::string format = formatProblem(announced, mac);
    note(format);
    note(ptpProblem(announced, mac.ptp));
    if (!format.empty()) return problems;
    note(inputsProblem(announced, mac));
    note(packetsProblem(announced, count(announced)));
    return problems;
}

}  // namespace Ctl
}  // namespace AES67
