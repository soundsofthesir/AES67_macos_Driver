/// @file System.h
/// @brief The parts of aes67ctl that look at or change this Mac.

#pragma once

#include "Checks.h"
#include "DriverChange.h"
#include "LiveStatus.h"
#include "Reload.h"
#include "RunCommand.h"
#include "SendSdp.h"
#include <CoreAudio/CoreAudio.h>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

struct InterfaceInfo {
    bool exists{false};
    bool up{false};  ///< by its flags, which a port without a cable can have too
    std::string ipv4;
};
InterfaceInfo interfaceInfo(const std::string& name);

/// Every IPv4 address this Mac has now; empty if they can't be read.
std::vector<std::string> localIPv4Addresses();

/// Facts for `doctor`. `groups` are checked for a route that bypasses the
/// interface, `configured` for a bridge, a link and an IPv4 address.
Facts gatherFacts(const std::string& interfaceName, const std::vector<std::string>& groups,
                  const std::vector<ConfiguredInterface>& configured = {});

/// Where the driver reads its files when it runs inside coreaudiod. Tests
/// redirect them with AES67_CONFIG_PATH and AES67_PTP_CONFIG_PATH.
std::string streamsPath();
std::string ptpPath();
/// True when the paths are the system's (not redirected), so writing needs root.
bool usingSystemPaths();

/// Create the configuration directory, owned by _coreaudiod (as postinstall does).
bool prepareConfigDirectory(std::string* error);

/// Write `contents` to `path` atomically.
bool writeFile(const std::string& path, const std::string& contents, std::string* error);

/// Restart coreaudiod so the driver loads again and reads its files.
bool restartCoreAudio(std::string* error);

/// The driver's device, by UID and whatever its name, if Core Audio has it.
/// `isCertain` is set to whether Core Audio listed every device, so that no
/// device means there is none.
std::optional<AudioObjectID> findDevice(bool* isCertain = nullptr);

/// The driver as Core Audio has it now. Waits a few seconds at most: empty if
/// Core Audio doesn't answer by then, see coreAudioHangs(). After that it is
/// empty at once.
DriverState driverState();

/// The running driver's own status (see LiveStatus.h). With redirected files
/// or while coreAudioHangs() there is none, as with an older driver.
LiveAnswer liveStatus();

/// Has the running driver read streams.json again (see Reload.h). Needs root.
/// Unavailable with redirected files, and while coreAudioHangs().
ReloadAnswer reloadDriver();

/// The revision of the running driver's list, if it takes "add" and "remove"
/// (see DriverChange.h). nullopt as reloadDriver() is Unavailable.
std::optional<uint64_t> driverListRevision();

/// Has the running driver make a change of its own. Needs root.
ReloadAnswer changeDriver(const DriverCommand& command);

/// What the device tells apps about its output now. nullopt with redirected
/// files, or if Core Audio doesn't say.
std::optional<OutputLatency> outputLatency();

/// The installed keepalive service, for `doctor`. Works without root.
KeepAliveState keepAliveState();

/// Whether driverState(), liveStatus(), reloadDriver(), driverListRevision(),
/// changeDriver() or outputLatency() left a thread waiting for Core Audio. The
/// process must then end with _exit(), as exit() would run beside that thread.
bool coreAudioHangs();

/// The installed driver bundle's version, "0.1.0 build 19", or "" if the
/// driver isn't installed.
std::string installedDriverVersion();

/// The version of the package that was installed last, "0.1.0.25" ("0.1.0" up
/// to 0.1.0-alpha.6), or "" if macOS has no receipt for one.
std::string installedPackageVersion();

/// The version the driver running in coreaudiod reports, "0.1.0 build 19
/// (abc1234)"; "" if it reports none (drivers before 0.1.0), nullopt if
/// Core Audio has no AES67 device.
std::optional<std::string> runningDriverVersion();

/// Wait for the driver's device to appear; false on timeout.
bool waitForDevice(std::chrono::seconds timeout);

/// Make the driver's device the default output.
bool setDefaultOutput(std::string* error);

/// When coreaudiod (and so the driver) last started, as `log show --start`
/// takes it ("2026-11-18 15:08:16"), or "" if it isn't running.
std::string coreAudioStartTime();

/// The driver's last PTP lock change, path delay message, and messages about
/// another domain, an ignored grandmaster, a failed start and failed sends since `start` (see coreAudioStartTime).
PtpLog lastPtpLog(const std::string& start);

/// This Mac and its running driver, for `sdp`.
SdpSources sdpSources();

/// This Mac's short host name, for stream names.
std::string shortHostName();

}  // namespace Ctl
}  // namespace AES67
