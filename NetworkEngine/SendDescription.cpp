/// @file SendDescription.cpp
/// @brief The description (SDP) of a send stream.

#include "SendDescription.h"
#include "NetworkInterfaceDetection.h"
#include <algorithm>
#include <chrono>

namespace AES67 {

namespace {
const std::string kFollows = "StreamManager: PTP grandmaster ";
const std::string kDomain = ", domain ";
const std::string kLetGo = "StreamManager: PTP let go of the clock";
} // namespace

SDPSession describeSend(const SDPSession& saved, const std::string& networkInterface, const std::string& address,
                        const std::optional<SdpPtpClock>& grandmaster, const std::string& localMac) {
    SDPSession sdp = saved;
    sdp.direction = "recvonly";  // AES67: what a receiver does with the stream
    // Only another sender's are text. Ours are numbers
    sdp.sessionIDText.clear();
    sdp.sessionVersionText.clear();
    sdp.originNetworkType = "IN";
    sdp.originAddressType = "IP4";
    sdp.originAddress = address;
    // Receivers filter on the source (a=source-filter), so name it only when
    // it is known: a named interface sends from its current address (a saved
    // one goes stale when that changes). With auto the stream moves when the
    // route does, and a filter would cut off receivers that still have the
    // old description, so there is none.
    sdp.sourceAddress = NetworkInterfaceDetection::isAuto(networkInterface) ? std::string{} : address;
    sdp.framecount = framesPerPacket(saved);  // as RTPTransmitter sends it

    // Our own clock reference only, whatever the saved stream held
    sdp.customAttributes.erase("ts-refclk");
    sdp.otherRefClocks.clear();
    sdp.ptpVersion = SDPSession{}.ptpVersion;
    if (grandmaster) {
        // RTP timestamps are the grandmaster's time plus the mediaclk offset
        sdp.ptpMasterMAC = grandmaster->identity;
        sdp.ptpDomain = grandmaster->domain;
        if (sdp.mediaClockType.empty()) {
            sdp.mediaClockType = "direct=0";
        }
    } else {
        // No PTP: the media clock is this Mac's own. Say so (localmac, which
        // is from ST 2110 and not in RFC 7273) rather than claim a PTP reference
        sdp.ptpDomain = -1;
        sdp.ptpMasterMAC.clear();
        if (!localMac.empty()) {
            sdp.otherRefClocks.push_back("localmac=" + localMac);
        }
        // Without PTP the RTP timestamps start at a random value, so no
        // media clock offset can be announced (#118)
        sdp.mediaClockType.clear();
    }
    return sdp;
}

uint64_t ntpSeconds() {
    constexpr uint64_t kNtpEpochToUnix = 2208988800ull;
    const auto unixSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return kNtpEpochToUnix + static_cast<uint64_t>(std::max<int64_t>(unixSeconds, 0));
}

std::string grandmasterLogLine(const std::optional<SdpPtpClock>& grandmaster, bool isRepeat) {
    if (!grandmaster) return kLetGo + ": re-announcing TX streams without a grandmaster";
    return kFollows + grandmaster->identity + kDomain + std::to_string(grandmaster->domain) +
           (isRepeat ? ": still the one in the TX streams" : ": re-announcing TX streams");
}

bool readGrandmasterLogLine(const std::string& line, std::optional<SdpPtpClock>& grandmaster) {
    if (line.find(kLetGo) != std::string::npos) {
        grandmaster.reset();
        return true;
    }
    const size_t start = line.find(kFollows);
    if (start == std::string::npos) return false;
    const size_t identity = start + kFollows.size();
    const size_t comma = line.find(kDomain, identity);
    if (comma == std::string::npos) return false;
    const size_t domain = comma + kDomain.size();
    const size_t end = line.find(':', domain);
    if (end == std::string::npos) return false;
    // The parser of descriptions checks both
    const auto clock = SDPParser::parsePtpReference("ptp=" + SDPSession{}.ptpVersion + ":" +
                                                    line.substr(identity, comma - identity) + ":" +
                                                    line.substr(domain, end - domain));
    if (!clock) return false;
    grandmaster = clock;
    return true;
}

} // namespace AES67
