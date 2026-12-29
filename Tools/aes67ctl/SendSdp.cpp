/// @file SendSdp.cpp
/// @brief `aes67ctl sdp`: prints the description (SDP) of a send stream.

#include "SendSdp.h"
#include "../../NetworkEngine/ChannelAllocator.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/StreamAddress.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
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
constexpr size_t kMaxReasonText = 256;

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

/// Why the driver refuses `sdp` whatever the other streams are, or "".
std::string ownProblem(const SDPSession& sdp, double deviceRate) {
    const auto address = parseStreamAddress(sdp.connectionAddress);
    if (!address) return "its address isn't an IPv4 address";
    if (!IN_MULTICAST(*address) && !isUnicastHostAddress(*address)) {
        return "its address is neither a multicast group nor the address of a device";
    }
    const bool isSend = ChannelAllocator::directionOf(sdp) == ChannelAllocator::Direction::Transmit;
    if (isSend && sdp.numChannels > kMaxSendStreamChannels) {
        return "a send stream carries at most " + std::to_string(kMaxSendStreamChannels) + " channels";
    }
    if (const std::string tooBig = packetSizeProblem(sdp); !tooBig.empty()) return tooBig;
    if (std::abs(deviceRate - sdp.sampleRate) > 0.1) {
        return "the stream is " + Setup::rateText(sdp.sampleRate) + " and the device runs at " +
               Setup::rateText(static_cast<uint32_t>(std::lround(deviceRate)));
    }
    return "";
}

/// Why the driver doesn't load `wanted`, one of `streams`, or "". The enabled
/// streams take their IDs, addresses and device channels in file order, as in
/// StreamManager::loadSavedStreams().
std::string refusedReason(const PersistedStreamConfig& wanted, const std::vector<SavedStreamEntry>& streams,
                          double deviceRate) {
    if (!wanted.enabled) return "it is disabled in streams.json";
    ChannelAllocator channels;
    std::vector<const PersistedStreamConfig*> loaded;
    const auto problem = [&](const PersistedStreamConfig& stream) -> std::string {
        if (const std::string own = ownProblem(stream.sdp, deviceRate); !own.empty()) return own;
        const auto direction = ChannelAllocator::directionOf(stream.sdp);
        for (const auto* other : loaded) {
            const std::string name = "'" + forLog(other->sdp.sessionName, kMaxNameText) + "'";
            if (other->mapping.streamID == stream.mapping.streamID) {
                return "it has the same streamID in streams.json as " + name;
            }
            if (ChannelAllocator::directionOf(other->sdp) == direction &&
                addressAndPort(other->sdp) == addressAndPort(stream.sdp)) {
                return name + " already uses its address and port";
            }
        }
        const ChannelMapping mapping = wholeStreamMapping(stream.mapping, stream.sdp.numChannels);
        if (channels.addMapping(direction, mapping)) return "";
        return forLog(channels.mappingProblem(direction, mapping), kMaxReasonText);
    };
    for (const auto& entry : streams) {
        if (!entry.config || !entry.config->enabled) continue;
        const std::string reason = problem(*entry.config);
        if (&*entry.config == &wanted) return reason;
        if (reason.empty()) loaded.push_back(&*entry.config);
    }
    return "";
}

/// Why the driver may have loaded other streams than those in streams.json now, or "".
std::string fileDoubt(const DriverNow& driver) {
    if (!driver.isStartKnown) return "It isn't known whether the file changed after Core Audio started";
    return driver.isFileNewer ? "The file changed as or after Core Audio started" : "";
}

/// Why it isn't known which clock the driver's descriptions name, or "".
std::string unknownClockReason(const DriverNow& driver) {
    if (!driver.isStartKnown) {
        return "can't tell when Core Audio started, so the driver's log lines since then, which say what clock it "
               "follows, can't be found";
    }
    if (!driver.isLogReadable) {
        return "can't read the driver's log, which says what clock it follows. Try with sudo";
    }
    // Also with a driver from before it logged the grandmaster it announces
    if (driver.isFollowing && !driver.grandmaster) {
        return "PTP follows a grandmaster, but the log doesn't say which grandmaster the driver announces. Try again "
               "in a few seconds, and if it stays so, restart Core Audio with sudo aes67ctl restart";
    }
    if (!driver.isClockKnown) {
        return "the log has no PTP line since Core Audio started that says whether the driver follows a grandmaster. "
               "macOS drops old lines. sudo aes67ctl restart makes the driver log it again";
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
        const auto has = [&line](const char* text) { return line.find(text) != std::string::npos; };
        if (readGrandmasterLogLine(line, driver.grandmaster)) {
            driver.isClockKnown = true;
        } else if (has(Ptp::LogLines::kOff) || has(Ptp::LogLines::kServoWindow)) {
            // The driver starts without PTP, or with PTP and no grandmaster yet
            driver.grandmaster.reset();
            driver.isLocked = false;
            driver.isFollowing = false;
            driver.isClockKnown = true;
        } else if (has(Ptp::LogLines::kLocked) || has(Ptp::LogLines::kUnconfirmed) || has(Ptp::LogLines::kNoSync)) {
            driver.isLocked = has(Ptp::LogLines::kLocked);
            driver.isFollowing = true;
            // The line that names the announced grandmaster comes after this one
            if (!driver.grandmaster) driver.isClockKnown = false;
        } else if (has(Ptp::LogLines::kUnlocked) || has(Ptp::LogLines::kNotLocked)) {
            // The driver may go on announcing a grandmaster, so this doesn't say that there is none
            driver.isLocked = false;
            driver.isFollowing = false;
        }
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
        const auto unreadable = std::count_if(streams.begin(), streams.end(),
                                              [](const SavedStreamEntry& entry) { return !entry.config; });
        if (unreadable > 0) {
            err << unreadable << (unreadable == 1 ? " entry" : " entries")
                << " in streams.json can't be read, so the stream may be there" << std::endl;
        }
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
    const DriverNow driver = mac.driver();
    if (driver.isHanging) return refuse("Core Audio doesn't answer, so it isn't known whether the driver sends this stream");
    if (!driver.isLoaded) return refuse("the driver isn't loaded, so it doesn't send this stream");
    if (!driver.sampleRate) {
        return refuse("can't read the device's sample rate, so it isn't known which streams the driver loads");
    }
    if (const std::string reason = refusedReason(stream, streams, *driver.sampleRate); !reason.empty()) {
        const std::string doubt = fileDoubt(driver);
        if (doubt.empty()) return refuse("the driver doesn't send this stream: " + reason);
        return refuse("the driver wouldn't load this stream from streams.json as it is now: " + reason + ". " + doubt +
                      ", so the driver may still send the stream as it was before");
    }
    if (const std::string reason = unknownClockReason(driver); !reason.empty()) return refuse(reason);
    const std::string address = mac.address(stream.networkInterface, stream.sdp.connectionAddress);
    if (address.empty()) {
        const std::string& setting = stream.networkInterface;
        if (NetworkInterfaceDetection::sendAddress(setting).s_addr != 0) {
            return refuse("this Mac doesn't have the address " + setting + " now");
        }
        return refuse((setting.empty() ? "the default interface" : forLog(setting, 64)) + " has no IPv4 address now");
    }

    SDPSession sdp = describeSend(stream.sdp, stream.networkInterface, address, driver.grandmaster,
                                  driver.grandmaster ? "" : mac.mac(address));
    sdp.sessionVersion = ntpSeconds();
    const std::string description = SDPParser::generate(sdp);
    const std::string text = withoutControls(description);
    out << text << std::flush;

    err << "warning: this doesn't check whether the driver could start the stream" << std::endl;
    if (driver.isFileNewer) {
        err << "warning: streams.json changed as or after Core Audio started. If this stream was changed and the "
               "driver hasn't reloaded the file since, it sends it as above only after sudo aes67ctl reload" << std::endl;
    }
    if (!driver.grandmaster) {
        err << "warning: the driver doesn't follow PTP now, so this description names no grandmaster. Equipment that "
               "needs one may refuse the stream or play it out of time. Once aes67ctl status shows a lock, run this "
               "again" << std::endl;
    } else if (!driver.isLocked) {
        err << "warning: the log doesn't say whether PTP is locked now. The description names the grandmaster that "
               "the driver announces" << std::endl;
    } else if (!*driver.isLocked && driver.isFollowing) {
        err << "warning: PTP is unlocked now. The driver follows the grandmaster in the description, but its time isn't "
               "confirmed" << std::endl;
    } else if (!*driver.isLocked) {
        err << "warning: PTP is unlocked now. The description names the last grandmaster, as the driver's own "
               "announcement still does" << std::endl;
    }
    if (text != description) {
        err << "warning: the stream's texts have control characters, printed as ?" << std::endl;
    }
    return kOk;
}

}  // namespace Ctl
}  // namespace AES67
