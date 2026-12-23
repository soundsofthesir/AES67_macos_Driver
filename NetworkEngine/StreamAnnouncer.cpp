//
// StreamAnnouncer.cpp
// AES67 macOS Driver
// What each send stream announces over SAP, and with which version
//

#include "StreamAnnouncer.h"
#include "LogText.h"
#include "NetworkInterfaceDetection.h"
#include "SendDescription.h"
#include "StreamAddress.h"
#include "../Driver/DebugLog.h"
#include <algorithm>

namespace AES67 {

static constexpr size_t kMaxLoggedText = 64;

void StreamAnnouncer::announce(const StreamID& id, SDPSession& saved, const std::string& networkInterface,
                               const std::optional<SdpPtpClock>& grandmaster, bool interfaceChanged) {
    // SAP announces multicast sessions
    if (isUnicastAddress(saved.connectionAddress)) {
        return;
    }
    std::string address = NetworkInterfaceDetection::resolveIPv4Address(networkInterface, saved.connectionAddress);
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    if (addressForTesting_) {
        address = addressForTesting_(networkInterface);
    }
#endif
    if (address.empty()) {
        // An earlier announcement names an address the stream no longer has
        AES67_LOGF("StreamManager: no IPv4 address for interface '%s'; '%s' is withdrawn",
                   forLog(networkInterface, kMaxLoggedText).c_str(), forLog(saved.sessionName, kMaxLoggedText).c_str());
        withdraw(id);
        return;
    }

    std::string localMac;
    if (!grandmaster) {
        localMac = NetworkInterfaceDetection::getMACAddressForIPAddress(address);
    }
    SDPSession sdp = describeSend(saved, networkInterface, address, grandmaster, localMac);

    // RFC 8866: a changed description gets a new version
    sdp.sessionVersion = 0;
    const std::string unversioned = SDPParser::generate(sdp);
    std::string& lastDescription = lastDescriptions_[id];
    if (unversioned != lastDescription) {
        uint64_t versionFloor = ntpSeconds();
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
        if (ntpSecondsForTesting_) {
            versionFloor = ntpSecondsForTesting_();
        }
#endif
        saved.sessionVersion = std::max(saved.sessionVersion + 1, versionFloor);
        lastDescription = unversioned;
    }
    sdp.sessionVersion = saved.sessionVersion;

    const std::string description = SDPParser::generate(sdp);
    const bool fromAddress = NetworkInterfaceDetection::sendAddress(networkInterface).s_addr != 0;
    if (sap_.announce(id, description, address, sdp.ttl, interfaceChanged, fromAddress)) {
        announced_[id] = description;
    } else {
        announced_.erase(id);  // SAPAnnouncer has withdrawn it
        AES67_NOTICEF("WARNING: '%s' is sent but not announced over SAP, so other devices don't list it: its "
                      "description is %zu bytes and the limit is %zu. Shorten its name, information or attributes",
                      forLog(sdp.sessionName, kMaxLoggedText).c_str(), description.size(), SAPAnnouncer::kMaxSdpBytes);
    }
}

void StreamAnnouncer::withdraw(const StreamID& id) {
    sap_.withdraw(id);
    announced_.erase(id);
}

std::optional<std::string> StreamAnnouncer::description(const StreamID& id) const {
    const auto found = announced_.find(id);
    return found != announced_.end() ? std::make_optional(found->second) : std::nullopt;
}

void StreamAnnouncer::remove(const StreamID& id) {
    withdraw(id);
    lastDescriptions_.erase(id);
}

} // namespace AES67
