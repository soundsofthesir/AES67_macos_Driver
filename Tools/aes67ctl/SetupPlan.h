/// @file SetupPlan.h
/// @brief What `aes67ctl setup` does with its options and says of PTP, and what
/// `remove` says of the default output, as pure functions (#590, #591).

#pragma once

#include "Args.h"
#include "Checks.h"
#include "PlayCheck.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/StreamConfig.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// Which of setup's options --no-ptp makes useless, or "".
inline std::string ignoredPtpOptions(const Args& args) {
    if (!args.has("--no-ptp")) return "";
    const bool domain = !args.all("--ptp-domain").empty();
    const bool hybrid = args.has("--ptp-hybrid");
    if (domain && hybrid) return "--ptp-domain and --ptp-hybrid are ignored with --no-ptp";
    if (domain) return "--ptp-domain is ignored with --no-ptp";
    return hybrid ? "--ptp-hybrid is ignored with --no-ptp" : "";
}

/// What is wrong with the options of `setup --keep`, or "". It changes only the
/// settings that are given, and no stream.
inline std::string keepProblem(const Args& args) {
    for (const char* option :
         {"--send", "--receive", "--send-channels", "--receive-channels", "--port", "--ttl", "--no-default-output"}) {
        if (args.values.count(option) || args.has(option)) return std::string(option) + " can't be used with --keep";
    }
    const auto ms = decimalNumber(args.value("--latency"));
    if (args.values.count("--latency") &&
        (!ms || *ms < StreamConfigManager::kMinLatencyMs || *ms > StreamConfigManager::kMaxLatencyMs)) {
        return "--latency must be " + std::to_string(static_cast<int>(StreamConfigManager::kMinLatencyMs)) + " to " +
               std::to_string(static_cast<int>(StreamConfigManager::kMaxLatencyMs));
    }
    // As from a script's unset variable
    if (args.values.count("--ptp-domain") && args.value("--ptp-domain").empty()) return "--ptp-domain must be 0 to 127";
    for (const char* option : {"--interface", "--ptp-domain", "--latency"}) {
        if (args.values.count(option)) return "";
    }
    for (const char* option :
         {"--ptp-hybrid", "--no-ptp-hybrid", "--ptp-grandmaster", "--no-ptp-grandmaster", "--no-ptp"}) {
        if (args.has(option)) return "";
    }
    return "--keep needs a setting to change";
}

/// What `setup --keep` changes in ptp.json. An option for the grandmaster turns
/// PTP on, as without --keep. The others leave it on or off.
/// @param domain the value of --ptp-domain, if it was given
inline Setup::PtpChange ptpChange(const Args& args, std::optional<uint8_t> domain) {
    Setup::PtpChange change;
    if (args.values.count("--interface")) change.networkInterface = args.value("--interface");
    change.domain = domain;
    if (args.has("--ptp-hybrid") || args.has("--no-ptp-hybrid")) change.hybrid = args.has("--ptp-hybrid");
    if (args.has("--ptp-grandmaster") || args.has("--no-ptp-grandmaster")) {
        change.enabled = true;
        change.grandmaster = args.has("--ptp-grandmaster");
    }
    if (args.has("--no-ptp")) change.enabled = false;
    return change;
}

/// Why `setup --keep` changes nothing on this Mac, or "". An interface without
/// a cable or an address is no reason: the driver tries it again until it works.
inline std::string changeProblem(const Facts& facts) {
    if (!facts.driverInstalled) return "driver not installed in /Library/Audio/Plug-Ins/HAL";
    if (facts.interfaceName.empty()) return "";
    if (!facts.interfaceExists) return facts.interfaceName + " not found";
    if (facts.bridge.empty() || facts.bridge == facts.interfaceName) return "";
    return facts.interfaceName + " is a member of " + facts.bridge +
           ", so the switch would drop PTP and streams after a few minutes. Turn off Internet Sharing first";
}

/// What is wrong with setup's options, or "". Without --send and --receive it
/// sets up only PTP, so options for a stream would do nothing. A group that is
/// given but empty, as from a script's unset variable, is still an error.
inline std::string setupProblem(const Args& args) {
    for (const char* option : {"--ptp-grandmaster", "--no-ptp-grandmaster"}) {
        if (args.has(option) && args.has("--no-ptp")) return std::string(option) + " can't be used with --no-ptp";
    }
    if (args.has("--ptp-grandmaster") && args.has("--no-ptp-grandmaster")) {
        return "give --ptp-grandmaster or --no-ptp-grandmaster, not both";
    }
    if (args.has("--ptp-hybrid") && args.has("--no-ptp-hybrid")) {
        return "give --ptp-hybrid or --no-ptp-hybrid, not both";
    }
    if (args.has("--keep")) return keepProblem(args);
    if (args.has("--no-ptp-hybrid")) return "--no-ptp-hybrid needs --keep";
    if (args.values.count("--latency")) return "--latency needs --keep";
    // Other wrong values get the usual message for a number
    const std::string channels = args.value("--receive-channels");
    if (!channels.empty() && channels.size() <= 6 && channels.find_first_not_of("0123456789") == std::string::npos &&
        std::stoul(channels) > Setup::kMaxStreamChannels) {
        const std::string most = std::to_string(Setup::kMaxStreamChannels);
        return "--receive-channels must be 1 to " + most + ", the most in one AES67 stream. For more channels, add " +
               "each of the sender's streams with: sudo aes67ctl add receive GROUP --interface IF --channels " + most;
    }
    if (!args.value("--send").empty() || !args.value("--receive").empty()) return "";
    if (!args.all("--send").empty() || !args.all("--receive").empty()) return "give --send, --receive or both";
    for (const char* option : {"--send-channels", "--receive-channels", "--port", "--ttl"}) {
        if (!args.all(option).empty()) return std::string(option) + " needs --send or --receive";
    }
    return ignoredPtpOptions(args);
}

/// The setup command `args` gave, without its receive stream: what to run to
/// keep the saved one. "" if nothing is left for it to do.
inline std::string commandWithoutReceive(const Args& args) {
    const bool sends = !args.value("--send").empty();
    const bool ptpOn = !args.has("--no-ptp");
    if (!sends && !ptpOn) return "";
    std::string command = "sudo aes67ctl setup";
    const auto addValue = [&](const char* option) {
        if (const std::string value = args.value(option); !value.empty()) command += std::string(" ") + option + " " + value;
    };
    const auto addFlag = [&](const char* option) {
        if (args.has(option)) command += std::string(" ") + option;
    };
    addValue("--interface");
    if (sends) {
        for (const char* option : {"--send", "--send-channels", "--port", "--ttl"}) addValue(option);
        addFlag("--no-default-output");
    }
    if (ptpOn) {
        addValue("--ptp-domain");
        addFlag("--ptp-hybrid");
        addFlag("--ptp-grandmaster");
        addFlag("--no-ptp-grandmaster");
    }
    addFlag("--no-ptp");
    addFlag("--no-restart");
    return command;
}

/// "replaces the stream on en7" if adding `request` to `before` replaces a
/// stream that uses another interface, or "" (#605). A send stream set to an
/// address that isn't its interface's first one is sent from another address
/// after it (#603), so that one gives "replaces the stream on en7, address 10.0.0.5".
/// @param firstAddress The address that an interface sends from
inline std::string replacedElsewhereText(
    const std::vector<SavedStreamEntry>& before, const Setup::StreamRequest& request, const ResolveInterface& resolve,
    const std::function<std::string(const std::string& name)>& firstAddress =
        NetworkInterfaceDetection::getInterfaceIPAddress) {
    std::string names;
    for (const auto& entry : before) {
        if (!entry.config || Setup::directionOf(entry) != request.direction ||
            entry.config->sdp.connectionAddress != request.group || entry.config->sdp.port != request.port) {
            continue;
        }
        const std::string& setting = entry.config->networkInterface;
        std::string name = resolve(setting, request.group);
        if (name == request.networkInterface) {
            if (request.direction != Setup::Direction::Send ||
                NetworkInterfaceDetection::sendAddress(setting).s_addr == 0 || firstAddress(name) == setting) {
                continue;
            }
            name += ", address " + setting;
        }
        if (name.empty()) name = NetworkInterfaceDetection::isAuto(setting) ? "the default interface" : setting;
        if (!names.empty()) names += ", ";
        names += forLog(name, 64);
    }
    return names.empty() ? "" : "replaces the stream on " + names;
}

/// What the stream `request` added has of the ones it replaced in `before`
/// (#629), such as "session ID 5 kept". "" if there is nothing to say. A new
/// session ID and a dropped source address are said too: a receiver can list
/// the stream twice, or this Mac plays any sender. A file written by hand can
/// have several entries on one address. The trim isn't in it.
inline std::string savedFieldText(const std::vector<SavedStreamEntry>& before,
                                  const std::vector<SavedStreamEntry>& after, const Setup::StreamRequest& request) {
    const auto find = [&request](const std::vector<SavedStreamEntry>& entries) {
        std::vector<const SDPSession*> found;
        for (const auto& entry : entries) {
            if (entry.config && Setup::directionOf(entry) == request.direction &&
                entry.config->sdp.connectionAddress == request.group && entry.config->sdp.port == request.port) {
                found.push_back(&entry.config->sdp);
            }
        }
        return found;
    };
    const auto added = find(after);
    if (added.empty()) return "";
    const SDPSession& now = *added.back();
    if (request.direction == Setup::Direction::Send) {
        const std::string id = std::to_string(now.sessionID);
        std::string last;
        for (const SDPSession* const old : find(before)) {
            if (old->sessionID == 0) continue;
            if (old->sessionID == now.sessionID) return "session ID " + id + " kept";
            last = std::to_string(old->sessionID);
        }
        return last.empty() ? "" : "new session ID " + id + " instead of " + last;
    }
    const std::string source = onlySender(now);
    std::string last;
    for (const SDPSession* const old : find(before)) {
        const std::string oldSource = onlySender(*old);
        if (oldSource.empty()) continue;
        if (oldSource == source) {
            return "source address " + source + " kept; to accept another sender, remove the stream first";
        }
        last = oldSource;
    }
    if (last.empty() || !source.empty()) return "";
    return "source address " + last + " not kept, so it plays any sender";
}

/// What setup does with the Mac's default output.
enum class OutputStep {
    Leave,
    Set,
    ChooseLater,  ///< --no-restart: the user has to choose it later
};

/// Only a send stream carries the Mac's sound. Without one, the default
/// output stays as it is, or the Mac would go silent.
inline OutputStep outputStep(const Args& args) {
    if (args.value("--send").empty() || args.has("--no-default-output")) return OutputStep::Leave;
    return args.has("--no-restart") ? OutputStep::ChooseLater : OutputStep::Set;
}

/// What this Mac as the grandmaster means for the network (#602).
inline const char* const kGrandmasterLimits =
    "No other device has been tried with it yet. The network's clock is interrupted by each restart of Core Audio, "
    "which a change to PTP needs, but its time doesn't jump. It stops while this Mac sleeps";

/// What setup says of "grandmaster" in the ptp.json it wrote, or "" if it is off.
inline std::string grandmasterText(const Ptp::Settings& written, const Args& args,
                                   const ClockSourceSetting& clockSource) {
    if (!written.grandmaster) return "";
    const std::string isOn =
        std::string("\"grandmaster\" is ") + (args.has("--ptp-grandmaster") ? "on" : "still on") + " in ptp.json";
    if (const std::string off = ptpOffText(clockSource); !off.empty()) return isOn + ", but PTP is " + off;
    return isOn + ": this Mac becomes the PTP grandmaster if domain " + std::to_string(written.domain) +
           " has none. " + kGrandmasterLimits + ". To turn it off: sudo aes67ctl setup --interface " +
           written.networkInterface + " --no-ptp-grandmaster";
}

/// How long setup waits for PTP to be locked.
inline constexpr std::chrono::seconds kLockTimeout{30};

/// What setup says when its wait ended with LogLines::kUnconfirmed: that it
/// waited, and the likely reason, by the lock and the path delay in `log`.
inline std::string unconfirmedAdvice(const PtpLog& log, bool usesPeerDelay) {
    const std::string unconfirmed =
        "PTP's time wasn't confirmed within " + std::to_string(kLockTimeout.count()) + " seconds, most likely because ";
    const bool isLinkMeasured = log.lock.find(", path delay ") != std::string::npos &&
                                log.lock.find(", path delay 0.0 us") == std::string::npos;
    if (usesPeerDelay && !isLinkMeasured) {
        return unconfirmed + "the device at the other end of the cable doesn't answer the driver's Pdelay_Req";
    }
    if (!usesPeerDelay && log.pathDelay.rfind(Ptp::LogLines::kBeingMeasured, 0) != 0) {
        return unconfirmed + "the driver gets no answer that it can use from the master to its Delay_Req";
    }
    const std::string tooSoon = unconfirmed + "the packets haven't fitted it for long enough";
    // The driver keeps the last delay of a link that isn't answered any more, and
    // neither its status nor the lines in `log` say that
    if (usesPeerDelay) {
        return tooSoon + ", or the device at the other end of the cable no longer answers the driver's Pdelay_Req. Run "
                         "aes67ctl status again in a minute";
    }
    return tooSoon + ", so run aes67ctl status again in a minute";
}

/// What to do when setup's wait ended without a lock to another PTP master, a
/// line each. None if the rows of status say all that is known. `settings` is
/// what setup wrote to `ptpFile`, and `fileProblem` is from ptpFileProblem().
/// It doesn't repeat those rows, and says only what `log` shows. This Mac as
/// the grandmaster is a lock too, but a master on another domain is still named
/// then (#602). With `hasLocked` the wait did end with a lock. If PTP is unlocked
/// again by now, setup didn't wait for nothing, and the ptp row says why it is.
inline std::vector<std::string> noLockAdvice(const PtpLog& log, const Ptp::Settings& settings,
                                             const std::string& ptpFile, const std::string& fileProblem,
                                             bool hasLocked = false) {
    if (hasLocked && !isOwnGrandmaster(log.lock)) return {};
    const auto startsWith = [&log](const char* words) { return Ptp::LogLines::startsWith(log.lock, words); };
    if (log.readable && !log.isOff && startsWith(Ptp::LogLines::kUnconfirmed)) {
        return {unconfirmedAdvice(log, settings.peerDelay)};
    }
    const bool hasOtherDomain = isOwnGrandmaster(log.lock) && !log.otherDomain.empty();
    if (!log.readable || log.isOff || (Ptp::LogLines::saysFollowing(log.lock) && !hasOtherDomain) ||
        startsWith(Ptp::LogLines::kInterfaceNotUsable)) {
        return {};
    }
    // Then the driver may never have listened, so the log says nothing about a
    // master. The ptp and start rows have the reason
    if (!log.cannotStart.empty() || !fileProblem.empty()) return {};
    // The driver measures the path delay only to a master it hears
    if (!log.pathDelay.empty() || startsWith(Ptp::LogLines::kAcquiring)) {
        return {"the driver has heard a PTP master, but PTP is still unlocked. Run aes67ctl status again in a minute"};
    }
    const std::string setup = "sudo aes67ctl setup --interface " + settings.networkInterface;
    std::vector<std::string> advice;
    if (!log.ignored.empty()) {
        advice.push_back("to follow the ignored grandmaster, add its clock identity to \"expectedGrandmasters\" in " +
                         ptpFile + ", then run: sudo aes67ctl restart");
    }
    static const std::string kOther = "Announces on domain ";
    if (const size_t at = log.otherDomain.find(kOther); at != std::string::npos) {
        const size_t from = at + kOther.size();
        const std::string domain =
            log.otherDomain.substr(from, log.otherDomain.find_first_not_of("0123456789", from) - from);
        if (domain.empty() || domain.size() > 3 || std::stoul(domain) > 127) {
            advice.push_back("the driver can only use the domains 0 to 127. Set the master to one of them");
        } else {
            advice.push_back("to use the master on domain " + domain + ": " + setup + " --ptp-domain " + domain +
                             (settings.unicastDelayRequests ? " --ptp-hybrid" : ""));
        }
    }
    if (!advice.empty()) return advice;
    // It then sends no Delay_Req, so the log has no path delay lines
    if (settings.peerDelay && !log.isLive) {
        return {"with \"peerDelay\" on, the driver's log doesn't show whether it hears a PTP master before it locks. "
                "Run aes67ctl status again in a minute"};
    }
    // A master whose Syncs don't arrive leaves no line either
    const std::string none = std::string(log.isLive ? "the driver hears" : "the driver's log names") +
                             " no PTP master. There may be none on domain " +
                             std::to_string(settings.domain) + ", or its packets may not all reach this Mac. ";
    if (settings.grandmaster) {
        return {none + "This Mac becomes the grandmaster after at least 20 s without one, or 6 s if it was the "
                       "grandmaster in the last 90 s. Run aes67ctl status again in a minute. If there is still no lock, "
                       "check the network for a master"};
    }
    return {none + "Streams run without PTP, but most AES67 devices need it to play them. Turn on a PTP master in one of "
                   "your devices, such as a mixing desk",
            "only if none of them can be the master, try this Mac: " + setup + " --ptp-grandmaster", kGrandmasterLimits};
}

/// What `remove` says if the Mac still plays to the device and none of the
/// streams `left` sends it, or "". Until the driver has read the change (`isApplied`), it still sends.
inline std::string silentOutputText(const std::vector<SavedStreamEntry>& left, bool isDefaultOutput, bool isApplied) {
    if (!isDefaultOutput || Setup::hasEnabledSend(left)) return "";
    return std::string("AES67 Device is still the default output, and ") + (isApplied ? "" : "after the reload ") +
           "no send stream carries it. To hear the Mac again, choose another output in System Settings > Sound";
}

}  // namespace Ctl
}  // namespace AES67
