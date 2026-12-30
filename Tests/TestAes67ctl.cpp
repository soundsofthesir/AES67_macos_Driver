/// @file TestAes67ctl.cpp
/// @brief aes67ctl's checks and packet parsing, from captured command output.

#include "../NetworkEngine/PTP/PtpLogLines.h"
#include "../NetworkEngine/PTP/PtpOtherDomains.h"
#include "../NetworkEngine/PTP/PtpOwnSends.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "../Tools/aes67ctl/Args.h"
#include "../NetworkEngine/Control/ControlMessages.h"
#include "../NetworkEngine/Json.h"
#include "../Tools/aes67ctl/Browse.h"
#include "../Tools/aes67ctl/Checks.h"
#include "../Tools/aes67ctl/Dante.h"
#include "../Tools/aes67ctl/HttpGet.h"
#include "../Tools/aes67ctl/KeepAlive.h"
#include "../Tools/aes67ctl/LocalNetwork.h"
#include "../Tools/aes67ctl/Nmos.h"
#include "../Tools/aes67ctl/OwnVariables.h"
#include "../Tools/aes67ctl/PacketProbe.h"
#include "../Tools/aes67ctl/PlayCheck.h"
#include "../Tools/aes67ctl/Ravenna.h"
#include "../Tools/aes67ctl/RunCommand.h"
#include "../Tools/aes67ctl/SendSdp.h"
#include "../Tools/aes67ctl/SetupPlan.h"
#include "LongOriginSdp.h"
#include "FakeInterfaces.h"
#include "RtspTestServer.h"
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::Ctl;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

// `ifconfig -a` with Internet Sharing bridging en9 (abridged)
const char* kBridgedIfconfig = R"(lo0: flags=8049<UP,LOOPBACK,RUNNING,MULTICAST> mtu 16384
	inet 127.0.0.1 netmask 0xff000000
en9: flags=8863<UP,BROADCAST,SMART,RUNNING,SIMPLEX,MULTICAST> mtu 1500
	ether 00:11:22:33:44:55
	inet 192.0.2.10 netmask 0xffffff00 broadcast 192.0.2.255
bridge100: flags=8a63<UP,BROADCAST,SMART,RUNNING,ALLMULTI,SIMPLEX,MULTICAST> mtu 1500
	options=3<RXCSUM,TXCSUM>
	ether 00:11:22:33:44:64
	Configuration:
		id 0:0:0:0:0:0 priority 0 hellotime 0 fwddelay 0
	member: en19 flags=3<LEARNING,DISCOVER>
	        ifmaxaddr 0 port 22 priority 0 path cost 0
	member: en9 flags=3<LEARNING,DISCOVER>
	        ifmaxaddr 0 port 9 priority 0 path cost 0
	status: active
)";

const char* kRouteViaVpn = R"(   route to: 239.69.1.2
destination: 224.0.0.0
       mask: 240.0.0.0
  interface: utun4
      flags: <UP,DONE,STATIC,PRCLONING>
)";

Facts healthy() {
    Facts facts;
    facts.interfaceName = "en9";
    facts.interfaceExists = true;
    facts.interfaceUp = true;
    facts.ipv4 = "192.0.2.10";
    facts.driverInstalled = true;
    facts.configDirExists = true;
    facts.configDirOwnedByDriver = true;
    facts.groupRoutes = {{"239.69.1.2", "en9"}};
    return facts;
}

bool mentions(const std::vector<Finding>& findings, Finding::Level level, const std::string& text) {
    for (const auto& f : findings) {
        if (f.level == level && f.text.find(text) != std::string::npos) return true;
    }
    return false;
}

void testArgs() {
    std::cout << "#515: an option or argument the command doesn't have is an error" << std::endl;
    const auto parse = [](const std::string& command, const std::vector<std::string>& words, std::string* error) {
        const auto options = optionsOf(command);
        return options ? parseArgs(*options, words, error) : std::nullopt;
    };
    const auto refused = [&parse](const std::string& command, const std::vector<std::string>& words,
                                  const std::string& expected) {
        std::string error;
        const bool parsed = parse(command, words, &error).has_value();
        CHECK(!parsed && error == expected, command << ": expected <" << expected << ">, got <" << error << ">");
    };
    std::string error;
    const auto add = parse("add", {"send", "239.69.1.2", "--interface", "en0", "--channels", "8", "--no-restart"}, &error);
    CHECK(add && add->positional.size() == 2 && add->value("--interface") == "en0" && add->value("--channels") == "8" &&
              add->has("--no-restart"),
          "arguments, values and flags are read: " << error);
    const auto doctor = parse("doctor", {"--group", "239.69.1.1", "--group", "239.69.1.2"}, &error);
    CHECK(doctor && doctor->all("--group").size() == 2, "an option can be repeated: " << error);
    const auto dashes = parse("add", {"receive", "--session", "-- Desk --"}, &error);
    CHECK(dashes && dashes->value("--session") == "-- Desk --", "a name can start with dashes: " << error);

    refused("add", {"send", "239.69.1.2", "--send-channels", "8"}, "unknown option: --send-channels");
    refused("setup", {"--ptp-domian", "5"}, "unknown option: --ptp-domian");
    refused("add", {"--channels=8", "--no-restart"}, "put a space, not =, between --channels and its value");
    refused("add", {"--channels", "--no-restart"}, "--channels needs a value");
    refused("add", {"send", "239.69.1.2", "--channels"}, "--channels needs a value");
    refused("add", {"send", "239.69.1.2", "239.69.1.3"}, "unexpected argument: 239.69.1.3");
    refused("setup", {"en0"}, "unexpected argument: en0");
    refused("status", {"--no-restart"}, "unknown option: --no-restart");
    refused("list", {"-v"}, "unexpected argument: -v");
    CHECK(decimalNumber("0.125") == 0.125 && decimalNumber("4") == 4.0 && decimalNumber(".25") == 0.25,
          "packet times are read");
    for (const char* bad : {"", ".", "1.0.0", "-1", "1e3", "1ms", "nan", "0,125", " 1", "0.33333333333"}) {
        CHECK(!decimalNumber(bad), "not a packet time: " << bad);
    }
    CHECK(!optionsOf("stauts") && optionsOf("restart") && optionsOf("keepalive"), "an unknown command has no options");
}

void testNewProblems() {
    std::cout << "#515: keepalive logs a problem once, and again when it changes" << std::endl;
    NewProblems log;
    CHECK(!log.isNews(""), "no problem");
    CHECK(log.isNews("not JSON") && !log.isNews("not JSON") && !log.isNews("not JSON"), "the same one is logged once");
    CHECK(log.isNews("a symlink"), "another one is logged");
    CHECK(!log.isNews("") && log.isNews("a symlink"), "and so is one that comes back");
    // #613: IO that can't start for a day, then runs, then can't start again
    NewProblems start;
    int lines = 0;
    for (int i = 0; i < 17280; ++i) lines += start.isNews("couldn't start IO") ? 1 : 0;
    CHECK(lines == 1 && !start.isNews("") && start.isNews("couldn't start IO"), "one line until it has worked");
}

/// One look of keepalive at the streams file and the device
struct KeepAliveRound {
    const char* what;
    std::optional<bool> wanted;      ///< nullopt: the file can't be read
    std::optional<uint32_t> device;  ///< nullopt: Core Audio hasn't loaded the driver
    bool isRunning;                  ///< what Core Audio says of the device
    bool starts;                     ///< whether IO can start on it
    std::string expected;            ///< what keepalive does and logs
};

void testKeepAliveLoop() {
    std::cout << "#642: keepalive starts IO again after a restart of Core Audio" << std::endl;
    const std::string stops = "stop; [stopped] ";
    const std::string runs = "[running IO on the AES67 device] ";
    const std::string fails = "[couldn't start IO on the AES67 device] ";
    const std::vector<KeepAliveRound> rounds = {
        {"no send stream", false, 50, false, true, ""},
        {"a send stream", true, 50, false, true, "start 50; " + runs},
        {"IO goes on", true, 50, true, true, ""},
        {"the file can't be read", std::nullopt, 50, true, true, ""},
        {"a restart, the device has the same ID", true, 50, false, true, stops + "start 50; " + runs},
        {"IO goes on after it", true, 50, true, true, ""},
        {"a restart, the device has another ID", true, 71, true, true, stops + "start 71; " + runs},
        {"IO goes on with that ID", true, 71, true, true, ""},
        {"a restart, the driver isn't loaded yet", true, std::nullopt, false, true, stops},
        {"it still isn't", true, std::nullopt, false, true, ""},
        {"it is, but IO can't start", true, 50, false, false, "start 50; " + fails},
        {"it still can't", true, 50, false, false, "start 50; "},
        {"now it can", true, 50, false, true, "start 50; " + runs},
        {"a restart, and IO can't start again", true, 50, false, false, stops + "start 50; " + fails},
        {"it can, while the file can't be read", std::nullopt, 50, false, true, "start 50; " + runs},
        {"a restart, the file can't be read", std::nullopt, 50, false, true, stops + "start 50; " + runs},
        {"the send stream is removed", false, 50, true, true, stops},
        {"a restart without a send stream", false, 71, false, true, ""},
        {"a send stream again", true, 71, false, true, "start 71; " + runs},
    };
    size_t round = 0;
    std::string done;
    KeepAliveSteps steps;
    steps.findDevice = [&] { return rounds[round].device; };
    steps.startIO = [&](uint32_t device) {
        done += "start " + std::to_string(device) + "; ";
        return rounds[round].starts;
    };
    steps.stopIO = [&] { done += "stop; "; };
    steps.isRunning = [&](uint32_t device) { return device == rounds[round].device && rounds[round].isRunning; };
    steps.log = [&](const std::string& text, std::ostream&) { done += "[" + text + "] "; };
    steps.wait = [&] {
        CHECK(done == rounds[round].expected, rounds[round].what << ": " << done);
        done.clear();
        return ++round < rounds.size();
    };
    keepAliveLoop([&] { return rounds[round].wanted; }, steps);
    CHECK(round == rounds.size(), "every round ran");
}

void testSetupPlan() {
    std::cout << "#590: setup changes the default output only for a send stream" << std::endl;
    const auto setup = [](const std::vector<std::string>& words) {
        return parseArgs(*optionsOf("setup"), words, nullptr).value_or(Args{});
    };
    const std::string send = "239.69.1.2";
    const std::string receive = "239.69.1.1";
    CHECK(outputStep(setup({"--send", send})) == OutputStep::Set, "a send stream carries the Mac's sound");
    CHECK(outputStep(setup({"--send", send, "--receive", receive})) == OutputStep::Set, "also next to a receive stream");
    CHECK(outputStep(setup({"--receive", receive})) == OutputStep::Leave, "a receive stream doesn't");
    CHECK(outputStep(setup({})) == OutputStep::Leave, "PTP alone doesn't");
    CHECK(outputStep(setup({"--send", send, "--no-default-output"})) == OutputStep::Leave, "--no-default-output");
    CHECK(outputStep(setup({"--send", send, "--no-restart"})) == OutputStep::ChooseLater,
          "with --no-restart the user has to choose it");
    CHECK(outputStep(setup({"--receive", receive, "--no-restart"})) == OutputStep::Leave, "but not for a receive stream");
    CHECK(outputStep(setup({"--send", send, "--no-restart", "--no-default-output"})) == OutputStep::Leave,
          "nor with --no-default-output");

    std::cout << "#590: setup without a group is only for PTP" << std::endl;
    CHECK(setupProblem(setup({})).empty() && setupProblem(setup({"--no-ptp"})).empty() &&
              setupProblem(setup({"--ptp-domain", "5", "--ptp-hybrid", "--no-restart"})).empty(),
          "PTP on, off, and with its options");
    CHECK(setupProblem(setup({"--send", ""})) == "give --send, --receive or both", "an empty group is still an error");
    CHECK(setupProblem(setup({"--send", "", "--receive", receive})).empty(), "unless the other one is there");
    for (const char* option : {"--send-channels", "--receive-channels", "--port", "--ttl"}) {
        CHECK(setupProblem(setup({option, "4"})) == std::string(option) + " needs --send or --receive",
              option << " does nothing without a stream");
        CHECK(setupProblem(setup({"--send", send, option, "4"})).empty(), option << " is accepted with one");
    }

    std::cout << "#591: the options for the grandmaster, and more than 8 channels in" << std::endl;
    for (const std::string option : {"--ptp-grandmaster", "--no-ptp-grandmaster"}) {
        CHECK(setupProblem(setup({option})).empty() && setupProblem(setup({"--send", send, option})).empty(),
              option << " works with and without a stream");
        CHECK(setupProblem(setup({option, "--no-ptp"})) == option + " can't be used with --no-ptp" &&
                  !setupProblem(setup({"--send", send, option, "--no-ptp"})).empty(),
              option << " needs PTP");
    }
    CHECK(!setupProblem(setup({"--ptp-grandmaster", "--no-ptp-grandmaster"})).empty(), "on and off at once");
    const std::string wide = setupProblem(setup({"--receive", receive, "--receive-channels", "32"}));
    CHECK(wide.rfind("--receive-channels must be 1 to 8", 0) == 0 &&
              wide.find("sudo aes67ctl add receive GROUP --interface IF --channels 8") != std::string::npos,
          "32 channels in: how to go on (" << wide << ")");
    CHECK(setupProblem(setup({"--receive", receive, "--receive-channels", "8"})).empty(), "8 channels are fine");
    CHECK(setupProblem(setup({"--receive", receive, "--receive-channels", "x"})).empty(),
          "what isn't a number is refused where numbers are read");

    const std::string both = "--ptp-domain and --ptp-hybrid are ignored with --no-ptp";
    CHECK(setupProblem(setup({"--no-ptp", "--ptp-domain", "5"})) == "--ptp-domain is ignored with --no-ptp" &&
              setupProblem(setup({"--no-ptp", "--ptp-hybrid"})) == "--ptp-hybrid is ignored with --no-ptp" &&
              setupProblem(setup({"--no-ptp", "--ptp-domain", "5", "--ptp-hybrid"})) == both,
          "PTP's options are an error when it is only turned off");
    const Args withStream = setup({"--send", send, "--no-ptp", "--ptp-domain", "5", "--ptp-hybrid"});
    CHECK(setupProblem(withStream).empty() && ignoredPtpOptions(withStream) == both, "with a stream setup only says it");
    CHECK(ignoredPtpOptions(setup({"--ptp-domain", "5", "--ptp-hybrid"})).empty(), "without --no-ptp they count");

    std::cout << "#27: setup --keep changes only settings, and only those that are given" << std::endl;
    CHECK(setupProblem(setup({"--keep"})) == "--keep needs a setting to change", "nothing to do");
    for (const std::vector<std::string>& one : std::vector<std::vector<std::string>>{
             {"--interface", "en0"}, {"--ptp-domain", "3"}, {"--latency", "2"}, {"--latency", "20"}, {"--latency", "4.5"},
             {"--ptp-hybrid"}, {"--no-ptp-hybrid"}, {"--ptp-grandmaster"}, {"--no-ptp-grandmaster"}, {"--no-ptp"},
             {"--no-ptp", "--ptp-domain", "3", "--ptp-hybrid"}}) {
        std::vector<std::string> words = one;
        words.push_back("--keep");
        CHECK(setupProblem(setup(words)).empty(), one[0] << " is enough: " << setupProblem(setup(words)));
    }
    for (const char* bad : {"1.9", "20.1", "x", "-4", "4e0", "1000"}) {
        CHECK(setupProblem(setup({"--keep", "--latency", bad})) == "--latency must be 2 to 20", "latency " << bad);
    }
    CHECK(setupProblem(setup({"--keep", "--ptp-domain", ""})) == "--ptp-domain must be 0 to 127" &&
              !setupProblem(setup({"--keep", "--latency", "4", "--ptp-domain", ""})).empty() &&
              !setupProblem(setup({"--keep", "--latency", ""})).empty(),
          "an empty value isn't left out");
    for (const char* option : {"--send", "--receive", "--send-channels", "--receive-channels", "--port", "--ttl"}) {
        CHECK(setupProblem(setup({"--keep", "--no-ptp", option, "4"})) == std::string(option) + " can't be used with --keep",
              option << " is for a stream");
    }
    CHECK(setupProblem(setup({"--latency", "4"})) == "--latency needs --keep" &&
              setupProblem(setup({"--no-ptp-hybrid"})) == "--no-ptp-hybrid needs --keep",
          "the two new ones only work with it");
    CHECK(!setupProblem(setup({"--keep", "--ptp-hybrid", "--no-ptp-hybrid"})).empty() &&
              !setupProblem(setup({"--keep", "--ptp-grandmaster", "--no-ptp"})).empty(),
          "on and off at once");
    const auto change = ptpChange(setup({"--keep", "--ptp-domain", "3"}), 3);
    CHECK(change.domain == 3 && !change.enabled && !change.networkInterface && !change.hybrid && !change.grandmaster,
          "a domain alone doesn't turn PTP on");
    const auto follow = ptpChange(setup({"--keep", "--interface", "en0", "--no-ptp-grandmaster"}), std::nullopt);
    CHECK(follow.enabled == true && follow.grandmaster == false && follow.networkInterface == "en0" && !follow.domain,
          "the option for the grandmaster does");
    CHECK(ptpChange(setup({"--keep", "--no-ptp"}), std::nullopt).enabled == false, "and --no-ptp turns it off");
    CHECK(ptpChange(setup({"--keep", "--latency", "4"}), std::nullopt).isEmpty(), "the latency isn't in ptp.json");
    Facts facts = healthy();
    facts.interfaceUp = false;
    facts.ipv4.clear();
    CHECK(changeProblem(facts).empty(), "an interface without a cable can be chosen");
    facts.bridge = "bridge100";
    CHECK(changeProblem(facts).find("member of bridge100") != std::string::npos, "one in a bridge can't");
    facts.interfaceExists = false;
    CHECK(changeProblem(facts) == "en9 not found", "nor one that has gone");
    CHECK(changeProblem(Facts{}).rfind("driver not installed", 0) == 0, "without the driver");

    std::cout << "#590: the command that keeps a saved receive stream" << std::endl;
    const auto keep = [&setup](const std::vector<std::string>& words) { return commandWithoutReceive(setup(words)); };
    CHECK(keep({"--interface", "en0", "--receive", receive, "--receive-channels", "2", "--port", "5006", "--ttl", "8",
                "--no-default-output"}) == "sudo aes67ctl setup --interface en0",
          "only PTP is left, and it takes no option of a stream");
    CHECK(keep({"--interface", "en0", "--receive", receive, "--ptp-domain", "5", "--ptp-hybrid", "--no-restart"}) ==
              "sudo aes67ctl setup --interface en0 --ptp-domain 5 --ptp-hybrid --no-restart",
          "PTP's options stay");
    for (const std::string option : {"--ptp-grandmaster", "--no-ptp-grandmaster"}) {
        CHECK(keep({"--interface", "en0", "--receive", receive, "--ptp-domain", "5", option}) ==
                  "sudo aes67ctl setup --interface en0 --ptp-domain 5 " + option,
              option << " stays (#591)");
    }
    CHECK(keep({"--interface", "en0", "--receive", receive, "--no-ptp", "--no-restart"}).empty(),
          "with --no-ptp nothing is left, and PTP isn't turned off");
    CHECK(keep({"--interface", "en0", "--send", send, "--receive", receive, "--receive-channels", "2", "--port", "5006",
                "--no-ptp"}) == "sudo aes67ctl setup --interface en0 --send 239.69.1.2 --port 5006 --no-ptp",
          "the send stream stays, with its options");

    std::cout << "#590: remove says when the Mac plays to a device that sends nothing" << std::endl;
    const auto entry = [](const std::string& direction, bool isEnabled) {
        PersistedStreamConfig config;
        config.sdp.direction = direction;
        config.enabled = isEnabled;
        return SavedStreamEntry{config, {}};
    };
    const std::string now = silentOutputText({}, true, true);
    CHECK(now.find("System Settings > Sound") != std::string::npos && now.find("after the reload") == std::string::npos,
          "no stream left: " << now);
    CHECK(silentOutputText({}, true, false).find("after the reload no send stream") != std::string::npos,
          "with --no-restart the driver still sends");
    CHECK(!silentOutputText({entry("recvonly", true), entry("sendonly", false)}, true, true).empty(),
          "a receive stream and a disabled send stream don't carry the output");
    CHECK(silentOutputText({entry("sendonly", true)}, true, true).empty(), "an enabled send stream does");
    CHECK(silentOutputText({}, false, true).empty(), "another output is in use");
}

void testParsers() {
    std::cout << "ifconfig and route output are read for bridges and routes" << std::endl;
    CHECK(bridgeOf(kBridgedIfconfig, "en9") == "bridge100", "en9 is a member of bridge100");
    CHECK(bridgeOf(kBridgedIfconfig, "en19") == "bridge100", "en19 too");
    CHECK(bridgeOf(kBridgedIfconfig, "en1").empty(), "en1 is not (a prefix of en19 is no match)");
    CHECK(bridgeOf(kBridgedIfconfig, "lo0").empty(), "lo0 is not");
    CHECK(bridgeOf(kBridgedIfconfig, "bridge100") == "bridge100", "bridge100 is a bridge itself (#448)");
    CHECK(bridgeOf("bridge0: flags=8863<UP> mtu 1500\n\tstatus: inactive\n", "bridge0").empty(),
          "a bridge with no members bridges nothing");
    const std::string unplugged = "en9: flags=8863<UP,BROADCAST,RUNNING> mtu 1500\n\tstatus: inactive\n" +
                                  std::string("en19: flags=8863<UP,BROADCAST,RUNNING> mtu 1500\n\tstatus: active\n");
    CHECK(isLinkInactive(unplugged, "en9"), "a port without a cable, though it is RUNNING (#605)");
    CHECK(!isLinkInactive(unplugged, "en19") && !isLinkInactive(unplugged, "en1"), "not another port");
    CHECK(!isLinkInactive(kBridgedIfconfig, "lo0"), "an interface without a status isn't called down");
    CHECK(routeInterface(kRouteViaVpn) == "utun4", "the route's interface is read");
    CHECK(routeInterface("route: writing to routing socket: not in table\n").empty(), "no route reads as unknown");
    CHECK(isPlainInterfaceName("en10") && isPlainInterfaceName("bridge100"), "plain names pass");
    CHECK(!isPlainInterfaceName("") && !isPlainInterfaceName("en0; rm") && !isPlainInterfaceName("-v"),
          "anything else is refused");
}

void testHealthyMac() {
    std::cout << "A healthy Mac has no failures" << std::endl;
    const auto findings = diagnose(healthy());
    CHECK(!hasFailure(findings), "no failure");
    CHECK(mentions(findings, Finding::Level::Ok, "en9 192.0.2.10"), "the address is shown");
    for (const auto& finding : findings) CHECK(finding.text.rfind("PTP", 0) != 0, "nothing about PTP without a status");

    Facts ptp = healthy();
    ptp.ptpLock = "locked to grandmaster G, path delay 62.0 us";
    CHECK(mentions(diagnose(ptp), Finding::Level::Ok, "PTP: " + ptp.ptpLock), "a lock is fine");
    for (const char* lock : {"unlocked (time not confirmed), following grandmaster G", "unlocked (no master)"}) {
        ptp.ptpLock = lock;
        CHECK(!hasFailure(diagnose(ptp)) && mentions(diagnose(ptp), Finding::Level::Warn, std::string("PTP: ") + lock),
              "a warning, as status exits with 0 too: " << lock);
    }
}

void testProblems() {
    std::cout << "Each known pitfall is reported" << std::endl;
    Facts bridged = healthy();
    bridged.bridge = "bridge100";
    bridged.internetSharing = true;
    auto findings = diagnose(bridged);
    CHECK(hasFailure(findings) && mentions(findings, Finding::Level::Fail, "member of bridge100"), "a bridged interface fails");
    CHECK(!mentions(findings, Finding::Level::Warn, "Internet Sharing is on"), "the bridge finding covers sharing");

    // #448
    Facts bridge = healthy();
    bridge.interfaceName = "bridge100";
    bridge.bridge = "bridge100";
    findings = diagnose(bridge);
    CHECK(!hasFailure(findings) && mentions(findings, Finding::Level::Warn, "bridge100 is a bridge;"),
          "the bridge itself warns");
    bridge = healthy();
    bridge.configured = {{"bridge100", "ptp.json", "bridge100"}};
    findings = diagnose(bridge);
    CHECK(!hasFailure(findings) && mentions(findings, Finding::Level::Warn, "bridge100 (ptp.json) is a bridge;"),
          "and so does one that a file names");

    Facts sharing = healthy();
    sharing.internetSharing = true;
    findings = diagnose(sharing);
    CHECK(!hasFailure(findings) && mentions(findings, Finding::Level::Warn, "Internet Sharing"), "sharing alone warns");

    Facts noAddress = healthy();
    noAddress.ipv4.clear();
    CHECK(mentions(diagnose(noAddress), Finding::Level::Fail, "no IPv4 address"), "a missing address fails");

    Facts down = healthy();
    down.interfaceUp = false;
    CHECK(mentions(diagnose(down), Finding::Level::Fail, "is down"), "a down interface fails");

    Facts missing = healthy();
    missing.interfaceExists = false;
    findings = diagnose(missing);
    CHECK(mentions(findings, Finding::Level::Fail, "en9 not found") && findings.size() == 2,
          "a missing interface fails, with nothing more about it");

    Facts vpn = healthy();
    vpn.groupRoutes = {{"239.69.1.2", "utun4"}};
    CHECK(!hasFailure(diagnose(vpn)) && mentions(diagnose(vpn), Finding::Level::Warn, "routes via utun4"),
          "a VPN-routed group warns");

    Facts noDriver = healthy();
    noDriver.driverInstalled = false;
    CHECK(mentions(diagnose(noDriver), Finding::Level::Fail, "driver not installed"), "a missing driver fails");
    Facts notLoaded = healthy();
    notLoaded.driver.loaded = false;
    notLoaded.driver.isInstalled = true;
    CHECK(mentions(diagnose(notLoaded), Finding::Level::Fail, "driver not loaded: run sudo aes67ctl restart"),
          "a driver that isn't loaded fails (#576)");
    Facts old = healthy();
    old.driver = {true, true, "0.1.0 build 20", "0.1.0 build 19 (abc1234)", std::nullopt, {}, {}};
    CHECK(!hasFailure(diagnose(old)) && mentions(diagnose(old), Finding::Level::Warn, "build 19 (abc1234) is running"),
          "an older version that still runs warns (#576)");
    Facts mixed = healthy();
    mixed.driver.installedVersion = "0.1.0 build 24";
    mixed.toolVersion = "0.1.0 build 24 (abc1234)";
    CHECK(!mentions(diagnose(mixed), Finding::Level::Warn, "aes67ctl is"), "an aes67ctl of the driver's build is fine");
    mixed.toolVersion = "0.1.0 build 25 (abc1234)";
    CHECK(!hasFailure(diagnose(mixed)) && mentions(diagnose(mixed), Finding::Level::Warn, "aes67ctl is 0.1.0 build 25"),
          "an aes67ctl of another build warns (#175)");

    Facts rootOwned = healthy();
    rootOwned.configDirOwnedByDriver = false;
    CHECK(mentions(diagnose(rootOwned), Finding::Level::Warn, "_coreaudiod"), "a root-owned config directory warns");
}

// #354: plain `doctor` checks the interfaces the driver's files use
void testConfiguredInterfaces() {
    std::cout << "#354: interfaces used by ptp.json and streams.json are checked for a bridge" << std::endl;
    const auto ptpOn = [](const std::string& setting, bool enabled = true) {
        Ptp::Settings settings;
        settings.enabled = enabled;
        settings.networkInterface = setting;
        return std::optional<Ptp::Settings>(settings);
    };
    const auto stream = [](const std::string& setting, bool enabled = true) {
        PersistedStreamConfig config;
        config.networkInterface = setting;
        config.enabled = enabled;
        config.sdp.connectionAddress = "239.69.1.2";
        return SavedStreamEntry{config, {}};
    };
    // This Mac: en9 holds 192.0.2.10, PTP's group routes via en19, the stream's via en9
    const auto resolve = [](const std::string& setting, const std::string& destination) -> std::string {
        if (setting.empty() || setting == "auto") return destination == "224.0.1.129" ? "en19" : "en9";
        if (setting == "192.0.2.10") return "en9";
        return setting == "gone0" ? "" : setting;
    };
    // doctor's findings about bridges, with or without --interface
    const auto bridged = [&](const std::optional<Ptp::Settings>& ptp, const std::vector<SavedStreamEntry>& streams,
                             const std::string& interfaceName = "") {
        Facts facts = healthy();
        facts.interfaceName = interfaceName;
        facts.bridge = bridgeOf(kBridgedIfconfig, interfaceName);
        facts.configured = configuredInterfaces(ptp, streams, resolve);
        for (auto& used : facts.configured) used.bridge = bridgeOf(kBridgedIfconfig, used.name);
        std::string text;
        for (const auto& f : diagnose(facts)) {
            const size_t at = f.text.find(" is a member of bridge100");
            if (f.level == Finding::Level::Fail && at != std::string::npos) text += f.text.substr(0, at) + ";";
        }
        return text;
    };
    const auto check = [](const std::string& got, const std::string& expected, const std::string& what) {
        CHECK(got == expected, what << " (got: " << got << ")");
    };
    check(bridged(ptpOn("en9"), {}), "en9 (ptp.json);", "one only in ptp.json");
    check(bridged(std::nullopt, {stream("en9")}), "en9 (streams.json);", "one only in streams.json");
    check(bridged(ptpOn("en9"), {stream("en9"), stream("en9")}), "en9 (ptp.json, streams.json);",
          "one in both files is reported once");
    check(bridged(ptpOn("en9"), {stream("en19")}), "en9 (ptp.json);en19 (streams.json);", "two are both reported");
    check(bridged(ptpOn("en9"), {stream("en9")}, "en9"), "en9;", "one also given with --interface is reported once");
    check(bridged(ptpOn("en9"), {}, "en1"), "en9 (ptp.json);", "one other than --interface is reported");
    check(bridged(ptpOn("en1"), {stream("gone0")}), "", "one in no bridge, or not present, is not");
    check(bridged(ptpOn("en9"), {stream("192.0.2.10")}), "en9 (ptp.json, streams.json);",
          "an address is the interface that holds it");
    check(bridged(ptpOn(""), {stream("auto")}), "en19 (ptp.json);en9 (streams.json);",
          "auto is the interface that routes the group");
    check(bridged(ptpOn("", false), {stream("auto", false)}), "", "auto that is off uses no interface");
    check(bridged(ptpOn("en9", false), {stream("en19", false)}), "en9 (ptp.json);en19 (streams.json);",
          "a named interface counts even if off");
    check(bridged(std::nullopt, {SavedStreamEntry{std::nullopt, {}}, stream("en9")}), "en9 (streams.json);",
          "an entry that can't be read doesn't hide the next");

    Facts sharing = healthy();
    sharing.interfaceName.clear();
    sharing.internetSharing = true;
    sharing.configured = {{"en9", "ptp.json", ""}};
    CHECK(mentions(diagnose(sharing), Finding::Level::Warn, "if it shares en9 (ptp.json)"),
          "sharing alone warns, as with --interface");
}

void testMissingInterfaces() {
    std::cout << "#576: an interface that this Mac doesn't have" << std::endl;
    const auto resolve = [](const std::string& setting, const std::string&) -> std::string {
        return setting == "en1" ? setting : "";
    };
    const auto findings = [&](const std::string& setting, bool ptpOn, bool streamOn, const std::string& given = "") {
        Ptp::Settings ptp;
        ptp.enabled = ptpOn;
        ptp.networkInterface = setting;
        PersistedStreamConfig stream;
        stream.enabled = streamOn;
        stream.networkInterface = setting;
        Facts facts = healthy();
        facts.interfaceName = given;
        facts.interfaceExists = false;
        facts.configured = configuredInterfaces(ptp, {SavedStreamEntry{stream, {}}}, resolve);
        return diagnose(facts);
    };
    using L = Finding::Level;
    CHECK(mentions(findings("en9", true, true), L::Fail, "en9 (ptp.json, streams.json) not found"), "fails, once for both");
    CHECK(mentions(findings("en9", false, true), L::Fail, "en9 (streams.json) not found"), "only the stream is on");
    CHECK(mentions(findings("en9", true, false), L::Fail, "en9 (ptp.json) not found"), "only PTP is on");
    CHECK(!hasFailure(findings("en9", false, false)), "no fault if both are off");
    CHECK(!hasFailure(findings("auto", true, true)), "auto names no interface");
    CHECK(!hasFailure(findings("en1", true, true)), "one that is there is fine");
    CHECK(mentions(findings("x\033[2J", false, true), L::Fail, "x?[2J (streams.json)"), "no control characters");
    const auto given = findings("en9", true, true, "en9");
    CHECK(std::count_if(given.begin(), given.end(), [](const Finding& f) { return f.level == L::Fail; }) == 1,
          "said once if --interface names it too");
}

void testSeveralInterfaces() {
    std::cout << "#605: a Mac with several networks" << std::endl;
    const auto stream = [](const std::string& setting, const std::string& group, bool isEnabled = true) {
        PersistedStreamConfig config;
        config.networkInterface = setting;
        config.enabled = isEnabled;
        config.sdp.connectionAddress = group;
        config.sdp.port = 5004;
        config.sdp.direction = "recvonly";
        return SavedStreamEntry{config, {}};
    };
    // en7 holds 192.0.2.7, and the groups route via en0
    const auto resolve = [](const std::string& setting, const std::string&) -> std::string {
        if (setting.empty() || setting == "auto") return "en0";
        if (setting == "192.0.2.7") return "en7";
        return setting == "gone0" ? "" : setting;
    };

    const std::vector<SavedStreamEntry> saved{stream("en7", "239.69.1.1"), stream("en5", "239.69.1.2"),
                                              stream("192.0.2.7", "239.69.1.3"), stream("en7", "192.0.2.9"),
                                              SavedStreamEntry{std::nullopt, {}}, stream("auto", "239.69.1.4")};
    using Groups = std::vector<std::string>;
    CHECK(groupsOn("en7", saved, resolve) == (Groups{"239.69.1.1", "239.69.1.3"}),
          "doctor checks the routes of the streams on its interface");
    CHECK(groupsOn("en5", saved, resolve) == Groups{"239.69.1.2"}, "and of no others");

    Setup::StreamRequest request;
    request.direction = Setup::Direction::Receive;
    request.group = "239.69.1.1";
    request.networkInterface = "en8";
    const auto replaced = [&](const std::string& setting) {
        return replacedElsewhereText({stream(setting, "239.69.1.1")}, request, resolve);
    };
    CHECK(replaced("en7") == "replaces the stream on en7", "got: " << replaced("en7"));
    CHECK(replaced("192.0.2.7") == "replaces the stream on en7", "got: " << replaced("192.0.2.7"));
    CHECK(replaced("auto") == "replaces the stream on en0", "got: " << replaced("auto"));
    CHECK(replaced("gone0") == "replaces the stream on gone0", "got: " << replaced("gone0"));
    CHECK(replaced("en8").empty(), "nothing on the same interface: " << replaced("en8"));
    request.networkInterface = "en7";
    CHECK(replaced("192.0.2.7").empty(), "nor if that was given by its address: " << replaced("192.0.2.7"));
    request.networkInterface = "en8";
    request.port = 5006;
    CHECK(replaced("en7").empty(), "a stream on another port stays");
    request.port = 5004;
    request.direction = Setup::Direction::Send;
    CHECK(replaced("en7").empty(), "and so does one in the other direction");

    // A new stream on en7 is sent from the first address there (#603)
    request.networkInterface = "en7";
    const auto replacedSend = [&](const std::string& setting, const std::string& firstAddress) {
        auto sent = stream(setting, "239.69.1.1");
        sent.config->sdp.direction = "sendonly";
        return replacedElsewhereText({sent}, request, resolve, [&](const std::string&) { return firstAddress; });
    };
    CHECK(replacedSend("192.0.2.7", "10.0.0.7") == "replaces the stream on en7, address 192.0.2.7",
          "got: " << replacedSend("192.0.2.7", "10.0.0.7"));
    CHECK(replacedSend("192.0.2.7", "192.0.2.7").empty(), "nothing if it keeps its address");
    CHECK(replacedSend("en7", "10.0.0.7").empty(), "nor if it was set to the interface");

    // What the stream keeps of the one it replaces (#629)
    const auto savedField = [&](const SavedStreamEntry& before, const SavedStreamEntry& after) {
        return savedFieldText({before}, {after}, request);
    };
    auto sent = stream("en7", "239.69.1.1");
    sent.config->sdp.direction = "sendonly";
    sent.config->sdp.sessionID = 5;
    auto resent = sent;
    CHECK(savedField(sent, resent) == "session ID 5 kept", "got: " << savedField(sent, resent));
    resent.config->sdp.sessionID = 6;
    CHECK(savedField(sent, resent) == "new session ID 6 instead of 5", "got: " << savedField(sent, resent));
    auto without = sent;
    without.config->sdp.sessionID = 0;
    CHECK(savedField(without, resent).empty(), "nothing if there was no old one");
    CHECK(savedFieldText({sent, without}, {sent}, request) == "session ID 5 kept", "it can come from an earlier entry");
    CHECK(savedFieldText({}, {sent}, request).empty(), "nor for a new stream");
    request.direction = Setup::Direction::Receive;
    auto heard = stream("en7", "239.69.1.1");
    const auto anySender = heard;
    heard.config->sdp.sourceAddress = "192.0.2.5";
    const std::string kept = "source address 192.0.2.5 kept; to accept another sender, remove the stream first";
    CHECK(savedField(heard, heard) == kept, "got: " << savedField(heard, heard));
    auto later = heard;
    later.config->sdp.sourceAddress = "192.0.2.6";
    CHECK(savedFieldText({heard, later}, {heard}, request) == kept, "the one that is kept, also from an earlier entry");
    CHECK(savedFieldText({heard, anySender}, {heard}, request) == kept, "or with a later entry that has none");
    CHECK(savedField(heard, later).empty(), "nothing if the stream has a new one");
    CHECK(savedField(heard, anySender) == "source address 192.0.2.5 not kept, so it plays any sender",
          "got: " << savedField(heard, anySender));
    CHECK(savedField(anySender, heard).empty() && savedField(anySender, anySender).empty(), "nothing without an old one");

    const auto withoutAddress = [&](bool isEnabled) {
        Facts facts = healthy();
        facts.interfaceName.clear();
        facts.configured = configuredInterfaces(std::nullopt, {stream("en7", "239.69.1.1", false),
                                                               stream("en7", "239.69.1.2", isEnabled)}, resolve);
        for (auto& used : facts.configured) used.withoutIPv4 = true;
        return diagnose(facts);
    };
    CHECK(mentions(withoutAddress(true), Finding::Level::Fail, "en7 (streams.json) has no IPv4 address"),
          "doctor names it without --interface");
    CHECK(!hasFailure(withoutAddress(false)), "but not if nothing on it is on");

    const auto withoutLink = [&](bool isEnabled) {
        Facts facts = healthy();
        facts.configured = {{"en7", "ptp.json", "", false, isEnabled}};
        facts.configured[0].withoutLink = true;
        return diagnose(facts);
    };
    CHECK(mentions(withoutLink(true), Finding::Level::Fail, "en7 (ptp.json) is down (no link)"),
          "a port without a cable that keeps its address");
    CHECK(!hasFailure(withoutLink(false)), "but not if nothing on it is on");

    // The streams without an interface, on a Mac where a VPN has the route
    const auto viaVpn = [](const std::string& setting, const std::string&) -> std::string {
        return setting.empty() || setting == "auto" ? "utun4" : setting;
    };
    const std::vector<SavedStreamEntry> moving{stream("auto", "239.69.1.4"), stream("", "239.69.1.5"),
                                               stream("auto", "239.69.1.4"), stream("auto", "239.69.1.6", false),
                                               stream("en7", "239.69.1.7"), stream("auto", "192.0.2.9"),
                                               SavedStreamEntry{std::nullopt, {}}};
    using Routes = std::vector<std::pair<std::string, std::string>>;
    CHECK(autoRoutes(moving, viaVpn) == (Routes{{"239.69.1.4", "utun4"}, {"239.69.1.5", "utun4"}}),
          "each group of an enabled stream without an interface, once");
    for (const char* given : {"", "en9"}) {
        Facts facts = healthy();
        facts.interfaceName = given;
        facts.autoRoutes = autoRoutes(moving, viaVpn);
        CHECK(!hasFailure(diagnose(facts)) &&
                  mentions(diagnose(facts), Finding::Level::Warn, "239.69.1.4 routes via utun4, which looks like a VPN"),
              "a VPN that takes a stream warns, with --interface <" << given << ">");
        facts.groupRoutes = {{"239.69.1.4", "utun4"}, {"239.69.1.7", "utun4"}};
        const auto both = diagnose(facts);
        CHECK(std::count_if(both.begin(), both.end(), [](const Finding& finding) {
                  return finding.text.find("239.69.1.4 routes via") != std::string::npos;
              }) == 1, "and once, also for a group given with --group");
        CHECK(mentions(both, Finding::Level::Warn, "239.69.1.7 routes via utun4, not") == (std::string(given) == "en9"),
              "a group whose stream has an interface keeps its own warning");
        facts.groupRoutes.clear();
        facts.autoRoutes = autoRoutes(moving, resolve);
        CHECK(!mentions(diagnose(facts), Finding::Level::Warn, "routes via"), "another network doesn't");
    }
}

void testDriverState() {
    std::cout << "#576: what status says of the driver, volume and mute" << std::endl;
    DriverState state;
    CHECK(driverProblem(state).empty(), "nothing without an answer from Core Audio");
    state.loaded = false;
    CHECK(driverProblem(state).rfind("not installed", 0) == 0, "got: " << driverProblem(state));
    state.isInstalled = true;
    CHECK(driverProblem(state).rfind("not loaded: run sudo aes67ctl restart", 0) == 0, "got: " << driverProblem(state));
    state.loaded = true;
    state.installedVersion = "0.1.0 build 2";
    CHECK(driverProblem(state).empty(), "nothing if the running version isn't known");
    state.runningVersion = "0.1.0 build 2 (abc1234)";
    CHECK(driverProblem(state).empty(), "nothing if the installed version runs");
    state.runningVersion = "0.1.0 build 2 (abc1234, v0.1.0-alpha.7)";
    CHECK(driverProblem(state).empty(), "nor if it is a release and names its tag (#175)");
    state.runningVersion = "0.1.0 build 20 (abc1234)";
    CHECK(driverProblem(state).rfind("0.1.0 build 20 (abc1234) is running, but 0.1.0 build 2 is installed: ", 0) == 0,
          "got: " << driverProblem(state));
    state.installedVersion.clear();
    CHECK(driverProblem(state).empty(), "nothing if the installed version isn't known");

    const std::string tagged = "0.1.0 build 25 (abc1234, v0.1.0-alpha.7)";
    CHECK(toolProblem("0.1.0 build 25", tagged).empty(), "nothing if aes67ctl has the driver's build");
    CHECK(toolProblem("0.1.0 build 2", tagged).rfind(
              "aes67ctl is " + tagged + ", but the installed driver is 0.1.0 build 2. ", 0) == 0,
          "got: " << toolProblem("0.1.0 build 2", tagged));
    CHECK(toolProblem("", tagged).empty() && toolProblem("0.1.0 build 25", "").empty(),
          "nothing if one of the two isn't known");

    CHECK(receiptVersion("package-id: com.aes67.driver\nversion: 0.1.0.25\nvolume: /\nlocation: \n") == "0.1.0.25",
          "the version is read from the package receipt");
    CHECK(receiptVersion("").empty() && receiptVersion("package-id: version: 1\n").empty(), "and is empty without one");

    CHECK(levelText({}).empty(), "nothing for a direction that isn't silenced");
    CHECK(levelText({true, false}) == "muted" && levelText({false, true}) == "volume 0" &&
              levelText({true, true}) == "muted, volume 0", "muted and volume 0 are named");
}

void testKeepAliveService() {
    std::cout << "#620: doctor names a keepalive service that doesn't run" << std::endl;
    const std::string others = "/sbin/launchd\n/usr/sbin/coreaudiod\n-zsh\n/usr/local/bin/aes67ctl doctor\n";
    CHECK(keepAliveRuns(0, others) == false, "no process of it");
    CHECK(keepAliveRuns(0, others + "/usr/local/bin/aes67ctl keepalive\n") == true, "the service");
    CHECK(keepAliveRuns(0, others + "aes67ctl keepalive  \n") == true, "one run by hand");
    CHECK(keepAliveRuns(0, others + "/Users/x/my build/aes67ctl keepalive") == true, "from a path with a space");
    CHECK(keepAliveRuns(0, others + "/x/not-aes67ctl keepalive\ntail -f /var/log/aes67driver-keepalive.log\n") == false,
          "other commands with such a name don't count");
    CHECK(!keepAliveRuns(1, others).has_value() && !keepAliveRuns(-1, "").has_value(), "unknown if ps fails");
    CHECK(!keepAliveRuns(0, "-zsh\naes67ctl doctor\n").has_value(), "unknown if ps shows only this user's processes");
    CHECK(!keepAliveRuns(0, others + "(aes67ctl)\n").has_value(), "unknown if ps hides the arguments");

    Facts facts = healthy();
    facts.hasEnabledSend = true;
    facts.keepAlive = {true, false, 3600};
    const auto findings = diagnose(facts);
    CHECK(!hasFailure(findings) && mentions(findings, Finding::Level::Warn, "System Settings > General > Login Items"),
          "an installed service that doesn't run warns, and says where to look");
    CHECK(mentions(findings, Finding::Level::Warn, "launchctl print system/com.aes67driver.keepalive") &&
              !mentions(findings, Finding::Level::Warn, "/var/log"),
          "and names no log file, as the service has none (#648)");
    const auto isQuiet = [](const Facts& given) { return !mentions(diagnose(given), Finding::Level::Warn, "keepalive"); };
    Facts noSend = facts;
    noSend.hasEnabledSend = false;
    CHECK(isQuiet(noSend), "nothing without an enabled send stream");
    facts.keepAlive = {false, false, 3600};
    CHECK(isQuiet(facts), "nothing if it isn't installed, as in a build without it");
    facts.keepAlive = {true, true, 3600};
    CHECK(isQuiet(facts), "nothing if it runs");
    facts.keepAlive = {true, std::nullopt, 3600};
    CHECK(isQuiet(facts), "nothing if that isn't known");
    facts.keepAlive = {true, false, 5};
    CHECK(isQuiet(facts), "nothing just after the Mac started or the install");
}

void testCommandLimit() {
    std::cout << "#620: a command that hangs doesn't stop doctor" << std::endl;
    using std::chrono::seconds;
    std::string output;
    CHECK(run({"/bin/sh", "-c", "echo one; exit 3"}, &output) == 3 && output == "one\n", "without a limit: " << output);
    CHECK(run({"/bin/sh", "-c", "echo two"}, &output, seconds(20)) == 0 && output == "two\n", "within it: " << output);
    CHECK(run({"/no/such/command"}, &output, seconds(20)) != 0, "one that isn't there fails");
    const auto start = std::chrono::steady_clock::now();
    CHECK(run({"/bin/sleep", "60"}, &output, std::chrono::milliseconds(200)) == -1 && output.empty(), "one that hangs");
    CHECK(std::chrono::steady_clock::now() - start < seconds(30), "is left after the limit");
}

std::vector<uint8_t> rtp(std::vector<uint8_t> payload, uint8_t firstByte = 0x80) {
    std::vector<uint8_t> packet = {firstByte, 97, 0, 1, 0, 0, 0, 48, 1, 2, 3, 4};
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

void testPacketParsing() {
    std::cout << "RTP payloads and L24 peaks are read" << std::endl;
    const auto packet = rtp({0x00, 0x00, 0x01, 0xFF, 0x00, 0x00, 0x7F, 0xFF, 0xFF});
    const auto [start, end] = rtpPayload(packet);
    CHECK(start == 12 && end == packet.size(), "the payload follows the 12-byte header");
    CHECK(peakL24(packet.data() + start, end - start) == 0x7FFFFF, "the loudest sample is full scale");
    const std::vector<uint8_t> negative = {0x80, 0x00, 0x00};
    CHECK(peakL24(negative.data(), negative.size()) == 0x800000, "negative full scale is read as a magnitude");
    const std::vector<uint8_t> quiet = {0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF};
    CHECK(peakL24(quiet.data(), quiet.size()) == 1, "-1 is a peak of 1");

    auto withCsrc = rtp({0, 0, 0, 0xAA, 0xBB, 0xCC, 0x00, 0x10, 0x00}, 0x81);  // one CSRC
    CHECK(rtpPayload(withCsrc).first == 16, "CSRCs are skipped");
    CHECK(rtpPayload(rtp({}, 0x40)).second == 0, "not version 2: not RTP");
    CHECK(rtpPayload(std::vector<uint8_t>(5, 0x80)).second == 0, "too short: not RTP");
    CHECK(rtpPayload(rtp({1, 2, 3, 0, 0, 3}, 0xA0)) == std::make_pair(size_t{12}, size_t{15}), "padding is left out");
    CHECK(rtpPayload(rtp({1, 2, 3, 0, 0, 0}, 0xA0)).second == 0, "a padding count of 0 is refused, as in the driver");
}

}  // namespace

// #173: status shows the last path delay message next to the last lock change
void testPtpLog() {
    const std::string prefix = " Df coreaudiod[123:4567] [com.aes67driver:driver] PTP: ";
    const std::string waiting = "2026-12-15 10:00:05.123" + prefix + "path delay: being measured, M answers Delay_Req\n";
    const std::string locked = "2026-12-15 10:00:10.123" + prefix + "locked to grandmaster G via M, path delay 62.0 us\n";
    const std::string stopped = "2026-12-15 11:00:00.123" + prefix + "path delay: not measured: M stopped\n";
    const std::string lost = "2026-12-15 12:00:00.123" + prefix + "unlocked (no master); PTP lets go of the clock\n";
    const std::string acquiring = "2026-12-15 12:00:00.123" + prefix + "unlocked (acquiring); PTP lets go of the clock\n";

    PtpLog log = parsePtpLog("Timestamp Ty Process[PID:TID]\n" + waiting + locked);
    CHECK(log.lock == "locked to grandmaster G via M, path delay 62.0 us", "the lock line (" << log.lock << ")");
    CHECK(log.pathDelay == "being measured, M answers Delay_Req, logged 2026-12-15 10:00:05",
          "the path delay line and its time (" << log.pathDelay << ")");
    log = parsePtpLog(waiting + locked + stopped);
    CHECK(log.lock.rfind("locked", 0) == 0 && log.pathDelay == "not measured: M stopped, logged 2026-12-15 11:00:00",
          "the last path delay line wins (" << log.pathDelay << ")");
    CHECK(parsePtpLog(stopped + acquiring).pathDelay.rfind("not measured", 0) == 0, "kept while acquiring");
    log = parsePtpLog(waiting + locked + lost);
    CHECK(log.lock.rfind("unlocked (no master)", 0) == 0 && log.pathDelay.empty(), "gone with the master");
    // #563: the interface went, with the lock and the master on it
    const std::string gone = "2026-12-15 12:00:00.123" + prefix + "unlocked (interface not usable); PTP lets go of the clock\n";
    log = parsePtpLog(waiting + locked + gone);
    CHECK(log.lock == "unlocked (interface not usable); PTP lets go of the clock" && log.pathDelay.empty(),
          "gone with the interface (" << log.lock << ", " << log.pathDelay << ")");
    CHECK(parsePtpLog(gone + locked).lock.rfind("locked", 0) == 0, "until it locks again");
    // The interface is back, and no master is heard on it
    const std::string back = "2026-12-15 12:05:00.123" + prefix + "unlocked since interface 'en7' came back\n";
    CHECK(parsePtpLog(locked + gone + back).lock == "unlocked since interface 'en7' came back",
          "or the interface is back (" << parsePtpLog(locked + gone + back).lock << ")");
    const std::string lockedToOther = "2026-12-15 13:00:00.123" + prefix + "locked to grandmaster G via N, path delay 9.0 us\n";
    CHECK(parsePtpLog(waiting + lockedToOther).pathDelay.empty(), "gone once locked to another master");
    // #380: the Mac became the grandmaster
    const std::string ours = "2026-12-15 13:00:00.123" + prefix +
                             "locked to grandmaster G via this Mac, which is the grandmaster: domain 0 had none\n";
    log = parsePtpLog(waiting + locked + ours);
    CHECK(log.lock.rfind("locked to grandmaster G via this Mac", 0) == 0 && log.pathDelay.empty(),
          "the Mac as the grandmaster: no path delay from before");
    const std::string other = "2026-12-15 13:00:00.123" + prefix + "path delay: being measured, N answers\n";
    CHECK(parsePtpLog(waiting + locked + other).pathDelay.rfind("being measured, N", 0) == 0,
          "a newer line about another master than the lock's is kept");

    // The time from the master isn't confirmed: it is still the one that the driver follows
    const std::string checking = "2026-12-15 13:30:00.123" + prefix +
                                 "unlocked (time not confirmed), following grandmaster G via M, path delay 62.0 us\n";
    log = parsePtpLog(waiting + locked + checking);
    CHECK(log.lock == "unlocked (time not confirmed), following grandmaster G via M, path delay 62.0 us" &&
              log.pathDelay.rfind("being measured, M", 0) == 0,
          "unlocked, with the path delay line of its master (" << log.lock << ", " << log.pathDelay << ")");
    CHECK(parsePtpLog(waiting + "2026-12-15 13:30:00.123" + prefix +
                      "unlocked (time not confirmed), following grandmaster G via N, path delay 9.0 us\n").pathDelay.empty(),
          "gone once it follows another master");
    CHECK(parsePtpLog(checking + locked).lock.rfind("locked", 0) == 0, "until the time is confirmed again");

    // Drivers before that check wrote "not locked"
    const std::string older = "2026-12-15 12:00:00.123" + prefix + "not locked (no master); PTP lets go of the clock\n";
    log = parsePtpLog(waiting + locked + older);
    CHECK(log.lock == "unlocked (no master); PTP lets go of the clock" && log.pathDelay.empty(),
          "an older driver's line reads the same (" << log.lock << ", " << log.pathDelay << ")");

    // #321: another domain has a master and ours has none
    const std::string hint = "2026-12-15 14:00:00.123" + prefix + "no master on domain 0; Announces on domain 1 from grandmaster G\n";
    log = parsePtpLog(waiting + locked + hint);
    CHECK(log.otherDomain == "no master on domain 0; Announces on domain 1 from grandmaster G, logged 2026-12-15 14:00:00",
          "the other domain and the time (" << log.otherDomain << ")");
    CHECK(log.lock.rfind("locked", 0) == 0 && log.pathDelay.empty(), "the lock line stays, the path delay goes");
    CHECK(!parsePtpLog(hint + lost).otherDomain.empty(), "kept when the lock is lost for want of a master");
    CHECK(parsePtpLog(hint + locked).otherDomain.empty(), "gone once locked");
    CHECK(parsePtpLog(hint + gone).otherDomain.empty(), "gone with the interface");
    // #602: but not when this Mac becomes the grandmaster, which is on its own domain
    const std::string butThisMac = "no master on domain 0 but this Mac; Announces on domain 1 from grandmaster G, "
                                   "logged 2026-12-15 14:00:00";
    log = parsePtpLog(hint + ours);
    CHECK(log.otherDomain == butThisMac, "a line from before the Mac took over (" << log.otherDomain << ")");
    const std::string hintAsOurs = "2026-12-15 14:00:00.123" + prefix +
                                   "no master on domain 0 but this Mac; Announces on domain 1 from grandmaster G\n";
    CHECK(parsePtpLog(ours + hintAsOurs).otherDomain == butThisMac && parsePtpLog(hintAsOurs + ours).otherDomain == butThisMac,
          "and one from after it");
    CHECK(parsePtpLog(hint + ours + acquiring).otherDomain.empty() && parsePtpLog(hint + ours + locked).otherDomain.empty(),
          "gone once the Mac follows another master");
    CHECK(parsePtpLog(ours).otherDomain.empty(), "nothing if no other domain was heard");
    for (const bool isGrandmaster : {false, true}) {
        const std::string end = "2026-12-15 15:00:00.123" + prefix + Ptp::describe(std::nullopt, 0, isGrandmaster) + "\n";
        CHECK(parsePtpLog(hint + ours + end).otherDomain.empty() && parsePtpLog(hint + end).otherDomain.empty(),
              "gone when the other domain went quiet");
        CHECK(!parsePtpLog(hint + end + hint).otherDomain.empty(), "and back with the next line");
    }
    CHECK(parsePtpLog(hint + acquiring).otherDomain.empty(), "gone once there is a master to acquire");
    CHECK(parsePtpLog(hint + waiting).otherDomain.empty(), "gone once a path delay is measured");
    // #623: with peerDelay there is no path delay line, and a lock that was held logs nothing new
    const std::string hasMaster = "2026-12-15 15:00:00.123" + prefix + Ptp::describeOwnMaster(0) + "\n";
    log = parsePtpLog(locked + hint + hasMaster);
    CHECK(log.otherDomain.empty() && log.lock.rfind("locked", 0) == 0,
          "gone once the domain has a master again (" << log.otherDomain << ", " << log.lock << ")");
    CHECK(!parsePtpLog(locked + hint + hasMaster + hint).otherDomain.empty(), "and back when that one goes");
    CHECK(parsePtpLog(waiting + locked + lost).otherDomain.empty(), "a lost lock alone is not about another domain");

    // #419: no lock because the grandmaster isn't in expectedGrandmasters
    const std::string ignoring = "2026-12-15 09:00:00.123" + prefix +
                                 "ignoring grandmaster B announced from 192.168.1.66 (priority1 128, clockClass 6): "
                                 "not in expectedGrandmasters\n";
    log = parsePtpLog(ignoring);
    CHECK(log.lock.empty() && log.ignored == "grandmaster B announced from 192.168.1.66 (priority1 128, clockClass 6): "
                                             "not in expectedGrandmasters, logged 2026-12-15 09:00:00",
          "the ignored grandmaster and the time (" << log.ignored << ")");
    CHECK(parsePtpLog(ignoring + locked).ignored.empty() && parsePtpLog(locked + ignoring).ignored.empty(),
          "left out while locked");
    CHECK(parsePtpLog(ignoring + checking).ignored.empty(), "and while the time is checked, as there is a master");
    CHECK(!parsePtpLog(ignoring + locked + lost).ignored.empty(), "back when the lock is lost, as it is logged only once");
    CHECK(parsePtpLog("").lock.empty() && parsePtpLog("").pathDelay.empty(), "nothing logged: nothing");
}

void testPtpLogPredicate() {
    std::cout << "#623: the log command prints every message that parsePtpLog() reads" << std::endl;
    const std::string predicate = ptpLogPredicate();
    const auto isPrinted = [&predicate](const std::string& message) {
        const std::string begins = "composedMessage BEGINSWITH \"";
        for (size_t at = predicate.find(begins); at != std::string::npos; at = predicate.find(begins, at)) {
            at += begins.size();
            const std::string start = predicate.substr(at, predicate.find('"', at) - at);
            if (message.rfind(start, 0) == 0) return true;
        }
        return false;
    };
    using Change = Ptp::SendFailures::Change;
    const std::vector<std::string> messages{
        Ptp::LogLines::kLockedTo,
        Ptp::LogLines::kUnconfirmed,
        Ptp::LogLines::kNoSync,
        Ptp::LogLines::kNoMaster,
        Ptp::LogLines::kAcquiring,
        Ptp::LogLines::kInterfaceNotUsable,
        Ptp::LogLines::kUnlockedSince,
        Ptp::LogLines::kNotLocked,
        Ptp::LogLines::kOff,
        Ptp::LogLines::kServoWindow,
        Ptp::LogLines::kCannotStart,
        "PTP: path delay: being measured, M answers Delay_Req",
        "PTP: ignoring grandmaster B announced from 192.168.1.66",
        "PTP: " + describe(Change::Fails, "en9", "No route to host"),
        "PTP: " + describe(Change::WorksAgain, "en9", ""),
        "PTP: " + Ptp::describe(Ptp::OtherDomain{}, 0),
        "PTP: " + Ptp::describe(std::nullopt, 0),
        "PTP: " + Ptp::describeOwnMaster(0),
    };
    for (const auto& message : messages) CHECK(isPrinted(message), "left out: " << message);
    CHECK(!isPrinted("PTP: peer delay: being measured, M at 192.168.1.66 answers Pdelay_Req"), "others are left out");
}

// #641: with the driver's own words. The other tests have them as text, as
// the log of an installed driver of another version does
void testDriverLogLines() {
    std::cout << "#641: status and sdp know the words that the driver logs" << std::endl;
    namespace LogLines = Ptp::LogLines;
    const std::string prefix = "2026-12-15 12:00:00.123 Df coreaudiod[1:2] [com.aes67driver:driver] ";
    const std::string locked = prefix + LogLines::kLockedTo + " G via M, path delay 62.0 us\n";
    const std::string ours = prefix + LogLines::kLockedTo + " G" + LogLines::kViaThisMac +
                             ", which is the grandmaster\n";
    const auto isLocked = [](const std::string& log) {
        DriverNow driver;
        readClockLog(log, driver);
        return driver.isLocked;
    };
    CHECK(followedGrandmaster(parsePtpLog(locked).lock) == "G" && isLocked(locked) == true, "a lock");
    const std::string checked = prefix + LogLines::kUnconfirmed + LogLines::kFollowing + "G via M, path delay 62.0 us\n";
    const std::string held = prefix + LogLines::kNoSync + LogLines::kFollowing + "G\n";
    for (const std::string& line : {checked, held}) {
        DriverNow driver;
        readClockLog(locked + line, driver);
        CHECK(followedGrandmaster(parsePtpLog(locked + line).lock) == "G" && driver.isLocked == false && driver.isFollowing,
              "follows it, but isn't locked: " << line);
        readClockLog(locked, driver);
        CHECK(driver.isLocked == true && driver.isFollowing, "locked again");
        for (const char* words : {LogLines::kNoMaster, LogLines::kNotLocked, LogLines::kServoWindow}) {
            readClockLog(line + prefix + words + "\n", driver);
            CHECK(driver.isLocked == false && !driver.isFollowing, "and follows none after: " << words);
        }
    }
    CHECK(!isOwnGrandmaster(parsePtpLog(locked).lock) && isOwnGrandmaster(parsePtpLog(ours).lock), "this Mac's own");
    for (const char* words : {LogLines::kNoMaster, LogLines::kAcquiring, LogLines::kInterfaceNotUsable,
                              LogLines::kUnlockedSince}) {
        const std::string lost = locked + prefix + words + "\n";
        CHECK(LogLines::kPrefix + parsePtpLog(lost).lock == words && isLocked(lost) == false, "no lock: " << words);
    }
    for (const char* words : {LogLines::kOff, LogLines::kServoWindow}) {
        const std::string start = prefix + words + "\n";
        CHECK(parsePtpLog(start).hasStart && isLocked(start) == false, "the driver's start: " << words);
    }
    const PtpLog failed = parsePtpLog(prefix + LogLines::kCannotStart + " 'en9', retrying: no such interface\n");
    CHECK(failed.cannotStart == "last failed on 'en9': no such interface, logged 2026-12-15 12:00:00",
          "a failed start: " << failed.cannotStart);
}

void testLockText() {
    std::cout << "#515: status says why there is no PTP lock" << std::endl;
    const ClockSourceSetting stream{ClockSourceSetting::Kind::Stream, "239.69.1.1:5004"};
    const ClockSourceSetting mac{ClockSourceSetting::Kind::Mac, {}};
    PtpLog log;
    CHECK(lockText(log, {}) == "no lock since coreaudiod started", "none logged, and PTP can run");
    CHECK(lockText(log, mac) == "off: \"clockSource\" in streams.json is \"mac\"", "got: " << lockText(log, mac));
    CHECK(lockText(log, stream) == "off: \"clockSource\" in streams.json is \"239.69.1.1:5004\"",
          "got: " << lockText(log, stream));
    log = ptpLogFrom(77, "");
    CHECK(lockText(log, {}).rfind("lock unknown: can't read the log", 0) == 0, "got: " << lockText(log, {}));
    CHECK(lockText(log, mac).rfind("off: ", 0) == 0, "PTP that is off has no lock to know");
    log = ptpLogFrom(0, "Timestamp               Ty Process[PID:TID]\n");
    CHECK(lockText(log, {}) == "no lock since coreaudiod started", "a log without PTP lines was read");
    log.lock = "locked to grandmaster G via M";
    CHECK(lockText(log, mac) == log.lock, "a lock is shown: the driver runs with the file from before");

    // #576: ptp.json keeps PTP off, or names an interface that is gone
    const auto resolve = [](const std::string& setting, const std::string&) -> std::string {
        return setting == "en1" ? setting : "";
    };
    const auto textFor = [&](const PtpFile& file) { return lockText({}, {}, ptpFileProblem(file, resolve)); };
    PtpFile file;
    CHECK(textFor(file) == "no lock since coreaudiod started", "a file that can't be read as this user says nothing");
    file.state = PtpFile::State::None;
    CHECK(textFor(file) == "no lock since coreaudiod started; no ptp.json now", "got: " << textFor(file));
    CHECK(lockText(log, {}, ptpFileProblem(file, resolve)) == log.lock, "a lock counts more than the file");
    const std::string unread = lockText(ptpLogFrom(77, ""), {}, ptpFileProblem(file, resolve));
    CHECK(unread.rfind("lock unknown: ", 0) == 0 && unread.find("; no ptp.json now") != std::string::npos,
          "the file doesn't show that there is no lock: " << unread);
    CHECK(lockText({}, mac, ptpFileProblem(file, resolve)).rfind("off: \"clockSource\"", 0) == 0, "clockSource first");
    file.state = PtpFile::State::Unusable;
    CHECK(textFor(file).rfind("no lock since coreaudiod started; ptp.json can't be used now", 0) == 0,
          "got: " << textFor(file));
    file.state = PtpFile::State::Read;
    file.settings.networkInterface = "en9";
    CHECK(textFor(file) == "no lock since coreaudiod started; ptp.json now leaves PTP off", "got: " << textFor(file));
    file.settings.enabled = true;
    CHECK(textFor(file) == "no lock since coreaudiod started; interface en9 in ptp.json not found",
          "got: " << textFor(file));
    for (const char* setting : {"en1", "", "auto"}) {
        file.settings.networkInterface = setting;
        CHECK(textFor(file) == "no lock since coreaudiod started", "'" << setting << "' got: " << textFor(file));
    }

    const std::string failed = "2026-12-15 12:00:00.123 Df coreaudiod[1:2] [com.aes67driver:driver] "
                               "PTP: cannot start on 'en9', retrying: no such interface\n";
    log = parsePtpLog(failed);
    CHECK(log.cannotStart == "last failed on 'en9': no such interface, logged 2026-12-15 12:00:00",
          "a failed start is kept: " << log.cannotStart);
    CHECK(parsePtpLog(failed + "2026-12-15 12:01:00.123 Df x PTP: locked to grandmaster G via M\n").cannotStart.empty(),
          "until a later line shows that it started");
    // The driver logs this when a start works after one that failed
    const std::string delay = "2026-12-15 11:00:00.123 Df x PTP: path delay: being measured, M answers Delay_Req\n";
    log = parsePtpLog(delay + failed + "2026-12-15 12:01:00.123 Df x PTP: unlocked since PTP started on 'en9'\n");
    CHECK(log.cannotStart.empty() && log.pathDelay.empty() &&
              lockText(log, {}) == "unlocked since PTP started on 'en9'",
          "or that it started without a master: " << lockText(log, {}) << ", " << log.cannotStart << log.pathDelay);
}

// #613: macOS drops old lines, so after weeks the log may not say whether PTP is locked
void testLostLockLine() {
    std::cout << "#613: status says that the lock is unknown when the log can't tell" << std::endl;
    using std::chrono::hours;
    using std::chrono::seconds;
    const std::string prefix = "2026-12-15 10:00:00.123 Df coreaudiod[1:2] [com.aes67driver:driver] PTP: ";
    const std::string started = prefix + "servo window 64 s, lock threshold 100000 ns, holdover limit 60 s\n";
    const std::string delay = prefix + "path delay: being measured, M answers Delay_Req\n";
    const std::string locked = prefix + "locked to grandmaster G via M, path delay 62.0 us\n";
    const std::string lost = prefix + "unlocked (no master); PTP lets go of the clock\n";
    const std::string none = "no lock since coreaudiod started";
    const std::string unknown = "lock unknown: the log no longer has the driver's start or a lock";
    const auto textFor = [](const std::string& lines, seconds sinceStart, const std::string& fileProblem = "") {
        return lockText(ptpLogFrom(0, lines, sinceStart), {}, fileProblem);
    };
    CHECK(textFor("", hours(500)) == unknown, "got: " << textFor("", hours(500)));
    CHECK(textFor(delay, hours(500)) == unknown, "other lines don't say it either");
    CHECK(textFor("", seconds(-1)) == unknown, "the clock was set back, so the search can miss the lines");
    CHECK(textFor("", seconds(0)) == none && textFor("", seconds(60)) == none, "a driver that has just started");
    CHECK(textFor(started, hours(500)) == none && textFor(started + delay, hours(500)) == none,
          "the log goes back to the start: there was no lock");
    CHECK(textFor(prefix + "off (no ptp.json)\n", hours(500)) == none, "PTP was off from the start");
    CHECK(textFor("", hours(500), "no ptp.json now") == none + "; no ptp.json now", "nor can there be one now");
    CHECK(textFor(locked, hours(500)).rfind("locked to", 0) == 0 && textFor(lost, hours(500)).rfind("unlocked", 0) == 0,
          "a line about the lock counts");
    CHECK(lockText(ptpLogFrom(0, "", hours(500)), {ClockSourceSetting::Kind::Mac, {}}).rfind("off: ", 0) == 0,
          "as does clockSource");
    CHECK(!ptpLogFrom(77, "", hours(500)).isCutOff, "a log that can't be read has its own text");

    // The driver's start can be logged after its first failure
    const std::string failed = prefix + "cannot start on 'en9', retrying: no such interface\n";
    CHECK(parsePtpLog(failed + started).cannotStart == parsePtpLog(failed).cannotStart &&
              !parsePtpLog(failed).cannotStart.empty(),
          "the start line doesn't hide a failed start");

    const std::string start = "2026-12-15 10:00:00";
    std::tm local{};
    local.tm_year = 126;
    local.tm_mon = 11;
    local.tm_mday = 15;
    local.tm_hour = 10;
    local.tm_isdst = -1;
    const std::time_t time = std::mktime(&local);
    CHECK(timeSince(start, time + 90) == seconds(90) && timeSince(start, time - 5) == seconds(-5), "the time since");
    CHECK(timeSince("", time) == seconds(0), "none is known");
}

// #613: the driver logs its lock again once a day, with the same texts
void testRepeatedLockLines() {
    std::cout << "#613: a lock that is logged again changes nothing that status shows" << std::endl;
    const std::string prefix = " Df coreaudiod[1:2] [com.aes67driver:driver] PTP: ";
    const std::string first = "2026-12-15 10:00:00.123" + prefix;
    const std::string later = "2026-12-16 10:00:00.123" + prefix;
    const std::string viaM = "locked to grandmaster G via M, path delay 62.0 us, rate +1.00 ppm\n";
    const std::string ours = "locked to grandmaster G via this Mac, which is the grandmaster: domain 0 had none\n";
    const auto isSame = [](const PtpLog& a, const PtpLog& b) {
        return a.lock == b.lock && a.pathDelay == b.pathDelay && a.otherDomain == b.otherDomain &&
               a.ignored == b.ignored && a.cannotStart == b.cannotStart && a.sendFailure == b.sendFailure;
    };
    const std::string following = first + "path delay: being measured, M answers Delay_Req\n" + first + viaM +
                                  first + "ignoring grandmaster H\n";
    CHECK(isSame(parsePtpLog(following), parsePtpLog(following + later + viaM)), "while it follows a master");
    const std::string own = first + "no master on domain 0; Announces on domain 1 from N\n" + first + ours + first +
                            "sending as the grandmaster fails on 'en9' (No route to host), still trying\n";
    const PtpLog log = parsePtpLog(own);
    CHECK(!log.otherDomain.empty() && !log.sendFailure.empty(), "as the grandmaster both rows are there");
    CHECK(isSame(log, parsePtpLog(own + later + ours)), "and stay");
}

void testFailedSends() {
    std::cout << "#602: this Mac is the grandmaster and can't send" << std::endl;
    using Change = Ptp::SendFailures::Change;
    const std::string prefix = "2026-12-15 12:00:00.123 Df coreaudiod[123:4567] [com.aes67driver:driver] PTP: ";
    const std::string ours = prefix + "locked to grandmaster G via this Mac, which is the grandmaster: domain 0 had none\n";
    const std::string fails = prefix + describe(Change::Fails, "en9", "No route to host") + "\n";
    const std::string works = prefix + describe(Change::WorksAgain, "en9", "") + "\n";
    const PtpLog log = parsePtpLog(ours + fails);
    CHECK(log.sendFailure == "as the grandmaster fails on 'en9' (No route to host), still trying, logged 2026-12-15 12:00:00",
          "the reason and the time (" << log.sendFailure << ")");
    CHECK(isOwnGrandmaster(log.lock), "beside the lock line");
    CHECK(!parsePtpLog(fails + ours).sendFailure.empty(), "in either order");
    CHECK(parsePtpLog(ours + fails + works).sendFailure.empty(), "gone when it is over");
    CHECK(!parsePtpLog(ours + fails + works + fails).sendFailure.empty(), "and back with the next failure");
    for (const std::string other : {"locked to grandmaster H via M, path delay 62.0 us", "unlocked (acquiring)",
                                    "unlocked (interface not usable); PTP lets go of the clock"}) {
        CHECK(parsePtpLog(ours + fails + prefix + other + "\n").sendFailure.empty(), "gone with the role: " << other);
    }
    // An older driver never logged the end, so its line says nothing about now
    CHECK(parsePtpLog(ours + prefix + "cannot send as the grandmaster on 'en9' (No route to host), still trying\n")
              .sendFailure.empty(),
          "not from an older driver's line");
}

void testGrandmasterText() {
    std::cout << "#591: setup says when this Mac may become the grandmaster, and how to stop that" << std::endl;
    Ptp::Settings settings;
    settings.enabled = true;
    settings.networkInterface = "en9";
    settings.domain = 5;
    Args given;
    given.flags.insert("--ptp-grandmaster");
    CHECK(grandmasterText(settings, {}, {}).empty(), "nothing while it is off");
    settings.grandmaster = true;
    const std::string on = grandmasterText(settings, given, {});
    CHECK(on.rfind("\"grandmaster\" is on in ptp.json", 0) == 0 && on.find("if domain 5 has none") != std::string::npos &&
              on.find("No other device has been tried") != std::string::npos &&
              on.find("restart of Core Audio") != std::string::npos && on.find("time doesn't jump") != std::string::npos &&
              on.find("while this Mac sleeps") != std::string::npos &&
              on.find("sudo aes67ctl setup --interface en9 --no-ptp-grandmaster") != std::string::npos,
          "got: " << on);
    CHECK(grandmasterText(settings, {}, {}).rfind("\"grandmaster\" is still on", 0) == 0,
          "a later setup without the option says that it stays on");
    const std::string off = grandmasterText(settings, given, {ClockSourceSetting::Kind::Mac, {}});
    CHECK(off.find("but PTP is off: \"clockSource\"") != std::string::npos && off.find("becomes") == std::string::npos,
          "no promise when clockSource keeps PTP off: " << off);
}

void testNoLockAdvice() {
    std::cout << "#591: what setup says when the wait ends without a PTP lock" << std::endl;
    Ptp::Settings settings;
    settings.enabled = true;
    settings.networkInterface = "en9";
    const std::string prefix = "2026-12-15 10:00:05.123 Df coreaudiod[123:4567] [com.aes67driver:driver] PTP: ";
    const std::string kFile = "/tmp/dir/ptp.json";
    const auto advice = [&](const std::string& lines) {
        std::string joined;
        for (const auto& line : noLockAdvice(parsePtpLog(lines), settings, kFile, "")) {
            joined += (joined.empty() ? "" : "\n") + line;
        }
        return joined;
    };
    const auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
    const std::string noMaster = "the driver's log names no PTP master. There may be none on domain 0, or its packets "
                                 "may not all reach this Mac. ";
    const std::string takeOver = "sudo aes67ctl setup --interface en9 --ptp-grandmaster";

    std::string text = advice("");
    CHECK(has(text, noMaster) && has(text, takeOver) && has(text, "Streams run without PTP") &&
              has(text, "No other device has been tried") && has(text, "restart of Core Audio") &&
              has(text, "while this Mac sleeps"),
          "no master, or one whose Syncs don't arrive, as that leaves no line either: " << text);
    CHECK(has(text, "try this Mac: " + takeOver + "\n"), "the command comes right after it and ends its line: " << text);
    CHECK(text.find("in one of your devices") < text.find("try this Mac"), "a device comes first, this Mac last: " << text);
    CHECK(advice(prefix + "unlocked (no master); PTP lets go of the clock\n") == text, "the same for one that went");

    const std::string delay = prefix + "path delay: M has not answered any of 4 Delay_Req\n";
    text = advice(delay);
    CHECK(has(text, "has heard a PTP master") && !has(text, noMaster) && !has(text, takeOver), "not locked yet: " << text);
    CHECK(advice(prefix + "unlocked (acquiring); PTP lets go of the clock\n") == text, "also after a lost lock");

    const std::string other = prefix + "no master on domain 0; Announces on domain 12 from grandmaster G, and on 2 more domains\n";
    text = advice(other);
    CHECK(text == "to use the master on domain 12: sudo aes67ctl setup --interface en9 --ptp-domain 12",
          "another domain: " << text);
    settings.unicastDelayRequests = true;
    CHECK(advice(other) == text + " --ptp-hybrid", "setup would turn hybrid off without it");
    settings.unicastDelayRequests = false;

    const std::string ignoring = prefix + "ignoring grandmaster B announced from 192.0.2.66 (priority1 128, clockClass 6): "
                                          "not in expectedGrandmasters\n";
    text = advice(ignoring);
    CHECK(has(text, "\"expectedGrandmasters\" in " + kFile) && has(text, "sudo aes67ctl restart") && !has(text, takeOver) &&
              !has(text, "192.0.2.66"),
          "an ignored one, without what the ignored row shows: " << text);
    CHECK(has(advice(ignoring + other), "\"expectedGrandmasters\"") && has(advice(ignoring + other), "--ptp-domain 12"),
          "both");

    text = advice(prefix + "no master on domain 0; Announces on domain 200 from grandmaster G\n");
    CHECK(has(text, "0 to 127") && !has(text, "aes67ctl setup"), "no command for a domain that setup refuses: " << text);

    const std::string failed = prefix + "cannot start on 'en9', retrying: port 319: Address already in use\n";
    for (const bool isGrandmaster : {false, true}) {
        settings.grandmaster = isGrandmaster;
        CHECK(advice(failed).empty(), "PTP can't start: status shows the reason: " << advice(failed));
        CHECK(noLockAdvice(parsePtpLog(""), settings, kFile, "interface en9 in ptp.json not found").empty(),
              "nor when the interface isn't found, which status shows too");
        CHECK(has(advice(failed + delay), "has heard a PTP master"), "until a later line shows that it runs");

        settings.peerDelay = true;
        text = advice("");
        CHECK(has(text, "\"peerDelay\"") && !has(text, "names no PTP master") && !has(text, takeOver),
              "peerDelay: the log can't tell: " << text);
        CHECK(has(advice(other), "--ptp-domain 12"), "but another domain is still named");
        settings.peerDelay = false;
    }

    settings.grandmaster = true;
    text = advice("");
    CHECK(has(text, noMaster) && has(text, "after at least 20 s without one, or 6 s if") && !has(text, takeOver),
          "the option is on already, and a master may still be there: " << text);
    const std::string ours = prefix + "locked to grandmaster G via this Mac, which is the grandmaster: domain 0 had none\n";
    CHECK(advice(ours).empty(), "nothing once this Mac is the grandmaster: status shows it");
    CHECK(advice(other + ours) == "to use the master on domain 12: sudo aes67ctl setup --interface en9 --ptp-domain 12",
          "but the master on another domain is still named (#602): " << advice(other + ours));
    settings.grandmaster = false;
    CHECK(advice(prefix + "locked to grandmaster G via M, path delay 62.0 us\n").empty(), "nor once locked");
    CHECK(advice(prefix + "unlocked (no Sync now), following grandmaster G\n").empty(), "nor when its Syncs stop then");

    // Setup waited the whole time then, and the lock row alone doesn't say why
    const auto unconfirmed = [&](const std::string& pathDelay) {
        return prefix + "unlocked (time not confirmed), following grandmaster G via M, path delay " + pathDelay + " us\n";
    };
    const std::string waited = "PTP's time wasn't confirmed within 30 seconds, most likely because ";
    const std::string noAnswer = waited + "the driver gets no answer that it can use from the master to its Delay_Req";
    const std::string tooSoon =
        waited + "the packets haven't fitted it for long enough, so run aes67ctl status again in a minute";
    CHECK(advice(delay + unconfirmed("0.0")) == noAnswer, "a master that never answers: " << advice(delay + unconfirmed("0.0")));
    CHECK(advice(unconfirmed("0.0")) == noAnswer, "also without a line about the path delay");
    const std::string measured = prefix + "path delay: being measured, M answers Delay_Req\n";
    CHECK(advice(measured + unconfirmed("62.0")) == tooSoon, "one that does: " << advice(measured + unconfirmed("62.0")));
    settings.peerDelay = true;
    CHECK(advice(unconfirmed("0.0")) == waited + "the device at the other end of the cable doesn't answer the driver's Pdelay_Req",
          "peerDelay, and nothing answers: " << advice(unconfirmed("0.0")));
    // The driver goes on with the last delay when the link isn't answered any more
    CHECK(advice(unconfirmed("0.4")) ==
              waited + "the packets haven't fitted it for long enough, or the device at the other end of the cable no "
                       "longer answers the driver's Pdelay_Req. Run aes67ctl status again in a minute",
          "peerDelay, and the link was measured, maybe a while ago: " << advice(unconfirmed("0.4")));
    settings.peerDelay = false;
    CHECK(advice(prefix + "unlocked (interface not usable); PTP lets go of the clock\n").empty(),
          "nor without the interface, where no master can be heard");
    CHECK(noLockAdvice(ptpLogFrom(77, ""), settings, kFile, "").empty(), "nor if the log can't be read");
    for (const std::string& now : {unconfirmed("62.0"), prefix + "unlocked (no master)\n", std::string()}) {
        CHECK(noLockAdvice(parsePtpLog(now), settings, kFile, "", true).empty(),
              "nor if it was locked before the wait was over and isn't now: " << now);
    }
    CHECK(!noLockAdvice(parsePtpLog(other + ours), settings, kFile, "", true).empty(),
          "but while this Mac is the grandmaster, the master on another domain is still named (#602)");
}

DiscoveredSession discovered(const std::string& name, const std::string& group, uint32_t rate, double ptime) {
    DiscoveredSession session;
    session.sdp.sessionName = name;
    session.sdp.connectionAddress = group;
    session.sdp.port = 5004;
    session.sdp.numChannels = 8;
    session.sdp.encoding = "L24";
    session.sdp.sampleRate = rate;
    session.sdp.ptime = ptime;
    session.sourceAddress = "10.46.70.20";
    return session;
}

void testBrowseLines() {
    std::cout << "#376: browse lines and finding a session by name" << std::endl;
    CHECK(sessionLine(discovered("Stage Box 1-8", "239.69.12.1", 48000, 1)) ==
              "239.69.12.1:5004  8 ch  L24  48 kHz  1 ms  10.46.70.20  Stage Box 1-8",
          "a line like list's: " << sessionLine(discovered("Stage Box 1-8", "239.69.12.1", 48000, 1)));
    CHECK(sessionLine(discovered("A", "239.69.12.1", 44100, 0.125)).find("44.1 kHz  0.125 ms") != std::string::npos,
          "fractional rates and packet times");
    CHECK(sessionLine(discovered("Evil\x1b[2J", "239.69.12.1", 48000, 1)).find('\x1b') == std::string::npos,
          "a name from the network can't send escape codes to the terminal");

    const std::vector<DiscoveredSession> sessions = {discovered("Desk", "239.69.1.1", 48000, 1),
                                                     discovered("Desk", "239.69.1.2", 48000, 1),
                                                     discovered("Stage", "239.69.1.3", 48000, 1)};
    CHECK(sessionsNamed(sessions, "Stage").size() == 1, "one stream by its name");
    CHECK(sessionsNamed(sessions, "Desk").size() == 2, "two streams that share a name");
    CHECK(sessionsNamed(sessions, "Desk", "239.69.1.2").size() == 1, "told apart by group");
    CHECK(sessionsNamed(sessions, "desk").empty(), "names match exactly");
}

// #383: what browse says would stop a stream from playing here

constexpr const char* kOurMaster = "00-1D-C1-FF-FE-12-34-56";

SavedStreamEntry savedReceive(const std::string& group, uint16_t channels, uint16_t firstInput, uint32_t rate = 48000) {
    Setup::StreamRequest request;
    request.direction = Setup::Direction::Receive;
    request.group = group;
    request.channels = channels;
    request.firstDeviceChannel = firstInput;
    request.networkInterface = "en9";
    std::string error;
    auto config = Setup::buildStream(request, "192.0.2.10", &error);
    CHECK(config.has_value(), "the saved stream is built: " << error);
    if (!config) return {};
    config->sdp.sampleRate = rate;
    return {config, StreamConfigManager::configToJSON(*config)};
}

/// Every input used except the last `free`
std::vector<SavedStreamEntry> inputsLeft(uint16_t free) {
    std::vector<SavedStreamEntry> entries;
    const auto used = static_cast<uint16_t>(StreamChannelMapper::kMaxDeviceChannels - free);
    for (uint16_t first = 0; first < used; first += 8) {
        const uint16_t channels = std::min<uint16_t>(8, used - first);
        entries.push_back(savedReceive("239.69.2." + std::to_string(first / 8 + 1), channels, first));
    }
    return entries;
}

ThisMac lockedMac() {
    ThisMac mac;
    mac.networkInterface = "en9";
    mac.ptp = PtpHere{true, 0, kOurMaster};
    mac.streams.emplace();
    return mac;
}

SDPSession onOurClock() {
    SDPSession sdp = discovered("Stage", "239.69.12.1", 48000, 1).sdp;
    sdp.ptpMasterMAC = kOurMaster;
    sdp.ptpDomain = 0;
    return sdp;
}

ProbeResult arriving(const SDPSession&) { return {true, 1000, std::nullopt}; }

/// The only problem, or all of them joined: a test for one thing fails if another shows up
std::string problemsOf(const SDPSession& sdp, const ThisMac& mac, const PacketCounter& count = arriving) {
    std::string all;
    for (const auto& problem : playProblems(sdp, mac, count)) all += (all.empty() ? "" : " | ") + problem;
    return all;
}

void testPlayCheckPtp() {
    std::cout << "#383: a stream's PTP clock against the one followed here" << std::endl;
    const auto check = [](const SDPSession& sdp, const ThisMac& mac, const std::string& expected) {
        const std::string got = problemsOf(sdp, mac);
        CHECK(got == expected, "expected <" << expected << ">, got <" << got << ">");
    };
    const std::string follows = std::string("PTP: it follows ") + kOurMaster + " domain ";
    check(onOurClock(), lockedMac(), "");

    SDPSession other = onOurClock();
    other.ptpDomain = 1;
    check(other, lockedMac(), follows + "1, and this Mac follows " + kOurMaster + " domain 0");
    other = onOurClock();
    other.ptpMasterMAC = "00-1D-C1-FF-FE-AA-AA-AA";
    check(other, lockedMac(),
          std::string("PTP: it follows 00-1D-C1-FF-FE-AA-AA-AA domain 0, and this Mac follows ") + kOurMaster + " domain 0");
    other.otherRefClocks = {std::string("ptp=IEEE1588-2008:") + kOurMaster + ":0"};
    check(other, lockedMac(), "");  // equivalent clocks, and one is ours

    ThisMac mac = lockedMac();
    mac.ptp->grandmaster.clear();
    check(onOurClock(), mac, follows + "0, and this Mac has no PTP lock on domain 0");
    mac.ptp->lockKnown = false;
    check(onOurClock(), mac, follows + "0, and the lock of this Mac is unknown: can't read the log");
    // #613: the log no longer goes back to the lock
    readLock(ptpLogFrom(0, "", std::chrono::hours(500)), *mac.ptp);
    check(onOurClock(), mac, follows + "0, and the lock of this Mac is unknown: the log no longer has it");
    readLock(ptpLogFrom(0, ""), *mac.ptp);
    check(onOurClock(), mac, follows + "0, and this Mac has no PTP lock on domain 0");
    readLock(ptpLogFrom(77, ""), *mac.ptp);
    check(onOurClock(), mac, follows + "0, and the lock of this Mac is unknown: can't read the log");
    mac.ptp->enabled = false;
    check(onOurClock(), mac, follows + "0, and PTP is off here");
    mac.ptp->clockSource = {ClockSourceSetting::Kind::Mac, {}};
    check(onOurClock(), mac, follows + "0, and PTP here is off: \"clockSource\" in streams.json is \"mac\"");
    mac.ptp->clockSource = {ClockSourceSetting::Kind::Stream, "239.69.12.1:5004"};
    check(onOurClock(), mac, "");  // the device follows this stream
    mac.ptp.reset();
    check(onOurClock(), mac, "PTP: not checked, ptp.json can't be read");

    mac = lockedMac();
    mac.ptp->enabled = false;
    check(discovered("Stage", "239.69.12.1", 48000, 1).sdp, mac, "");  // it names no clock
    SDPSession own = discovered("Stage", "239.69.12.1", 48000, 1).sdp;
    own.ptpDomain = -1;
    own.otherRefClocks = {"localmac=00-1D-C1-12-34-56"};
    check(own, lockedMac(), "PTP: its clock (localmac=00-1D-C1-12-34-56) can't be checked");

    // #637: without a lock the device follows the stream, so nothing is wrong
    const std::string unchecked = "PTP: its clock (localmac=00-1D-C1-12-34-56) can't be checked";
    mac = lockedMac();
    mac.ptp->enabled = false;
    check(own, mac, "");
    mac.ptp->enabled = true;
    readLock(ptpLogFrom(0, ""), *mac.ptp);
    check(own, mac, "");
    readLock(ptpLogFrom(77, ""), *mac.ptp);
    check(own, mac, unchecked);  // there may be a lock
    readLock(ptpLogFrom(0, "", std::chrono::hours(500)), *mac.ptp);
    check(own, mac, unchecked);
    mac.ptp->enabled = false;
    for (const auto kind : {ClockSourceSetting::Kind::Ptp, ClockSourceSetting::Kind::Mac}) {
        mac.ptp->clockSource = {kind, {}};
        check(own, mac, unchecked);  // the device follows no stream
    }
    mac.ptp->clockSource = {ClockSourceSetting::Kind::Stream, "239.69.12.2:5004"};
    check(own, mac, unchecked);
    mac.ptp->clockSource.stream = "239.69.12.1:5004";
    check(own, mac, "");
    mac.ptp->clockSource = {};
    mac.streams = std::vector<SavedStreamEntry>{savedReceive("239.69.2.1", 2, 0)};
    check(own, mac, unchecked);  // it may follow the other stream
    mac.streams->front().config->sdp.otherRefClocks = own.otherRefClocks;
    check(own, mac, "");  // which is on the same clock
    mac.streams->front().config->sdp.otherRefClocks.clear();
    mac.streams->front().config->enabled = false;
    check(own, mac, "");
    own.otherRefClocks = {"ntp=192.0.2.1"};
    check(own, mac, "PTP: its clock (ntp=192.0.2.1) can't be checked");

    CHECK(followedGrandmaster(std::string("locked to grandmaster ") + kOurMaster + " via M, path delay 62.0 us") == kOurMaster,
          "the grandmaster is read from the lock line");
    CHECK(followedGrandmaster("unlocked (no master); PTP lets go of the clock").empty() && followedGrandmaster("").empty(),
          "and is empty without a lock");
}

void testPlayCheckFormat() {
    std::cout << "#383: a format, rate or packet time the driver can't take" << std::endl;
    size_t counted = 0;
    const auto refused = [&counted](const SDPSession& sdp, const ThisMac& mac, const std::string& expected) {
        const std::string got = problemsOf(sdp, mac, [&counted](const SDPSession& announced) {
            ++counted;
            return arriving(announced);
        });
        CHECK(got.find(expected) != std::string::npos, "expected <" << expected << ">, got <" << got << ">");
    };
    SDPSession sdp = onOurClock();
    sdp.encoding = "AM824";
    refused(sdp, lockedMac(), "Unsupported encoding: AM824");
    sdp = onOurClock();
    sdp.ptime = 20;
    refused(sdp, lockedMac(), "Packet time (ptime)");
    sdp = onOurClock();
    sdp.numChannels = 64;
    refused(sdp, lockedMac(), "64 channels don't fit in one packet");
    sdp = onOurClock();
    sdp.connectionAddress = "10.46.70.20";
    refused(sdp, lockedMac(), "not IPv4 multicast");
    sdp = onOurClock();
    sdp.sampleRate = 32000;
    refused(sdp, lockedMac(), "the device can't run at 32 kHz");

    sdp = onOurClock();
    sdp.sampleRate = 96000;
    sdp.numChannels = 2;
    CHECK(problemsOf(sdp, lockedMac()).empty(), "96 kHz plays when nothing else sets the rate");
    ThisMac mac = lockedMac();
    mac.streams = std::vector<SavedStreamEntry>{savedReceive("239.69.2.1", 2, 0)};
    refused(sdp, mac, "it is 96 kHz, and the streams already set up here run the device at 48 kHz");
    mac.streams->front().config->enabled = false;
    CHECK(problemsOf(sdp, mac).empty(), "a disabled stream doesn't set the rate");
    mac.streams = std::vector<SavedStreamEntry>{savedReceive(sdp.connectionAddress, 2, 0)};
    CHECK(problemsOf(sdp, mac).empty(), "nor does the entry it would replace");
    CHECK(counted == 0, "a stream the driver can't take is not joined");
}

void testPlayCheckInputsAndPackets() {
    std::cout << "#383: free inputs and arriving packets" << std::endl;
    ThisMac mac = lockedMac();
    mac.streams = inputsLeft(8);
    CHECK(problemsOf(onOurClock(), mac).empty(), "8 channels fit in the last 8 inputs");
    mac.streams = inputsLeft(7);
    CHECK(problemsOf(onOurClock(), mac) == "no 8 free device inputs in a row", "7 are not enough, got: " << problemsOf(onOurClock(), mac));
    mac.streams.reset();
    CHECK(problemsOf(onOurClock(), mac) == "free inputs: not checked, streams.json can't be read", "an unreadable file is said");

    std::string joined;
    const auto silent = [&joined](const SDPSession& sdp) {
        joined = sdp.connectionAddress + ":" + std::to_string(sdp.port);
        return ProbeResult{true, 0, std::nullopt};
    };
    CHECK(problemsOf(onOurClock(), lockedMac(), silent).rfind("no packets in 1 s", 0) == 0, "no packets");
    CHECK(joined == "239.69.12.1:5004", "counted on the stream's own group and port: " << joined);
    CHECK(problemsOf(onOurClock(), lockedMac(), [](const SDPSession&) { return ProbeResult{}; })
                  .rfind("can't listen on its group", 0) == 0, "a failed join is not called silence");

    CHECK(playText({}) == "    will play here\n", "nothing in the way");
    CHECK(playText({"a", "b"}) == "    a\n    b\n", "one line for each problem");
}

// #107: the driver drops packets that aren't from the stream's source address
void testOtherSender() {
    std::cout << "#107: packets from another device than the stream's source" << std::endl;
    ProbeResult result{true, 0, std::nullopt, ""};
    const PacketFilter fromDesk{{"10.0.0.5"}, std::nullopt};
    CHECK(!countPacket(result, "10.0.0.9", 97, 288, fromDesk) && result.packets == 0 && result.otherSender == "10.0.0.9",
          "another sender's packet is not the stream's");
    const ProbeResult onlyOther = result;
    CHECK(countPacket(result, "10.0.0.5", 97, 288, fromDesk) && result.packets == 1, "its source's is");
    ProbeResult any{true, 0, std::nullopt, ""};
    CHECK(countPacket(any, "10.0.0.9", 97, 288, {}) && any.packets == 1 && any.otherSender.empty(), "without a source, any is");

    const std::string expected = "no packets from 10.0.0.5, but 10.0.0.9 is sending";
    SDPSession sdp = onOurClock();
    sdp.sourceAddress = "10.0.0.5";
    std::string got = problemsOf(sdp, lockedMac(), [&](const SDPSession&) { return onlyOther; });
    CHECK(got == expected, "the play check says so: " << got);
    CHECK(problemsOf(sdp, lockedMac(), [&](const SDPSession&) { return result; }).empty(), "both sending: it plays");

    const auto duration = std::chrono::milliseconds(1000);
    PersistedStreamConfig stream = *savedReceive("239.69.12.1", 2, 0).config;
    CHECK(fromText(stream).empty() && onlySender(stream.sdp).empty(), "no source address: nothing to show");
    stream.sdp.sourceAddress = "10.0.0.5";
    got = describeProbe(stream, onlyOther, duration);
    CHECK(got == expected, "status says so: " << got);
    CHECK(describeProbe(stream, result, duration) == "1 packets/s, silent", "and counts only the source's packets");
    CHECK(describeProbe(stream, {true, 0, std::nullopt, ""}, duration).rfind("no packets in 1 s: ", 0) == 0,
          "nobody sending");
    CHECK(fromText(stream) == "  from 10.0.0.5", "list and status show the source: " << fromText(stream));

    stream.sdp.sourceAddress = "0.0.0.0";
    CHECK(fromText(stream).empty() && onlySender(stream.sdp).empty(),
          "0.0.0.0 is any sender, as without a source address (#554): " << fromText(stream));

    stream.sdp.sourceAddress = "desk.example";
    CHECK(onlySender(stream.sdp).empty(), "a name can't be compared with packets, so any sender is accepted");
    CHECK(fromText(stream) == "  from any sender (its source address, desk.example, can't be used)",
          "and that is shown: " << fromText(stream));
}

void testStatusText() {
    std::cout << "#515: status doesn't call a stream it can't probe broken" << std::endl;
    const auto duration = std::chrono::milliseconds(1000);
    const ProbeResult heard{true, 1000, std::nullopt, ""};
    PersistedStreamConfig send = *savedReceive("239.69.12.1", 2, 0).config;
    send.sdp.direction = "sendonly";
    for (const char* setting : {"en9", "192.0.2.10", "auto"}) {
        send.networkInterface = setting;
        CHECK(canProbe(send) && isFailing(send, {}) && !isFailing(send, heard), setting << " is probed");
        CHECK(statusText(send, heard, duration) == std::string(setting) + "  1000 packets/s, silent",
              "got: " << statusText(send, heard, duration));
    }
    CHECK(statusText(send, {}, duration) == "auto  can't listen on the group", "a failed join is still said");
    const ProbeResult nothing{true, 0, std::nullopt, ""};
    CHECK(statusText(send, nothing, duration).rfind("auto  no packets (driver not loaded, or", 0) == 0,
          "got: " << statusText(send, nothing, duration));
    CHECK(statusText(send, nothing, duration, false) == "auto  no packets",
          "the driver row has said that it isn't loaded: " << statusText(send, nothing, duration, false));
    send.networkInterface = "gone0";
    CHECK(statusText(send, {}, duration) == "gone0  interface not found", "got: " << statusText(send, {}, duration));
    send.networkInterface = "en7";
    const auto noAddress = [](const std::string& setting, const std::string&) {
        NetworkInterfaceDetection::InterfaceState state;
        state.name = setting;
        return std::optional<NetworkInterfaceDetection::InterfaceState>(state);
    };
    const std::string unplugged = statusText(send, {}, duration, true, noAddress);
    CHECK(unplugged == "en7  interface has no IPv4 address", "a port without a cable (#605): " << unplugged);
    send.networkInterface = "auto";

    PersistedStreamConfig other = send;
    other.sdp.connectionAddress = "10.0.0.9";
    CHECK(!canProbe(other) && !isFailing(other, {}), "a unicast stream is not probed, and doesn't fail status");
    CHECK(statusText(other, {}, duration) == "auto  unicast, not probed", "got: " << statusText(other, {}, duration));
    other = send;
    other.networkInterface.clear();
    CHECK(!isFailing(other, {}) && statusText(other, {}, duration) == "default interface, not probed",
          "nor is one without an interface: " << statusText(other, {}, duration));
    other = *savedReceive("239.69.12.1", 2, 0).config;
    other.networkInterface = "en9";
    CHECK(!isFailing(other, {true, 0, std::nullopt, ""}), "a silent receive stream doesn't fail status");

    send.enabled = false;
    CHECK(!canProbe(send) && !isFailing(send, {}) && statusText(send, {}, duration) == "disabled",
          "a disabled stream is called that, and isn't probed: " << statusText(send, {}, duration));
}

// #575: the driver drops these packets, so status must not call the stream healthy
void testUnplayablePackets() {
    std::cout << "#575: packets that the driver can't play" << std::endl;
    const auto duration = std::chrono::milliseconds(1000);
    PersistedStreamConfig stream = *savedReceive("239.69.12.1", 2, 0).config;  // L24, 48 kHz, 1 ms, payload type 97
    const auto hear = [&stream](uint8_t payloadType, size_t bytes) {
        ProbeResult result{true, 0, std::nullopt, ""};
        countPacket(result, "10.0.0.5", payloadType, bytes, filterFor(stream, {"10.0.0.2"}));
        return result;
    };
    const auto check = [&](const ProbeResult& result, const std::string& expected) {
        const std::string got = describeProbe(stream, result, duration);
        CHECK(got == expected + ": the driver can't play it", "expected <" << expected << ">, got <" << got << ">");
        CHECK(isFailing(stream, result), "and status fails: " << expected);
    };

    CHECK(hear(97, 288).packets == 1 && !isFailing(stream, hear(97, 288)), "48 frames of 2 channels fit");
    check(hear(98, 288), "payload type 98, the stream expects 97");
    check(hear(97, 1152), "1152 bytes of audio in a packet, the stream expects 288 (48 frames of 2 ch)");
    check(hear(97, 192), "192 bytes of audio in a packet, the stream expects 288 (48 frames of 2 ch)");
    check(hear(97, 0), "0 bytes of audio in a packet, the stream expects 288 (48 frames of 2 ch)");
    check(hear(97, 1501), "more than 1500 bytes of audio in a packet");

    for (const uint8_t rtcp : {72, 73, 74, 75, 76}) {  // sender report to APP, with the marker bit taken off
        const ProbeResult reports = hear(rtcp, 20);
        CHECK(reports.packets == 0 && reports.refused.empty() && !isFailing(stream, reports) &&
                  describeProbe(stream, reports, duration).rfind("no packets in 1 s", 0) == 0,
              "RTCP alone is no packets: " << describeProbe(stream, reports, duration));
    }
    check(hear(71, 288), "payload type 71, the stream expects 97");
    check(hear(77, 288), "payload type 77, the stream expects 97");

    ProbeResult both = hear(98, 288);
    countPacket(both, "10.0.0.5", 97, 288, filterFor(stream, {}));
    CHECK(both.packets == 1 && !isFailing(stream, both) && describeProbe(stream, both, duration) == "1 packets/s, silent",
          "with packets it can play as well, only those count: " << describeProbe(stream, both, duration));

    stream.sdp.encoding = "L16";
    CHECK(hear(97, 192).packets == 1 && hear(97, 288).packets == 0, "L16 has 2 bytes a sample");
    stream.sdp.encoding = "L24";
    stream.sdp.sampleRate = 44100;
    CHECK(hear(97, 44 * 6).packets == 1 && hear(97, 45 * 6).packets == 1 && hear(97, 48 * 6).packets == 1,
          "44.1 kHz packets have 44, 45 or 48 frames, as in the driver");
    check(hear(97, 46 * 6), "276 bytes of audio in a packet, the stream expects 264-270 or 288 (44-45 or 48 frames of 2 ch)");

    stream.sdp.sourceAddress = "10.0.0.7";
    CHECK(hear(98, 288).refused.empty() && hear(98, 288).otherSender == "10.0.0.5",
          "another sender's packets are not judged");

    ProbeResult announced{true, 0, std::nullopt, ""};
    countPacket(announced, "10.0.0.5", 99, 288, filterFor(onOurClock()));
    const std::string got = problemsOf(onOurClock(), lockedMac(), [&](const SDPSession&) { return announced; });
    CHECK(got.rfind("payload type 99, the stream expects ", 0) == 0, "browse says so too: " << got);
}

// #575: another device's packets don't show that this Mac sends
void testSendFromThisMac() {
    std::cout << "#575: a send stream counts only this Mac's packets" << std::endl;
    const auto duration = std::chrono::milliseconds(1000);
    PersistedStreamConfig send = *savedReceive("239.69.12.1", 2, 0).config;
    send.sdp.direction = "sendonly";
    send.sdp.sourceAddress = "10.0.0.9";  // the driver doesn't use a send stream's saved one
    const PacketFilter filter = filterFor(send, {"127.0.0.1", "10.0.0.2", "10.0.0.3"});

    ProbeResult result{true, 0, std::nullopt, ""};
    countPacket(result, "10.0.0.9", 97, 288, filter);
    std::string got = describeProbe(send, result, duration);
    CHECK(got == "no packets from this Mac, but 10.0.0.9 is sending" && isFailing(send, result), "got: " << got);

    CHECK(countPacket(result, "10.0.0.3", 97, 288, filter), "any address of this Mac is its own");
    got = describeProbe(send, result, duration);
    CHECK(got == "1 packets/s, silent, but 10.0.0.9 sends to this group too" && !isFailing(send, result), "got: " << got);

    ProbeResult reports{true, 0, std::nullopt, ""};
    CHECK(!countPacket(reports, "10.0.0.3", 72, 20, filter) && !countPacket(reports, "10.0.0.9", 73, 20, filter) &&
              reports.packets == 0 && reports.otherSender.empty(), "RTCP doesn't show that anyone sends audio");

    ProbeResult unknown{true, 0, std::nullopt, ""};
    countPacket(unknown, "10.0.0.9", 97, 288, filterFor(send, {}));
    CHECK(unknown.packets == 1 && unknown.otherSender.empty(), "without this Mac's addresses, no sender is called another");
}

// #637: a receive stream on the group this Mac sends to plays the Mac's own sound
void testOwnSound() {
    std::cout << "#637: a Mac that receives its own send stream" << std::endl;
    const auto lookUp = [](const std::string& setting, const std::string&) {
        std::optional<NetworkInterfaceDetection::InterfaceState> state;
        const bool isEn7 = setting == "en7" || setting == "auto" || setting == "192.0.2.10" || setting == "192.0.2.11";
        if (!isEn7 && setting != "en8" && setting != "10.0.0.2") return state;
        state.emplace();
        state->name = isEn7 ? "en7" : "en8";
        return state;
    };
    SavedStreamEntry in = savedReceive("239.69.1.2", 2, 0);
    in.config->networkInterface = "en7";
    SavedStreamEntry out = in;
    out.config->sdp.direction = "sendonly";
    const auto textOf = [&](const std::vector<Setup::StreamRequest>& added = {}) {
        return ownSoundText({out, in}, added, lookUp);
    };
    const std::string expected =
        "this Mac also receives what it sends to 239.69.1.2:5004, so its inputs can have its own sound";
    CHECK(textOf() == expected, "got: " << textOf());
    CHECK(ownSoundText({in}, {}, lookUp).empty() && ownSoundText({out}, {}, lookUp).empty(), "it takes both streams");

    Setup::StreamRequest request;
    request.group = "239.69.1.2";
    CHECK(textOf({request}) == expected, "said for the stream that was added: " << textOf({request}));
    request.group = "239.69.1.9";
    CHECK(textOf({request}).empty(), "not for another one");

    const SavedStreamEntry bothIn = in;
    const SavedStreamEntry bothOut = out;
    const auto check = [&](const std::string& what, bool isOwn, const std::function<void()>& change) {
        in = bothIn;
        out = bothOut;
        change();
        CHECK(textOf() == (isOwn ? expected : ""), what << ", got: " << textOf());
    };
    PersistedStreamConfig& receive = *in.config;
    PersistedStreamConfig& send = *out.config;
    check("another device is the source", false, [&] { receive.sdp.sourceAddress = "192.0.2.77"; });
    check("this Mac is the source", true, [&] { receive.sdp.sourceAddress = "192.0.2.10"; });
    check("any address of the interface can be the one", true, [&] { receive.sdp.sourceAddress = "192.0.2.11"; });
    check("0.0.0.0 is any sender", true, [&] { receive.sdp.sourceAddress = "0.0.0.0"; });
    check("the source is this Mac's address on another interface", false,
          [&] { receive.sdp.sourceAddress = "10.0.0.2"; });
    check("sent from the source address", true, [&] {
        send.networkInterface = "192.0.2.11";
        receive.sdp.sourceAddress = "192.0.2.11";
    });
    check("sent from another address of the interface", false, [&] {
        send.networkInterface = "192.0.2.11";
        receive.sdp.sourceAddress = "192.0.2.10";
    });
    check("another interface", false, [&] { send.networkInterface = "en8"; });
    check("auto is the same interface here", true, [&] { send.networkInterface = "auto"; });
    check("an interface that isn't there", false, [&] { receive.networkInterface = send.networkInterface = "gone0"; });
    check("another port", false, [&] { send.sdp.port = 5006; });
    check("another group", false, [&] { send.sdp.connectionAddress = "239.69.1.3"; });
    check("the send stream is off", false, [&] { send.enabled = false; });
    check("the receive stream is off", false, [&] { receive.enabled = false; });
    check("the driver drops the payload type", false, [&] { receive.sdp.payloadType = 98; });
    check("the driver drops the packet size", false, [&] { send.sdp.numChannels = 4; });
}

void testNoPacketsText() {
    std::cout << "#575: status and browse give the same reasons for no packets" << std::endl;
    const ProbeResult nothing{true, 0, std::nullopt, ""};
    const std::string status =
        describeProbe(*savedReceive("239.69.12.1", 2, 0).config, nothing, std::chrono::milliseconds(1000));
    CHECK(status == "no packets in 1 s: check the sender and the address, then the switch's IGMP querier, the firewall "
                    "and this terminal's Local Network permission", "got: " << status);
    const std::string browse = problemsOf(onOurClock(), lockedMac(), [&](const SDPSession&) { return nothing; });
    CHECK(browse == status, "got: " << browse);
}

void testSilentDante() {
    std::cout << "#385: Dante devices that announce no AES67 stream" << std::endl;
    using std::chrono::seconds;
    const SilentDante::Clock::time_point start{};
    const std::string advice = "    announces no AES67 streams: in Dante Controller, turn on its AES67 mode and add a "
                               "multicast flow with AES67 on\n";
    const DanteDevice desk{"Desk", {"10.46.70.40"}};
    const DanteDevice stage{"Stage", {"169.254.3.4", "10.46.70.20"}};  // discovered() announces from its second address
    const std::vector<DiscoveredSession> sessions = {discovered("Stage 1-8", "239.69.12.1", 48000, 1)};
    const auto check = [](const std::string& got, const std::string& expected, const std::string& what) {
        CHECK(got == expected, what << ": expected <" << expected << ">, got <" << got << ">");
    };

    SilentDante dante;
    check(dante.report({desk, stage}, sessions, start), "", "nothing at first");
    check(dante.report({desk, stage}, sessions, start + seconds(39)), "", "still time to announce");
    check(dante.report({desk, stage}, sessions, start + seconds(40)), "Dante device  10.46.70.40  Desk\n" + advice,
          "only the device with no stream from its address");
    check(dante.report({desk, stage}, sessions, start + seconds(90)), "", "printed once");
    check(dante.report({desk, stage}, {}, start + seconds(100)), "", "a device whose stream has just gone gets time");
    check(dante.report({desk, stage}, {}, start + seconds(130)), "Dante device  169.254.3.4  Stage\n" + advice,
          "and is printed when no other follows");
    check(dante.report({stage}, {}, start + seconds(140)), "", "one device goes away");
    check(dante.report({desk, stage}, {}, start + seconds(150)), "", "back after a restart, it gets time again");
    check(dante.report({desk, stage}, {}, start + seconds(190)), "Dante device  10.46.70.40  Desk\n" + advice,
          "and is printed again");

    SilentDante brief;
    check(brief.report({desk, stage}, sessions, start), "", "nothing at first");
    check(brief.report({desk, stage}, sessions, start + seconds(10), true),
          "Dante device  10.46.70.40  Desk\n"
          "    no AES67 streams announced in 10 s: browse for 45 s or more to be sure\n",
          "a short browse doesn't say the device announces none");

    SilentDante odd;
    const std::vector<DanteDevice> oddDevices = {{"Unresolved", {}}, {"Evil\x1b[2J", {"10.46.70.41"}}};
    odd.report(oddDevices, {}, start);
    check(odd.report(oddDevices, {}, start + seconds(40)), "Dante device  10.46.70.41  Evil?[2J\n" + advice,
          "no address is not checked, and a name can't send escape codes to the terminal");
}

void testUnreadableStream() {
    std::cout << "#579: a stream announced with a description that can't be read" << std::endl;
    SAPAnnouncement packet;
    packet.sourceAddress = "10.46.70.20";
    packet.sessionDescription = "v=0\r\ns=Stage\x1b[2J\r\nt=\x1b[2J\r\n";
    std::string text = unreadableStream(packet, "its line t=\x1b[2J");
    CHECK(text == "SAP stream  10.46.70.20  Stage?[2J\n    its description can't be read: its line t=?[2J\n",
          "named, with the reason, and no escape codes for the terminal: " << text);
    packet.sessionDescription = "v=0";
    text = unreadableStream(packet, std::string(5000, 'a'));
    CHECK(text.rfind("SAP stream  10.46.70.20  \n", 0) == 0 && text.size() < 300, "no name, and a long line cut");
}

UnreadableStream unreadable(const std::string& sdp, const std::string& sender, const std::string& problem) {
    return {sdp, sender, problem, "<" + problem + ">"};
}

void testListedUnreadable() {
    std::cout << "#579: a stream that can't be read is listed once, however it is found" << std::endl;
    using Over = ListedStreams::Over;
    const ListedUnreadable::Clock::time_point start{};
    const std::string sdp = RtspTest::unreadableSdp("Odd");
    for (const Over over : {Over::Sap, Over::Rtsp, Over::Nmos}) {
        const Over other = over == Over::Sap ? Over::Rtsp : Over::Sap;
        ListedUnreadable listed;
        CHECK(listed.add(unreadable(sdp, "10.46.70.20", "a"), over, start) == "<a>", "printed the first time");
        CHECK(listed.add(unreadable(sdp, "10.46.70.20", "a"), over, start).empty(), "not when it is announced again");
        CHECK(listed.add(unreadable(sdp + "a=recvonly\r\n", "10.46.70.20", "b"), other, start).empty(),
              "nor when it is found another way, in other words");
        CHECK(listed.add(unreadable(sdp, "10.46.70.20", "c"), over, start) == "<c>", "a new reason is printed");
        CHECK(listed.add(unreadable(sdp, "169.254.1.2", "a"), over, start).empty(),
              "the same o= line from the device's other address is the same stream");
        CHECK(listed.add(unreadable(RtspTest::unreadableSdp("Two"), "10.46.70.20", "a"), over, start) == "<a>",
              "another name is another stream");
        std::string moved = sdp;
        moved.replace(moved.find("239.69.1.1/"), 10, "239.69.1.2");
        CHECK(listed.add(unreadable(moved, "10.46.70.20", "a"), over, start) == "<a>", "so is another group");
        CHECK(listed.add(unreadable("v=0", "10.46.70.20", "a"), over, start) == "<a>", "and one that says nothing");
    }

    ListedUnreadable flooded;
    size_t printed = 0;
    for (size_t i = 0; i < ListedUnreadable::kMax; ++i) {
        const std::string name = "S" + std::to_string(i);
        printed += flooded.add(unreadable(RtspTest::unreadableSdp(name), "10.46.70.20", "a"), Over::Sap, start) == "<a>";
    }
    CHECK(printed == 1024, "the first 1024 are printed: " << printed);
    CHECK(flooded.add(unreadable(RtspTest::unreadableSdp("S5"), "10.46.70.20", "a"), Over::Sap, start).empty(),
          "one of those again doesn't fill the list");
    std::string text = flooded.add(unreadable(sdp, "10.46.70.21", "a"), Over::Sap, start);
    CHECK(text == "streams\n    more than 1024 can't be read: the others are not listed\n", "then it is full: " << text);
    text = flooded.add(unreadable(sdp, "10.46.70.21", "b"), Over::Sap, start);
    CHECK(text.empty(), "said once: " << text);
    CHECK(flooded.senders(start).size() == 2, "a device whose stream isn't listed does announce one");
}

void testUnreadableSenders() {
    std::cout << "#579: a Dante device whose announcements can't be read, and stop" << std::endl;
    using std::chrono::seconds;
    const ListedUnreadable::Clock::time_point start{};
    const std::vector<DanteDevice> devices{{"Desk", {"10.46.70.40"}}};
    const auto odd = unreadable(RtspTest::unreadableSdp("Odd"), "10.46.70.40", "a");
    ListedUnreadable listed;
    listed.add(odd, ListedStreams::Over::Sap, start);
    listed.add(odd, ListedStreams::Over::Sap, start + seconds(30));
    const auto gone = start + seconds(30) + SAPSessionTable::kDefaultTimeout;
    SilentDante dante;
    CHECK(dante.report(devices, listed.senders(start + seconds(1)), start + seconds(1)).empty(), "it announces a stream");
    CHECK(dante.report(devices, listed.senders(gone - seconds(1)), gone - seconds(1)).empty(),
          "for as long as one that can be read, since it was last heard");
    CHECK(dante.report(devices, listed.senders(gone + seconds(40)), gone + seconds(40))
                  .rfind("Dante device  10.46.70.40  Desk\n    announces no AES67 streams", 0) == 0,
          "and is then said to announce none");

    ListedUnreadable others;
    others.add(odd, ListedStreams::Over::Rtsp, start);
    CHECK(others.senders(start).empty(), "a description read over RTSP is no announcement");
    for (size_t i = 0; i <= ListedUnreadable::kMax; ++i) {
        others.add(unreadable("v=0", "sender " + std::to_string(i), "a"), ListedStreams::Over::Sap, start + seconds(i));
    }
    const auto senders = others.senders(start + seconds(1));
    CHECK(senders.size() == ListedUnreadable::kMax &&
              std::none_of(senders.begin(), senders.end(),
                           [](const DiscoveredSession& s) { return s.sourceAddress == "sender 0"; }),
          "a flood pushes out the sender not heard for longest: " << senders.size());
}

// Announces each SDP from 127.0.0.1 up to ten times a second, to the listener
// on this machine, while it exists
class RepeatedAnnouncement {
public:
    explicit RepeatedAnnouncement(const std::string& sdp) : RepeatedAnnouncement(std::vector<std::string>{sdp}) {}
    explicit RepeatedAnnouncement(const std::vector<std::string>& sdps) {
        thread_ = std::thread([this, sdps] {
            const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(SAPListener::Config{}.port);
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            while (running_) {
                for (size_t i = 0; i < sdps.size(); ++i) {
                    // SAP version 1, no authentication, a hash, and the origin 127.0.0.1
                    const std::string packet = std::string("\x20\x00\x00\x01\x7f\x00\x00\x01", 8) + sdps[i];
                    ::sendto(fd, packet.data(), packet.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
                    // So that many don't overrun the listener's socket
                    if (i % 32 == 31) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            ::close(fd);
        });
    }
    ~RepeatedAnnouncement() {
        running_ = false;
        thread_.join();
    }
    RepeatedAnnouncement(const RepeatedAnnouncement&) = delete;
    RepeatedAnnouncement& operator=(const RepeatedAnnouncement&) = delete;

private:
    std::atomic<bool> running_{true};
    std::thread thread_;
};

void testFindUnreadableSession() {
    std::cout << "#579: add receive --session names a stream that can't be read" << std::endl;
    const RepeatedAnnouncement announcement(RtspTest::unreadableSdp("Odd"));
    const auto errorFor = [](const std::string& name, const std::string& group) {
        std::string error;
        const MdnsFinder none = [] { return std::vector<MdnsService>{}; };
        CHECK(!findSession(name, group, "127.0.0.1", std::chrono::seconds(1), none, {none, none}, &error), "not found: " << name);
        return error;
    };
    const std::string expected = "can't add \"Odd\" from 127.0.0.1: its description can't be read: its line a=ptime:fast";
    std::string error = errorFor("Odd", "");
    CHECK(error == expected, "with the reason: " << error);
    error = errorFor("Odd", "239.69.1.1");
    CHECK(error == expected, "on its group too: " << error);
    error = errorFor("Odd", "239.69.1.9");
    CHECK(error.find("no stream named \"Odd\" on 239.69.1.9 found in ") == 0, "but not on another: " << error);
    error = errorFor("Even", "");
    CHECK(error.find("no stream named \"Even\" found in ") == 0, "nor for another name: " << error);
}

using RavennaClock = RavennaStreams::Clock;

// Calls take() at `now` until `count` sessions have been read or a wait far
// longer than any test needs is over
RavennaStreams::Found readUntil(RavennaStreams& streams, size_t count, RavennaClock::time_point now) {
    RavennaStreams::Found all;
    const auto end = RavennaClock::now() + std::chrono::seconds(20);
    while (RavennaClock::now() < end) {
        const auto found = streams.take(now);
        all.sessions.insert(all.sessions.end(), found.sessions.begin(), found.sessions.end());
        all.failures += found.failures;
        all.unreadable.insert(all.unreadable.end(), found.unreadable.begin(), found.unreadable.end());
        if (all.sessions.size() >= count && !streams.waiting()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return all;
}

size_t timesIn(const std::string& text, const std::string& part) {
    size_t times = 0;
    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++times;
    return times;
}

void testRavennaUrl() {
    std::cout << "#379: the RTSP address of a RAVENNA session" << std::endl;
    // The example in "RAVENNA Operating Principles" section 3.5.3.3
    CHECK(ravennaUrl("10.46.70.50", 8080, "special-session") == "rtsp://10.46.70.50:8080/by-name/special-session",
          "as the specification has it");
    const std::string odd = ravennaUrl("10.46.70.50", 554, "A/1 \xc3\xa9 RTSP/1.0\r\nX: y");
    CHECK(odd == "rtsp://10.46.70.50:554/by-name/A%2F1%20%C3%A9%20RTSP%2F1.0%0D%0AX%3A%20y",
          "a name can't add lines to the request: " << odd);
}

void testRavennaStreams() {
    std::cout << "#379: RAVENNA streams read over RTSP" << std::endl;
    using RtspTest::Reply;
    const std::vector<std::string> here{"127.0.0.1"};
    const RavennaClock::time_point start{};
    RtspTest::TestServer server([](int cseq) { return Reply{{}, {RtspTest::describeReply(cseq, "Stage")}}; });
    // Takes the request and never answers
    RtspTest::TestServer silent([](int) { return Reply{}; });
    // A device that has the name but no such session, and one that sends junk
    RtspTest::TestServer missing([](int cseq) {
        return Reply{{}, {"RTSP/1.0 404 Not found\r\nCSeq: " + std::to_string(cseq) + "\r\n\r\n"}};
    });
    RtspTest::TestServer junk([](int cseq) {
        return Reply{{}, {"RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(cseq) + "\r\nContent-Length: 4\r\n\r\njunk"}};
    });

    {
        std::vector<MdnsService> services{{"Stage", here, server.port()}, {"Unresolved", {}, 0}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        const auto found = readUntil(streams, 1, start);
        CHECK(found.sessions.size() == 1 && found.failures.empty(), "one session read");
        if (!found.sessions.empty()) {
            CHECK(sessionLine(found.sessions[0]) == "239.69.1.1:5004  2 ch  L24  48 kHz  1 ms  127.0.0.1  Stage",
                  "listed like a SAP one: " << sessionLine(found.sessions[0]));
            CHECK(found.sessions[0].sdpText == RtspTest::sdpNamed("Stage"), "with the SDP as sent");
        }
        streams.take(start + std::chrono::hours(1));
        CHECK(!streams.waiting(), "a session that was read isn't asked for again");
        services.clear();
        streams.take(start);
        services.push_back({"Stage", here, server.port()});
        CHECK(readUntil(streams, 1, start).sessions.size() == 1, "one that went away and came back is");
    }
    {
        // Nothing answers on 127.0.0.2
        const std::vector<MdnsService> services{{"Stage", {"127.0.0.2", "127.0.0.1"}, server.port()}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        const auto found = readUntil(streams, 1, start);
        CHECK(found.sessions.size() == 1 && found.failures.empty(), "a device's other address is tried at once");
    }
    {
        // No interface here has this address, so nothing may be asked, though the server can be reached
        const std::vector<MdnsService> services{{"Stage", here, server.port()}};
        RavennaStreams streams([&services] { return services; }, "192.0.2.10");
        const auto found = readUntil(streams, 0, start);
        CHECK(found.sessions.empty() &&
                  found.failures == "RAVENNA stream  127.0.0.1  Stage\n    no stream description over RTSP\n",
              "a session is read only over the interface given (#605): " << found.failures);
    }
    {
        // More sessions than are asked at once, on a device that never answers
        std::vector<MdnsService> services;
        for (int i = 0; i < 40; ++i) services.push_back({"A" + std::to_string(i), {"127.0.0.1"}, silent.port()});
        RavennaStreams streams([&services] { return services; }, "127.0.0.1", std::chrono::seconds(2));
        const auto before = RavennaClock::now();
        streams.take(start);
        CHECK(RavennaClock::now() - before < std::chrono::seconds(1), "take() doesn't wait for a silent device");
        CHECK(streams.waiting(), "though it is being asked");
        // 4 are being asked, and with no time to ask more the others are named
        const auto found = streams.finish(std::chrono::seconds(0));
        CHECK(RavennaClock::now() - before < std::chrono::seconds(10), "nor does finish(), for longer than the timeout");
        CHECK(timesIn(found.failures, "    no stream description over RTSP\n") == 4 &&
                  timesIn(found.failures, "    not read over RTSP in time: try a longer --seconds\n") == 36,
              "each session is accounted for: " << found.failures);
    }
    {
        // The end comes when only the first few sessions have been asked
        std::vector<MdnsService> services;
        for (int i = 0; i < 20; ++i) services.push_back({"A" + std::to_string(i), here, server.port()});
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        const size_t early = streams.take(start).sessions.size();
        const auto found = streams.finish(std::chrono::seconds(20));
        CHECK(early + found.sessions.size() == 20 && found.failures.empty(),
              "finish() reads the sessions not asked yet: " << found.sessions.size() << found.failures);
    }
    {
        const std::vector<MdnsService> services{{"Stage", {"127.0.0.2", "127.0.0.1"}, server.port()}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        streams.take(start);
        const auto found = streams.finish(std::chrono::seconds(20));
        CHECK(found.sessions.size() == 1 && found.failures.empty(), "finish() tries a device's other address too");
        RavennaStreams brief([&services] { return services; }, "127.0.0.1", std::chrono::milliseconds(500));
        brief.take(start);
        const std::string failures = brief.finish(std::chrono::seconds(0)).failures;
        CHECK(failures == "RAVENNA stream  127.0.0.2  Stage\n"
                          "    not read over RTSP in time: try a longer --seconds\n",
              "without time for it, the device isn't said to have failed: " << failures);
        const std::string stopped = brief.finish(std::chrono::seconds(0), true).failures;
        CHECK(stopped == "RAVENNA stream  127.0.0.2  Stage\n    not read over RTSP before the search stopped\n",
              "nor is a longer time advised when it wasn't used up: " << stopped);
    }
    {
        const std::vector<MdnsService> services{{"Evil\x1b[2J", here, missing.port()}, {"Junk", here, junk.port()}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        const std::string expected =
            "RAVENNA stream  127.0.0.1  Evil?[2J\n    no stream description over RTSP\n"
            "RAVENNA stream  127.0.0.1  Junk\n    no stream description over RTSP\n";
        std::string failures = readUntil(streams, 0, start).failures;
        // The two may come in either order
        const bool both = failures.size() == expected.size() && failures.find("Evil?[2J\n") != std::string::npos &&
                          failures.find("Junk\n") != std::string::npos;
        CHECK(both, "a session without a description is said to have none: " << failures);
        streams.take(start + kDescribeAgainAfter - std::chrono::seconds(1));
        CHECK(!streams.waiting(), "and isn't asked again at once");
        streams.take(start + kDescribeAgainAfter);
        CHECK(streams.waiting(), "but later");
        failures = readUntil(streams, 0, start + kDescribeAgainAfter).failures;
        CHECK(failures.empty(), "without saying so twice: " << failures);
    }
    {
        RtspTest::TestServer unreadable(
            [](int cseq) { return Reply{{}, {RtspTest::sdpReply(cseq, RtspTest::unreadableSdp("Odd"))}}; });
        // Nothing answers on 127.0.0.2, which is tried last
        const std::vector<MdnsService> services{{"Odd", {"127.0.0.1", "127.0.0.2"}, unreadable.port()}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        RavennaStreams::Found all;
        const auto before = RavennaClock::now();
        while (all.unreadable.empty() && all.failures.empty() &&
               RavennaClock::now() - before < std::chrono::seconds(20)) {
            all = streams.take(start);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(all.failures.empty() && all.unreadable.size() == 1,
              "a description that can't be read isn't said to be missing (#579): " << all.failures);
        if (!all.unreadable.empty()) {
            const UnreadableStream& odd = all.unreadable[0];
            CHECK(odd.text == "RAVENNA stream  127.0.0.1  Odd\n"
                              "    its description can't be read: its line a=ptime:fast\n",
                  "with the address that gave it, not the last one tried: " << odd.text);
            CHECK(odd.sourceAddress == "127.0.0.1" && odd.sdpText == RtspTest::unreadableSdp("Odd"), "and as sent");
        }
    }
    {
        std::string sdp = RtspTest::sdpNamed("Camera");
        sdp.replace(sdp.find("m=audio"), 7, "m=video");
        RtspTest::TestServer video([&sdp](int cseq) { return Reply{{}, {RtspTest::sdpReply(cseq, sdp)}}; });
        const std::vector<MdnsService> services{{"Camera", here, video.port()}};
        RavennaStreams streams([&services] { return services; }, "127.0.0.1");
        auto found = readUntil(streams, 0, start);
        CHECK(found.sessions.empty() && found.unreadable.empty() && found.failures.empty(),
              "a session without audio is left out (#579): " << found.failures);
        streams.take(start + std::chrono::hours(1));
        CHECK(!streams.waiting(), "and not asked for again");
        found = streams.finish(std::chrono::seconds(0));
        CHECK(found.unreadable.empty() && found.failures.empty(), "nor said to be missing at the end: " << found.failures);
    }
    {
        // Sessions of one device beyond its share wait; another device's don't
        std::vector<MdnsService> services;
        for (int i = 0; i < 40; ++i) services.push_back({"A" + std::to_string(i), here, silent.port()});
        services.push_back({"Stage", {"localhost"}, server.port()});  // so its address isn't the silent one's
        RavennaStreams streams([&services] { return services; }, "127.0.0.1", std::chrono::seconds(5));
        const auto before = RavennaClock::now();
        std::vector<DiscoveredSession> sessions;
        while (sessions.empty() && RavennaClock::now() - before < std::chrono::seconds(4)) {
            sessions = streams.take(start).sessions;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(sessions.size() == 1, "a silent device with many sessions doesn't hold up another device");
    }
}

NmosFinders nmosFinders(std::vector<MdnsService> registries, std::vector<MdnsService> nodes = {}) {
    return {[registries] { return registries; }, [nodes] { return nodes; }};
}

void testBrowseEndsEarly() {
    std::cout << "#379: browse --seconds lists every RAVENNA stream found by then" << std::endl;
    // Each request gets a stream on a group of its own
    std::atomic<int> streams{0};
    RtspTest::TestServer server([&streams](int cseq) {
        std::string reply = RtspTest::describeReply(cseq, "Stage");
        reply.replace(reply.find("239.69.1.1/"), 10, "239.69.1." + std::to_string(++streams));
        return RtspTest::Reply{{}, {reply}};
    });
    std::vector<MdnsService> services;
    for (int i = 0; i < 9; ++i) services.push_back({"A" + std::to_string(i), {"127.0.0.1"}, server.port()});
    std::ostringstream out;
    auto* const stdoutBuffer = std::cout.rdbuf(out.rdbuf());
    const int code = browse("127.0.0.1", std::chrono::seconds(1), lockedMac,
                            [] { return std::vector<MdnsService>{}; }, [&services] { return services; }, nmosFinders({}));
    std::cout.rdbuf(stdoutBuffer);
    CHECK(code == 0 && timesIn(out.str(), "  127.0.0.1  Stage\n") == 9, "all 9 are listed: " << out.str());
}

// An HTTP reply. `status` is as "200 OK", and `headers` are whole lines.
RtspTest::Reply http(const std::string& body, const std::string& status = "200 OK", const std::string& headers = "") {
    return {{}, {"HTTP/1.1 " + status + "\r\n" + headers + "Content-Length: " + std::to_string(body.size()) +
                 "\r\n\r\n" + body}};
}

bool asksFor(const std::string& request, const std::string& path) { return request.rfind("GET " + path, 0) == 0; }

// "http://127.0.0.1:<port>" of the server the request came to
std::string serverOf(const std::string& request) {
    const size_t at = request.find("Host: ");
    return "http://" + request.substr(at + 6, request.find("\r\n", at) - at - 6);
}

// A sender as in IS-04's examples, with the keys browse reads. `href` is JSON.
std::string senderJson(const std::string& label, const std::string& href, const std::string& version = "1:0",
                       const std::string& transport = "urn:x-nmos:transport:rtp.mcast", bool active = true) {
    return R"({"label": ")" + label + R"(", "version": ")" + version + R"(", "manifest_href": )" + href +
           R"(, "transport": ")" + transport + R"(", "subscription": {"receiver_id": null, "active": )" +
           (active ? "true" : "false") + "}}";
}

MdnsService nmosService(const std::string& name, uint16_t port, const std::string& version = "v1.2,v1.3") {
    return {name, {"127.0.0.1"}, port, {{"api_proto", "http"}, {"api_ver", version}, {"api_auth", "false"}}};
}

void testHttpGet() {
    std::cout << "#384: HTTP from addresses that devices give" << std::endl;
    CHECK(httpHost("http://10.46.70.60/a.sdp") == "10.46.70.60" && httpHost("HTTP://node-1.example:8080") == "node-1.example",
          "plain http addresses");
    for (const std::string& url : std::vector<std::string>{
             "", "http://", "https://10.0.0.1/", "ftp://10.0.0.1/", "file:///etc/passwd", "/a.sdp",
             "http://user@10.0.0.1/", "http://10.0.0.1\\@10.0.0.2/", "http://[::1]/", "http://10.0.0.1:/",
             "http://10.0.0.1:0/", "http://10.0.0.1:65536/", "http://10.0.0.1:80:80/", "http://10.0.0.1/a b",
             "http://10.0.0.1/\r\nX: y", "http://10.0.0.1/\xc3\xa9", "http://10.0.0.1/" + std::string(3000, 'a')}) {
        CHECK(!httpHost(url), "refused: " << url.substr(0, 60));
    }

    std::atomic<int> requests{0};
    RtspTest::TestServer server([&requests](const std::string& request) {
        ++requests;
        if (asksFor(request, "/moved ")) return http("", "301 Moved Permanently", "Location: /moved/\r\n");
        if (asksFor(request, "/moved/ ")) return http("here", "200 OK", "x-paging-since:  5:6 \r\n");
        if (asksFor(request, "/loop ")) return http("", "302 Found", "Location: /loop\r\n");
        if (asksFor(request, "/file ")) return http("", "302 Found", "Location: file:///etc/passwd\r\n");
        if (asksFor(request, "/long ")) return http(std::string(101, 'a'));
        if (asksFor(request, "/endless ")) return http("", "200 OK", "X: " + std::string(80000, 'a') + "\r\n");
        if (asksFor(request, "/chunked ")) {
            return RtspTest::Reply{{}, {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n", "2\r\nde\r\n0\r\n\r\n"}};
        }
        if (asksFor(request, "/slow ")) return RtspTest::Reply{};
        return http("gone", "404 Not Found");
    });
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    const auto get = [&base](const std::string& path, const std::string& interfaceAddress = "127.0.0.1",
                             std::chrono::milliseconds time = std::chrono::seconds(10)) {
        return httpGet(base + path, interfaceAddress, 100, std::chrono::steady_clock::now() + time);
    };
    const HttpReply moved = get("/moved");
    CHECK(moved.problem.empty() && moved.body == "here" && moved.pagingSince == "5:6" && moved.peer == "127.0.0.1",
          "a redirect is followed: " << moved.problem);
    CHECK(get("/chunked").body == "abcde", "a chunked body");
    CHECK(get("/none").problem == "HTTP 404", "a 404 is a problem");
    CHECK(get("/loop").problem == "too many redirects", "redirects end");
    CHECK(get("/file").problem == "its address is not a plain http one", "a redirect is checked: " << get("/file").problem);
    CHECK(get("/long").problem == "the answer is too long", "the body is limited: " << get("/long").problem);
    CHECK(!get("/endless").problem.empty(), "so are the headers");
    const auto before = std::chrono::steady_clock::now();
    CHECK(get("/slow", "127.0.0.1", std::chrono::milliseconds(300)).problem == "no answer in time", "and the time");
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(5), "which it keeps to");

    // A device must not be able to make browse ask this Mac's own services
    const int asked = requests;
    CHECK(get("/moved", "192.0.2.10").problem == "its address is not one browse connects to", "loopback is refused");
    const std::string port = std::to_string(server.port());
    for (const char* host : {"localhost", "2130706433", "0.0.0.0", "239.69.1.1"}) {
        const HttpReply reply = httpGet(std::string("http://") + host + ":" + port + "/moved", "192.0.2.10", 100,
                                        std::chrono::steady_clock::now() + std::chrono::seconds(10));
        CHECK(!reply.problem.empty(), "however it is written: " << host);
    }
    CHECK(requests == asked, "and no request is sent");
}

// Like readUntil() for RAVENNA
NmosStreams::Found readUntil(NmosStreams& streams, size_t count, NmosStreams::Clock::time_point now) {
    NmosStreams::Found all;
    const auto end = NmosStreams::Clock::now() + std::chrono::seconds(20);
    while (NmosStreams::Clock::now() < end) {
        const auto found = streams.take(now);
        all.sessions.insert(all.sessions.end(), found.sessions.begin(), found.sessions.end());
        all.failures += found.failures;
        all.unreadable.insert(all.unreadable.end(), found.unreadable.begin(), found.unreadable.end());
        if (all.sessions.size() >= count && !streams.waiting()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return all;
}

void testNmosRegistry() {
    std::cout << "#384: streams listed by an NMOS registry" << std::endl;
    CHECK(nmosApiVersion("v1.0,v1.1,v1.2,v1.3") == "v1.3" && nmosApiVersion("v1.2, v1.10,v2.0") == "v1.2" &&
              nmosApiVersion("") == "v1.0" && nmosApiVersion("v2.0").empty(),
          "the newest version known here");
    const NmosStreams::Clock::time_point start{};
    std::atomic<int> version{1};
    std::atomic<int> described{0};
    std::atomic<int> lists{0};
    // Two pages, of which only two senders have an audio stream
    RtspTest::TestServer registry([&](const std::string& request) {
        const std::string base = serverOf(request);
        const std::string path = "/x-nmos/query/v1.3/senders?query.downgrade=v1.0&paging.order=create&paging.limit=100";
        if (asksFor(request, path + "&paging.until=0:15 ")) {
            return http("[" + senderJson("Desk", "\"" + base + "/desk.sdp\"") + "]", "200 OK",
                        "X-Paging-Limit: 4\r\nX-Paging-Since: 0:0\r\n");
        }
        if (asksFor(request, path + " ")) {
            ++lists;
            return http("[" + senderJson("Stage", "\"" + base + "/stage.sdp\"", std::to_string(version) + ":0") + "," +
                            senderJson("Camera", "\"" + base + "/video.sdp\"") + "," + senderJson("None", "null") + "," +
                            senderJson("Dash", "\"" + base + "/dash\"", "1:0", "urn:x-nmos:transport:dash") + ", 7]",
                        "200 OK", "X-Paging-Limit: 4\r\nX-Paging-Since: 0:15\r\n");
        }
        if (asksFor(request, "/stage.sdp ")) {
            ++described;
            return http(RtspTest::sdpNamed("Stage"));
        }
        if (asksFor(request, "/desk.sdp ")) return http(RtspTest::sdpNamed("Desk"));
        if (asksFor(request, "/video.sdp ")) {
            return http("v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=Camera\r\nt=0 0\r\nm=video 5004 RTP/AVP 96\r\n");
        }
        return http("", "404 Not Found");
    });
    NmosStreams streams(nmosFinders({nmosService("Registry", registry.port())}), "127.0.0.1");
    const auto found = readUntil(streams, 2, start);
    CHECK(found.sessions.size() == 2 && found.failures.empty(),
          "the audio streams of both pages: " << found.sessions.size() << found.failures);
    for (const auto& session : found.sessions) {
        const std::string line = sessionLine(session);
        CHECK(line == "239.69.1.1:5004  2 ch  L24  48 kHz  1 ms  127.0.0.1  " + session.sdp.sessionName,
              "listed like a SAP one: " << line);
    }
    streams.take(start + kRegistryAgainAfter - std::chrono::seconds(1));
    CHECK(!streams.waiting(), "the registry isn't asked again at once");
    // take() until the second list has been read
    readUntil(streams, 0, start + kRegistryAgainAfter);
    CHECK(lists == 2 && described == 1, "but later, and an unchanged sender isn't read again");
    version = 2;
    const auto changed = readUntil(streams, 1, start + 2 * kRegistryAgainAfter);
    CHECK(changed.sessions.size() == 1 && described == 2, "a changed one is");

    // One that knows neither pages nor downgrades
    RtspTest::TestServer plain([](const std::string& request) {
        if (request.find('?') != std::string::npos) return http("{}", "501 Not Implemented");
        if (asksFor(request, "/x-nmos/query/v1.1/senders ")) {
            return http("[" + senderJson("Stage", "\"" + serverOf(request) + "/stage.sdp\"") + "]");
        }
        return http(RtspTest::sdpNamed("Stage"));
    });
    NmosStreams old(nmosFinders({nmosService("Old", plain.port(), "v1.0,v1.1")}), "127.0.0.1");
    CHECK(readUntil(old, 1, start).sessions.size() == 1, "a registry without paging");
}

void testNmosDevices() {
    std::cout << "#384: streams listed by NMOS devices themselves" << std::endl;
    const NmosStreams::Clock::time_point start{};
    std::atomic<int> lists{0};
    RtspTest::TestServer device([&lists](const std::string& request) {
        const std::string base = serverOf(request);
        if (asksFor(request, "/x-nmos/node/v1.3/senders ")) {
            ++lists;
            return http("[" + senderJson("Stage", "\"" + base + "/stage.sdp\"") + "," +
                        senderJson("Evil\\u001b[2J", "\"" + base + "/none\"") + "," +
                        senderJson("Odd", "\"" + base + "/odd.sdp\"") + "," +
                        senderJson("Off", "\"" + base + "/off\"", "1:0", "urn:x-nmos:transport:rtp", false) + "," +
                        senderJson("File", R"("file:///etc/passwd")") + "]");
        }
        if (asksFor(request, "/stage.sdp ")) return http(RtspTest::sdpNamed("Stage"));
        if (asksFor(request, "/odd.sdp ")) return http(RtspTest::unreadableSdp("Odd"));
        return http("", "404 Not Found");
    });
    RtspTest::TestServer silent([](const std::string&) { return RtspTest::Reply{}; });
    RtspTest::TestServer junk([](const std::string&) { return http("{\"code\": 200}"); });
    {
        auto service = nmosService("Device", device.port());
        service.addresses = {"127.0.0.2", "127.0.0.1"};  // nothing answers on the first
        NmosStreams streams(nmosFinders({}, {service}), "127.0.0.1");
        auto found = readUntil(streams, 1, start);
        CHECK(found.sessions.size() == 1, "one stream read, from the device's other address");
        CHECK(timesIn(found.failures, "\n    no stream description: ") == 2 &&
                  timesIn(found.failures, "NMOS stream  127.0.0.1  Evil?[2J\n    no stream description: HTTP 404\n") == 1 &&
                  timesIn(found.failures, "NMOS stream  -  File\n") == 1,
              "senders without a description are named, but not one that is off: " << found.failures);
        const std::string odd = found.unreadable.empty() ? "" : found.unreadable[0].text;
        CHECK(found.unreadable.size() == 1 && odd == "NMOS stream  127.0.0.1  Odd\n"
                                                     "    its description can't be read: its line a=ptime:fast\n",
              "one that can't be read is said to be so (#579): " << odd);
        streams.take(start + std::chrono::hours(1));
        CHECK(!streams.waiting() && lists == 1, "a device's list is read once");
    }
    {
        auto secure = nmosService("Secure", device.port());
        secure.txt["api_proto"] = "https";
        auto locked = nmosService("Locked", device.port());
        locked.txt["api_auth"] = "true";
        NmosStreams streams(nmosFinders({locked}, {secure, nmosService("New", device.port(), "v2.0"),
                                                   nmosService("Junk", junk.port()), {"Unresolved", {}, 0}}),
                            "127.0.0.1");
        const std::string failures = readUntil(streams, 0, start).failures;
        CHECK(failures.find("NMOS registry  127.0.0.1  Locked\n    senders not read: it asks for a login") !=
                      std::string::npos &&
                  failures.find("NMOS device  127.0.0.1  Secure\n    senders not read: it uses https") !=
                      std::string::npos &&
                  failures.find("New\n    senders not read: it has none of the IS-04 versions") != std::string::npos &&
                  failures.find("Junk\n    senders not read: the answer is no list of senders\n") != std::string::npos &&
                  timesIn(failures, "senders not read") == 4 && lists == 1,
              "devices that can't be read are named, and why: " << failures);
        streams.take(start + kRegistryAgainAfter);
        CHECK(readUntil(streams, 0, start + kRegistryAgainAfter).failures.empty(), "once");
    }
    {
        // A list whose senders are all on a device that never answers
        const std::string nowhere = "http://127.0.0.1:" + std::to_string(silent.port()) + "/";
        RtspTest::TestServer many([&nowhere](const std::string&) {
            std::string list;
            for (int i = 0; i < 1100; ++i) {
                list += (i ? "," : "") + senderJson("A", "\"" + nowhere + std::to_string(i) + "\"");
            }
            return http("[" + list + "]");
        });
        NmosStreams streams(nmosFinders({}, {nmosService("Many", many.port()), nmosService("Silent", silent.port())}),
                            "127.0.0.1", std::chrono::seconds(2));
        const auto before = NmosStreams::Clock::now();
        std::string failures = streams.take(start).failures;
        CHECK(NmosStreams::Clock::now() - before < std::chrono::seconds(1), "take() doesn't wait for a silent device");
        while (failures.empty() && NmosStreams::Clock::now() - before < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            failures += streams.take(start).failures;
        }
        const auto ending = NmosStreams::Clock::now();
        failures += streams.finish(std::chrono::seconds(0)).failures;
        CHECK(NmosStreams::Clock::now() - ending < std::chrono::seconds(10), "nor does finish(), for longer than the timeout");
        CHECK(timesIn(failures, "more than 1024 found: the others are not read\n") == 1 &&
                  timesIn(failures, " not read in time: try a longer --seconds\n") >= 1,
              "what was left out is said: " << failures.substr(0, 1000));
    }
}

void testBrowseNmos() {
    std::cout << "#384: browse lists an NMOS stream" << std::endl;
    RtspTest::TestServer device([](const std::string& request) {
        if (asksFor(request, "/x-nmos/node/")) {
            return http("[" + senderJson("Stage", "\"" + serverOf(request) + "/stage.sdp\"") + "]");
        }
        return http(RtspTest::sdpNamed("Stage"));
    });
    RtspTest::TestServer ravenna([](int cseq) { return RtspTest::Reply{{}, {RtspTest::describeReply(cseq, "Stage")}}; });
    std::ostringstream out;
    auto* const stdoutBuffer = std::cout.rdbuf(out.rdbuf());
    const int code = browse(
        "127.0.0.1", std::chrono::seconds(1), lockedMac, [] { return std::vector<MdnsService>{}; },
        [&ravenna] { return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, ravenna.port()}}; },
        nmosFinders({}, {nmosService("Device", device.port())}));
    std::cout.rdbuf(stdoutBuffer);
    CHECK(code == 0 && timesIn(out.str(), "  127.0.0.1  Stage\n") == 1, "once, though RAVENNA has it too: " << out.str());
}

void testBrowseOwnStream() {
    std::cout << "#637: browse says that a stream is this Mac's own" << std::endl;
    SDPSession announced = discovered("Stage", "239.69.1.1", 48000, 1).sdp;
    announced.sessionID = 1;  // as in RtspTest::sdpNamed()
    const std::string own = "10.46.70.21";
    ThisMac mac = lockedMac();
    mac.addresses = {"127.0.0.1", own, "192.168.1.5"};
    SavedStreamEntry sent = savedReceive("239.69.1.1", 2, 0);
    if (!sent.config) return;
    sent.config->sdp.direction = "sendonly";
    sent.config->sdp.sessionID = 1;
    mac.streams = std::vector<SavedStreamEntry>{sent};
    PersistedStreamConfig& saved = *mac.streams->front().config;
    CHECK(isSentHere(announced, own, mac), "the same group, port and session ID");
    CHECK(isSentHere(announced, "192.168.1.5", mac), "from another interface of this Mac");
    CHECK(!isSentHere(announced, "10.46.70.20", mac), "another Mac with the same streams.json");
    saved.sdp.sessionID = 2;
    CHECK(!isSentHere(announced, own, mac), "another device sends to the same group");
    saved.sdp.sessionID = 1;
    saved.sdp.port = 5006;
    CHECK(!isSentHere(announced, own, mac), "another port");
    saved.sdp.port = 5004;
    saved.enabled = false;
    CHECK(!isSentHere(announced, own, mac), "the send stream is off");
    saved.enabled = true;
    saved.sdp.direction = "recvonly";
    CHECK(!isSentHere(announced, own, mac), "a receive stream");
    ThisMac unreadable = mac;
    unreadable.streams.reset();
    CHECK(!isSentHere(announced, own, unreadable), "streams.json can't be read");

    saved.sdp.direction = "sendonly";
    RtspTest::TestServer server([](int cseq) { return RtspTest::Reply{{}, {RtspTest::describeReply(cseq, "Stage")}}; });
    std::ostringstream out;
    auto* const stdoutBuffer = std::cout.rdbuf(out.rdbuf());
    browse("127.0.0.1", std::chrono::seconds(1), [&mac] { return mac; }, [] { return std::vector<MdnsService>{}; },
           [&server] { return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, server.port()}}; }, nmosFinders({}));
    std::cout.rdbuf(stdoutBuffer);
    CHECK(timesIn(out.str(), "  127.0.0.1  Stage\n    sent by this Mac\n") == 1 && timesIn(out.str(), "\n") == 2,
          "and nothing else: " << out.str());

    mac.addresses = {own};
    std::ostringstream other;
    std::cout.rdbuf(other.rdbuf());
    browse("127.0.0.1", std::chrono::seconds(1), [&mac] { return mac; }, [] { return std::vector<MdnsService>{}; },
           [&server] { return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, server.port()}}; }, nmosFinders({}));
    std::cout.rdbuf(stdoutBuffer);
    CHECK(timesIn(other.str(), "  127.0.0.1  Stage\n") == 1 && timesIn(other.str(), "sent by this Mac") == 0,
          "another Mac's stream is checked: " << other.str());
}

void testBrowseUnreadable() {
    std::cout << "#579: browse lists a stream that can't be read once" << std::endl;
    const std::string sdp = RtspTest::unreadableSdp("Odd");
    const RepeatedAnnouncement announcement(sdp);
    RtspTest::TestServer device([&sdp](const std::string& request) {
        if (asksFor(request, "/x-nmos/node/")) {
            return http("[" + senderJson("Odd", "\"" + serverOf(request) + "/odd.sdp\"") + "]");
        }
        return http(sdp);
    });
    RtspTest::TestServer ravenna([&sdp](int cseq) { return RtspTest::Reply{{}, {RtspTest::sdpReply(cseq, sdp)}}; });
    std::ostringstream out;
    auto* const stdoutBuffer = std::cout.rdbuf(out.rdbuf());
    const int code = browse(
        "127.0.0.1", std::chrono::seconds(2), lockedMac, [] { return std::vector<MdnsService>{}; },
        [&ravenna] { return std::vector<MdnsService>{{"Odd", {"127.0.0.1"}, ravenna.port()}}; },
        nmosFinders({}, {nmosService("Device", device.port())}));
    std::cout.rdbuf(stdoutBuffer);
    const std::string expected = " stream  127.0.0.1  Odd\n    its description can't be read: its line a=ptime:fast\n";
    CHECK(code == 0 && timesIn(out.str(), expected) == 1 && timesIn(out.str(), "\n") == 2,
          "though SAP, RAVENNA and NMOS all have it: " << out.str());
}

/// What browse --json prints on loopback
std::string browseJson(const MdnsFinder& dante, const MdnsFinder& ravenna, int* code, bool isDenied = false) {
    std::ostringstream out;
    auto* const stdoutBuffer = std::cout.rdbuf(out.rdbuf());
    const auto look = []() -> ThisMac {
        CHECK(false, "it doesn't look at this Mac");
        return {};
    };
    *code = browse("127.0.0.1", std::chrono::seconds(1), look, dante, ravenna, nmosFinders({}),
                   JsonOutput{"en0", [isDenied] { return isDenied; }});
    std::cout.rdbuf(stdoutBuffer);
    return out.str();
}

void testLocalNetworkCheck() {
    int error = 0;
    LocalNetworkCheck check([&error] { return error; });
    const LocalNetworkCheck::Clock::time_point start{};
    const auto at = [start](int ms) { return start + std::chrono::milliseconds(ms); };
    CHECK(!check.isDenied(at(0)), "a send that works");
    error = EHOSTUNREACH;
    CHECK(!check.isDenied(at(1000)) && !check.isDenied(at(1900)), "for a moment while the network changes");
    CHECK(check.isDenied(at(2000)), "macOS refuses the local network");
    error = 0;
    CHECK(!check.isDenied(at(2100)), "the user allows it");
    error = EHOSTUNREACH;
    CHECK(!check.isDenied(at(2200)) && check.isDenied(at(3200)), "counted from the last send that worked");
    error = ENETDOWN;
    CHECK(!check.isDenied(at(9000)), "another error isn't a refusal");
    CHECK(trySend("127.0.0.1") != EHOSTUNREACH, "this Mac itself is always allowed");
    CHECK(trySend("no address") == EINVAL, "no address");
}

void testBrowseJson() {
    std::cout << "#38: browse --json for the Manager app" << std::endl;
    const auto none = [] { return std::vector<MdnsService>{}; };
    RtspTest::TestServer stage([](int cseq) { return RtspTest::Reply{{}, {RtspTest::describeReply(cseq, "Stage")}}; });
    RtspTest::TestServer odd([](int cseq) {
        return RtspTest::Reply{{}, {RtspTest::sdpReply(cseq, RtspTest::unreadableSdp("Odd"))}};
    });
    int code = -1;
    const std::string out = browseJson(
        none,
        [&] {
            return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, stage.port()}, {"Odd", {"127.0.0.1"}, odd.port()}};
        },
        &code);
    CHECK(code == 0 && timesIn(out, "\n") == 2, "a line for each: " << out);
    std::istringstream lines(out);
    bool sawStream = false;
    bool sawUnreadable = false;
    for (std::string line; std::getline(lines, line);) {
        const auto json = JsonValue::parse(line);
        CHECK(json.has_value(), "JSON: " << line);
        if (!json) continue;
        if (const JsonValue* const stream = json->find("stream")) {
            sawStream = true;
            CHECK(*stream->find("name")->asString() == "Stage" && *stream->find("address")->asString() == "239.69.1.1" &&
                      stream->find("port")->asUInt64() == 5004u && !stream->find("problem"),
                  "the stream: " << line);
            CHECK(*stream->find("sdp")->asString() == RtspTest::sdpNamed("Stage"), "its SDP as it came: " << line);
        } else if (const JsonValue* const unreadable = json->find("unreadable")) {
            sawUnreadable = true;
            CHECK(*unreadable->find("name")->asString() == "Odd" &&
                      *unreadable->find("problem")->asString() ==
                          "its description can't be read: its line a=ptime:fast",
                  "why it can't be read: " << line);
        }
    }
    CHECK(sawStream && sawUnreadable, "both: " << out);

    CHECK(browseJson(none, none, &code) == "" && code == 0, "nothing found, nothing printed");
    CHECK(browseJson(none, none, &code, true) == "{ \"denied\": true }\n" && code == 1, "it ends when macOS refuses");

    DiscoveredSession session = discovered("A\nB \"C\"", "239.69.1.1", 48000, 1);
    CHECK(timesIn(streamLine(session, "en0"), "\n") == 1, "a name stays in its line: " << streamLine(session, "en0"));
    session.sdp.sampleRate = 32000;
    CHECK(streamLine(session, "en0").find("\"problem\": \"") != std::string::npos,
          "a rate that the device doesn't have: " << streamLine(session, "en0"));

    const std::string bad = "B\xFChne";
    DiscoveredSession latin = discovered(bad, "239.69.1.1", 48000, 1);
    latin.sdpText = RtspTest::sdpNamed(bad);
    for (const std::string& line : {streamLine(latin, "en0"), unreadableLine(bad, {"", bad, bad, ""}),
                                    silentLine({bad, {bad}, 0})}) {
        CHECK(Control::isUtf8(line) && JsonValue::parse(line) && line.find("B\xEF\xBF\xBDhne") != std::string::npos,
              "valid JSON for a name that isn't UTF-8: " << line);
    }
    CHECK(streamLine(latin, "en0").find("\"sdp\"") == std::string::npos, "no SDP that the driver can't take");

    using Clock = SilentDante::Clock;
    SilentDante silent;
    const std::vector<DanteDevice> devices{{"FOH-Console", {"10.46.70.22", "10.46.71.22"}, 0}};
    const auto start = Clock::now();
    CHECK(silent.take(devices, {}, start).empty() && silent.take(devices, {}, start + kDanteWait / 2).empty(),
          "a device gets its time");
    const auto found = silent.take(devices, {}, start + kDanteWait);
    CHECK(found.size() == 1 && silentLine(found[0]) ==
              "{ \"silent\": { \"name\": \"FOH-Console\", \"addresses\": [\"10.46.70.22\", \"10.46.71.22\"] } }\n",
          "then it is given: " << (found.empty() ? "" : silentLine(found[0])));
    CHECK(silent.take(devices, {}, start + 2 * kDanteWait).empty(), "once");
}

std::string sampleText(const std::string& name) {
    std::ifstream file(std::string(AES67_CONTROL_MESSAGES_DIR) + "/" + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

/// The Manager app's tests read the same files
void testAppSamples() {
    std::cout << "#38: what the Manager app reads and sends" << std::endl;
    const auto announced = [](const std::string& name, const std::string& rate, const std::string& sender) {
        DiscoveredSession session;
        session.sdpText = RtspTest::sdpNamed(name);
        session.sdpText.replace(session.sdpText.find("48000"), 5, rate);
        session.sdp = SDPParser::parseString(session.sdpText).value_or(SDPSession{});
        session.sourceAddress = sender;
        return session;
    };
    const std::string lines =
        streamLine(announced("B\xC3\xBChne \"Links\"", "48000", "192.168.1.20"), "en0") +
        streamLine(announced("Odd rate", "32000", "192.168.1.21"), "en0") +
        unreadableLine("Desk", {"", "192.168.1.22", "its line a=ptime:fast", ""}) +
        silentLine({"FOH-Console", {"10.46.70.22", "10.46.71.22"}, 0}) +
        streamLine(announced("B\xFChne", "48000", "192.168.1.23"), "en0") + deniedLine();
    CHECK(lines == sampleText("browse.txt"), "the lines differ from browse.txt:\n" << lines);

    const auto request = JsonValue::parse(sampleText("aesq-add-address.json"));
    const JsonValue* const text = request ? request->find("sdp") : nullptr;
    const auto sdp = text && text->asString() ? SDPParser::parseString(*text->asString()) : std::nullopt;
    std::string problem;
    CHECK(sdp && Setup::buildReceive(*sdp, "en0", 10, &problem), "the driver takes the app's own SDP: " << problem);
    CHECK(sdp && sdp->numChannels == 8 && sdp->connectionAddress == "239.69.20.1" && sdp->port == 5004,
          "as the user typed it");
}

void testListedOnce() {
    std::cout << "#379: a stream found over SAP and RTSP is listed once" << std::endl;
    using Over = ListedStreams::Over;
    const auto stream = [](uint64_t version, const std::string& id, const std::string& sender,
                           const std::string& group = "239.69.1.1") {
        DiscoveredSession session = discovered("Stage", group, 48000, 1);
        session.sdp.sessionVersion = version;
        session.sdpText = "v=0\r\no=- " + id + " " + std::to_string(version) + " IN IP4 10.46.70.50\r\n";
        session.sourceAddress = sender;
        return session;
    };
    const auto first = stream(1, "7", "10.46.70.50");
    for (const Over over : {Over::Sap, Over::Rtsp}) {
        const Over other = over == Over::Sap ? Over::Rtsp : Over::Sap;
        ListedStreams listed;
        CHECK(listed.isNews(first, over), "listed the first time");
        CHECK(!listed.isNews(first, other), "not when it is found the other way too");
        CHECK(listed.isNews(stream(2, "7", "10.46.70.50"), over), "a newer version is listed");
        CHECK(!listed.isNews(stream(2, "7", "10.46.70.50"), other), "once");
        CHECK(!listed.isNews(stream(2, "7", "10.46.70.50"), Over::Rtsp), "nor when it is read again unchanged");
        // A device that restarts may give the stream another o= line, or start its versions again
        CHECK(listed.isNews(stream(9, "8", "10.46.70.50"), Over::Rtsp), "a new session read over RTSP is listed");
        auto reformatted = stream(1, "8", "10.46.70.50");
        reformatted.sdpText += "a=rtpmap:96 L16/48000/8\r\n";
        CHECK(listed.isNews(reformatted, Over::Rtsp), "so is another format with a lower version");
        CHECK(!listed.isNews(reformatted, Over::Sap), "once, when SAP brings the same change");
        CHECK(listed.isNews(stream(1, "9", "10.46.70.50"), Over::Sap), "a new session over SAP is listed");
        CHECK(!listed.isNews(stream(1, "9", "10.46.70.50"), Over::Rtsp), "once, when it is read over RTSP");
        CHECK(listed.isNews(stream(2, "9", "10.46.70.50"), Over::Rtsp), "and its next version is compared with it");
    }
    {
        // The o= line stored is that of the last change
        ListedStreams listed;
        listed.isNews(first, Over::Sap);
        listed.isNews(stream(1, "9", "10.46.70.50"), Over::Sap);
        CHECK(listed.isNews(stream(2, "9", "10.46.70.50"), Over::Rtsp), "a newer version of the changed session");
    }
    {
        // Devices write the SDP anew for each way
        ListedStreams listed;
        auto rewritten = first;
        rewritten.sdpText += "a=recvonly\r\n";
        listed.isNews(first, Over::Rtsp);
        CHECK(!listed.isNews(rewritten, Over::Nmos), "the same stream read over NMOS in other words");
        CHECK(!listed.isNews(first, Over::Rtsp) && !listed.isNews(rewritten, Over::Nmos), "nor when both are read again");
        CHECK(!listed.isNews(first, Over::Sap), "or SAP brings it as well");
        CHECK(listed.isNews(first, Over::Nmos), "another SDP over NMOS is listed");
    }
    ListedStreams listed;
    listed.isNews(first, Over::Rtsp);
    CHECK(!listed.isNews(stream(1, "7", "169.254.1.2"), Over::Sap), "the same o= line from the device's other address");
    CHECK(!ListedStreams(listed).isNews(first, Over::Rtsp), "the same session read again");
    CHECK(listed.isNews(stream(1, "7", "10.46.70.50", "239.69.1.2"), Over::Rtsp), "another group is another stream");
    CHECK(listed.isNews(stream(1, "8", "10.46.70.51"), Over::Rtsp), "so is another device on the same group");
    // The listener has already left out what is no change
    CHECK(listed.isNews(first, Over::Sap), "a change over SAP is listed even if the version stayed");
}

void testLongVersions() {
    std::cout << "Versions above 64 bits: browse and add see which is newer" << std::endl;
    using Over = ListedStreams::Over;
    const auto stream = [](const std::string& version, const std::string& id = TestSupport::kLongID) {
        DiscoveredSession session;
        TestSupport::LongOriginStream intercom;
        intercom.version = version;
        intercom.id = id;
        session.sdpText = TestSupport::longOriginSdp(intercom);
        session.sdp = SDPParser::parseString(session.sdpText).value_or(SDPSession{});
        session.sourceAddress = intercom.source;
        return session;
    };
    const auto first = stream(TestSupport::kLongVersion);
    auto next = stream("246802468024680246802468024680246802469");
    ListedStreams listed;
    CHECK(listed.isNews(first, Over::Sap) && !listed.isNews(first, Over::Rtsp), "listed once");
    CHECK(listed.isNews(next, Over::Nmos), "a version one higher is news, though only its last digit differs");
    CHECK(!listed.isNews(next, Over::Nmos), "and is then the known one");

    next.sdp.payloadType = 98;
    const std::string name = first.sdp.sessionName;
    std::string error;
    for (const auto& offers : {std::vector<Offer>{{first, Over::Sap}, {next, Over::Rtsp}},
                               std::vector<Offer>{{next, Over::Rtsp}, {first, Over::Sap}}}) {
        const auto picked = pickOffer(offers, name, &error);
        CHECK(picked && picked->session.sdp.payloadType == 98, "the newer description is added: " << error);
    }
    auto other = stream("246802468024680246802468024680246802469", "2357913579135791357913579135791357913");
    other.sdp.payloadType = 98;
    CHECK(!pickOffer({{first, Over::Sap}, {other, Over::Rtsp}}, name, &error),
          "versions of session IDs that differ in the first digit aren't compared");
}

// "Stage" with payload type 98, as another device might describe it
std::string stage98() {
    std::string sdp = RtspTest::sdpNamed("Stage");
    sdp.replace(sdp.find("AVP 96"), 6, "AVP 98");
    return sdp.replace(sdp.find("rtpmap:96"), 9, "rtpmap:98");
}

void testPickOffer() {
    std::cout << "#580: one stream found in several ways" << std::endl;
    using Over = ListedStreams::Over;
    const auto offer = [](Over over, const std::string& id = "7", uint64_t version = 1,
                          const std::string& sender = "10.46.70.50", const std::string& group = "239.69.1.1") {
        DiscoveredSession session = discovered("Stage", group, 48000, 1);
        session.sdp.sessionVersion = version;
        session.sdpText = "v=0\r\no=- " + id + " " + std::to_string(version) + " IN IP4 10.46.70.50\r\n";
        session.sourceAddress = sender;
        return Offer{session, over};
    };
    const auto refused = [](const std::vector<Offer>& offers, const std::string& expected) {
        std::string error;
        CHECK(!pickOffer(offers, "Stage", &error) && error.find(expected) != std::string::npos,
              "expected <" << expected << ">, got <" << error << ">");
    };
    std::string error;
    const Offer sap = offer(Over::Sap);
    const auto same = pickOffer({sap, offer(Over::Rtsp, "7", 1, "169.254.1.2"), offer(Over::Nmos, "8")}, "Stage", &error);
    CHECK(same && same->over == Over::Sap, "the same o= line or the same sender is one stream: " << error);
    refused({}, "no stream named \"Stage\"");
    refused({sap, offer(Over::Rtsp, "8", 1, "10.46.70.51")}, "more than one description of \"Stage\" on 239.69.1.1; ");
    // Without that, the new stream would keep the old one's source address (#629)
    refused({sap, offer(Over::Rtsp, "8", 1, "10.46.70.51")}, "remove it first if it is already set up:\n");
    refused({sap, offer(Over::Rtsp, "7", 1, "10.46.70.50", "239.69.1.2")}, "give its group as well");

    const auto differs = [&](const std::string& what, const std::function<void(SDPSession&)>& change,
                             bool newerReplaces = true) {
        Offer other = offer(Over::Rtsp);
        change(other.session.sdp);
        refused({sap, other}, "with another " + what + ";");
        refused({other, sap}, "with another " + what + ";");
        // A newer version from the same sender replaces the older one, whichever way it came
        other.session = offer(Over::Rtsp, "7", 2).session;
        change(other.session.sdp);
        const auto newer = pickOffer({sap, other}, "Stage", nullptr);
        CHECK(newerReplaces ? newer && newer->over == Over::Rtsp : !newer, "a newer version: " << what);
        // Another host can copy the o= line and raise its version
        for (const Over over : {Over::Sap, Over::Rtsp, Over::Nmos}) {
            Offer copy = offer(over, "7", 9, "10.46.70.99");
            change(copy.session.sdp);
            refused({sap, copy}, "with another " + what + ";");
            refused({copy, sap}, "10.46.70.99  Stage  payload type ");
            refused({copy, sap}, "10.46.70.50  Stage  payload type ");
        }
    };
    differs("payload type", [](SDPSession& sdp) { sdp.payloadType = 98; });
    differs("format", [](SDPSession& sdp) { sdp.encoding = "L16"; });
    differs("format", [](SDPSession& sdp) { sdp.sampleRate = 96000; });
    differs("format", [](SDPSession& sdp) { sdp.numChannels = 2; });
    differs("packet time", [](SDPSession& sdp) { sdp.ptime = 0.125; });
    differs("source address", [](SDPSession& sdp) { sdp.sourceAddress = "10.46.70.50"; }, false);
    differs("clock", [](SDPSession& sdp) { sdp.ptpDomain = 5; });
    differs("clock", [](SDPSession& sdp) { sdp.mediaClockType = "direct=9"; });

    Offer other = offer(Over::Rtsp);
    other.session.sdp.payloadType = 98;
    refused({sap, other}, "Stage  payload type 98, over RTSP");
    Offer reworded = offer(Over::Rtsp, "8", 2);
    reworded.session.sdp.payloadType = 98;
    refused({sap, reworded}, "with another payload type");  // versions of different o= lines
    Offer longOne = offer(Over::Rtsp);
    longOne.session.sdpText.append(kMaxOfferBytes, 'a');
    refused({longOne}, "is over 4096 bytes");
    std::vector<Offer> many(SAPSessionTable::kMaxSessions, offer(Over::Rtsp));
    many.push_back(sap);
    CHECK(pickOffer(many, "Stage", &error), "as many as are kept: " << error);
    many.push_back(offer(Over::Nmos));
    refused(many, "more than 256 descriptions of \"Stage\" were found over RTSP and NMOS");
    for (const auto& offers : {std::vector<Offer>{longOne, sap}, std::vector<Offer>{sap, longOne}}) {
        const auto shortOne = pickOffer(offers, "Stage", &error);
        CHECK(shortOne && shortOne->over == Over::Sap, "of two that are alike, the one that isn't too long: " << error);
    }
}

void testFindSession() {
    std::cout << "#580: add receive --session finds streams over RTSP and NMOS" << std::endl;
    RtspTest::TestServer ravenna(
        [](int cseq) { return RtspTest::Reply{{}, {RtspTest::sdpReply(cseq, stage98())}}; });
    std::atomic<bool> differs{false};
    RtspTest::TestServer device([&differs](const std::string& request) {
        if (asksFor(request, "/x-nmos/node/")) {
            return http("[" + senderJson("Stage", "\"" + serverOf(request) + "/stage.sdp\"") + "]");
        }
        return http(differs ? RtspTest::sdpNamed("Stage") : stage98());
    });
    const MdnsFinder none = [] { return std::vector<MdnsService>{}; };
    const MdnsFinder rtsp = [&ravenna] {
        return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, ravenna.port()}};
    };
    const NmosFinders nmos = nmosFinders({}, {nmosService("Device", device.port())});
    std::string error;
    const auto find = [&error](const std::string& name, const std::string& group, const MdnsFinder& overRtsp,
                               const NmosFinders& overNmos, int seconds = 1) {
        error.clear();
        return findSession(name, group, "127.0.0.1", std::chrono::seconds(seconds), overRtsp, overNmos, &error);
    };
    const auto isStage98 = [](const std::optional<Offer>& offer, ListedStreams::Over over) {
        return offer && offer->over == over && offer->session.sdp.payloadType == 98 &&
               offer->session.sdp.connectionAddress == "239.69.1.1";
    };
    CHECK(isStage98(find("Stage", "", rtsp, nmosFinders({})), ListedStreams::Over::Rtsp), "over RTSP: " << error);
    CHECK(isStage98(find("Stage", "", none, nmos), ListedStreams::Over::Nmos), "over NMOS: " << error);
    CHECK(isStage98(find("Stage", "", rtsp, nmos), ListedStreams::Over::Rtsp), "over both, alike: " << error);
    const auto before = std::chrono::steady_clock::now();
    CHECK(isStage98(find("Stage", "239.69.1.1", rtsp, nmos, 60), ListedStreams::Over::Rtsp), "on its group: " << error);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(30), "without the whole wait");
    CHECK(!find("Desk", "", rtsp, nmos) && error.find("no stream named \"Desk\" found in ") == 0,
          "another name: " << error);
    CHECK(!find("Stage", "239.69.1.2", rtsp, nmos) && error.find("\"Stage\" on 239.69.1.2 found") != std::string::npos,
          "another group: " << error);
    RtspTest::TestServer odd(
        [](int cseq) { return RtspTest::Reply{{}, {RtspTest::sdpReply(cseq, RtspTest::unreadableSdp("Odd"))}}; });
    const MdnsFinder oddFinder = [&odd] { return std::vector<MdnsService>{{"Odd", {"127.0.0.1"}, odd.port()}}; };
    CHECK(!find("Odd", "", oddFinder, nmosFinders({})) &&
              error == "can't add \"Odd\" from 127.0.0.1: its description can't be read: its line a=ptime:fast",
          "one that can't be read over RTSP, with the reason: " << error);
    {
        // A device that has no such stream, beside one that has it
        RtspTest::TestServer missing([](int cseq) {
            return RtspTest::Reply{{}, {"RTSP/1.0 404 Not found\r\nCSeq: " + std::to_string(cseq) + "\r\n\r\n"}};
        });
        const MdnsFinder both = [&ravenna, &missing] {
            return std::vector<MdnsService>{{"Stage", {"127.0.0.1"}, ravenna.port()},
                                            {"Mute", {"127.0.0.1"}, missing.port()}};
        };
        std::string notRead;
        const auto found = findSession("Stage", "", "127.0.0.1", std::chrono::seconds(1), both, nmosFinders({}), &error,
                                       &notRead);
        CHECK(isStage98(found, ListedStreams::Over::Rtsp) &&
                  notRead == "RAVENNA stream  127.0.0.1  Mute\n    no stream description over RTSP\n",
              "a device without a description is named, though the stream is found: " << notRead);
    }
    {
        // The stream as announced, and a newer version of it from another address
        const RepeatedAnnouncement announcement(RtspTest::sdpNamed("Stage"));
        RtspTest::TestServer copy([](int cseq) {
            std::string sdp = stage98();
            sdp.replace(sdp.find("o=- 1 1 "), 8, "o=- 1 9 ");
            return RtspTest::Reply{{}, {RtspTest::sdpReply(cseq, sdp)}};
        });
        const MdnsFinder elsewhere = [&copy] {
            return std::vector<MdnsService>{{"Stage", {"localhost"}, copy.port()}};
        };
        CHECK(!find("Stage", "", elsewhere, nmosFinders({})) &&
                  error.find("with another payload type") != std::string::npos &&
                  error.find("over SAP") != std::string::npos && error.find("over RTSP") != std::string::npos,
              "both are listed: " << error);
    }
    {
        // One more stream than the listener keeps
        std::vector<std::string> sdps{RtspTest::sdpNamed("Stage")};
        for (size_t i = 0; i < SAPSessionTable::kMaxSessions; ++i) {
            std::string sdp = RtspTest::sdpNamed("Other");
            sdps.push_back(sdp.replace(sdp.find("239.69.1.1/"), 11, "239.69.2." + std::to_string(i) + "/"));
        }
        const RepeatedAnnouncement flood(sdps);
        // 3 s, as all 257 have to arrive
        CHECK(!find("Stage", "", rtsp, nmosFinders({}), 3) && error.find("more than 256 streams are announced") == 0,
              "nothing is taken when some were dropped: " << error);
    }
    differs = true;
    CHECK(!find("Stage", "", rtsp, nmos) && error.find("with another payload type") != std::string::npos,
          "descriptions that differ: " << error);
}

const char* const kGrandmaster = "00-1D-C1-FF-FE-12-34-56";

SavedStreamEntry savedSend(const std::string& name, const std::string& address, const std::string& networkInterface,
                           uint16_t firstChannel = 0) {
    PersistedStreamConfig config;
    config.mapping.streamID = StreamID::generate();
    config.mapping.streamName = name;
    config.mapping.deviceChannelStart = firstChannel;
    config.networkInterface = networkInterface;
    config.sdp.sessionName = name;
    config.sdp.sessionID = 4242;
    config.sdp.connectionAddress = address;
    config.sdp.payloadType = 97;
    config.sdp.direction = "sendonly";
    config.sdp.framecount = 1;  // the driver goes by the packet time
    // Out of date, as after a change of address or grandmaster
    config.sdp.originAddress = "192.0.2.77";
    config.sdp.sourceAddress = "192.0.2.77";
    config.sdp.ptpMasterMAC = "AC-DE-48-FF-FE-00-11-22";
    config.sdp.otherRefClocks = {"ptp=IEEE1588-2008:AC-DE-48-FF-FE-00-11-33:0"};
    config.sdp.customAttributes["ts-refclk"] = "ptp=IEEE1588-2008:AC-DE-48-FF-FE-00-11-44:0";
    return {config, {}};
}

// The driver announces this text, and `aes67ctl sdp` prints it
void testDescribeSend() {
    std::cout << "#581: the description of a send stream, byte for byte" << std::endl;
    const SDPSession saved = savedSend("Desk", "239.69.1.2", "en9").config->sdp;
    const std::string start =
        "v=0\r\no=- 4242 0 IN IP4 192.0.2.10\r\ns=Desk\r\nc=IN IP4 239.69.1.2/32\r\nt=0 0\r\n"
        "m=audio 5004 RTP/AVP 97\r\na=rtpmap:97 L24/48000/2\r\na=ptime:1\r\na=framecount:48\r\na=recvonly\r\n";
    const std::string filter = "a=source-filter: incl IN IP4 239.69.1.2 192.0.2.10\r\n";
    const SdpPtpClock clock{"IEEE1588-2008", kGrandmaster, 3};

    std::string text = SDPParser::generate(describeSend(saved, "en9", "192.0.2.10", clock, ""));
    CHECK(text == start + filter + "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:3\r\na=mediaclk:direct=0\r\n",
          "with a grandmaster, got: " << text);
    text = SDPParser::generate(describeSend(saved, "en9", "192.0.2.10", std::nullopt, "00-11-22-33-44-55"));
    CHECK(text == start + filter + "a=ts-refclk:localmac=00-11-22-33-44-55\r\n", "without one, got: " << text);
    text = SDPParser::generate(describeSend(saved, "auto", "192.0.2.10", std::nullopt, ""));
    CHECK(text == start, "auto has no source filter, got: " << text);
    // Copied by hand from a received stream, whose numbers are above 64 bits
    SDPSession copied = saved;
    copied.sessionIDText = TestSupport::kLongID;
    copied.sessionVersionText = TestSupport::kLongVersion;
    text = SDPParser::generate(describeSend(copied, "auto", "192.0.2.10", std::nullopt, ""));
    CHECK(text == start, "the session ID and version are this Mac's own, got: " << text);
}

void testClockLog() {
    std::cout << "#581: the grandmaster in the driver's descriptions is read from its log" << std::endl;
    const std::string prefix = "2026-12-23 15:08:16.123 Df coreaudiod[1:2] [com.aes67driver:general] ";
    const std::string follows = prefix + grandmasterLogLine(SdpPtpClock{"IEEE1588-2008", kGrandmaster, 3}) + "\n";
    const std::string locked = prefix + "PTP: locked to grandmaster AC-DE-48-FF-FE-00-11-22 via X, path delay 1.0 us\n";
    const std::string notLocked = prefix + "PTP: unlocked (no master); PTP lets go of the clock\n";
    const auto read = [](const std::string& log) {
        DriverNow driver;
        readClockLog(log, driver);
        return driver;
    };
    CHECK(!read("").isClockKnown, "nothing logged says nothing: macOS drops old lines");
    CHECK(!read(notLocked).isClockKnown, "a loss of lock alone: the driver may still announce a grandmaster");
    CHECK(!read(locked).isClockKnown, "a lock without the line that names the grandmaster");
    for (const char* start : {"PTP: off (no ptp.json)", "PTP: off: \"clockSource\" in streams.json is \"mac\"",
                              "PTP: servo window 30 s, lock threshold 1000 ns, holdover limit 10 s"}) {
        const DriverNow started = read(prefix + start + "\n");
        CHECK(started.isClockKnown && !started.grandmaster && started.isLocked == false,
              "no grandmaster after " << start);
        CHECK(!read(prefix + start + "\n" + locked + notLocked).isClockKnown, "a lock came after " << start);
    }
    // The grandmaster can change without a new "PTP: locked" line
    DriverNow driver = read(locked + follows);
    CHECK(driver.isClockKnown && driver.isLocked == true && driver.grandmaster &&
              driver.grandmaster->identity == kGrandmaster && driver.grandmaster->domain == 3,
          "the announced one counts, not the one in the lock line");
    driver = read(locked + follows + notLocked);
    CHECK(driver.isLocked == false && driver.grandmaster, "a short loss of lock keeps it");
    const std::string checking = prefix + "PTP: unlocked (time not confirmed), following grandmaster "
                                          "AC-DE-48-FF-FE-00-11-22 via X, path delay 1.0 us\n";
    driver = read(locked + follows + checking);
    CHECK(driver.isClockKnown && driver.isLocked == false && driver.isFollowing && driver.grandmaster,
          "a time that isn't confirmed keeps it too");
    CHECK(!read(checking).isClockKnown, "but doesn't name the announced one");
    // #613: both lines again a day later, and only those are still in the log
    const std::string repeated =
        prefix + grandmasterLogLine(SdpPtpClock{"IEEE1588-2008", kGrandmaster, 3}, true) + "\n";
    CHECK(repeated.find("re-announcing") == std::string::npos, "the line that is logged again announces nothing");
    driver = read(locked + repeated);
    CHECK(driver.isClockKnown && driver.isLocked == true && driver.grandmaster &&
              driver.grandmaster->identity == kGrandmaster && driver.grandmaster->domain == 3,
          "a lock that is logged again");
    driver = read(follows);
    CHECK(driver.isClockKnown && driver.grandmaster && !driver.isLocked, "the lock line is gone: the lock isn't known");
    driver = read(locked + follows + notLocked + prefix + grandmasterLogLine(std::nullopt) + "\n");
    CHECK(driver.isClockKnown && !driver.grandmaster, "gone once PTP lets go of the clock");
    CHECK(!read(prefix + "StreamManager: PTP grandmaster nonsense, domain 0: x\n").grandmaster, "not a clock identity");
}

struct SdpRun {
    int status;
    std::string out;
    std::string err;
};

SdpRun runSdp(const std::string& wanted, const std::vector<SavedStreamEntry>& streams, const DriverNow& driver,
              const std::string& address = "192.0.2.10") {
    Args args;
    args.positional = {wanted};
    const SdpSources mac{[&] { return driver; }, [&](const std::string&, const std::string&) { return address; },
                         [](const std::string&) { return std::string("00-11-22-33-44-55"); }};
    std::ostringstream out;
    std::ostringstream err;
    const int status = printSdp(args, streams, mac, out, err);
    return {status, out.str(), err.str()};
}

DriverNow lockedDriver() {
    DriverNow driver;
    driver.isLoaded = true;
    driver.sampleRate = 48000;
    driver.isStartKnown = true;
    driver.isLogReadable = true;
    driver.isClockKnown = true;
    driver.isLocked = true;
    driver.isFollowing = true;
    driver.grandmaster = SdpPtpClock{"IEEE1588-2008", kGrandmaster, 0};
    return driver;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

const SavedStreamEntry kUnreadable{std::nullopt, {}};
const std::string kNotChecked = "warning: this doesn't check whether the driver could start the stream\n";

void testPrintSdp() {
    std::cout << "#581: sdp prints a send stream's description, and only that on stdout" << std::endl;
    const std::vector<SavedStreamEntry> streams = {savedSend("Desk", "239.69.1.2", "en9"),
                                                   savedSend("Booth", "192.0.2.50", "en9", 2)};
    for (const char* wanted : {"Desk", "239.69.1.2", "239.69.1.2:5004"}) {
        const SdpRun run = runSdp(wanted, streams, lockedDriver());
        CHECK(run.status == 0 && run.err == kNotChecked && run.out.rfind("v=0\r\n", 0) == 0 &&
                  has(run.out, "s=Desk\r\n") &&
                  has(run.out, std::string("a=ts-refclk:ptp=IEEE1588-2008:") + kGrandmaster + ":0\r\n"),
              "by " << wanted << ", got: " << run.out << run.err);
        const auto read = SDPParser::parseString(run.out);
        CHECK(read && read->sessionID == 4242 && read->sessionVersion > 3900000000u, "with the time as its version");
    }
    const SdpRun unicast = runSdp("Booth", streams, lockedDriver());
    CHECK(unicast.status == 0 && has(unicast.out, "c=IN IP4 192.0.2.50\r\n") &&
              has(unicast.out, "a=source-filter: incl IN IP4 192.0.2.50 192.0.2.10\r\n"),
          "a unicast stream too, got: " << unicast.out << unicast.err);

    DriverNow driver = lockedDriver();
    driver.isLocked = driver.isFollowing = false;
    SdpRun run = runSdp("Desk", streams, driver);
    CHECK(run.status == 0 && has(run.out, kGrandmaster) && has(run.err, "PTP is unlocked now. The description names the last grandmaster"),
          "got: " << run.err);
    driver.isFollowing = true;
    run = runSdp("Desk", streams, driver);
    CHECK(run.status == 0 && has(run.out, kGrandmaster) && has(run.err, "PTP is unlocked now. The driver follows the") &&
              !has(run.err, "the last grandmaster"),
          "got: " << run.err);
    driver.isFollowing = false;
    driver.isLocked.reset();
    run = runSdp("Desk", streams, driver);
    CHECK(run.status == 0 && has(run.out, kGrandmaster) && !has(run.err, "PTP is unlocked") &&
              has(run.err, "the log doesn't say whether PTP is locked now"),
          "got: " << run.err);
    driver.grandmaster.reset();
    run = runSdp("Desk", streams, driver);
    CHECK(run.status == 0 && !has(run.out, "refclk:ptp") && !has(run.out, "mediaclk") &&
              has(run.out, "a=ts-refclk:localmac=00-11-22-33-44-55\r\n") && has(run.err, "names no grandmaster"),
          "without PTP it names the Mac's clock and warns, got: " << run.out << run.err);
    driver = lockedDriver();
    driver.isFileNewer = true;
    run = runSdp("Desk", streams, driver);
    CHECK(run.status == 0 && !run.out.empty() && has(run.err, "changed as or after Core Audio started"),
          "got: " << run.err);

    auto odd = streams;
    odd[0].config->sdp.sessionName = "De\x1b[2Jsk";
    run = runSdp("239.69.1.2", odd, lockedDriver());
    CHECK(run.status == 0 && has(run.out, "s=De?[2Jsk\r\n") && !has(run.out, "\x1b") && has(run.err, "control characters"),
          "a control character in the name, got: " << run.err);
}

// As in sdpSources(), but for the driver
void testSdpFollowsTheChosenAddress() {
    std::cout << "#603: sdp names the address that the stream is sent from, and its interface" << std::endl;
    const TestSupport::FakeAddresses::Mac mac{0x02, 0x11, 0x22, 0x33, 0x44, 0xAB};
    const TestSupport::FakeAddresses fake({"192.168.1.5", "10.0.0.5"}, nullptr, &mac);
    const auto runWith = [](const std::string& setting) {
        DriverNow driver = lockedDriver();
        driver.grandmaster.reset();  // so that the description has the MAC address
        driver.isLocked = driver.isFollowing = false;
        const SdpSources sources{[driver] { return driver; }, NetworkInterfaceDetection::resolveIPv4Address,
                                 NetworkInterfaceDetection::getMACAddressForIPAddress};
        Args args;
        args.positional = {"Desk"};
        std::ostringstream out;
        std::ostringstream err;
        const int status = printSdp(args, {savedSend("Desk", "239.69.1.2", setting)}, sources, out, err);
        return SdpRun{status, out.str(), err.str()};
    };
    const auto names = [&](const std::string& setting, const std::string& address) {
        const SdpRun run = runWith(setting);
        CHECK(run.status == 0 && has(run.out, " IN IP4 " + address + "\r\ns=Desk\r\n") &&
                  has(run.out, "a=source-filter: incl IN IP4 239.69.1.2 " + address + "\r\n") &&
                  has(run.out, "a=ts-refclk:localmac=02-11-22-33-44-AB\r\n"),
              setting << " should give " << address << ", got: " << run.out << run.err);
    };
    names("192.168.1.5", "192.168.1.5");
    names("10.0.0.5", "10.0.0.5");
    names(fake.interfaceName(), "192.168.1.5");

    const SdpRun gone = runWith("10.0.0.6");
    CHECK(gone.status == 1 && gone.out.empty() &&
              gone.err == "no description printed: this Mac doesn't have the address 10.0.0.6 now\n",
          "an address the Mac doesn't have, got: " << gone.out << gone.err);
}

void testSdpRefusals() {
    std::cout << "#581: sdp prints no description that may be wrong" << std::endl;
    const auto refused = [](const SdpRun& run, const std::string& reason) {
        CHECK(run.status == 1 && run.out.empty() && has(run.err, reason),
              "expected <" << reason << ">, got: " << run.err);
    };
    const std::vector<SavedStreamEntry> streams = {savedSend("Desk", "239.69.1.2", "en9")};
    const SdpRun misspelled = runSdp("Dask", streams, lockedDriver());
    refused(misspelled, "no send stream has the name or address Dask");
    CHECK(!has(misspelled.err, "can't be read"), "every entry can be read, got: " << misspelled.err);
    auto changed = streams;
    changed.push_back(kUnreadable);
    refused(runSdp("Dask", changed, lockedDriver()), "1 entry in streams.json can't be read");
    changed.push_back(kUnreadable);
    refused(runSdp("Dask", changed, lockedDriver()), "2 entries in streams.json can't be read");
    changed = streams;
    changed[0].config->sdp.direction = "recvonly";
    refused(runSdp("Desk", changed, lockedDriver()), "no send stream");
    changed = streams;
    changed[0].config->enabled = false;
    refused(runSdp("Desk", changed, lockedDriver()), "the driver doesn't send this stream: it is disabled");
    // The driver may still have the stream from before the file changed
    for (const bool isStartKnown : {true, false}) {
        DriverNow older = lockedDriver();
        older.isStartKnown = isStartKnown;
        older.isFileNewer = isStartKnown;
        const SdpRun run = runSdp("Desk", changed, older);
        refused(run, "it is disabled in streams.json");
        refused(run, isStartKnown ? "The file changed as or after Core Audio started, so the driver may still send"
                                  : "It isn't known whether the file changed after Core Audio started, so the");
        CHECK(!has(run.err, "doesn't send"), "that isn't known, got: " << run.err);
    }
    changed[0].config->sdp.sessionName = "Old";
    changed.push_back(streams[0]);
    CHECK(has(runSdp("239.69.1.2", changed, lockedDriver()).out, "s=Desk\r\n"), "a disabled one is no second match");
    changed = {savedSend("Desk", "239.69.1.2", "en9"), savedSend("Desk", "239.69.1.3", "en9")};
    refused(runSdp("Desk", changed, lockedDriver()), "  239.69.1.3:5004  Desk\n");
    changed = streams;
    changed[0].config->sdp.numChannels = 9;
    refused(runSdp("Desk", changed, lockedDriver()), "at most 8 channels");
    for (const char* address : {"0.1.2.3", "240.0.0.1", "255.255.255.255"}) {
        refused(runSdp("Desk", {savedSend("Desk", address, "en9")}, lockedDriver()), "its address is neither");
    }

    refused(runSdp("Desk", streams, lockedDriver(), ""), "en9 has no IPv4 address");
    refused(runSdp("Desk", streams, DriverNow{}), "the driver isn't loaded");
    DriverNow driver;
    driver.isHanging = true;
    const SdpRun hanging = runSdp("Desk", streams, driver);
    refused(hanging, "Core Audio doesn't answer");
    CHECK(!has(hanging.err, "isn't loaded"), "that isn't known, got: " << hanging.err);
    driver = lockedDriver();
    driver.sampleRate = 96000;
    refused(runSdp("Desk", streams, driver), "the stream is 48 kHz and the device runs at 96 kHz");
    driver.sampleRate.reset();
    refused(runSdp("Desk", streams, driver), "can't read the device's sample rate");
    driver = lockedDriver();
    driver.isLogReadable = false;
    refused(runSdp("Desk", streams, driver), "can't read the driver's log");
    driver.isStartKnown = false;
    const SdpRun noStart = runSdp("Desk", streams, driver);
    refused(noStart, "can't tell when Core Audio started");
    CHECK(!has(noStart.err, "sudo"), "sudo doesn't help there, got: " << noStart.err);
    driver = lockedDriver();
    driver.grandmaster.reset();
    driver.isLocked = driver.isFollowing = driver.isClockKnown = false;
    refused(runSdp("Desk", streams, driver), "the log has no PTP line since Core Audio started");
    driver = lockedDriver();
    driver.grandmaster.reset();
    refused(runSdp("Desk", streams, driver), "doesn't say which grandmaster");
    driver.isLocked = false;
    refused(runSdp("Desk", streams, driver), "doesn't say which grandmaster");
}

void testSdpRefusedStreams() {
    std::cout << "#581: sdp has no description of a stream that the driver refused because of another" << std::endl;
    const auto desk = savedSend("Desk", "239.69.1.2", "en9");
    const auto refused = [&](const SavedStreamEntry& first, const std::string& reason) {
        const SdpRun run = runSdp("Desk", {first, desk}, lockedDriver());
        CHECK(run.status == 1 && run.out.empty() && has(run.err, reason),
              "expected <" << reason << ">, got: " << run.err);
    };
    const auto printed = [&](const std::vector<SavedStreamEntry>& streams, const std::string& what) {
        const SdpRun run = runSdp("Desk", streams, lockedDriver());
        CHECK(run.status == 0 && has(run.out, "s=Desk\r\n"), what << ", got: " << run.err);
    };
    const auto overlapping = savedSend("Booth", "239.69.1.3", "en9", 1);
    refused(overlapping, "'Booth' was using its output channel 2 when it was loaded");
    printed({desk, overlapping}, "the first in the file has the channels");

    auto other = savedSend("Booth", "239.69.1.3", "en9", 2);
    printed({other, desk}, "other channels");
    other.config->mapping.streamID = desk.config->mapping.streamID;
    refused(other, "the same streamID in streams.json as 'Booth'");
    other.config->sdp.direction = "recvonly";
    refused(other, "the same streamID in streams.json as 'Booth'");
    refused(savedSend("Booth", "239.69.1.2", "en9", 2), "'Booth' already uses its address and port");
    DriverNow older = lockedDriver();
    older.isFileNewer = true;
    const SdpRun run = runSdp("Desk", {overlapping, desk}, older);
    CHECK(run.status == 1 && run.out.empty() && has(run.err, "may still send") && !has(run.err, "doesn't send"),
          "the file changed, got: " << run.err);

    // Streams that the driver doesn't load take nothing
    other = overlapping;
    other.config->enabled = false;
    printed({other, desk}, "a disabled stream holds no channels");
    other = overlapping;
    other.config->sdp.sampleRate = 96000;
    printed({other, desk}, "nor does one at another rate");
    printed({savedSend("Booth", "240.0.0.1", "en9", 1), desk}, "nor does one to an address that no stream can use");
    other = overlapping;
    other.config->sdp.direction = "recvonly";
    printed({other, desk}, "a receive stream has input channels");
    printed({kUnreadable, desk}, "an entry that can't be read");
}

// Another process, as the other tests need their own variables
void testOwnVariables() {
    std::cout << "#27: aes67ctl as root doesn't use the variables that move its files" << std::endl;
    const auto codeAfter = [](uid_t user) {
        const pid_t child = fork();
        if (child == 0) {
            setenv("AES67_CONFIG_PATH", "/tmp/other.json", 1);
            setenv("AES67_IFCONFIG_PATH", "/tmp/program", 1);
            setenv("AES67_", "", 1);
            setenv("NOT_AES67_CONFIG_PATH", "kept", 1);
            dropOwnVariables(user);
            const int left = (getenv("AES67_CONFIG_PATH") ? 1 : 0) + (getenv("AES67_IFCONFIG_PATH") ? 1 : 0) +
                             (getenv("AES67_") ? 1 : 0);
            _exit(getenv("NOT_AES67_CONFIG_PATH") ? left : 9);
        }
        int status = -1;
        return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };
    CHECK(codeAfter(0) == 0, "root has none of them, and all others");
    CHECK(codeAfter(501) == 3, "another user keeps them");
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);  // RtspTestServer writes to connections the client has closed
    testArgs();
    testNewProblems();
    testKeepAliveLoop();
    testSetupPlan();
    testOwnVariables();
    testParsers();
    testHealthyMac();
    testProblems();
    testConfiguredInterfaces();
    testMissingInterfaces();
    testSeveralInterfaces();
    testDriverState();
    testKeepAliveService();
    testCommandLimit();
    testPacketParsing();
    testPtpLog();
    testPtpLogPredicate();
    testDriverLogLines();
    testLockText();
    testLostLockLine();
    testRepeatedLockLines();
    testFailedSends();
    testGrandmasterText();
    testNoLockAdvice();
    testBrowseLines();
    testPlayCheckPtp();
    testPlayCheckFormat();
    testPlayCheckInputsAndPackets();
    testOtherSender();
    testStatusText();
    testUnplayablePackets();
    testSendFromThisMac();
    testOwnSound();
    testNoPacketsText();
    testSilentDante();
    testUnreadableStream();
    testListedUnreadable();
    testUnreadableSenders();
    testFindUnreadableSession();
    testRavennaUrl();
    testRavennaStreams();
    testBrowseEndsEarly();
    testHttpGet();
    testNmosRegistry();
    testNmosDevices();
    testBrowseNmos();
    testBrowseOwnStream();
    testBrowseUnreadable();
    testLocalNetworkCheck();
    testBrowseJson();
    testAppSamples();
    testListedOnce();
    testLongVersions();
    testPickOffer();
    testFindSession();
    testDescribeSend();
    testClockLog();
    testPrintSdp();
    testSdpFollowsTheChosenAddress();
    testSdpRefusals();
    testSdpRefusedStreams();
    std::cout << "aes67ctl: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
