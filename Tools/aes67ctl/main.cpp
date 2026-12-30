/// @file main.cpp
/// @brief aes67ctl: set up the driver's streams and PTP without editing JSON.
///
///   aes67ctl doctor  [--interface IF] [--group G]...
///   aes67ctl setup   --interface IF [--send G] [--receive G] [options]
///   aes67ctl setup   --keep [options]
///   aes67ctl add     send|receive G --interface IF [options]
///   aes67ctl add     receive [G] --session NAME --interface IF [options]
///   aes67ctl remove  G
///   aes67ctl browse  --interface IF [--seconds N] [--json]
///   aes67ctl list
///   aes67ctl sdp     NAME|G[:P]
///   aes67ctl reload
///   aes67ctl restart
///   aes67ctl status
///   aes67ctl keepalive   (run by a LaunchDaemon, see KeepAlive.h)
///   aes67ctl version
///
/// The driver reads streams.json when coreaudiod loads it and at a reload, and
/// ptp.json only when it loads. So `add` and `remove` have the driver make the
/// change itself if it can (DriverChange.h). Other commands that change the
/// streams write the file and have the driver reload it, and those that change
/// ptp.json restart coreaudiod. With a driver that can't reload they all restart it.
/// --no-restart does neither, to batch several changes.

#include "Args.h"
#include "Browse.h"
#include "Checks.h"
#include "DriverChange.h"
#include "KeepAlive.h"
#include "LocalNetwork.h"
#include "OwnVariables.h"
#include "PacketProbe.h"
#include "PlayCheck.h"
#include "SendSdp.h"
#include "SetupPlan.h"
#include "StatusReport.h"
#include "System.h"
#include "Version.h"
#include "../../NetworkEngine/ConfigLock.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpLogLines.h"
#include "../../NetworkEngine/PTP/PtpSettings.h"
#include "../../NetworkEngine/ReadFile.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>
#include <thread>

using namespace AES67;
using namespace AES67::Ctl;

namespace {

constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;
constexpr auto kDeviceTimeout = std::chrono::seconds(15);
constexpr auto kFileLockWait = std::chrono::seconds(10);  // several commands may be waiting in line
constexpr auto kProbeTime = std::chrono::milliseconds(2000);
constexpr size_t kMaxErrorText = 256;  // of an error that quotes a file

const char* kUsageText = R"(usage:
  aes67ctl doctor  [--interface IF] [--group G]...
  aes67ctl setup   --interface IF [--send G] [--receive G]
                   [--send-channels N] [--receive-channels N] [--port P] [--ttl T]
                   [--ptp-domain D] [--ptp-hybrid] [--no-ptp]
                   [--ptp-grandmaster | --no-ptp-grandmaster]
                   [--no-default-output] [--no-restart]
  aes67ctl setup   --keep [--interface IF] [--ptp-domain D] [--latency MS]
                   [--ptp-hybrid | --no-ptp-hybrid] [--no-restart]
                   [--ptp-grandmaster | --no-ptp-grandmaster | --no-ptp]
  aes67ctl add     send|receive G --interface IF [--channels N] [--first-channel N]
                   [--port P] [--ttl T] [--name NAME] [--no-restart]
                   receive only: [--payload-type N] [--encoding L16|L24]
                   [--rate HZ] [--packet-time MS]
  aes67ctl add     receive [G] --session NAME --interface IF [--first-channel N]
                   [--seconds N] [--no-restart]
  aes67ctl remove  G [--no-restart]
  aes67ctl browse  --interface IF [--seconds N] [--json]
  aes67ctl list
  aes67ctl sdp     NAME|G[:P]
  aes67ctl reload
  aes67ctl restart
  aes67ctl status
  aes67ctl keepalive
  aes67ctl version

Channels are 1-based in output: a 2-channel send stream from channel 1
carries the Mac's stereo output. Without --first-channel, add places the
stream on the first free channels in its direction.

add receive G expects payload type 97, L24, 48 kHz and 1 ms packets. If the
sender uses others, give them, for example --payload-type 98 --rate 96000
--packet-time 0.125. The driver drops packets that differ.

add receive G and setup keep the source address of the stream they replace.
To accept another sender, run remove G first, which removes every stream on G.

The device runs at one sample rate, and new streams are 48 kHz unless
announced otherwise or set with --rate. setup and add refuse, and write nothing, if saved
streams at another rate would stop playing.

An AES67 send stream carries at most 8 channels. setup writes a wider one
as streams of 8: for 12 channels, "HOST out 1-8" on G and outputs 1-8,
then "HOST out 9-12" on the next address and outputs 9-12, same port.
Running setup again with the same G replaces them all, and so does add
send G with the same --name. add with another --name, or aimed at a later
part's group, changes only the entry on that group. setup refuses, and
writes nothing, if a later group is already in use on the port, including
by an entry it can't read. remove on any part's group removes every part.

setup without --send and --receive turns PTP on, or off with --no-ptp, and
leaves the streams alone. Turning PTP on sets domain 0 and no hybrid mode,
unless --ptp-domain and --ptp-hybrid are given again or an option for the
grandmaster is used. Only --send makes the device the default output.

--ptp-grandmaster lets this Mac be the PTP grandmaster when its domain has
none. Use it only if no other device can be the grandmaster: none has been
tried with it yet. The network's clock is interrupted by each restart of
Core Audio, but its time doesn't jump. It stops while this Mac sleeps. The
option stays on in later runs of setup until --no-ptp-grandmaster. Both turn
PTP on, and keep the domain and the other PTP settings that ptp.json has,
unless you give new ones.

setup --keep changes only the settings you give, and leaves the others and
all streams alone. Only an option for the grandmaster turns PTP on, and only
--no-ptp turns it off. If "clockSource" in streams.json keeps PTP off, an option
for the grandmaster also sets that back to "auto". --latency is how far behind the current time received
audio plays, 2 to 20 ms. Streams stay on their own interface.

browse lists the streams other devices announce (SAP) on the interface,
those RAVENNA devices list over mDNS, and those NMOS registries and devices
list (IS-04, read only), until Ctrl-C or for --seconds.
Under each it says what would stop it from playing here: its format, PTP,
no free inputs or no packets. It also lists the Dante devices that announce
no stream for 40 s, and what to turn on. --json is for programs: it prints
what it finds as a JSON object on each line, without that check.

add receive --session adds the stream with that name as its sender describes
it: its group, port, channels and format. It finds the streams browse lists.
It listens 45 s (--seconds), to be sure no other stream has the name. With G
it listens at least 3 s and stops at the first description it finds on G. One
that differs and comes later isn't seen; leave out G to compare all it hears.
If it finds descriptions that differ, it lists them and adds nothing.
It then makes the same check as browse.

add and remove have the driver change its streams, or change streams.json and
have the driver reload it, as setup does. Streams that didn't change play on.
They restart Core Audio, which interrupts all sound, only if that isn't enough:
after a change to PTP, or with a driver that can't reload. With --no-restart
they only write the file. Run
reload after the last change, or restart if you changed PTP. reload also
applies streams you edited in the file, and names changed settings that need
a restart.

sdp prints the description (SDP) of a send stream, to paste into equipment
that asks for one. The stream is given by its name or its address.
)";

std::optional<unsigned long> number(const std::string& text, unsigned long max) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos || text.size() > 6) return std::nullopt;
    const unsigned long value = std::stoul(text);
    if (value > max) return std::nullopt;
    return value;
}

/// Read a numeric option into `out`; false (with a message) if it isn't a number in range.
template <typename T>
bool readNumber(const Args& args, const std::string& key, unsigned long min, unsigned long max, T& out) {
    const std::string text = args.value(key);
    if (text.empty()) return true;
    const auto value = number(text, max);
    if (!value || *value < min) {
        std::cerr << key << " must be " << min << " to " << max << std::endl;
        return false;
    }
    out = static_cast<T>(*value);
    return true;
}

void printFindings(const std::vector<Finding>& findings) {
    for (const auto& finding : findings) {
        const char* tag = finding.level == Finding::Level::Ok ? "ok  " : finding.level == Finding::Level::Warn ? "warn" : "FAIL";
        std::cout << tag << "  " << finding.text << std::endl;
    }
}

bool needsRoot() {
    if (!usingSystemPaths() || geteuid() == 0) return false;
    std::cerr << "run with sudo: the driver's files are in /Library/Application Support/AES67Driver" << std::endl;
    return true;
}

bool checkInterface(const std::string& name) {
    if (isPlainInterfaceName(name)) return true;
    std::cerr << (name.empty() ? "--interface is required" : "not an interface name: " + name) << std::endl;
    return false;
}

/// Groups go to `route` as arguments: only plain multicast addresses pass.
bool checkGroups(const std::vector<std::string>& groups) {
    for (const auto& group : groups) {
        if (!Setup::isMulticastIPv4(group)) {
            std::cerr << "not an IPv4 multicast address: " << group << std::endl;
            return false;
        }
    }
    return true;
}

/// open() flags to read a config file as the driver does, through a symlink. A
/// link can also lead to a pipe: opening one must not wait for a writer, and
/// readFileUpTo() then refuses it.
constexpr int kAsDriver = O_NONBLOCK;

/// Reads a config file into `text`, which has no value if there is no file.
/// Files over `maxBytes` are refused, and symlinks too unless `openFlags` is kAsDriver.
/// @return false, with the reason written to `out`, if the file can't be read.
bool readConfigFile(const std::string& path, size_t maxBytes, std::optional<std::string>& text,
                    std::ostream& out = std::cerr, int openFlags = O_NOFOLLOW) {
    std::string contents;
    const int error = readFileUpTo(path, maxBytes, contents, openFlags);
    if (error == ENOENT) return true;
    if (error == ELOOP) {
        out << path << " is a symlink; replace it with a regular file or remove it" << std::endl;
        return false;
    }
    if (error != 0) {
        out << "can't read " << path << ": " << readErrorText(error, maxBytes) << "; fix or remove it" << std::endl;
        return false;
    }
    text = std::move(contents);
    return true;
}

/// False, with a message, for a streams file that can't be read, or, if
/// `toChange`, that must stay as it is (#157).
bool canUse(const std::string& path, const std::string& contents, bool toChange, std::ostream& out = std::cerr) {
    const auto reason =
        toChange ? StreamConfigManager::whyNotReplace(contents) : StreamConfigManager::whyNotLoad(contents);
    if (!reason) return true;
    out << path << " " << *reason << "; it was left as it is. Fix or remove it, or update aes67ctl and the driver "
        << "if a newer version wrote it" << std::endl;
    return false;
}

/// The streams file's entries ({} if there is none, or it is empty). Read here rather than
/// with StreamConfigManager::loadConfig: that follows symlinks, and logs the
/// reason. `openFlags` is as for readConfigFile, and `toChange` as for canUse.
/// nullopt, with the reason written to `out`, if the file can't be used.
/// `clockSource` is set to the file's.
std::optional<std::vector<SavedStreamEntry>> loadStreams(std::ostream& out = std::cerr,
                                                         ClockSourceSetting* clockSource = nullptr,
                                                         int openFlags = O_NOFOLLOW, bool toChange = false) {
    const std::string path = streamsPath();
    std::optional<std::string> text;
    if (!readConfigFile(path, StreamConfigManager::kMaxFileBytes, text, out, openFlags)) return std::nullopt;
    if (!text || text->empty()) return std::vector<SavedStreamEntry>{};
    if (!canUse(path, *text, toChange, out)) return std::nullopt;
    if (clockSource) *clockSource = Setup::clockSourceOf(*text);
    return StreamConfigManager::fromJSON(*text);
}

/// loadStreams() for a command that saves them again: a file that saveStreams()
/// would refuse fails before anything else is changed.
std::optional<std::vector<SavedStreamEntry>> loadStreamsToChange() {
    return loadStreams(std::cerr, nullptr, O_NOFOLLOW, true);
}

/// Keeps other commands and the driver from changing streams.json (#515). Take
/// it before loadStreams(), hold it until saveStreams() is done, and let go
/// before the driver reads it. nullptr, with a message, if someone else keeps it.
std::unique_ptr<ConfigLock> lockStreams() {
    std::string error;
    if (!prepareConfigDirectory(&error)) {
        std::cerr << error << std::endl;
        return nullptr;
    }
    auto lock = std::make_unique<ConfigLock>(streamsPath(), kFileLockWait);
    if (lock->state() == ConfigLock::State::Busy) {
        std::cerr << lock->problem() << ". Nothing was changed; try again" << std::endl;
        return nullptr;
    }
    if (lock->state() == ConfigLock::State::Unavailable) {
        std::cerr << "warning: " << lock->problem() << "; a change made at the same time can be lost" << std::endl;
    }
    return lock;
}

/// The lock is the one from lockStreams(), held since before `entries` were read.
/// `change` has the file's own settings that are new.
bool saveStreams(const std::vector<SavedStreamEntry>& entries, const ConfigLock& /*held*/,
                 const Setup::FileChange& change = {}) {
    std::string error;
    std::optional<std::string> existing;
    if (!readConfigFile(streamsPath(), StreamConfigManager::kMaxFileBytes, existing)) return false;
    if (existing && !canUse(streamsPath(), *existing, true)) return false;
    const std::string text = Setup::toFileText(entries, existing.value_or(""), change);
    if (text.size() > StreamConfigManager::kMaxFileBytes) {
        std::cerr << streamsPath() << " would be " << text.size() << " bytes, and the driver reads at most "
                  << StreamConfigManager::kMaxFileBytes << "; it was left as it is" << std::endl;
        return false;
    }
    if (!writeFile(streamsPath(), text, &error)) {
        std::cerr << error << std::endl;
        return false;
    }
    return true;
}

/// False, with a message, if writing `after` over `before` would stop saved
/// streams from playing (#515).
bool keepsStreamsPlaying(const std::vector<SavedStreamEntry>& before, const std::vector<SavedStreamEntry>& after) {
    const std::string silenced = Setup::silencedByRate(before, after);
    if (silenced.empty()) return true;
    std::cerr << silenced << ". Nothing was changed; remove them first if you don't need them" << std::endl;
    return false;
}

/// Restart coreaudiod and wait for the device. False with a message on failure.
bool restartAndWait() {
    std::string error;
    std::cout << "restarting coreaudiod" << std::endl;
    if (!restartCoreAudio(&error)) {
        std::cerr << error << std::endl;
        return false;
    }
    if (!waitForDevice(kDeviceTimeout)) {
        std::cerr << "AES67 Device did not appear within " << kDeviceTimeout.count()
                  << " s; see: /usr/bin/log show --last 2m --info --predicate 'subsystem == \"com.aes67driver\"'" << std::endl;
        return false;
    }
    return true;
}

/// Says, before the driver reloads `entries`, if that can stop the device's sound for a moment.
void warnOfLongerPackets(const std::vector<SavedStreamEntry>& entries) {
    const std::string longer = longerPacketsText(entries, outputLatency());
    if (!longer.empty()) std::cout << "warning  " << longer << std::endl;
}

enum class PtpStep {
    None,
    Kept,     ///< the command sets up PTP, and ptp.json had it like that already
    Changed,  ///< the command wrote another ptp.json, which needs a restart
};

/// Prints what the driver did, and restarts Core Audio if that isn't enough.
/// False with a message on failure.
bool finishChange(const ReloadAnswer& answer, PtpStep ptp = PtpStep::None) {
    if (const std::string why = whyRestartToo(answer.result, ptp == PtpStep::Kept); !why.empty()) {
        std::cout << "reload   not enough: " << why << std::endl;
        return restartAndWait();
    }
    printReload(answer, std::cout, std::cerr);
    return true;
}

/// Has the driver use the files a command saved: with a reload, or with a
/// restart if that isn't enough. False with a message on failure.
bool applyChange(const std::vector<SavedStreamEntry>& entries, PtpStep ptp = PtpStep::None, bool warns = true) {
    if (ptp == PtpStep::Changed) return restartAndWait();
    if (warns) warnOfLongerPackets(entries);
    const ReloadAnswer answer = reloadDriver();
    if (answer.state != ReloadAnswer::State::Applied) {
        const bool isKnown = answer.state != ReloadAnswer::State::NoAnswer;
        std::cout << "reload   " << (isKnown ? "not possible: " : "") << answer.problem << std::endl;
        return restartAndWait();
    }
    return finishChange(answer, ptp);
}

/// Makes the change on this Mac, see changeStreams(). The exit code.
int makeChange(const ChangeMaker& make, bool applies) {
    std::unique_ptr<ConfigLock> held;
    ChangeSteps steps;
    steps.revision = driverListRevision;
    steps.lock = [&held] { return (held = lockStreams()) != nullptr; };
    steps.unlock = [&held] { held.reset(); };
    steps.load = loadStreamsToChange;
    steps.save = [&held](const std::vector<SavedStreamEntry>& entries) { return saveStreams(entries, *held); };
    steps.warn = warnOfLongerPackets;
    steps.ask = changeDriver;
    steps.finish = [](const ReloadAnswer& answer) { return finishChange(answer); };
    steps.apply = [](const std::vector<SavedStreamEntry>& entries, bool warns) {
        return applyChange(entries, PtpStep::None, warns);
    };
    return changeStreams(make, applies, steps, std::cout) ? kOk : kFailed;
}

// ---------------------------------------------------------------------------
// status
// ---------------------------------------------------------------------------

/// ptp.json's settings. nullopt if there is no file, or, with the reason
/// written to `out`, if it can't be used. Reads through a symlink, as the driver does.
std::optional<Ptp::Settings> loadPtpSettings(std::ostream& out) {
    std::optional<std::string> text;
    if (!readConfigFile(ptpPath(), Ptp::Settings::kMaxFileBytes, text, out, kAsDriver) || !text) return std::nullopt;
    std::string error;
    const Ptp::Settings settings = Ptp::Settings::parse(*text, &error);
    if (error.empty()) return settings;
    out << ptpPath() << ": " << forLog(error, kMaxErrorText) << "; the driver leaves PTP off. Fix or remove it"
        << std::endl;
    return std::nullopt;
}

/// The interface the driver would use now for a setting in its files.
std::string interfaceFor(const std::string& setting, const std::string& destination) {
    const auto state = NetworkInterfaceDetection::currentState(setting, destination);
    return state ? state->name : "";
}

/// Whether a file can't be read only because this account may not.
bool needsSudoToRead(const std::string& path, size_t maxBytes) {
    std::string contents;
    return geteuid() != 0 && readFileUpTo(path, maxBytes, contents, kAsDriver) == EACCES;
}

/// ptp.json for status, which leaves the details of a problem to doctor.
PtpFile readPtpFile() {
    std::ostringstream problem;
    if (const auto settings = loadPtpSettings(problem)) return {PtpFile::State::Read, *settings};
    if (problem.str().empty()) return {PtpFile::State::None, {}};
    const bool isUnknown = needsSudoToRead(ptpPath(), Ptp::Settings::kMaxFileBytes);
    return {isUnknown ? PtpFile::State::Unknown : PtpFile::State::Unusable, {}};
}

/// The line for a Mac that can hear itself, if it can (#637)
void printOwnSound(const std::vector<SavedStreamEntry>& entries, const std::vector<Setup::StreamRequest>& added = {}) {
    const std::string own = ownSoundText(entries, added);
    if (!own.empty()) std::cout << "own      " << own << std::endl;
}

/// PTP from the driver's own status, or from its log if there is none.
PtpLog ptpNow(const std::optional<LiveStatus>& live) {
    if (!live) return lastPtpLog(coreAudioStartTime());
    return ptpFromDriver(live->status, needsLog(live->status) ? lastPtpLog(coreAudioStartTime()) : PtpLog{});
}

/// Listens to every stream that can be probed, all at the same time.
std::vector<ProbedStream> probeStreams(const std::vector<SavedStreamEntry>& entries) {
    std::vector<ProbedStream> streams;
    for (const auto& entry : entries) {
        if (entry.config) streams.push_back({*entry.config, {}});
    }
    const std::vector<std::string> macAddresses = localIPv4Addresses();
    std::vector<std::thread> probes;
    for (auto& stream : streams) {
        probes.emplace_back([&stream, &macAddresses] {
            const PersistedStreamConfig& s = stream.config;
            if (!canProbe(s)) return;
            // A name, an address or "auto", as the driver resolves it
            const std::string address =
                NetworkInterfaceDetection::resolveIPv4Address(s.networkInterface, s.sdp.connectionAddress);
            if (!address.empty()) {
                stream.result = probe(s.sdp.connectionAddress, s.sdp.port, address, kProbeTime, filterFor(s, macAddresses));
            }
        });
    }
    for (auto& t : probes) t.join();
    return streams;
}

/// `shownPtp` is given what the rows say of PTP.
int status(PtpLog* shownPtp = nullptr) {
    ClockSourceSetting clockSource;
    const auto entries = loadStreams(std::cerr, &clockSource);
    const DriverState driver = driverState();
    const LiveAnswer answer = liveStatus();
    const PtpLog ptp = ptpNow(answer.live);
    if (shownPtp) *shownPtp = ptp;
    printDriverRows(std::cout, driver, answer, ptp, clockSource, ptpFileProblem(readPtpFile(), interfaceFor));
    if (!entries) return kFailed;

    const std::vector<ProbedStream> streams = probeStreams(*entries);
    const bool failing =
        std::any_of(streams.begin(), streams.end(), [](const auto& s) { return isFailing(s.config, s.result); });
    printStreamRows(std::cout, streams, answer.live, kProbeTime, driver.loaded.value_or(true));
    printOwnSound(*entries);
    if (const size_t unreadable = entries->size() - streams.size(); unreadable > 0) {
        std::cout << unreadable << (unreadable == 1 ? " entry" : " entries") << " in " << streamsPath()
                  << " can't be read, and the driver skips " << (unreadable == 1 ? "it" : "them") << std::endl;
    }
    if (entries->empty()) std::cout << "no streams in " << streamsPath() << std::endl;
    if (driver.isDefaultOutput) {
        std::cout << "output   AES67 Device is " << (*driver.isDefaultOutput ? "" : "not ") << "the default output"
                  << std::endl;
    }
    if (const std::string level = levelText(driver.output); !level.empty()) std::cout << "output   " << level << std::endl;
    if (const std::string level = levelText(driver.input); !level.empty()) std::cout << "input    " << level << std::endl;
    return failing || !driver.loaded.value_or(true) ? kFailed : kOk;
}

/// After a restart: wait for PTP to lock, then report. `ptp` is the ptp.json
/// setup wrote, or empty if the driver doesn't run PTP with it.
int statusAfterRestart(const std::optional<Ptp::Settings>& ptp) {
    bool hasLocked = false;
    if (ptp) {
        std::cout << "waiting for PTP lock" << std::endl;
        const auto deadline = std::chrono::steady_clock::now() + kLockTimeout;
        while (std::chrono::steady_clock::now() < deadline) {
            hasLocked = Ptp::LogLines::startsWith(ptpNow(liveStatus().live).lock, Ptp::LogLines::kLocked);
            if (hasLocked) break;
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    // The advice goes by the same words as the rows. Listening to the streams takes
    // seconds, and PTP can change meanwhile
    PtpLog shown;
    const int code = status(&shown);
    if (ptp) {
        // Without coreaudiod there is nothing to judge by
        if (coreAudioStartTime().empty()) return code;
        const std::string fileProblem = ptpFileProblem(readPtpFile(), interfaceFor);
        for (const auto& line : noLockAdvice(shown, *ptp, ptpPath(), fileProblem, hasLocked)) {
            std::cout << "next     " << line << std::endl;
        }
    }
    return code;
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------

/// Prints this tool's version, the installed driver's, the one coreaudiod is
/// running, and the package's. Installed and running differ until coreaudiod restarts.
int version() {
    const std::string installed = installedDriverVersion();
    const auto running = runningDriverVersion();
    std::cout << "aes67ctl   " << kVersionString << std::endl;
    std::cout << "installed  " << (installed.empty() ? "not installed" : installed) << std::endl;
    if (!running) {
        std::cout << "running    not loaded" << std::endl;
    } else {
        std::cout << "running    " << (running->empty() ? "not reported (before 0.1.0)" : *running) << std::endl;
    }
    const std::string package = installedPackageVersion();
    std::cout << "package    " << (package.empty() ? "none" : package) << std::endl;
    if (const std::string problem = toolProblem(installed, kVersionString); !problem.empty()) {
        std::cout << problem << std::endl;
    }
    if (running && runsOtherVersion(installed, *running)) {
        std::cout << "the installed driver loads at the next restart: sudo aes67ctl restart" << std::endl;
    }
    return kOk;
}

/// Adds the findings for a config file. `reason` is what its loader wrote, or ""
/// if nothing was wrong. A symlink is only a warning, because the driver reads
/// through it. So is a file this account may not read: it can be a good file (#567).
/// `reader` is the other command that reads the file through a symlink.
void addFileFindings(std::vector<Finding>& findings, const std::string& path, size_t maxBytes,
                     const std::string& reader, std::string reason) {
    std::error_code ignored;
    if (std::filesystem::is_symlink(path, ignored)) {
        findings.push_back({Finding::Level::Warn, path + " is a symlink. The driver and aes67ctl " + reader +
                                                      " read the file it points to, but aes67ctl's other commands "
                                                      "refuse it"});
    }
    if (reason.empty()) return;
    if (needsSudoToRead(path, maxBytes)) {
        findings.push_back({Finding::Level::Warn, "can't read " + path + " without sudo; run doctor with sudo to check "
                                                      "what is in it"});
        return;
    }
    if (reason.back() == '\n') reason.pop_back();
    findings.push_back({Finding::Level::Fail, std::move(reason)});
}

int doctor(const Args& args) {
    const std::string name = args.value("--interface");
    if (!name.empty() && !checkInterface(name)) return kUsage;
    std::vector<std::string> groups = args.all("--group");
    if (!checkGroups(groups)) return kUsage;
    // A file that can't be used is a finding, and the rest is still checked
    std::ostringstream streamsProblem;
    std::ostringstream ptpProblem;
    ClockSourceSetting clockSource;
    const auto entries = loadStreams(streamsProblem, &clockSource, kAsDriver).value_or(std::vector<SavedStreamEntry>{});
    if (groups.empty()) groups = groupsOn(name, entries, interfaceFor);
    auto ptp = loadPtpSettings(ptpProblem);
    if (ptp && !clockSource.usesPtp()) ptp->enabled = false;  // the driver doesn't start it
    const auto configured = configuredInterfaces(ptp, entries, interfaceFor);
    Facts facts = gatherFacts(name, groups, configured);
    facts.driver = driverState();
    facts.toolVersion = kVersionString;
    facts.autoRoutes = autoRoutes(entries, interfaceFor);
    facts.hasEnabledSend = Setup::hasEnabledSend(entries);
    if (facts.hasEnabledSend) facts.keepAlive = keepAliveState();
    // Only by the driver's own status: a line in the log can be hours old
    const LiveAnswer answer = liveStatus();
    if (answer.live && answer.live->status.ptp) facts.ptpLock = ptpFromDriver(answer.live->status, {}).lock;
    auto findings = diagnose(facts);
    addFileFindings(findings, ptpPath(), Ptp::Settings::kMaxFileBytes, "status", ptpProblem.str());
    addFileFindings(findings, streamsPath(), StreamConfigManager::kMaxFileBytes, "keepalive", streamsProblem.str());
    printFindings(findings);
    return hasFailure(findings) ? kFailed : kOk;
}

Setup::StreamRequest baseRequest(Setup::Direction direction, const std::string& group, const std::string& interfaceName) {
    Setup::StreamRequest request;
    request.direction = direction;
    request.group = group;
    request.networkInterface = interfaceName;
    request.name = shortHostName() + (direction == Setup::Direction::Send ? " out" : " in");
    return request;
}

/// The format of a stream added by its group (#580). With --session it comes
/// from the sender's description.
constexpr const char* kFormatOptions[] = {"--payload-type", "--encoding", "--rate", "--packet-time"};

/// Whether an option is there, also with an empty value
bool isGiven(const Args& args, const std::string& option) { return args.values.count(option) > 0; }

/// Setup::buildStream() has the driver's own check of the values together.
bool readFormatOptions(const Args& args, Setup::StreamRequest& request) {
    for (const char* option : kFormatOptions) {
        if (isGiven(args, option) && args.value(option).empty()) {
            std::cerr << option << " needs a value" << std::endl;
            return false;
        }
    }
    if (!readNumber(args, "--payload-type", 96, 127, request.payloadType)) return false;
    if (isGiven(args, "--rate")) {
        const auto rate = number(args.value("--rate"), 999999);
        if (!rate || !Setup::isDeviceRate(static_cast<uint32_t>(*rate))) {
            std::cerr << "--rate must be 44100 or 48000, or 2, 4 or 8 times one of them" << std::endl;
            return false;
        }
        request.sampleRate = static_cast<uint32_t>(*rate);
    }
    request.encoding = args.value("--encoding", request.encoding);
    if (isGiven(args, "--packet-time")) {
        const auto ms = decimalNumber(args.value("--packet-time"));
        if (!ms) {
            std::cerr << "--packet-time must be in milliseconds, such as 1 or 0.125" << std::endl;
            return false;
        }
        request.packetTimeMs = *ms;
    }
    return true;
}

bool readCommonOptions(const Args& args, Setup::StreamRequest& request) {
    return readNumber(args, "--port", 1, 65535, request.port) && readNumber(args, "--ttl", 0, 255, request.ttl);
}

/// "trim -6.5 dB" after two spaces, or nothing for a stream without one (#172)
std::string trimText(const PersistedStreamConfig& stream) {
    if (stream.trimDb == 0.0) return "";
    char text[48];
    std::snprintf(text, sizeof(text), "  trim %g dB", stream.trimDb);
    return text;
}

/// `before` is the file without `request`, and `entries` with it. A new stream has
/// no trim of its own, so one that is there came from the stream it replaced
void printAdded(const Setup::StreamRequest& request, const std::vector<SavedStreamEntry>& before,
                const std::vector<SavedStreamEntry>& entries) {
    std::string kept;
    for (const auto& entry : entries) {
        if (entry.config && Setup::directionOf(entry) == request.direction &&
            entry.config->sdp.connectionAddress == request.group && entry.config->sdp.port == request.port) {
            kept = trimText(*entry.config);
        }
    }
    if (!kept.empty()) kept += " kept from the stream it replaces";
    std::string replaced = replacedElsewhereText(before, request, interfaceFor);
    if (!replaced.empty()) replaced = "  " + replaced;
    if (const std::string saved = savedFieldText(before, entries, request); !saved.empty()) replaced += "  " + saved;
    std::cout << (request.direction == Setup::Direction::Send ? "send     " : "receive  ") << request.group << "  "
              << request.channels << " ch  "
              << (request.direction == Setup::Direction::Send ? "outputs " : "inputs ")
              << channelRange(request.firstDeviceChannel, request.channels) << "  " << request.networkInterface
              << replaced << kept << std::endl;
}

/// Add `request` to `entries` and to `added` (printed once everything is
/// added); false with a message if it can't be built or clashes.
bool addTo(std::vector<SavedStreamEntry>& entries, const Setup::StreamRequest& request,
           std::vector<Setup::StreamRequest>& added) {
    std::string error;
    const auto stream = Setup::buildStream(request, interfaceInfo(request.networkInterface).ipv4, &error);
    const auto result = stream ? Setup::addStream(entries, *stream, &error, interfaceFor) : std::nullopt;
    if (!result) {
        std::cerr << request.group << ": " << error << std::endl;
        return false;
    }
    entries = *result;
    added.push_back(request);
    return true;
}

/// As addTo, with a send stream over 8 channels written as 8-channel parts (#171).
bool addSendTo(std::vector<SavedStreamEntry>& entries, const Setup::StreamRequest& request,
               std::vector<Setup::StreamRequest>& added) {
    std::string error;
    const auto parts = Setup::sendParts(request, &error);
    const auto result =
        parts ? Setup::addSendStream(entries, request, interfaceInfo(request.networkInterface).ipv4, &error)
              : std::nullopt;
    if (!parts || !result) {
        std::cerr << request.group << ": " << error << std::endl;
        return false;
    }
    entries = *result;
    added.insert(added.end(), parts->begin(), parts->end());
    return true;
}

/// Whether `after`, made by adding a stream to `before`, is there and stops no saved stream
bool canAdd(const std::vector<SavedStreamEntry>& before, const std::optional<std::vector<SavedStreamEntry>>& after) {
    return after && Setup::silencedByRate(before, *after).empty();
}

/// False, with a message, if setup would replace a saved receive stream that
/// has another format or channel count (#590). The message names only
/// commands that would work, each at the end of a line, to be copied.
bool keepsReceiveFormat(const std::vector<SavedStreamEntry>& saved, const Setup::StreamRequest& receive,
                        const Setup::StreamRequest& send, const Args& args) {
    const auto stream = Setup::buildStream(receive, "", nullptr);
    const std::string replaced = stream ? Setup::replacedReceiveFormat(saved, *stream) : "";
    if (replaced.empty()) return true;
    std::cerr << replaced << ". Nothing was changed";
    const std::string keep = commandWithoutReceive(args);
    if (keep.empty()) {
        std::cerr << "\nTo keep the saved stream, nothing has to be run";
    } else if (send.group.empty() ||
               canAdd(saved, Setup::addSendStream(saved, send, interfaceInfo(send.networkInterface).ipv4, nullptr))) {
        std::cerr << "\nTo keep the saved stream, run instead: " << keep;
    }
    size_t removed = 0;
    const auto left = Setup::removeStreams(saved, receive.group, &removed);
    if (canAdd(left, Setup::addStream(left, *stream, nullptr))) {
        std::cerr << "\nTo replace it, first run: sudo aes67ctl remove " << receive.group << " --no-restart";
        if (removed > 1) {
            std::cerr << "\nThat also removes " << removed - 1 << (removed == 2 ? " other stream" : " other streams")
                      << ": it takes all on the group, sent or received and on any port, and every part of a split "
                      << "send stream";
        }
    }
    std::cerr << std::endl;
    return false;
}

/// setup --no-ptp without a stream. It needs neither the interface, which may
/// be gone, nor streams.json. Without a change it doesn't restart Core Audio.
int turnPtpOff(bool restarts) {
    auto lock = lockStreams();
    if (!lock) return kFailed;
    std::optional<std::string> existing;
    if (!readConfigFile(ptpPath(), Ptp::Settings::kMaxFileBytes, existing)) return kFailed;
    std::string error;
    // With a file the driver refuses PTP is off too, but it would start once
    // the file is put right, so that one is changed
    if (!existing || (!Ptp::Settings::parse(*existing, &error).enabled && error.empty())) {
        std::cout << "ptp      already off in the settings, so nothing was changed or restarted. If Core Audio wasn't "
                  << "restarted since they changed, run: sudo aes67ctl restart" << std::endl;
        return kOk;
    }
    const auto text = Setup::ptpFileTextOff(*existing, &error);
    if (!text) {
        std::cerr << ptpPath() << ": " << forLog(error, kMaxErrorText) << "; fix or remove it" << std::endl;
        return kFailed;
    }
    if (!writeFile(ptpPath(), *text, &error)) {
        std::cerr << error << std::endl;
        return kFailed;
    }
    lock.reset();
    std::cout << "ptp      off" << std::endl;
    return !restarts || restartAndWait() ? kOk : kFailed;
}

/// ptp.json's new text for `setup --keep`, or nullopt with a message
std::optional<std::string> changedPtpText(const Setup::PtpChange& change) {
    std::optional<std::string> existing;
    if (!readConfigFile(ptpPath(), Ptp::Settings::kMaxFileBytes, existing)) return std::nullopt;
    std::string error;
    const auto text = Setup::ptpFileTextWith(existing, change, &error);
    if (!text) std::cerr << ptpPath() << ": " << forLog(error, kMaxErrorText) << "; fix or remove it" << std::endl;
    return text;
}

/// setup --keep: writes only the settings that are given. Both texts are ready
/// before the first is written, so a refused run changes nothing. It restarts
/// Core Audio also if the files had it all already, as the driver may have
/// started before that. It doesn't wait for PTP, which status shows.
int changeSettings(const Args& args) {
    uint8_t domain = 0;
    if (!readNumber(args, "--ptp-domain", 0, 127, domain)) return kUsage;
    const auto change = ptpChange(args, args.values.count("--ptp-domain") ? std::optional(domain) : std::nullopt);
    const auto latency = decimalNumber(args.value("--latency"));
    if (needsRoot()) return kFailed;
    if (const std::string problem = changeProblem(gatherFacts(args.value("--interface"), {})); !problem.empty()) {
        std::cerr << problem << std::endl;
        return kFailed;
    }
    auto lock = lockStreams();
    if (!lock) return kFailed;

    std::optional<std::string> ptpText;
    if (!change.isEmpty() && !(ptpText = changedPtpText(change))) return kFailed;
    std::optional<std::vector<SavedStreamEntry>> entries;
    // Turning PTP off needs no good streams.json
    Setup::FileChange streamsChange{latency, false};
    if (latency || change.enabled == true) {
        ClockSourceSetting clockSource;
        entries = loadStreams(std::cerr, &clockSource, O_NOFOLLOW, latency.has_value());
        if (!entries) return kFailed;
        streamsChange.resetsClockSource = change.enabled == true && !clockSource.usesPtp();
        // Now the file has to be one that can be written too
        if (streamsChange.resetsClockSource && !loadStreamsToChange()) return kFailed;
    }

    // ptp.json first: if streams.json then fails, its "clockSource" still keeps
    // PTP off, as before
    std::string error;
    if (ptpText && !writeFile(ptpPath(), *ptpText, &error)) {
        std::cerr << error << std::endl;
        return kFailed;
    }
    if (!streamsChange.isEmpty() && !saveStreams(*entries, *lock, streamsChange)) {
        if (ptpText) std::cerr << "ptp.json was updated; streams.json was not" << std::endl;
        return kFailed;
    }
    lock.reset();
    if (ptpText) {
        const Ptp::Settings ptp = Ptp::Settings::parse(*ptpText);
        std::cout << "ptp      " << (ptp.enabled ? "on" : "off") << std::endl;
    }
    if (streamsChange.resetsClockSource) {
        std::cout << "clock    \"clockSource\" in streams.json kept PTP off, and is now \"auto\"" << std::endl;
    }
    if (latency) std::cout << "latency  " << *latency << " ms" << std::endl;
    return args.has("--no-restart") || restartAndWait() ? kOk : kFailed;
}

int setup(const Args& args) {
    const std::string name = args.value("--interface");
    const std::string sendGroup = args.value("--send");
    const std::string receiveGroup = args.value("--receive");
    if ((!args.has("--keep") || args.values.count("--interface")) && !checkInterface(name)) return kUsage;
    if (const std::string problem = setupProblem(args); !problem.empty()) {
        std::cerr << problem << std::endl;
        return kUsage;
    }
    if (args.has("--keep")) return changeSettings(args);
    const bool ptpOnly = sendGroup.empty() && receiveGroup.empty();
    const bool ptpOn = !args.has("--no-ptp");
    std::vector<std::string> groups;
    for (const auto& group : {sendGroup, receiveGroup}) {
        if (!group.empty()) groups.push_back(group);
    }
    if (!checkGroups(groups)) return kUsage;

    Setup::StreamRequest send = baseRequest(Setup::Direction::Send, sendGroup, name);
    Setup::StreamRequest receive = baseRequest(Setup::Direction::Receive, receiveGroup, name);
    uint8_t ptpDomain = 0;
    const bool isGrandmasterGiven = args.has("--ptp-grandmaster") || args.has("--no-ptp-grandmaster");
    if (!readNumber(args, "--send-channels", 1, StreamChannelMapper::kMaxDeviceChannels, send.channels) ||
        !readNumber(args, "--receive-channels", 1, Setup::kMaxStreamChannels, receive.channels) ||
        !readCommonOptions(args, send) || !readCommonOptions(args, receive) ||
        !readNumber(args, "--ptp-domain", 0, 127, ptpDomain)) {
        return kUsage;
    }
    // A send over 8 channels also goes to the groups after --send: doctor checks them all
    if (!sendGroup.empty()) {
        std::string error;
        const auto parts = Setup::sendParts(send, &error);
        if (!parts) {
            std::cerr << sendGroup << ": " << error << std::endl;
            return kFailed;
        }
        for (size_t i = 1; i < parts->size(); ++i) groups.push_back((*parts)[i].group);
    }
    if (needsRoot()) return kFailed;
    if (ptpOnly && !ptpOn) return turnPtpOff(!args.has("--no-restart"));

    // Fix the directory's owner first, so doctor doesn't warn about what setup fixes
    std::string error;
    if (!prepareConfigDirectory(&error)) {
        std::cerr << error << std::endl;
        return kFailed;
    }
    const auto findings = diagnose(gatherFacts(name, groups));
    printFindings(findings);
    if (hasFailure(findings)) return kFailed;

    auto lock = lockStreams();
    if (!lock) return kFailed;
    ClockSourceSetting clockSource;
    const auto saved = loadStreams(std::cerr, &clockSource, O_NOFOLLOW, !ptpOnly);
    if (!saved) return kFailed;
    auto entries = saved;
    // Receive first, so a send part on a later group can't take the receive
    // group. Nothing is printed until both are added: a refused run shows no
    // stream lines, as it writes no streams
    std::vector<Setup::StreamRequest> added;
    if ((!receiveGroup.empty() && !addTo(*entries, receive, added)) ||
        (!sendGroup.empty() && !addSendTo(*entries, send, added))) {
        return kFailed;
    }
    if (!keepsStreamsPlaying(*saved, *entries)) return kFailed;
    // After the channels: replacing the stream is no way on if they are in use
    if (!receiveGroup.empty() && !keepsReceiveFormat(*saved, receive, send, args)) return kFailed;
    // ptp.json first: if streams.json then fails, nothing that changes what
    // the driver sends has been written
    std::optional<Ptp::Settings> ptp;  // as written, if it turns PTP on
    PtpStep ptpStep = PtpStep::None;
    if (ptpOn) {
        std::optional<std::string> existing;
        if (!readConfigFile(ptpPath(), Ptp::Settings::kMaxFileBytes, existing)) return kFailed;
        const bool hybrid = args.has("--ptp-hybrid");
        const auto domain = args.value("--ptp-domain").empty() ? std::nullopt : std::optional<uint8_t>(ptpDomain);
        const auto text = isGrandmasterGiven
                              ? Setup::ptpFileTextGrandmaster(existing, name, domain, hybrid,
                                                              args.has("--ptp-grandmaster"), &error)
                              : Setup::ptpFileText(existing, name, ptpDomain, hybrid, &error);
        if (!text) {
            std::cerr << ptpPath() << ": " << forLog(error, kMaxErrorText) << "; fix or remove it" << std::endl;
            return kFailed;
        }
        if (!writeFile(ptpPath(), *text, &error)) {
            std::cerr << error << std::endl;
            return kFailed;
        }
        ptp = Ptp::Settings::parse(*text);
        ptpStep = Setup::isSamePtpFile(existing, *text) ? PtpStep::Kept : PtpStep::Changed;
    }
    if (!ptpOnly && !saveStreams(*entries, *lock)) {
        if (ptpOn) std::cerr << "ptp.json was updated; streams.json was not" << std::endl;
        return kFailed;
    }
    lock.reset();
    for (const auto& request : added) printAdded(request, *saved, *entries);
    // With a restart, the status at the end says it
    if (!ptpOnly && args.has("--no-restart")) printOwnSound(*entries, added);
    if (ptp) {
        std::cout << "ptp      " << name << ", domain " << static_cast<int>(ptp->domain)
                  << (ptp->unicastDelayRequests ? ", hybrid" : "") << std::endl;
        const std::string grandmaster = grandmasterText(*ptp, args, clockSource);
        if (!grandmaster.empty()) std::cout << "ptp      " << grandmaster << std::endl;
    } else {
        if (const std::string useless = ignoredPtpOptions(args); !useless.empty()) {
            std::cout << "ptp      " << useless << std::endl;
        }
        std::ostringstream ignored;  // the driver leaves PTP off with a file it can't use
        if (const auto ptp = loadPtpSettings(ignored); ptp && ptp->enabled) {
            std::cout << "ptp      still on in " << ptpPath() << ". To turn it off: sudo aes67ctl setup --interface "
                      << name << " --no-ptp" << std::endl;
        }
    }

    const OutputStep output = outputStep(args);
    if (output == OutputStep::ChooseLater) {
        std::cout << "output   not changed. Once the driver has loaded the stream, choose AES67 Device in System "
                     "Settings > Sound"
                  << std::endl;
    }
    if (args.has("--no-restart")) return kOk;
    if (!applyChange(*entries, ptpStep)) return kFailed;
    if (output == OutputStep::Set) {
        if (!setDefaultOutput(&error)) {
            std::cerr << error << std::endl;
            return kFailed;
        }
    }
    return statusAfterRestart(clockSource.usesPtp() ? ptp : std::nullopt);
}

/// This Mac's side of the check browse and add receive --session make (#383)
ThisMac lookAtThisMac(const std::string& interfaceName) {
    ThisMac mac;
    mac.networkInterface = interfaceName;
    mac.addresses = localIPv4Addresses();
    ClockSourceSetting clockSource;
    mac.streams = loadStreams(std::cerr, &clockSource);
    std::optional<std::string> text;
    if (!readConfigFile(ptpPath(), Ptp::Settings::kMaxFileBytes, text)) return mac;
    // No file, or one the driver refuses: PTP is off
    const Ptp::Settings settings = text ? Ptp::Settings::parse(*text) : Ptp::Settings{};
    mac.ptp = PtpHere{settings.enabled, settings.domain, "", clockSource, true};
    if (settings.enabled && clockSource.usesPtp()) {
        readLock(lastPtpLog(coreAudioStartTime()), *mac.ptp);
    }
    return mac;
}

/// add receive [G] --session NAME: the stream as its sender describes it (#376)
int addAnnounced(const Args& args) {
    if (args.positional.empty() || args.positional[0] != "receive" || args.positional.size() > 2) {
        std::cerr << "usage: aes67ctl add receive [GROUP] --session NAME --interface IF" << std::endl;
        return kUsage;
    }
    std::vector<std::string> notHere{"--channels", "--port", "--ttl", "--name"};
    notHere.insert(notHere.end(), std::begin(kFormatOptions), std::end(kFormatOptions));
    for (const auto& option : notHere) {
        if (isGiven(args, option)) {
            std::cerr << option << " can't be used with --session: the stream is added as announced" << std::endl;
            return kUsage;
        }
    }
    const std::string sessionName = args.value("--session");
    if (sessionName.empty()) {
        std::cerr << "--session needs a value" << std::endl;
        return kUsage;
    }
    const std::string name = args.value("--interface");
    const std::string group = args.positional.size() == 2 ? args.positional[1] : "";
    if (!checkInterface(name) || (!group.empty() && !checkGroups({group}))) return kUsage;
    unsigned long firstChannel = 0;
    unsigned long seconds = static_cast<unsigned long>(kSessionWait.count());
    if (!readNumber(args, "--first-channel", 1, StreamChannelMapper::kMaxDeviceChannels, firstChannel) ||
        !readNumber(args, "--seconds", 1, 600, seconds)) {
        return kUsage;
    }
    if (needsRoot()) return kFailed;
    const std::string address = interfaceInfo(name).ipv4;
    if (address.empty()) {
        std::cerr << name << " has no IPv4 address" << std::endl;
        return kFailed;
    }
    // Read before listening too, so a file that can't be changed fails at once
    if (!loadStreamsToChange()) return kFailed;

    std::cout << (group.empty() ? "listening " + std::to_string(seconds) + " s for \""
                                : "waiting up to " + std::to_string(seconds) + " s for \"")
              << forLog(sessionName, 128) << "\"" << (group.empty() ? "" : " on " + group) << ", and up to "
              << kReadingTime.count() << " s more to read what is found" << std::endl;
    std::string error;
    std::string notRead;
    const auto offer = findSession(sessionName, group, address, std::chrono::seconds(seconds), ravennaOn(name),
                                   nmosOn(name), &error, &notRead);
    std::cerr << notRead << std::flush;
    if (!offer) {
        std::cerr << error << std::endl;
        return kFailed;
    }
    const DiscoveredSession* const found = &offer->session;
    std::cout << "found over " << overText(offer->over) << ": " << sessionLine(*found) << std::endl;
    // Said once it is added, not a reason to refuse: the sender or PTP may
    // only be off for now. Before the file is read, as the check takes a while
    const auto problems = playProblems(found->sdp, lookAtThisMac(name), countOn(address));
    // The file is read again after the wait: another change may have been saved meanwhile
    const auto make = [&](std::vector<SavedStreamEntry> saved, bool) -> std::optional<StreamsChange> {
        Setup::StreamRequest request = baseRequest(Setup::Direction::Receive, found->sdp.connectionAddress, name);
        request.port = found->sdp.port;
        request.channels = found->sdp.numChannels;
        if (firstChannel > 0) {
            request.firstDeviceChannel = static_cast<uint16_t>(firstChannel - 1);
        } else {
            const auto free = Setup::firstFreeChannel(saved, request);
            if (!free) {
                std::cerr << "no " << request.channels << " free device inputs in a row" << std::endl;
                return std::nullopt;
            }
            request.firstDeviceChannel = *free;
        }
        const auto stream = Setup::buildAnnouncedReceive(found->sdp, name, request.firstDeviceChannel, &error);
        const auto result = stream ? Setup::addStream(saved, *stream, &error, interfaceFor) : std::nullopt;
        if (!result) {
            std::cerr << forLog(found->sdp.connectionAddress, 128) << ": " << error << std::endl;
            return std::nullopt;
        }
        if (!keepsStreamsPlaying(saved, *result)) return std::nullopt;
        return StreamsChange{saved, *result, [=] {
            printAdded(request, saved, *result);
            printOwnSound(*result, {request});
            std::cout << playText(problems) << std::flush;
        }};
    };
    return makeChange(make, !args.has("--no-restart"));
}

int browseCommand(const Args& args) {
    const std::string name = args.value("--interface");
    if (!checkInterface(name)) return kUsage;
    unsigned long seconds = 0;
    if (!readNumber(args, "--seconds", 1, 3600, seconds)) return kUsage;
    const std::string address = interfaceInfo(name).ipv4;
    if (address.empty()) {
        std::cerr << name << " has no IPv4 address" << std::endl;
        return kFailed;
    }
    std::optional<JsonOutput> json;
    if (args.has("--json")) {
        const auto check = std::make_shared<LocalNetworkCheck>([address] { return trySend(address); });
        json = JsonOutput{name, [check] {
            return localNetworkDenied() || check->isDenied(LocalNetworkCheck::Clock::now());
        }};
    }
    if (!json) std::cout << "listening on " << name << std::endl;
    return browse(address, std::chrono::seconds(seconds), [&name] { return lookAtThisMac(name); },
                  danteOn(name), ravennaOn(name), nmosOn(name), json);
}

int add(const Args& args) {
    if (isGiven(args, "--session")) return addAnnounced(args);
    if (args.positional.size() != 2 || (args.positional[0] != "send" && args.positional[0] != "receive")) {
        std::cerr << "usage: aes67ctl add send|receive GROUP --interface IF" << std::endl;
        return kUsage;
    }
    if (!args.value("--seconds").empty()) {
        std::cerr << "--seconds is only for --session" << std::endl;
        return kUsage;
    }
    const auto direction = args.positional[0] == "send" ? Setup::Direction::Send : Setup::Direction::Receive;
    for (const char* option : kFormatOptions) {
        if (direction == Setup::Direction::Send && isGiven(args, option)) {
            std::cerr << option << " is only for receive streams" << std::endl;
            return kUsage;
        }
    }
    const std::string name = args.value("--interface");
    if (!checkInterface(name) || !checkGroups({args.positional[1]})) return kUsage;
    Setup::StreamRequest request = baseRequest(direction, args.positional[1], name);
    unsigned long firstChannel = 1;
    if (!readNumber(args, "--channels", 1, Setup::kMaxStreamChannels, request.channels) ||
        !readNumber(args, "--first-channel", 1, StreamChannelMapper::kMaxDeviceChannels, firstChannel) ||
        !readCommonOptions(args, request) || !readFormatOptions(args, request)) {
        return kUsage;
    }
    request.firstDeviceChannel = static_cast<uint16_t>(firstChannel - 1);
    request.name = args.value("--name", request.name);
    if (needsRoot()) return kFailed;

    const auto make = [&](std::vector<SavedStreamEntry> saved, bool) -> std::optional<StreamsChange> {
        if (args.value("--first-channel").empty()) {
            const auto free = Setup::firstFreeChannel(saved, request);
            if (!free) {
                std::cerr << "no " << request.channels << " free device "
                          << (direction == Setup::Direction::Send ? "outputs" : "inputs") << " in a row" << std::endl;
                return std::nullopt;
            }
            request.firstDeviceChannel = *free;
        }
        // A send replaces every part of the stream it was split into by setup
        auto entries = saved;
        std::vector<Setup::StreamRequest> added;
        const bool ok = direction == Setup::Direction::Send ? addSendTo(entries, request, added)
                                                            : addTo(entries, request, added);
        if (!ok || !keepsStreamsPlaying(saved, entries)) return std::nullopt;
        if (const std::string clash = Setup::rateClash(entries, request.sampleRate); !clash.empty()) {
            std::cerr << request.group << ": " << clash << ". Nothing was changed" << std::endl;
            return std::nullopt;
        }
        return StreamsChange{saved, entries, [=] {
            for (const auto& part : added) printAdded(part, saved, entries);
            printOwnSound(entries, added);
        }};
    };
    return makeChange(make, !args.has("--no-restart"));
}

int remove(const Args& args) {
    if (args.positional.size() != 1) {
        std::cerr << "usage: aes67ctl remove GROUP" << std::endl;
        return kUsage;
    }
    if (!checkGroups(args.positional)) return kUsage;
    if (needsRoot()) return kFailed;
    Removal removal;
    const auto make = removalOf(args.positional[0], removal, std::cout, std::cerr);
    const bool applies = !args.has("--no-restart");
    if (const int code = makeChange(make, applies); code != kOk) return code;
    const std::string silent = silentOutputText(removal.left, driverState().isDefaultOutput.value_or(false), applies);
    if (!silent.empty()) std::cout << "output   " << silent << std::endl;
    return kOk;
}

/// Has the driver read streams.json again. It never restarts Core Audio.
int reload() {
    if (needsRoot()) return kFailed;
    std::ostringstream ignored;  // the driver says what is wrong with the file
    if (const auto entries = loadStreams(ignored, nullptr, kAsDriver)) warnOfLongerPackets(*entries);
    return printReload(reloadDriver(), std::cout, std::cerr) ? kOk : kFailed;
}

int list() {
    const auto entries = loadStreams();
    if (!entries) return kFailed;
    for (const auto& entry : *entries) {
        if (!entry.config) {
            std::cout << "unreadable entry (kept as written)" << std::endl;
            continue;
        }
        const PersistedStreamConfig& s = *entry.config;
        const bool send = Setup::directionOf(entry) == Setup::Direction::Send;
        // Names can come from another device's announcement (add --session)
        std::cout << (send ? "send     " : "receive  ") << forLog(s.sdp.connectionAddress, 128) << ":" << s.sdp.port
                  << "  " << s.sdp.numChannels << " ch  " << (send ? "outputs " : "inputs ")
                  << channelRange(s.mapping.deviceChannelStart, s.sdp.numChannels) << "  "
                  << (s.networkInterface.empty() ? "default interface" : forLog(s.networkInterface, 64)) << "  "
                  << forLog(s.sdp.sessionName, 128) << fromText(s) << trimText(s) << (s.enabled ? "" : "  (disabled)")
                  << std::endl;
    }
    if (entries->empty()) std::cout << "no streams in " << streamsPath() << std::endl;
    return kOk;
}

/// The exit code of a command that asked for driverState().
int leave(int code) {
    if (coreAudioHangs()) {
        std::cout << std::flush;
        _exit(code);
    }
    return code;
}

}  // namespace

int main(int argc, char** argv) {
    dropOwnVariables(geteuid());
    if (argc < 2 || std::string(argv[1]) == "help" || std::string(argv[1]) == "--help") {
        std::cout << kUsageText;
        return argc < 2 ? kUsage : kOk;
    }
    const std::string command = argv[1];
    std::string error;
    const auto options = optionsOf(command);
    if (!options) {
        std::cerr << "unknown command: " << command << "\n" << kUsageText;
        return kUsage;
    }
    const auto args = parseArgs(*options, std::vector<std::string>(argv + 2, argv + argc), &error);
    if (!args) {
        std::cerr << error << "; see: aes67ctl help" << std::endl;
        return kUsage;
    }
    if (command == "doctor") return leave(doctor(*args));
    if (command == "setup") return leave(setup(*args));
    if (command == "add") return leave(add(*args));
    if (command == "remove") return leave(remove(*args));
    if (command == "list") return list();
    if (command == "reload") return leave(reload());
    if (command == "sdp") {
        const auto entries = loadStreams();
        return leave(entries ? printSdp(*args, *entries, sdpSources(), std::cout, std::cerr) : kFailed);
    }
    if (command == "browse") return leave(browseCommand(*args));
    if (command == "status") return leave(status());
    if (command == "version" || command == "--version") return version();
    if (command == "keepalive") {
        return keepAlive([log = NewProblems{}]() mutable -> std::optional<bool> {
            std::ostringstream problem;
            // Through a symlink, or the driver would send without this service (#629)
            const auto entries = loadStreams(problem, nullptr, kAsDriver);
            if (log.isNews(problem.str())) logKeepAlive(problem.str(), std::cerr);
            if (!entries) return std::nullopt;
            return Setup::hasEnabledSend(*entries);
        });
    }
    // Only "restart" is left
    if (geteuid() != 0) {
        std::cerr << "run with sudo" << std::endl;
        return kFailed;
    }
    return restartAndWait() ? kOk : kFailed;
}
