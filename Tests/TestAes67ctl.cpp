/// @file TestAes67ctl.cpp
/// @brief aes67ctl's checks and packet parsing, from captured command output.

#include "../Tools/aes67ctl/Browse.h"
#include "../Tools/aes67ctl/Checks.h"
#include "../Tools/aes67ctl/Dante.h"
#include "../Tools/aes67ctl/PacketProbe.h"
#include "../Tools/aes67ctl/PlayCheck.h"
#include <algorithm>
#include <iostream>
#include <string>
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

int main() {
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
    std::cout << "aes67ctl: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
