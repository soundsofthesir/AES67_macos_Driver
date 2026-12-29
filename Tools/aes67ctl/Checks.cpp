/// @file Checks.cpp
/// @brief `aes67ctl doctor` checks.

#include "Checks.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <cctype>
#include <ctime>
#include <sstream>

namespace AES67 {
namespace Ctl {

namespace LogLines = Ptp::LogLines;

namespace {

constexpr const char* kPtpGroup = "224.0.1.129";  // as in Ptp::TimeReceiver::Config
// The driver logs its start within seconds. Only later does a missing line mean
// that the log has lost it
constexpr auto kStartLogTime = std::chrono::minutes(5);
constexpr size_t kMaxSettingText = 64;                // of an interface setting, as list shows it
constexpr long long kKeepAliveStartSeconds = 30;      // for launchd to start the service

std::string trim(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

void add(std::vector<Finding>& findings, Finding::Level level, std::string text) {
    findings.push_back({level, std::move(text)});
}

/// By the names macOS gives the interfaces of VPNs
bool isVpn(const std::string& interfaceName) {
    for (const char* prefix : {"utun", "ipsec", "ppp"}) {
        if (interfaceName.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

/// `label` is the interface as the finding first shows it.
void addBridge(std::vector<Finding>& findings, const std::string& name, const std::string& label,
               const std::string& bridge, bool internetSharing) {
    if (bridge == name) {
        // Not a failure: two Macs joined over Thunderbolt Bridge have no other port to name
        add(findings, Finding::Level::Warn,
            label + " is a bridge; if a port in it goes to a switch with IGMP snooping, PTP and streams may stop "
                "after a few minutes");
    } else if (!bridge.empty()) {
        add(findings, Finding::Level::Fail,
            label + " is a member of " + bridge +
                ": the Mac stops answering IGMP queries and the switch drops PTP and streams after a few minutes. "
                "Turn off Internet Sharing, then check " + name + "'s IP address");
    } else if (internetSharing) {
        add(findings, Finding::Level::Warn,
            "Internet Sharing is on; if it shares " + label + ", multicast stops after a few minutes");
    }
}

}  // namespace

bool isPlainInterfaceName(const std::string& name) {
    if (name.empty() || name.size() > 15) return false;
    for (const char c : name) {
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

std::string bridgeOf(const std::string& ifconfigOutput, const std::string& interfaceName) {
    std::istringstream lines(ifconfigOutput);
    std::string line;
    std::string current;  // the interface whose block we are in
    while (std::getline(lines, line)) {
        if (!line.empty() && !std::isspace(static_cast<unsigned char>(line[0]))) {
            current = line.substr(0, line.find(':'));
            continue;
        }
        const std::string text = trim(line);
        if (text.rfind("member: ", 0) != 0) continue;
        std::istringstream words(text.substr(8));
        std::string member;
        words >> member;
        if (member == interfaceName || current == interfaceName) return current;
    }
    return "";
}

bool isLinkInactive(const std::string& ifconfigOutput, const std::string& interfaceName) {
    std::istringstream lines(ifconfigOutput);
    std::string line;
    std::string current;  // the interface whose block we are in
    while (std::getline(lines, line)) {
        if (!line.empty() && !std::isspace(static_cast<unsigned char>(line[0]))) {
            current = line.substr(0, line.find(':'));
        } else if (current == interfaceName && trim(line) == "status: inactive") {
            return true;
        }
    }
    return false;
}

std::string routeInterface(const std::string& routeGetOutput) {
    std::istringstream lines(routeGetOutput);
    std::string line;
    while (std::getline(lines, line)) {
        const std::string text = trim(line);
        if (text.rfind("interface:", 0) == 0) return trim(text.substr(10));
    }
    return "";
}

std::vector<ConfiguredInterface> configuredInterfaces(const std::optional<Ptp::Settings>& ptp,
                                                      const std::vector<SavedStreamEntry>& streams,
                                                      const ResolveInterface& resolve) {
    std::vector<ConfiguredInterface> found;
    const auto use = [&](const std::string& setting, const std::string& destination, bool enabled,
                         const std::string& file) {
        if (!enabled && NetworkInterfaceDetection::isAuto(setting)) return;
        std::string name = resolve(setting, destination);
        const bool missing = name.empty();
        if (missing) {
            if (!enabled || NetworkInterfaceDetection::isAuto(setting)) return;
            name = setting;
        }
        const auto same = std::find_if(found.begin(), found.end(), [&](const auto& f) { return f.name == name; });
        if (same == found.end()) {
            found.push_back({name, file, "", missing, enabled});
            return;
        }
        same->enabled = same->enabled || enabled;
        if (same->files.find(file) == std::string::npos) same->files += ", " + file;
    };
    if (ptp) use(ptp->networkInterface, kPtpGroup, ptp->enabled, "ptp.json");
    for (const auto& entry : streams) {
        if (!entry.config) continue;  // the driver can't run it either
        use(entry.config->networkInterface, entry.config->sdp.connectionAddress, entry.config->enabled, "streams.json");
    }
    return found;
}

std::vector<std::string> groupsOn(const std::string& interfaceName, const std::vector<SavedStreamEntry>& streams,
                                  const ResolveInterface& resolve) {
    std::vector<std::string> groups;
    for (const auto& entry : streams) {
        if (!entry.config) continue;
        const std::string& group = entry.config->sdp.connectionAddress;
        if (Setup::isMulticastIPv4(group) && resolve(entry.config->networkInterface, group) == interfaceName) {
            groups.push_back(group);
        }
    }
    return groups;
}

std::vector<std::pair<std::string, std::string>> autoRoutes(const std::vector<SavedStreamEntry>& streams,
                                                            const ResolveInterface& resolve) {
    std::vector<std::pair<std::string, std::string>> routes;
    for (const auto& entry : streams) {
        if (!entry.config || !entry.config->enabled) continue;
        const std::string& setting = entry.config->networkInterface;
        const std::string& group = entry.config->sdp.connectionAddress;
        if (!NetworkInterfaceDetection::isAuto(setting) || !Setup::isMulticastIPv4(group)) continue;
        const std::pair<std::string, std::string> route{group, resolve(setting, group)};
        if (std::find(routes.begin(), routes.end(), route) == routes.end()) routes.push_back(route);
    }
    return routes;
}

bool runsOtherVersion(const std::string& installed, const std::string& running) {
    return !installed.empty() && !running.empty() && running.rfind(installed + " (", 0) != 0;
}

std::string toolProblem(const std::string& installed, const std::string& tool) {
    if (!runsOtherVersion(installed, tool)) return "";
    return "aes67ctl is " + tool + ", but the installed driver is " + installed +
           ". Install the package again, so that both have one version";
}

std::string receiptVersion(const std::string& pkgInfo) {
    static const std::string kVersionLabel = "version: ";
    std::istringstream lines(pkgInfo);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(kVersionLabel, 0) == 0) return trim(line.substr(kVersionLabel.size()));
    }
    return "";
}

std::string driverProblem(const DriverState& state) {
    static const std::string kRestart = "run sudo aes67ctl restart (it interrupts all sound)";
    if (!state.loaded) return "";
    if (!*state.loaded) {
        return state.isInstalled ? "not loaded: " + kRestart : "not installed in /Library/Audio/Plug-Ins/HAL";
    }
    if (!runsOtherVersion(state.installedVersion, state.runningVersion)) return "";
    return forLog(state.runningVersion, kMaxSettingText) + " is running, but " + state.installedVersion +
           " is installed: " + kRestart;
}

std::string levelText(const DeviceLevel& level) {
    if (level.muted) return level.volumeZero ? "muted, volume 0" : "muted";
    return level.volumeZero ? "volume 0" : "";
}

std::optional<bool> keepAliveRuns(int exitStatus, const std::string& psOutput) {
    static const std::string kCommand = "aes67ctl keepalive";
    if (exitStatus != 0) return std::nullopt;
    bool showsRoot = false;
    bool isHidden = false;
    std::istringstream lines(psOutput);
    std::string line;
    while (std::getline(lines, line)) {
        const std::string text = trim(line);
        if (text == "/sbin/launchd") showsRoot = true;
        if (text == "(aes67ctl)") isHidden = true;  // ps couldn't read its arguments
        if (text.size() < kCommand.size()) continue;
        const size_t at = text.size() - kCommand.size();
        if (text.compare(at, kCommand.size(), kCommand) == 0 && (at == 0 || text[at - 1] == '/')) return true;
    }
    // The service runs as another user. Without launchd in the list, ps doesn't show those
    if (!showsRoot || isHidden) return std::nullopt;
    return false;
}

std::string keepAliveProblem(const KeepAliveState& state) {
    if (!state.isInstalled || state.isRunning.value_or(true) || state.secondsToStart < kKeepAliveStartSeconds) return "";
    return "the keepalive service (com.aes67driver.keepalive) isn't running, so send streams can lose packets while no "
           "app plays. Check that it is on in System Settings > General > Login Items (Login Items & Extensions on "
           "newer macOS). If it is on, see its last exit code: launchctl print system/com.aes67driver.keepalive";
}

std::vector<Finding> diagnose(const Facts& facts) {
    using L = Finding::Level;
    std::vector<Finding> findings;

    if (facts.driverInstalled) {
        add(findings, L::Ok, "driver installed");
        // An older version still plays, so that is only a warning
        const std::string problem = driverProblem(facts.driver);
        if (!problem.empty()) add(findings, *facts.driver.loaded ? L::Warn : L::Fail, "driver " + problem);
        const std::string tool = toolProblem(facts.driver.installedVersion, facts.toolVersion);
        if (!tool.empty()) add(findings, L::Warn, tool);
    } else {
        add(findings, L::Fail, "driver not installed in /Library/Audio/Plug-Ins/HAL");
    }
    if (!facts.configDirExists) {
        add(findings, L::Warn, "no configuration directory yet; setup creates it");
    } else if (!facts.configDirOwnedByDriver) {
        add(findings, L::Warn,
            "configuration directory is not owned by _coreaudiod; the driver can't save changes "
            "(sudo chown _coreaudiod:wheel \"/Library/Application Support/AES67Driver\")");
    }

    if (!facts.ptpLock.empty()) {
        const bool isLocked = LogLines::startsWith(facts.ptpLock, LogLines::kLocked);
        add(findings, isLocked ? L::Ok : L::Warn, LogLines::kPrefix + facts.ptpLock);
    }

    const std::string keepAlive = facts.hasEnabledSend ? keepAliveProblem(facts.keepAlive) : "";
    if (!keepAlive.empty()) add(findings, L::Warn, keepAlive);

    for (const auto& used : facts.configured) {
        if (used.name == facts.interfaceName) continue;  // checked below
        if (used.missing) {
            add(findings, L::Fail, forLog(used.name, kMaxSettingText) + " (" + used.files + ") not found");
            continue;
        }
        const std::string label = used.name + " (" + used.files + ")";
        if (used.enabled && used.withoutLink) add(findings, L::Fail, label + " is down (no link)");
        if (used.enabled && used.withoutIPv4) add(findings, L::Fail, label + " has no IPv4 address");
        addBridge(findings, used.name, label, used.bridge, facts.internetSharing);
    }
    for (const auto& [group, routed] : facts.autoRoutes) {
        if (!isVpn(routed)) continue;
        add(findings, L::Warn,
            group + " routes via " + routed + ", which looks like a VPN, and the driver uses " + routed +
                " too, because the stream has no interface of its own. Add the stream again with --interface");
    }

    if (facts.interfaceName.empty()) return findings;
    const std::string& name = facts.interfaceName;
    if (!facts.interfaceExists) {
        add(findings, L::Fail, name + " not found");
        return findings;
    }
    if (!facts.interfaceUp) add(findings, L::Fail, name + " is down (no link)");
    if (facts.ipv4.empty()) {
        add(findings, L::Fail, name + " has no IPv4 address");
    } else {
        add(findings, L::Ok, name + " " + facts.ipv4);
    }
    addBridge(findings, name, name, facts.bridge, facts.internetSharing);
    for (const auto& [group, routed] : facts.groupRoutes) {
        // One on "auto" that a VPN takes has its warning above
        const bool isWarned = isVpn(routed) && std::find(facts.autoRoutes.begin(), facts.autoRoutes.end(),
                                                         std::make_pair(group, routed)) != facts.autoRoutes.end();
        if (!routed.empty() && routed != name && !isWarned) {
            add(findings, L::Warn,
                group + " routes via " + routed + ", not " + name +
                    ". The driver uses " + name + " directly; other multicast tools on this Mac won't");
        }
    }
    return findings;
}

/// "no master on domain 0; Announces ..." as "no master on domain 0 but this Mac; Announces ...",
/// for a line logged before this Mac became the grandmaster.
static std::string butThisMac(const std::string& otherDomain) {
    static const std::string kButThisMac = " but this Mac";
    const size_t at = otherDomain.find(';');
    if (at == std::string::npos || otherDomain.find(kButThisMac) < at) return otherDomain;
    return otherDomain.substr(0, at) + kButThisMac + otherDomain.substr(at);
}

/// "cannot start on 'en9', retrying: reason" as "last failed on 'en9': reason",
/// because the driver may have started since.
static std::string failedStartText(const std::string& message) {
    static const std::string kRetrying = "', retrying: ";
    const std::string words = LogLines::kCannotStart;
    std::string text = "last failed on" + (LogLines::kPrefix + message).substr(words.size());
    const size_t at = text.find(kRetrying);
    return at == std::string::npos ? text : text.replace(at, kRetrying.size(), "': ");
}

bool isOwnGrandmaster(const std::string& lock) {
    return LogLines::startsWith(lock, LogLines::kLocked) && lock.find(LogLines::kViaThisMac) != std::string::npos;
}

/// One of the lines the driver logs once when it starts, without "PTP: ".
static bool isStartLine(const std::string& message) {
    return LogLines::startsWith(message, LogLines::kServoWindow) || LogLines::startsWith(message, LogLines::kOff);
}

std::string ptpLogPredicate() {
    std::string starts;
    for (const char* start : {LogLines::kLocked, LogLines::kUnlocked, LogLines::kNotLocked, LogLines::kOff,
                              LogLines::kServoWindow,
                              "PTP: path delay", "PTP: ignoring grandmaster", LogLines::kCannotStart,
                              "PTP: sending as the grandmaster", "PTP: no master on domain", "PTP: domain "}) {
        starts += std::string(starts.empty() ? "" : " OR ") + "composedMessage BEGINSWITH \"" + start + "\"";
    }
    return "subsystem == \"com.aes67driver\" AND (" + starts + ")";
}

PtpLog parsePtpLog(const std::string& logShowOutput) {
    static const std::string kPrefix = LogLines::kPrefix;
    static const std::string kPathDelay = "path delay: ";
    static const std::string kNoMaster = "no master on domain ";
    static const std::string kHasMaster = " has a master";  // after "domain N", with peerDelay (#623)
    static const std::string kIgnoring = "ignoring ";
    static const std::string kSending = "sending ";
    static constexpr size_t kDateTimeLength = 19;  // "2026-11-18 15:08:16"
    PtpLog log;
    size_t from = 0;
    while (from < logShowOutput.size()) {
        const size_t newline = logShowOutput.find('\n', from);
        const size_t end = newline == std::string::npos ? logShowOutput.size() : newline;
        const std::string line = logShowOutput.substr(from, end - from);
        from = end + 1;
        const size_t at = line.find(kPrefix);
        if (at == std::string::npos) continue;
        const std::string message = LogLines::inTodaysWords(line.substr(at + kPrefix.size()));
        // It can come after the first failed start, so it says nothing about that
        if (isStartLine(message)) {
            log.hasStart = true;
            continue;
        }
        const std::string logged = at > kDateTimeLength ? ", logged " + line.substr(0, kDateTimeLength) : "";
        // Any other message here shows that it started since. The driver logs "unlocked
        // since PTP started" for that. An older driver doesn't, so this row can be out of date
        const bool failed = LogLines::startsWith(message, LogLines::kCannotStart);
        log.cannotStart = failed ? failedStartText(message) + logged : "";
        if (message.rfind(kPathDelay, 0) == 0) {
            log.pathDelay = message.substr(kPathDelay.size()) + logged;
            log.otherDomain.clear();  // logged only while there is a master
        } else if (message.rfind(kNoMaster, 0) == 0) {
            const bool isOver = message.find("; Announces on domain ") == std::string::npos;
            log.otherDomain = isOver ? "" : message + logged;
            log.pathDelay.clear();
        } else if (message.rfind("domain ", 0) == 0 && message.find(kHasMaster) != std::string::npos) {
            log.otherDomain.clear();
        } else if (message.rfind(kIgnoring + "grandmaster ", 0) == 0) {
            log.ignored = message.substr(kIgnoring.size()) + logged;
        } else if (message.rfind(kSending + "as the grandmaster ", 0) == 0) {
            const bool fails = message.rfind(kSending + "as the grandmaster fails", 0) == 0;
            log.sendFailure = fails ? message.substr(kSending.size()) + logged : "";
        } else if (LogLines::saysFollowing(message) || LogLines::startsWith(message, LogLines::kUnlocked)) {
            log.lock = message;
            const bool isGrandmaster = isOwnGrandmaster(message);
            if (!isGrandmaster) log.sendFailure.clear();
            const bool noMaster = LogLines::startsWith(message, LogLines::kNoMaster);
            // Without its interface the driver hears no master on any domain (#563),
            // and after "unlocked since" it has only just started to listen
            if (noMaster || LogLines::startsWith(message, LogLines::kInterfaceNotUsable) ||
                LogLines::startsWith(message, LogLines::kUnlockedSince)) {
                log.pathDelay.clear();
            }
            if (isGrandmaster) {
                log.otherDomain = butThisMac(log.otherDomain);  // still true: the Mac is on its own domain (#602)
            } else if (!noMaster) {
                log.otherDomain.clear();
            }
            // "locked to grandmaster G via M, ...": an older line about another master is out of date
            const size_t via = message.find(" via ");
            if (LogLines::saysFollowing(message) && via != std::string::npos) {
                const size_t name = via + 5;
                const std::string master = message.substr(name, message.find(',', name) - name);
                if (log.pathDelay.find(master) == std::string::npos) log.pathDelay.clear();
            }
        }
    }
    // Logged once, maybe before the lock was lost, so it is kept until here
    if (LogLines::saysFollowing(log.lock)) log.ignored.clear();
    return log;
}

PtpLog ptpLogFrom(int exitStatus, const std::string& logShowOutput, std::chrono::seconds sinceStart) {
    if (exitStatus == 0) {
        PtpLog log = parsePtpLog(logShowOutput);
        const bool isStartDue = sinceStart < std::chrono::seconds(0) || sinceStart >= kStartLogTime;
        log.isCutOff = isStartDue && log.lock.empty() && !log.hasStart;
        return log;
    }
    PtpLog log;
    log.readable = false;
    return log;
}

std::chrono::seconds timeSince(const std::string& start, std::time_t now) {
    std::tm local{};
    if (!strptime(start.c_str(), "%Y-%m-%d %H:%M:%S", &local)) return std::chrono::seconds(0);
    local.tm_isdst = -1;  // let mktime() find out
    return std::chrono::seconds(now - std::mktime(&local));
}

std::string ptpOffText(const ClockSourceSetting& clockSource) {
    if (clockSource.usesPtp()) return "";
    return "off: \"clockSource\" in streams.json is \"" + (clockSource.stream.empty() ? "mac" : clockSource.stream) + "\"";
}

std::string ptpFileProblem(const PtpFile& file, const ResolveInterface& resolve) {
    switch (file.state) {
        case PtpFile::State::None:
            return "no ptp.json now";
        case PtpFile::State::Unusable:
            return "ptp.json can't be used now, and aes67ctl doctor says why";
        case PtpFile::State::Unknown:
            return "";
        case PtpFile::State::Read:
            break;
    }
    if (!file.settings.enabled) return "ptp.json now leaves PTP off";
    const std::string& setting = file.settings.networkInterface;
    if (NetworkInterfaceDetection::isAuto(setting) || !resolve(setting, kPtpGroup).empty()) return "";
    return "interface " + forLog(setting, kMaxSettingText) + " in ptp.json not found";
}

std::string lockText(const PtpLog& log, const ClockSourceSetting& clockSource, const std::string& fileProblem) {
    if (!log.lock.empty()) {
        const bool addsProblem = log.isLive && !fileProblem.empty() && LogLines::startsWith(log.lock, LogLines::kUnlocked);
        return addsProblem ? log.lock + "; " + fileProblem : log.lock;
    }
    const std::string off = ptpOffText(clockSource);
    if (!off.empty()) return off;
    if (log.isOff) return fileProblem.empty() ? "off in the running driver" : "off; " + fileProblem;
    std::string text = "no lock since coreaudiod started";
    if (!log.readable) {
        text = "lock unknown: can't read the log (is this an administrator account?)";
    } else if (log.isCutOff && fileProblem.empty()) {
        text = "lock unknown: the log no longer has the driver's start or a lock";
    }
    return fileProblem.empty() ? text : text + "; " + fileProblem;
}

std::string followedGrandmaster(const std::string& lock) {
    const std::string line = LogLines::kPrefix + lock;
    for (const std::string& before : {LogLines::kLockedTo + std::string(" "), std::string(LogLines::kFollowing)}) {
        const size_t at = line.find(before);
        if (at == std::string::npos) continue;
        const size_t from = at + before.size();
        return line.substr(from, line.find_first_of(" ,:", from) - from);
    }
    return "";
}

bool hasFailure(const std::vector<Finding>& findings) {
    for (const auto& finding : findings) {
        if (finding.level == Finding::Level::Fail) return true;
    }
    return false;
}

}  // namespace Ctl
}  // namespace AES67
