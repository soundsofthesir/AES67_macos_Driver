/// @file PlayCheck.cpp
/// @brief What would stop an announced stream from playing on this Mac.

#include "PlayCheck.h"
#include "../../NetworkEngine/LogText.h"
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

std::string packetsProblem(const ProbeResult& result) {
    if (!result.joined) return "can't listen on its group (does this terminal have Local Network permission?)";
    if (result.packets > 0) return "";
    return "no packets in " + std::to_string(kCountTime.count() / 1000) +
           " s: usually the switch has no IGMP querier, or multicast is routed out another interface";
}

}  // namespace

std::string rateText(uint32_t sampleRate) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g kHz", sampleRate / 1000.0);
    return text;
}

PacketCounter countOn(const std::string& interfaceAddress) {
    return [interfaceAddress](const SDPSession& sdp) {
        return probe(sdp.connectionAddress, sdp.port, interfaceAddress, kCountTime);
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
    note(packetsProblem(count(announced)));
    return problems;
}

}  // namespace Ctl
}  // namespace AES67
