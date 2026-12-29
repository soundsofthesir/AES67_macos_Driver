/// @file Checks.h
/// @brief What `aes67ctl doctor` checks, as pure functions over gathered facts.

#pragma once

#include "../../NetworkEngine/PTP/PtpSettings.h"
#include "../../NetworkEngine/StreamConfig.h"
#include <chrono>
#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AES67 {
namespace Ctl {

struct Finding {
    enum class Level { Ok, Warn, Fail };
    Level level;
    std::string text;
};

/// An interface that ptp.json or streams.json uses.
struct ConfiguredInterface {
    std::string name;
    std::string files;   ///< which files use it: "ptp.json", "streams.json" or "ptp.json, streams.json"
    std::string bridge;  ///< as Facts::bridge
    bool missing{false}; ///< this Mac has no such interface; `name` is then the setting
    bool enabled{false}; ///< PTP or a stream that uses it is on
    bool withoutIPv4{false};  ///< it is there, but has no IPv4 address
    bool withoutLink{false};  ///< it is there, but down, such as a port without a cable
};

/// What silences the device in one direction, as macOS's sound settings have it.
struct DeviceLevel {
    bool muted{false};
    bool volumeZero{false};
};

/// The driver as Core Audio has it now. What isn't known for certain has no
/// value or is empty, and nothing is said about it.
struct DriverState {
    std::optional<bool> loaded;
    bool isInstalled{false};
    std::string installedVersion;  ///< "0.1.0 build 19"
    std::string runningVersion;    ///< "0.1.0 build 19 (abc1234)"
    std::optional<bool> isDefaultOutput;
    DeviceLevel input;
    DeviceLevel output;
};

/// Whether the running driver isn't the installed one. False if either version is empty.
bool runsOtherVersion(const std::string& installed, const std::string& running);

/// That aes67ctl and the installed driver have different builds, and what to do,
/// or "". `tool` is as DriverState::runningVersion. "" if either is empty.
std::string toolProblem(const std::string& installed, const std::string& tool);

/// The version in the output of `pkgutil --pkg-info`, or "" if it has none.
std::string receiptVersion(const std::string& pkgInfo);

/// What is wrong with the driver and what to do, to follow "driver ", or "".
std::string driverProblem(const DriverState& state);

/// "muted", "volume 0" or both, or "" if neither is so.
std::string levelText(const DeviceLevel& level);

/// The installed keepalive service, which keeps send streams running while no
/// app plays (see KeepAlive.h).
struct KeepAliveState {
    bool isInstalled{false};       ///< its LaunchDaemon file is there. A build without it has none
    std::optional<bool> isRunning; ///< as keepAliveRuns() returns it
    long long secondsToStart{0};   ///< how long it has had since the Mac or Core Audio started, or it was installed
};

/// Whether `aes67ctl keepalive` runs, from the exit status and output of
/// `ps -axww -o command=`. One run by hand counts too, as it does the same.
/// nullopt if ps failed or didn't show every process.
std::optional<bool> keepAliveRuns(int exitStatus, const std::string& psOutput);

/// What to do about an installed service that doesn't run, or "".
std::string keepAliveProblem(const KeepAliveState& state);

/// What `doctor` looks at, gathered by System.h (or by a test).
struct Facts {
    std::string interfaceName;
    bool interfaceExists{false};
    bool interfaceUp{false};
    std::string ipv4;
    std::string bridge;              ///< as bridgeOf() returns it
    bool internetSharing{false};
    /// group -> the interface the routing table sends it to ("" if unknown)
    std::vector<std::pair<std::string, std::string>> groupRoutes;
    std::vector<ConfiguredInterface> configured;  ///< from the files; may include interfaceName
    /// As groupRoutes, for the streams without an interface, as autoRoutes() returns them
    std::vector<std::pair<std::string, std::string>> autoRoutes;
    bool driverInstalled{false};
    bool configDirExists{false};
    bool configDirOwnedByDriver{false};
    DriverState driver;  ///< left empty by gatherFacts(): setup restarts Core Audio anyway
    std::string toolVersion;  ///< aes67ctl's own, for toolProblem(); left empty by gatherFacts()
    bool hasEnabledSend{false};  ///< as Setup::hasEnabledSend(); left empty by gatherFacts(), as keepAlive
    KeepAliveState keepAlive;
    std::string ptpLock;  ///< PtpLog::lock from the driver's own status; "" without one, or with PTP off
};

std::vector<Finding> diagnose(const Facts& facts);

/// True if any finding is a failure: `setup` stops on these.
bool hasFailure(const std::vector<Finding>& findings);

/// The name of the interface an interface setting means for traffic to
/// `destination`, or "" if there is none now.
using ResolveInterface = std::function<std::string(const std::string& setting, const std::string& destination)>;

/// The interfaces the two files use, each once. `ptp` is empty without a
/// usable ptp.json. A setting that names an interface (or its address) counts
/// even if PTP or the stream is off. "auto" names none, so it counts only if
/// PTP or the stream is on, as the interface that routes its group. One that
/// this Mac doesn't have counts only if PTP or the stream is on.
std::vector<ConfiguredInterface> configuredInterfaces(const std::optional<Ptp::Settings>& ptp,
                                                      const std::vector<SavedStreamEntry>& streams,
                                                      const ResolveInterface& resolve);

/// The multicast groups of the saved streams that use `interfaceName` (#605).
std::vector<std::string> groupsOn(const std::string& interfaceName, const std::vector<SavedStreamEntry>& streams,
                                  const ResolveInterface& resolve);

/// The multicast groups of the enabled streams that are set to no interface,
/// each once, with the interface the driver uses for them now. A VPN can take
/// that route, and then the stream too.
std::vector<std::pair<std::string, std::string>> autoRoutes(const std::vector<SavedStreamEntry>& streams,
                                                            const ResolveInterface& resolve);

/// The driver's last PTP messages, without the "PTP: " prefix, or "". With
/// `isLive` they are its own status of now in the same words, without a time
/// (ptpFromDriver()).
struct PtpLog {
    bool isLive{false};
    bool isOff{false};      ///< only if isLive: the driver runs without PTP
    bool readable{true};    ///< false: `log show` failed, so nothing below is known
    bool hasStart{false};   ///< the log has a line the driver writes once, when it starts
    bool isCutOff{false};   ///< from ptpLogFrom(): the log has no word of the lock, and has lost the driver's start
    std::string lock;       ///< the last lock change ("locked to grandmaster ...", "unlocked (...")
    std::string pathDelay;  ///< the last "path delay: " message and when it was logged
    std::string otherDomain;  ///< the last "no master on domain" message and when it was logged
    std::string ignored;  ///< while unlocked: the last "ignoring grandmaster" message, without "ignoring ", and when
    std::string cannotStart;  ///< the last failed start and when, if no other message came after it
    std::string sendFailure;  ///< while this Mac is the grandmaster and can't send: that message, without "sending ", and when
};

/// The predicate that makes `log show` print the messages parsePtpLog() reads.
/// A message whose start isn't in it never gets there.
std::string ptpLogPredicate();

/// From `log show --style compact` output holding the driver's PTP messages.
/// Left out, as it says nothing about now: a path delay message from before
/// the log says there is no master or no usable interface, or that PTP started
/// again, or from before a lock to another master, and a "no master on domain"
/// message from before the log shows there is one. This Mac as the grandmaster
/// is not one: the message stays, and says "but this Mac".
PtpLog parsePtpLog(const std::string& logShowOutput);

/// parsePtpLog() of what `log show` printed, unless it failed: it exits with
/// 77 for an account that isn't an administrator.
/// @param sinceStart How long ago Core Audio started. Less than 0 if the
///        Mac's clock was set back since.
PtpLog ptpLogFrom(int exitStatus, const std::string& logShowOutput,
                  std::chrono::seconds sinceStart = std::chrono::seconds(0));

/// The time from `start`, a local time as `log show --start` takes it
/// ("2026-11-18 15:08:16"), to `now`. 0 if `start` can't be read.
std::chrono::seconds timeSince(const std::string& start, std::time_t now);

/// Why the driver doesn't run PTP with this "clockSource", whatever ptp.json
/// says: `off: "clockSource" in streams.json is "mac"`. "" if it can.
std::string ptpOffText(const ClockSourceSetting& clockSource);

/// What ptp.json holds, for ptpFileProblem().
struct PtpFile {
    enum class State { None, Unknown, Unusable, Read };
    State state{State::Unknown};
    Ptp::Settings settings;  ///< if Read
};

/// Why there can be no lock with ptp.json as it is now: it leaves PTP off, or
/// names an interface that this Mac doesn't have. "" if neither is known. The
/// running driver may have started with another ptp.json.
std::string ptpFileProblem(const PtpFile& file, const ResolveInterface& resolve);

/// What status says of the PTP lock. A lock in the log counts more than
/// `clockSource`: the driver hasn't read a file changed since it started.
/// `fileProblem` (from ptpFileProblem()) follows what the log says of no lock,
/// and the driver's own word that it isn't locked.
std::string lockText(const PtpLog& log, const ClockSourceSetting& clockSource, const std::string& fileProblem = "");

/// Whether PtpLog::lock says that this Mac is the grandmaster.
bool isOwnGrandmaster(const std::string& lock);

/// The grandmaster in PtpLog::lock that the driver follows, also while it is
/// unlocked, or "" if it follows none.
std::string followedGrandmaster(const std::string& lock);

/// The bridge `interfaceName` is a member of, from `ifconfig -a` output, or ""
/// if there is none. A bridge that has members is returned as its own.
std::string bridgeOf(const std::string& ifconfigOutput, const std::string& interfaceName);

/// Whether `ifconfig -a` output has "status: inactive" for `interfaceName`: a
/// port without a cable. Its RUNNING flag can still be set (#605). False if it
/// has no status, as loopback.
bool isLinkInactive(const std::string& ifconfigOutput, const std::string& interfaceName);

/// The "interface:" line of `route -n get` output, or "".
std::string routeInterface(const std::string& routeGetOutput);

/// An interface name the tool will pass to other commands: letters and
/// digits only ("en10", "bridge100").
bool isPlainInterfaceName(const std::string& name);

}  // namespace Ctl
}  // namespace AES67
