/// @file TestAes67ctl.cpp
/// @brief aes67ctl's checks and packet parsing, from captured command output.

#include "../Tools/aes67ctl/Browse.h"
#include "../Tools/aes67ctl/Checks.h"
#include "../Tools/aes67ctl/Dante.h"
#include "../Tools/aes67ctl/PacketProbe.h"
#include "../Tools/aes67ctl/PlayCheck.h"
#include "../Tools/aes67ctl/Ravenna.h"
#include "RtspTestServer.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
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

void testParsers() {
    std::cout << "ifconfig and route output are read for bridges and routes" << std::endl;
    CHECK(bridgeOf(kBridgedIfconfig, "en9") == "bridge100", "en9 is a member of bridge100");
    CHECK(bridgeOf(kBridgedIfconfig, "en19") == "bridge100", "en19 too");
    CHECK(bridgeOf(kBridgedIfconfig, "en1").empty(), "en1 is not (a prefix of en19 is no match)");
    CHECK(bridgeOf(kBridgedIfconfig, "lo0").empty(), "lo0 is not");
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
}

void testProblems() {
    std::cout << "Each known pitfall is reported" << std::endl;
    Facts bridged = healthy();
    bridged.bridge = "bridge100";
    bridged.internetSharing = true;
    auto findings = diagnose(bridged);
    CHECK(hasFailure(findings) && mentions(findings, Finding::Level::Fail, "member of bridge100"), "a bridged interface fails");
    CHECK(!mentions(findings, Finding::Level::Warn, "Internet Sharing is on"), "the bridge finding covers sharing");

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

    Facts rootOwned = healthy();
    rootOwned.configDirOwnedByDriver = false;
    CHECK(mentions(diagnose(rootOwned), Finding::Level::Warn, "_coreaudiod"), "a root-owned config directory warns");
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
}

}  // namespace

// #173: status shows the last path delay message next to the last lock change
void testPtpLog() {
    const std::string prefix = " Df coreaudiod[123:4567] [com.aes67driver:driver] PTP: ";
    const std::string waiting = "2026-12-15 10:00:05.123" + prefix + "path delay: being measured, M answers Delay_Req\n";
    const std::string locked = "2026-12-15 10:00:10.123" + prefix + "locked to grandmaster G via M, path delay 62.0 us\n";
    const std::string stopped = "2026-12-15 11:00:00.123" + prefix + "path delay: not measured: M stopped\n";
    const std::string lost = "2026-12-15 12:00:00.123" + prefix + "not locked (no master); PTP lets go of the clock\n";
    const std::string acquiring = "2026-12-15 12:00:00.123" + prefix + "not locked (acquiring); PTP lets go of the clock\n";

    PtpLog log = parsePtpLog("Timestamp Ty Process[PID:TID]\n" + waiting + locked);
    CHECK(log.lock == "locked to grandmaster G via M, path delay 62.0 us", "the lock line (" << log.lock << ")");
    CHECK(log.pathDelay == "being measured, M answers Delay_Req, logged 2026-12-15 10:00:05",
          "the path delay line and its time (" << log.pathDelay << ")");
    log = parsePtpLog(waiting + locked + stopped);
    CHECK(log.lock.rfind("locked", 0) == 0 && log.pathDelay == "not measured: M stopped, logged 2026-12-15 11:00:00",
          "the last path delay line wins (" << log.pathDelay << ")");
    CHECK(parsePtpLog(stopped + acquiring).pathDelay.rfind("not measured", 0) == 0, "kept while acquiring");
    log = parsePtpLog(waiting + locked + lost);
    CHECK(log.lock.rfind("not locked (no master)", 0) == 0 && log.pathDelay.empty(), "gone with the master");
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

    // #321: another domain has a master and ours has none
    const std::string hint = "2026-12-15 14:00:00.123" + prefix + "no master on domain 0; Announces on domain 1 from grandmaster G\n";
    log = parsePtpLog(waiting + locked + hint);
    CHECK(log.otherDomain == "no master on domain 0; Announces on domain 1 from grandmaster G, logged 2026-12-15 14:00:00",
          "the other domain and the time (" << log.otherDomain << ")");
    CHECK(log.lock.rfind("locked", 0) == 0 && log.pathDelay.empty(), "the lock line stays, the path delay goes");
    CHECK(!parsePtpLog(hint + lost).otherDomain.empty(), "kept when the lock is lost for want of a master");
    CHECK(parsePtpLog(hint + locked).otherDomain.empty(), "gone once locked");
    CHECK(parsePtpLog(hint + acquiring).otherDomain.empty(), "gone once there is a master to acquire");
    CHECK(parsePtpLog(hint + waiting).otherDomain.empty(), "gone once a path delay is measured");
    CHECK(parsePtpLog(waiting + locked + lost).otherDomain.empty(), "a lost lock alone is not about another domain");
    CHECK(parsePtpLog("").lock.empty() && parsePtpLog("").pathDelay.empty(), "nothing logged: nothing");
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
    mac.ptp->enabled = false;
    check(onOurClock(), mac, follows + "0, and PTP is off here");
    mac.ptp.reset();
    check(onOurClock(), mac, "PTP: not checked, ptp.json can't be read");

    mac = lockedMac();
    mac.ptp->enabled = false;
    check(discovered("Stage", "239.69.12.1", 48000, 1).sdp, mac, "");  // it names no clock
    SDPSession own = discovered("Stage", "239.69.12.1", 48000, 1).sdp;
    own.ptpDomain = -1;
    own.otherRefClocks = {"localmac=00-1D-C1-12-34-56"};
    check(own, lockedMac(), "PTP: its clock (localmac=00-1D-C1-12-34-56) can't be checked");

    CHECK(lockedGrandmaster(std::string("locked to grandmaster ") + kOurMaster + " via M, path delay 62.0 us") == kOurMaster,
          "the grandmaster is read from the lock line");
    CHECK(lockedGrandmaster("not locked (no master); PTP lets go of the clock").empty() && lockedGrandmaster("").empty(),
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
        RavennaStreams streams([&services] { return services; });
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
        RavennaStreams streams([&services] { return services; });
        const auto found = readUntil(streams, 1, start);
        CHECK(found.sessions.size() == 1 && found.failures.empty(), "a device's other address is tried at once");
    }
    {
        // More sessions than are asked at once, on a device that never answers
        std::vector<MdnsService> services;
        for (int i = 0; i < 40; ++i) services.push_back({"A" + std::to_string(i), {"127.0.0.1"}, silent.port()});
        RavennaStreams streams([&services] { return services; }, std::chrono::seconds(2));
        const auto before = RavennaClock::now();
        streams.take(start);
        CHECK(RavennaClock::now() - before < std::chrono::seconds(1), "take() doesn't wait for a silent device");
        CHECK(streams.waiting(), "though it is being asked");
        // 4 are being asked, and with no time to ask more the others are named
        const auto found = streams.finish(std::chrono::seconds(0));
        CHECK(RavennaClock::now() - before < std::chrono::seconds(10), "nor does finish(), for longer than the timeout");
        CHECK(timesIn(found.failures, "    no stream description over RTSP\n") == 4 &&
                  timesIn(found.failures, "    not read over RTSP before browse ended: browse for longer\n") == 36,
              "each session is accounted for: " << found.failures);
    }
    {
        // The end comes when only the first few sessions have been asked
        std::vector<MdnsService> services;
        for (int i = 0; i < 20; ++i) services.push_back({"A" + std::to_string(i), here, server.port()});
        RavennaStreams streams([&services] { return services; });
        const size_t early = streams.take(start).sessions.size();
        const auto found = streams.finish(std::chrono::seconds(20));
        CHECK(early + found.sessions.size() == 20 && found.failures.empty(),
              "finish() reads the sessions not asked yet: " << found.sessions.size() << found.failures);
    }
    {
        const std::vector<MdnsService> services{{"Stage", {"127.0.0.2", "127.0.0.1"}, server.port()}};
        RavennaStreams streams([&services] { return services; });
        streams.take(start);
        const auto found = streams.finish(std::chrono::seconds(20));
        CHECK(found.sessions.size() == 1 && found.failures.empty(), "finish() tries a device's other address too");
        RavennaStreams brief([&services] { return services; }, std::chrono::milliseconds(500));
        brief.take(start);
        const std::string failures = brief.finish(std::chrono::seconds(0)).failures;
        CHECK(failures == "RAVENNA stream  127.0.0.2  Stage\n"
                          "    not read over RTSP before browse ended: browse for longer\n",
              "without time for it, the device isn't said to have failed: " << failures);
    }
    {
        const std::vector<MdnsService> services{{"Evil\x1b[2J", here, missing.port()}, {"Junk", here, junk.port()}};
        RavennaStreams streams([&services] { return services; });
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
        // Sessions of one device beyond its share wait; another device's don't
        std::vector<MdnsService> services;
        for (int i = 0; i < 40; ++i) services.push_back({"A" + std::to_string(i), here, silent.port()});
        services.push_back({"Stage", {"localhost"}, server.port()});  // so its address isn't the silent one's
        RavennaStreams streams([&services] { return services; }, std::chrono::seconds(5));
        const auto before = RavennaClock::now();
        std::vector<DiscoveredSession> sessions;
        while (sessions.empty() && RavennaClock::now() - before < std::chrono::seconds(4)) {
            sessions = streams.take(start).sessions;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(sessions.size() == 1, "a silent device with many sessions doesn't hold up another device");
    }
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
                            [] { return std::vector<MdnsService>{}; }, [&services] { return services; });
    std::cout.rdbuf(stdoutBuffer);
    CHECK(code == 0 && timesIn(out.str(), "  127.0.0.1  Stage\n") == 9, "all 9 are listed: " << out.str());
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
    ListedStreams listed;
    listed.isNews(first, Over::Rtsp);
    CHECK(!listed.isNews(stream(1, "7", "169.254.1.2"), Over::Sap), "the same o= line from the device's other address");
    CHECK(!ListedStreams(listed).isNews(first, Over::Rtsp), "the same session read again");
    CHECK(listed.isNews(stream(1, "7", "10.46.70.50", "239.69.1.2"), Over::Rtsp), "another group is another stream");
    CHECK(listed.isNews(stream(1, "8", "10.46.70.51"), Over::Rtsp), "so is another device on the same group");
    // The listener has already left out what is no change
    CHECK(listed.isNews(first, Over::Sap), "a change over SAP is listed even if the version stayed");
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);  // RtspTestServer writes to connections the client has closed
    testParsers();
    testHealthyMac();
    testProblems();
    testPacketParsing();
    testPtpLog();
    testBrowseLines();
    testPlayCheckPtp();
    testPlayCheckFormat();
    testPlayCheckInputsAndPackets();
    testSilentDante();
    testRavennaUrl();
    testRavennaStreams();
    testBrowseEndsEarly();
    testListedOnce();
    std::cout << "aes67ctl: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
