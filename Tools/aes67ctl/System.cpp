/// @file System.cpp
/// @brief The parts of aes67ctl that look at or change this Mac.

#include "System.h"
#include "Version.h"
#include "../../NetworkEngine/Control/ControlKey.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/ReadFile.h"
#include "../../NetworkEngine/StreamConfig.h"
#include "../../Shared/DeviceIdentity.h"
#include <CoreAudio/CoreAudio.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <future>
#include <memory>
#include <thread>

namespace AES67 {
namespace Ctl {

namespace {

constexpr const char* kSystemDir = "/Library/Application Support/AES67Driver";
constexpr const char* kDriverBundle = "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver";
constexpr const char* kKeepAlivePlist = "/Library/LaunchDaemons/com.aes67driver.keepalive.plist";
constexpr auto kCoreAudioWait = std::chrono::seconds(5);
constexpr auto kProcessLookupLimit = std::chrono::seconds(5);  // for pgrep and ps
constexpr auto kReceiptLimit = std::chrono::seconds(5);
constexpr time_t kDriverLoadSeconds = 15;  // as long as main.cpp waits for the device after a restart

const char* env(const char* name) {
    const char* value = std::getenv(name);
    return value && value[0] != '\0' ? value : nullptr;
}

std::string toString(CFStringRef text) {
    if (!text) return "";
    char buffer[256] = {};
    return CFStringGetCString(text, buffer, sizeof(buffer), kCFStringEncodingUTF8) ? buffer : "";
}

AudioObjectPropertyAddress defaultOutputAddress() {
    return {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

/// The version a device of the driver reports, or "".
std::string versionOf(AudioObjectID device) {
    const AudioObjectPropertyAddress address{kVersionPropertySelector, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    CFStringRef text = nullptr;
    UInt32 size = sizeof(text);
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &text) != noErr || !text) return "";
    const std::string version = toString(text);
    CFRelease(text);
    return version;
}

/// AES67_DRIVER_PATH stands in for the installed driver only with the config
/// paths moved too, so tests can run setup without installing it. nullptr if it doesn't.
const char* driverStandIn() {
    return usingSystemPaths() ? nullptr : env("AES67_DRIVER_PATH");
}

bool isDriverInstalled() {
    const char* standIn = driverStandIn();
    struct stat st {};
    return stat(standIn ? standIn : kDriverBundle, &st) == 0 && S_ISDIR(st.st_mode);
}

/// When coreaudiod last started, or 0 if it isn't running.
time_t coreAudioStart() {
    std::string pidText;
    if (run({"/usr/bin/pgrep", "-x", "coreaudiod"}, &pidText, kProcessLookupLimit) != 0) return 0;
    const pid_t pid = static_cast<pid_t>(std::atoi(pidText.c_str()));
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    kinfo_proc info{};
    size_t size = sizeof(info);
    if (pid <= 0 || sysctl(mib, 4, &info, &size, nullptr, 0) != 0 || size == 0) return 0;
    return info.kp_proc.p_starttime.tv_sec;
}

/// Mute and volume 0, each false unless Core Audio says that it is so.
DeviceLevel levelOf(AudioObjectID device, AudioObjectPropertyScope scope) {
    DeviceLevel level;
    UInt32 muted = 0;
    UInt32 size = sizeof(muted);
    const AudioObjectPropertyAddress mute{kAudioDevicePropertyMute, scope, kAudioObjectPropertyElementMain};
    level.muted = AudioObjectGetPropertyData(device, &mute, 0, nullptr, &size, &muted) == noErr && muted != 0;
    Float32 scalar = 1.0f;
    size = sizeof(scalar);
    const AudioObjectPropertyAddress volume{kAudioDevicePropertyVolumeScalar, scope, kAudioObjectPropertyElementMain};
    level.volumeZero =
        AudioObjectGetPropertyData(device, &volume, 0, nullptr, &size, &scalar) == noErr && scalar <= 0.0f;
    return level;
}

/// driverState() without its time limit.
DriverState readDriverState() {
    DriverState state;
    state.isInstalled = isDriverInstalled();
    state.installedVersion = installedDriverVersion();
    bool isCertain = false;
    const auto device = findDevice(&isCertain);
    if (!device) {
        // Just after it starts, coreaudiod may still be loading the driver
        const time_t started = coreAudioStart();
        if (isCertain && started > 0 && std::time(nullptr) - started >= kDriverLoadSeconds) state.loaded = false;
        return state;
    }
    state.loaded = true;
    state.runningVersion = versionOf(*device);
    AudioObjectID current = kAudioObjectUnknown;
    UInt32 size = sizeof(current);
    const AudioObjectPropertyAddress address = defaultOutputAddress();
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, &current) == noErr) {
        state.isDefaultOutput = current == *device;
    }
    state.input = levelOf(*device, kAudioObjectPropertyScopeInput);
    state.output = levelOf(*device, kAudioObjectPropertyScopeOutput);
    return state;
}

bool hangs = false;  // set and read by the main thread only

/// What `ask` returns, or nullopt if Core Audio doesn't answer in time: a call
/// can wait for ever while coreaudiod hangs. It isn't asked again after that.
template <typename Ask>
auto inTime(Ask ask) -> std::optional<decltype(ask())> {
    if (hangs) return std::nullopt;
    const auto answer = std::make_shared<std::promise<decltype(ask())>>();
    auto result = answer->get_future();
    std::thread([answer, ask] { answer->set_value(ask()); }).detach();
    if (result.wait_for(kCoreAudioWait) == std::future_status::ready) return result.get();
    hangs = true;
    return std::nullopt;
}

/// A text of any length. nullopt if it isn't one.
std::optional<std::string> wholeText(CFTypeRef value) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return std::nullopt;
    const auto text = static_cast<CFStringRef>(value);
    const CFRange all = CFRangeMake(0, CFStringGetLength(text));
    CFIndex size = 0;
    if (CFStringGetBytes(text, all, kCFStringEncodingUTF8, 0, false, nullptr, 0, &size) != all.length) return std::nullopt;
    std::string bytes(static_cast<size_t>(size), '\0');
    CFStringGetBytes(text, all, kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(bytes.data()), size, &size);
    return bytes;
}

/// One of the driver's messages, without a time limit.
PropertyText readMessage(UInt32 selector) {
    const auto device = findDevice();
    const AudioObjectPropertyAddress address{selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (!device || !AudioObjectHasProperty(*device, &address)) return {};
    CFTypeRef value = nullptr;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(*device, &address, 0, nullptr, &size, &value) != noErr || !value) {
        return {PropertyText::State::Failed, ""};
    }
    const auto text = wholeText(value);
    CFRelease(value);
    return text ? PropertyText{PropertyText::State::Read, *text} : PropertyText{PropertyText::State::Failed, ""};
}

PropertyText readMessageInTime(uint32_t selector) {
    return inTime([selector] { return readMessage(selector); })
        .value_or(PropertyText{PropertyText::State::Failed, ""});
}

/// Writes a request to the driver, without a time limit.
RequestAnswer writeRequest(const std::string& request) {
    const auto device = findDevice();
    const AudioObjectPropertyAddress address{Control::kRequestsPropertySelector, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    const CFStringRef text =
        device ? CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(request.data()),
                                         static_cast<CFIndex>(request.size()), kCFStringEncodingUTF8, false)
               : nullptr;
    if (!text) return RequestAnswer::Failed;
    const OSStatus status = AudioObjectSetPropertyData(*device, &address, 0, nullptr, sizeof(text), &text);
    CFRelease(text);
    if (status == noErr) return RequestAnswer::Taken;
    return status == kAudioDevicePermissionsError ? RequestAnswer::WrongKey : RequestAnswer::Failed;
}

/// The driver's key file, which administrators and root can read. Never through a link.
std::optional<std::string> readKeyFile(std::string* problem) {
    std::string text;
    const int error = readFileUpTo(Control::keyDirectory() + "/" + Control::kKeyFileName, Control::kKeyCharacters, text,
                                   O_NOFOLLOW | O_NONBLOCK);
    if (error == 0) return text;
    *problem = readErrorText(error, Control::kKeyCharacters);
    return std::nullopt;
}

/// outputLatency() without its time limit.
std::optional<OutputLatency> readOutputLatency() {
    const auto device = findDevice();
    if (!device) return std::nullopt;
    const AudioObjectPropertyAddress streams{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                             kAudioObjectPropertyElementMain};
    // The device has one output stream
    AudioObjectID stream = kAudioObjectUnknown;
    UInt32 size = sizeof(stream);
    if (AudioObjectGetPropertyData(*device, &streams, 0, nullptr, &size, &stream) != noErr || size != sizeof(stream)) {
        return std::nullopt;
    }
    const AudioObjectPropertyAddress latency{kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    UInt32 frames = 0;
    size = sizeof(frames);
    if (AudioObjectGetPropertyData(stream, &latency, 0, nullptr, &size, &frames) != noErr) return std::nullopt;
    const AudioObjectPropertyAddress nominal{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    Float64 rate = 0.0;
    size = sizeof(rate);
    if (AudioObjectGetPropertyData(*device, &nominal, 0, nullptr, &size, &rate) != noErr) return std::nullopt;
    return OutputLatency{frames, rate};
}

}  // namespace

DriverState driverState() {
    if (driverStandIn()) return {};  // what runs isn't the stand-in
    return inTime(readDriverState).value_or(DriverState{});
}

LiveAnswer liveStatus() {
    // The driver's streams come from the system's files, not from those
    if (!usingSystemPaths() || hangs) return {};
    LiveSources sources;
    sources.read = readMessageInTime;
    sources.sleep = [](std::chrono::milliseconds time) { std::this_thread::sleep_for(time); };
    return readLiveStatus(sources);
}

static ReloadSources driverSources() {
    ReloadSources sources;
    sources.read = readMessageInTime;
    sources.readKey = readKeyFile;
    sources.write = [](const std::string& request) {
        return inTime([request] { return writeRequest(request); }).value_or(RequestAnswer::Failed);
    };
    sources.newID = [] { return StreamID::generate().toString(); };
    sources.sleep = [](std::chrono::milliseconds time) { std::this_thread::sleep_for(time); };
    return sources;
}

ReloadAnswer reloadDriver() {
    if (!usingSystemPaths()) return {ReloadAnswer::State::Unavailable, "the driver doesn't use these files", {}};
    return reloadStreams(driverSources());
}

std::optional<uint64_t> driverListRevision() {
    if (!usingSystemPaths() || hangs) return std::nullopt;
    return listRevision(driverSources());
}

ReloadAnswer changeDriver(const DriverCommand& command) {
    return askDriver(driverSources(), command.name, command.request);
}

std::optional<OutputLatency> outputLatency() {
    if (!usingSystemPaths()) return std::nullopt;
    return inTime(readOutputLatency).value_or(std::nullopt);
}

bool coreAudioHangs() { return hangs; }

std::optional<AudioObjectID> findDevice(bool* isCertain) {
    if (isCertain) *isCertain = false;
    // Looked for among all devices, as the UID depends on the name the running
    // driver was given, which streams.json may no longer have
    const AudioObjectPropertyAddress list{kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list, 0, nullptr, &size) != noErr) return std::nullopt;
    std::vector<AudioObjectID> devices(size / sizeof(AudioObjectID));
    if (devices.empty() ||
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &list, 0, nullptr, &size, devices.data()) != noErr) {
        return std::nullopt;
    }
    devices.resize(size / sizeof(AudioObjectID));

    const AudioObjectPropertyAddress address{kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    bool allRead = !devices.empty();
    for (const AudioObjectID device : devices) {
        CFStringRef text = nullptr;
        size = sizeof(text);
        if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &text) != noErr || !text) {
            allRead = false;
            continue;
        }
        const std::string uid = toString(text);
        CFRelease(text);
        if (isDriverDeviceUID(uid)) return device;
    }
    if (isCertain) *isCertain = allRead;
    return std::nullopt;
}

std::string installedDriverVersion() {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        nullptr, reinterpret_cast<const UInt8*>(kDriverBundle), static_cast<CFIndex>(std::strlen(kDriverBundle)), true);
    CFDictionaryRef info = url ? CFBundleCopyInfoDictionaryInDirectory(url) : nullptr;
    if (url) CFRelease(url);
    if (!info) return "";
    const auto value = [&](const char* key) {
        CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
        const void* found = CFDictionaryGetValue(info, name);
        CFRelease(name);
        return found && CFGetTypeID(found) == CFStringGetTypeID() ? toString(static_cast<CFStringRef>(found)) : "";
    };
    const std::string version = value("CFBundleShortVersionString");
    const std::string build = value("CFBundleVersion");
    CFRelease(info);
    if (version.empty()) return "";
    return build.empty() ? version : version + " build " + build;
}

std::string installedPackageVersion() {
    std::string output;
    const bool isFound = run({"/usr/sbin/pkgutil", "--pkg-info", "com.aes67.driver"}, &output, kReceiptLimit) == 0;
    return isFound ? receiptVersion(output) : "";
}

std::optional<std::string> runningDriverVersion() {
    const auto device = findDevice();
    return device ? std::optional<std::string>(versionOf(*device)) : std::nullopt;
}

InterfaceInfo interfaceInfo(const std::string& name) {
    InterfaceInfo info;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return info;
    for (ifaddrs* entry = list; entry; entry = entry->ifa_next) {
        if (name != entry->ifa_name) continue;
        info.exists = true;
        info.up = info.up || ((entry->ifa_flags & IFF_UP) && (entry->ifa_flags & IFF_RUNNING));
        if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET && info.ipv4.empty()) {
            char text[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(entry->ifa_addr)->sin_addr, text, sizeof(text));
            info.ipv4 = text;
        }
    }
    freeifaddrs(list);
    return info;
}

std::vector<std::string> localIPv4Addresses() {
    std::vector<std::string> addresses;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return addresses;
    for (const ifaddrs* entry = list; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET) continue;
        char text[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr, text, sizeof(text));
        addresses.emplace_back(text);
    }
    freeifaddrs(list);
    return addresses;
}

Facts gatherFacts(const std::string& interfaceName, const std::vector<std::string>& groups,
                  const std::vector<ConfiguredInterface>& configured) {
    Facts facts;
    struct stat st {};
    facts.driverInstalled = isDriverInstalled();
    const std::string dir = std::filesystem::path(streamsPath()).parent_path();
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        facts.configDirExists = true;
        const passwd* driverUser = getpwnam("_coreaudiod");
        facts.configDirOwnedByDriver = !usingSystemPaths() || (driverUser && st.st_uid == driverUser->pw_uid);
    }
    facts.internetSharing = run({"/usr/bin/pgrep", "-x", "InternetSharing"}, nullptr, kProcessLookupLimit) == 0;

    std::string ifconfig;
    // As AES67_DRIVER_PATH: tests can't make a real bridge without root
    const char* ifconfigPath = usingSystemPaths() ? nullptr : env("AES67_IFCONFIG_PATH");
    if (run({ifconfigPath ? ifconfigPath : "/sbin/ifconfig", "-a"}, &ifconfig) != 0) ifconfig.clear();
    const auto isUp = [&ifconfig](const InterfaceInfo& info, const std::string& name) {
        return info.up && !isLinkInactive(ifconfig, name);
    };
    for (const auto& used : configured) {
        ConfiguredInterface checked = used;
        checked.bridge = bridgeOf(ifconfig, used.name);
        if (!used.missing) {
            const InterfaceInfo info = interfaceInfo(used.name);
            checked.withoutIPv4 = info.ipv4.empty();
            checked.withoutLink = !isUp(info, used.name);
        }
        facts.configured.push_back(std::move(checked));
    }

    facts.interfaceName = interfaceName;
    if (interfaceName.empty()) return facts;
    const InterfaceInfo info = interfaceInfo(interfaceName);
    facts.interfaceExists = info.exists;
    facts.interfaceUp = isUp(info, interfaceName);
    facts.ipv4 = info.ipv4;
    facts.bridge = bridgeOf(ifconfig, interfaceName);
    for (const auto& group : groups) {
        std::string route;
        run({"/sbin/route", "-n", "get", group}, &route);
        facts.groupRoutes.emplace_back(group, routeInterface(route));
    }
    return facts;
}

KeepAliveState keepAliveState() {
    KeepAliveState state;
    // The service reads the system's files, so with others it says nothing about their streams.
    // Tests name a file to stand in for the installed one
    const char* plist = usingSystemPaths() ? kKeepAlivePlist : env("AES67_KEEPALIVE_PLIST");
    struct stat st {};
    if (!plist || stat(plist, &st) != 0) return state;
    state.isInstalled = true;

    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    timeval boot{};
    size_t size = sizeof(boot);
    if (sysctl(mib, 2, &boot, &size, nullptr, 0) != 0) boot.tv_sec = 0;
    // The installer writes the file each time, just before it starts the service. With FileVault
    // the services may start only once the disk is unlocked, long after the kernel. When coreaudiod
    // started is nearer to that. As AES67_DRIVER_PATH: tests can't choose when that was
    const char* standIn = usingSystemPaths() ? nullptr : env("AES67_CORE_AUDIO_START");
    const long long coreAudioStarted = standIn ? std::atoll(standIn) : static_cast<long long>(coreAudioStart());
    const long long started =
        std::max({static_cast<long long>(boot.tv_sec), static_cast<long long>(st.st_mtime), coreAudioStarted});
    state.secondsToStart = static_cast<long long>(std::time(nullptr)) - started;

    std::string processes;
    const int exitStatus = run({"/bin/ps", "-axww", "-o", "command="}, &processes, kProcessLookupLimit);
    state.isRunning = keepAliveRuns(exitStatus, processes);
    return state;
}

std::string streamsPath() {
    if (const char* path = env("AES67_CONFIG_PATH")) return path;
    return std::string(kSystemDir) + "/streams.json";
}

std::string ptpPath() {
    if (const char* path = env("AES67_PTP_CONFIG_PATH")) return path;
    return std::string(kSystemDir) + "/ptp.json";
}

bool usingSystemPaths() {
    return !env("AES67_CONFIG_PATH") && !env("AES67_PTP_CONFIG_PATH");
}

bool prepareConfigDirectory(std::string* error) {
    const std::filesystem::path streamsDir = std::filesystem::path(streamsPath()).parent_path();
    const std::filesystem::path ptpDir = std::filesystem::path(ptpPath()).parent_path();
    for (const auto& dir : {streamsDir, ptpDir}) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            if (error) *error = "can't create " + dir.string() + ": " + ec.message();
            return false;
        }
    }
    if (!usingSystemPaths()) return true;
    // The driver saves by renaming a temp file in this directory (#42)
    const passwd* driverUser = getpwnam("_coreaudiod");
    if (!driverUser || chown(kSystemDir, driverUser->pw_uid, 0) != 0 || chmod(kSystemDir, 0755) != 0) {
        if (error) *error = std::string("can't give ") + kSystemDir + " to _coreaudiod: " + strerror(errno);
        return false;
    }
    return true;
}

bool writeFile(const std::string& path, const std::string& contents, std::string* error) {
    std::string reason;
    if (StreamConfigManager::writeFileAtomically(path, contents, &reason)) return true;
    if (error) *error = "can't write " + path + ": " + reason;
    return false;
}

bool restartCoreAudio(std::string* error) {
    std::string pidText;
    run({"/usr/bin/pgrep", "-x", "coreaudiod"}, &pidText, kProcessLookupLimit);
    const pid_t old = static_cast<pid_t>(std::atoi(pidText.c_str()));
    // launchd starts it again. With SIP on, launchctl kickstart can't restart it
    if (run({"/usr/bin/killall", "coreaudiod"}) != 0) {
        if (error) *error = "couldn't stop coreaudiod (killall failed)";
        return false;
    }
    // Talk to Core Audio only once the old daemon is gone, or this process
    // connects to it and loses the device list as it exits
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (old > 0 && kill(old, 0) == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return true;
}

bool waitForDevice(std::chrono::seconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (findDevice()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return false;
}

bool setDefaultOutput(std::string* error) {
    const auto device = findDevice();
    if (!device) {
        if (error) *error = "AES67 Device not found";
        return false;
    }
    AudioObjectID id = *device;
    const AudioObjectPropertyAddress address = defaultOutputAddress();
    const OSStatus status =
        AudioObjectSetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, sizeof(id), &id);
    if (status != noErr) {
        if (error) *error = "Core Audio refused the default output change (" + std::to_string(status) + ")";
        return false;
    }
    return true;
}

/// As `log show --start` takes it, "2026-11-18 15:08:16".
static std::string localTimeText(time_t time) {
    tm local{};
    localtime_r(&time, &local);
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
    return text;
}

std::string coreAudioStartTime() {
    const time_t started = coreAudioStart();
    return started == 0 ? "" : localTimeText(started);
}

/// As AES67_DRIVER_PATH: tests can't choose what is in the log, or who may read it
static std::string logTool() {
    const char* path = usingSystemPaths() ? nullptr : env("AES67_LOG_TOOL_PATH");
    return path ? path : "/usr/bin/log";
}

PtpLog lastPtpLog(const std::string& start) {
    if (start.empty()) return {};
    std::string output;
    const std::string tool = logTool();
    const int status = run(
        {tool, "show", "--start", start, "--style", "compact", "--predicate", ptpLogPredicate()},
        &output);
    PtpLog log = ptpLogFrom(status, output, timeSince(start, std::time(nullptr)));
    // A driver that isn't loaded has no lock, and no start to log
    if (log.isCutOff && !coreAudioHangs() && driverState().loaded == false) log.isCutOff = false;
    return log;
}

static DriverNow driverNow() {
    DriverNow driver;
    // It has a time limit, and findDevice() could wait for ever while Core Audio hangs
    driverState();
    driver.isHanging = coreAudioHangs();
    if (driver.isHanging) return driver;
    const auto device = findDevice();
    if (!device) return driver;
    driver.isLoaded = true;
    const AudioObjectPropertyAddress address{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    Float64 rate = 0;
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(*device, &address, 0, nullptr, &size, &rate) == noErr) driver.sampleRate = rate;

    const std::string start = coreAudioStartTime();
    if (start.empty()) return driver;
    driver.isStartKnown = true;
    // Both are whole seconds: a change in the second of the start may have come after it
    struct stat file {};
    driver.isFileNewer = stat(streamsPath().c_str(), &file) == 0 && localTimeText(file.st_mtime) >= start;
    std::string predicate = "subsystem == \"com.aes67driver\" AND (composedMessage BEGINSWITH \"StreamManager: PTP \"";
    for (const char* words : {Ptp::LogLines::kOff, Ptp::LogLines::kServoWindow, Ptp::LogLines::kLocked,
                              Ptp::LogLines::kUnlocked, Ptp::LogLines::kNotLocked}) {
        predicate += std::string(" OR composedMessage BEGINSWITH \"") + words + "\"";
    }
    predicate += ")";
    std::string output;
    const int status =
        run({logTool(), "show", "--start", start, "--style", "compact", "--predicate", predicate}, &output);
    driver.isLogReadable = status == 0;  // 77 for an account that isn't an administrator
    if (driver.isLogReadable) readClockLog(output, driver);
    return driver;
}

SdpSources sdpSources() {
    return {driverNow, NetworkInterfaceDetection::resolveIPv4Address,
            NetworkInterfaceDetection::getMACAddressForIPAddress};
}

std::string shortHostName() {
    char name[256] = {};
    if (gethostname(name, sizeof(name) - 1) != 0) return "Mac";
    std::string text = name;
    const size_t dot = text.find('.');
    if (dot != std::string::npos) text.resize(dot);
    return text.empty() ? "Mac" : text;
}

}  // namespace Ctl
}  // namespace AES67
