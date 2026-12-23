/// @file SendSdp.cpp
/// @brief `aes67ctl sdp`: prints the description (SDP) of a send stream.

#include "SendSdp.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <functional>
#include <sstream>

namespace AES67 {
namespace Ctl {

namespace {

constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;
constexpr size_t kMaxNameText = 128;

std::string addressAndPort(const SDPSession& sdp) { return sdp.connectionAddress + ":" + std::to_string(sdp.port); }

/// The send streams that `wanted` names. If several do, the disabled ones are left out.
std::vector<const PersistedStreamConfig*> findSends(const std::vector<SavedStreamEntry>& streams,
                                                    const std::string& wanted) {
    std::vector<const PersistedStreamConfig*> found;
    for (const auto& entry : streams) {
        if (!entry.config || Setup::directionOf(entry) != Setup::Direction::Send) continue;
        const SDPSession& sdp = entry.config->sdp;
        if (wanted == sdp.sessionName || wanted == sdp.connectionAddress || wanted == addressAndPort(sdp)) {
            found.push_back(&*entry.config);
        }
    }
    const auto isEnabled = [](const PersistedStreamConfig* stream) { return stream->enabled; };
    if (found.size() > 1 && std::any_of(found.begin(), found.end(), isEnabled)) {
        found.erase(std::remove_if(found.begin(), found.end(), std::not_fn(isEnabled)), found.end());
    }
    return found;
}

/// Why the driver doesn't send `stream`, or "" if nothing here says so.
std::string notSentReason(const PersistedStreamConfig& stream, const DriverNow& driver) {
    const SDPSession& sdp = stream.sdp;
    in_addr destination{};
    if (inet_pton(AF_INET, sdp.connectionAddress.c_str(), &destination) != 1) {
        return "its address isn't an IPv4 address";
    }
    if (sdp.numChannels > kMaxSendStreamChannels) {
        return "a send stream carries at most " + std::to_string(kMaxSendStreamChannels) + " channels";
    }
    if (const std::string tooBig = packetSizeProblem(sdp); !tooBig.empty()) return tooBig;
    if (!driver.isLoaded) return "the driver isn't loaded";
    if (driver.sampleRate && std::abs(*driver.sampleRate - sdp.sampleRate) > 0.1) {
        return "the stream is " + Setup::rateText(sdp.sampleRate) + " and the device runs at " +
               Setup::rateText(static_cast<uint32_t>(std::lround(*driver.sampleRate)));
    }
    return "";
}

/// Why it isn't known which clock the driver's descriptions name, or "".
std::string unknownClockReason(const DriverNow& driver) {
    if (!driver.isLogReadable) {
        return "can't read the driver's log, which says what clock it follows. Try with sudo";
    }
    // Also with a driver from before it logged the grandmaster it announces
    if (driver.isLocked && !driver.grandmaster) {
        return "PTP is locked, but the log doesn't say which grandmaster the driver announces. Try again in a few "
               "seconds, and if it stays so, restart Core Audio with sudo aes67ctl restart";
    }
    return "";
}

/// `description` with '?' for each control character but its line ends. The
/// driver refuses line breaks in a field, but sends the others as they are.
std::string withoutControls(const std::string& description) {
    static const std::string kLineEnd = "\r\n";
    std::string text;
    size_t from = 0;
    while (from < description.size()) {
        const size_t end = std::min(description.find(kLineEnd, from), description.size());
        const std::string line = description.substr(from, end - from);
        text += forLog(line, line.size()) + kLineEnd;
        from = end + kLineEnd.size();
    }
    return text;
}

}  // namespace

void readClockLog(const std::string& logShowOutput, DriverNow& driver) {
    std::istringstream lines(logShowOutput);
    std::string line;
    while (std::getline(lines, line)) {
        if (readGrandmasterLogLine(line, driver.grandmaster)) continue;
        if (line.find("PTP: locked") != std::string::npos) driver.isLocked = true;
        if (line.find("PTP: not locked") != std::string::npos) driver.isLocked = false;
    }
}

int printSdp(const Args& args, const std::vector<SavedStreamEntry>& streams, const SdpSources& mac, std::ostream& out,
             std::ostream& err) {
    if (args.positional.size() != 1) {
        err << "usage: aes67ctl sdp NAME|ADDRESS[:PORT]" << std::endl;
        return kUsage;
    }
    const std::string wanted = forLog(args.positional[0], kMaxNameText);
    const auto found = findSends(streams, args.positional[0]);
    if (found.empty()) {
        err << "no send stream has the name or address " << wanted << "; see: aes67ctl list" << std::endl;
        return kFailed;
    }
    if (found.size() > 1) {
        err << "several send streams match " << wanted << ". Give the address and port, or the name, of one:"
            << std::endl;
        for (const auto* stream : found) {
            err << "  " << forLog(addressAndPort(stream->sdp), kMaxNameText) << "  "
                << forLog(stream->sdp.sessionName, kMaxNameText) << std::endl;
        }
        return kFailed;
    }

    const PersistedStreamConfig& stream = *found.front();
    const auto refuse = [&err](const std::string& reason) {
        err << "no description printed: " << reason << std::endl;
        return kFailed;
    };
    if (!stream.enabled) return refuse("the stream is disabled in streams.json, so the driver doesn't send it");
    const DriverNow driver = mac.driver();
    if (const std::string reason = notSentReason(stream, driver); !reason.empty()) {
        return refuse("the driver doesn't send this stream: " + reason);
    }
    if (const std::string reason = unknownClockReason(driver); !reason.empty()) return refuse(reason);
    const std::string address = mac.address(stream.networkInterface, stream.sdp.connectionAddress);
    if (address.empty()) {
        const std::string& setting = stream.networkInterface;
        return refuse((setting.empty() ? "the default interface" : forLog(setting, 64)) + " has no IPv4 address now");
    }

    SDPSession sdp = describeSend(stream.sdp, stream.networkInterface, address, driver.grandmaster,
                                  driver.grandmaster ? "" : mac.mac(address));
    sdp.sessionVersion = ntpSeconds();
    const std::string description = SDPParser::generate(sdp);
    const std::string text = withoutControls(description);
    out << text << std::flush;

    if (driver.isFileNewer) {
        err << "warning: streams.json changed after Core Audio started. If this stream was changed, the driver sends "
               "it as above only after sudo aes67ctl restart" << std::endl;
    }
    if (!driver.grandmaster) {
        err << "warning: the driver doesn't follow PTP now, so this description names no grandmaster. Equipment that "
               "needs one may refuse the stream or play it out of time. Once aes67ctl status shows a lock, run this "
               "again" << std::endl;
    } else if (!driver.isLocked) {
        err << "warning: PTP isn't locked now. The description names the last grandmaster, as the driver's own "
               "announcement still does" << std::endl;
    }
    if (text != description) {
        err << "warning: the stream's texts have control characters, printed as ?" << std::endl;
    }
    return kOk;
}

}  // namespace Ctl
}  // namespace AES67
