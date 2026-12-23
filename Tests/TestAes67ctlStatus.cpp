/// @file TestAes67ctlStatus.cpp
/// @brief What `aes67ctl status` prints with the driver's own messages (#27),
/// from the sample files in Tests/ControlMessages. Needs no driver.

#include "../Tools/aes67ctl/LiveStatus.h"
#include "../Tools/aes67ctl/SetupPlan.h"
#include "../Tools/aes67ctl/StatusReport.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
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

constexpr uint64_t kMadeAt = 1766400000123;  // in the samples
constexpr auto kTime = std::chrono::milliseconds(2000);
constexpr const char* kUsesLog = ", so the ptp line comes from the log";

std::string sample(const std::string& name) {
    std::ifstream file(std::string(AES67_CONTROL_MESSAGES_DIR) + "/" + name + ".json", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(!text.empty(), "can't read the sample " << name);
    return text;
}

/// `text` with the first `from` replaced, which must be there.
std::string with(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    CHECK(at != std::string::npos, "the sample has no " << from);
    return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

/// Stands in for the driver and the clock. Each sleep moves the clock on.
struct FakeDriver {
    std::string info = sample("aesi");
    std::string status = sample("aess");
    std::string list = sample("aesl");
    uint64_t nowMs = kMadeAt + 500;
    int renewedAfter = -1;  ///< sleeps until `status` gets a new time. -1: never
    std::string renewedAs;  ///< what it is then, if not the same
    int sleeps = 0;
    std::map<uint32_t, PropertyText::State> states;  ///< for one that isn't Read

    LiveAnswer read() {
        LiveSources sources;
        sources.read = [this](uint32_t selector) -> PropertyText {
            if (const auto state = states.find(selector); state != states.end()) return {state->second, ""};
            if (selector == Control::kInfoPropertySelector) return {PropertyText::State::Read, info};
            return {PropertyText::State::Read, selector == Control::kStatusPropertySelector ? status : list};
        };
        sources.nowMs = [this] { return nowMs; };
        sources.sleep = [this](std::chrono::milliseconds time) {
            nowMs += static_cast<uint64_t>(time.count());
            if (++sleeps != renewedAfter) return;
            if (!renewedAs.empty()) status = renewedAs;
            status = with(status, std::to_string(kMadeAt), std::to_string(nowMs));
        };
        return readLiveStatus(sources);
    }
};

DriverState loadedDriver() {
    DriverState state;
    state.loaded = true;
    return state;
}

std::string driverRows(const LiveAnswer& answer, const PtpLog& log = {}, const std::string& fileProblem = "",
                       const ClockSourceSetting& clockSource = {}) {
    std::ostringstream out;
    const PtpLog ptp = answer.live ? ptpFromDriver(answer.live->status, log) : log;
    printDriverRows(out, loadedDriver(), answer, ptp, clockSource, fileProblem);
    return out.str();
}

/// The streams of aesl.json as streams.json has them, the readable ones
std::vector<ProbedStream> savedStreams() {
    std::vector<ProbedStream> streams;
    const auto list = JsonValue::parse(sample("aesl"));
    for (const auto& item : *list->find("streams")->asArray()) {
        if (const auto config = StreamConfigManager::configFromJSON(*item.find("entry"))) streams.push_back({*config, {}});
    }
    CHECK(streams.size() == 3, "three of the four entries can be read, got " << streams.size());
    streams.resize(3);
    streams[0].result = {true, 2000, -20.0, "", ""};
    streams[1].config.networkInterface = "en7";
    return streams;
}

std::string streamRows(const std::vector<ProbedStream>& streams, const std::optional<LiveStatus>& live) {
    std::ostringstream out;
    printStreamRows(out, streams, live, kTime, true, [](const std::string& setting, const std::string&) {
        NetworkInterfaceDetection::InterfaceState state;
        state.name = setting;
        state.ipv4 = "192.168.1.20";
        return std::optional<NetworkInterfaceDetection::InterfaceState>(state);
    });
    return out.str();
}

void expect(const std::string& got, const std::string& expected, const std::string& what) {
    CHECK(got == expected, what << ", got:\n" << got << "expected:\n" << expected);
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void testSamplePtp() {
    std::cout << "PTP and the clock from the samples" << std::endl;
    FakeDriver driver;
    const LiveAnswer answer = driver.read();
    CHECK(answer.live && answer.problem.empty(), "the samples are read: " << answer.problem);
    CHECK(driver.sleeps == 0, "a new status needs no second read");
    if (!answer.live) return;
    CHECK(!needsLog(answer.live->status), "the log isn't needed with a lock");
    expect(driverRows(answer, {}, "no ptp.json now"),
           "ptp      locked to grandmaster 00-1D-C1-FF-FE-D1-7B-F3, path delay 1.3 us, offset -0.12 samples\n"
           "delay    being measured, 00-1D-C1-FF-FE-D1-7B-F3 answers Delay_Req\n"
           "clock    48000 Hz, follows PTP\n",
           "a lock");

    driver.status = sample("aess-no-master");
    expect(driverRows(driver.read()),
           "ptp      not locked (no master)\n"
           "ignored  grandmaster 00-1D-C1-FF-FE-D1-7B-F3 announced from 192.168.1.66 (priority1 128, clockClass 6): "
           "not in expectedGrandmasters\n"
           "domain   no master on domain 0; Announces on domain 1 from grandmaster 00-1D-C1-FF-FE-D1-7B-F3\n"
           "clock    48000 Hz, follows neither PTP nor a stream\n",
           "no master");
}

void testPtpStates() {
    std::cout << "The other states of PTP" << std::endl;
    const auto rows = [](const std::string& status, const PtpLog& log = {}, const std::string& fileProblem = "") {
        FakeDriver driver;
        driver.status = status;
        driver.renewedAfter = 5;  // PTP that doesn't receive is read twice
        return driverRows(driver.read(), log, fileProblem);
    };
    const std::string locked = sample("aess");
    CHECK(has(rows(with(locked, "\"locked\"", "\"acquiring\"")), "ptp      not locked (acquiring)\n"), "acquiring");
    const std::string holdover = rows(with(locked, "\"locked\"", "\"holdover\""));
    CHECK(has(holdover, "ptp      locked to grandmaster 00-1D-C1-FF-FE-D1-7B-F3, but it gives no usable time now"),
          "holdover isn't a plain lock: " << holdover);

    PtpLog log;
    log.cannotStart = "last failed on 'en9': no such interface, logged 2026-11-18 15:08:16";
    log.sendFailure = "as the grandmaster fails on 'en9' (No route to host), still trying";
    log.lock = "locked to grandmaster 11-11-11-11-11-11-11-11 via x";
    const std::string deaf = with(locked, "\"receiving\": true", "\"receiving\": false");
    const std::string deafRows = rows(deaf, log, "interface en9 in ptp.json not found");
    CHECK(deafRows.rfind("ptp      not locked (interface not usable); interface en9 in ptp.json not found\n"
                         "start    last failed on 'en9': no such interface, logged 2026-11-18 15:08:16\n", 0) == 0,
          "the log has the reason, and its older lock isn't shown: " << deafRows);
    const std::string own = with(locked, "\"isGrandmaster\": false", "\"isGrandmaster\": true");
    const std::string ownRows = rows(own, log);
    CHECK(has(ownRows, "ptp      locked to grandmaster 00-1D-C1-FF-FE-D1-7B-F3 via this Mac, which is the grandmaster: "
                       "domain 0 had none\nsending  as the grandmaster fails on 'en9'"),
          "this Mac as the grandmaster: " << ownRows);
    log.readable = false;
    CHECK(has(rows(own, log), "sending  unknown: can't read the log"), "no silence about sends that aren't known");
    CHECK(has(rows(deaf, log), "start    unknown: can't read the log"), "nor about a failed start");

    FakeDriver driver;
    driver.status = "{\"madeAtMs\": " + std::to_string(kMadeAt) +
                    ", \"clock\": {\"source\": \"stream\", \"sampleRate\": 96000, \"stable\": false, \"domain\": 0}, "
                    "\"streams\": []}";
    const LiveAnswer off = driver.read();
    expect(driverRows(off, {}, "no ptp.json now"),
           "ptp      off; no ptp.json now\nclock    96000 Hz, follows a receive stream, not stable yet\n", "PTP is off");
    CHECK(has(driverRows(off), "ptp      off in the running driver\n"), "or was turned on since");
    CHECK(has(driverRows(off, {}, "", {ClockSourceSetting::Kind::Mac, {}}),
              "ptp      off: \"clockSource\" in streams.json is \"mac\"\n"), "or clockSource says so");
}

void testSampleStreams() {
    std::cout << "The streams from the samples" << std::endl;
    FakeDriver driver;
    driver.list = with(driver.list, "\"networkInterface\": \"\"", "\"networkInterface\": \"en7\"");
    const std::string without =
        "receive  239.69.1.1  2 ch  inputs 1-2  en0  1000 packets/s, peak -20.0 dBFS\n"
        "send     239.69.1.2  8 ch  outputs 1-8  en7  can't listen on the group\n"
        "receive  239.69.1.3  1 ch  inputs 3  disabled\n";
    expect(streamRows(savedStreams(), std::nullopt), without, "without the driver's status, the rows are as before");
    expect(streamRows(savedStreams(), driver.read().live),
           "receive  239.69.1.1  2 ch  inputs 1-2  en0  1000 packets/s, peak -20.0 dBFS\n"
           "         running, 360000 packets received, 3 lost, 4 late, 7 read too late to play, 5 early, "
           "6 from another sender, 1 malformed, 2 out of order, 8 timing restarts\n"
           "send     239.69.1.2  8 ch  outputs 1-8  en7  can't listen on the group\n"
           "         not running: No network interface \"en7\"\n"
           "receive  239.69.1.3  1 ch  inputs 3  disabled\n",
           "the driver's row is below each");
}

void testStreamStates() {
    std::cout << "Streams that wait, and files that changed since" << std::endl;
    std::vector<ProbedStream> streams = savedStreams();
    streams.resize(1);
    FakeDriver driver;
    const std::string status = driver.status;
    driver.status = with(status, "\"running\"", "\"waitingForIO\"");
    CHECK(has(streamRows(streams, driver.read().live), "\n         waiting for an app to use the device\n"),
          "waiting isn't a fault: " << streamRows(streams, driver.read().live));
    driver.status = with(with(status, "\"connected\": true", "\"connected\": false"), "\"lastPacketAgeMs\": 1",
                         "\"lastPacketAgeMs\": 12345");
    CHECK(has(streamRows(streams, driver.read().live), "360000 packets received, the last one 12 s ago, 3 lost"),
          "packets that stopped: " << streamRows(streams, driver.read().live));

    // The ID in capitals is the same ID
    driver.status = status;
    driver.status = with(status, "bbbbbbbb-cccc-dddd-eeee-ffffffffffff", "BBBBBBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF");
    CHECK(driver.read().live.has_value(), "an ID in capitals is read");

    driver.status = status;
    streams[0].config.sdp.port = 5006;
    CHECK(has(streamRows(streams, driver.read().live), "8 timing restarts. This is with its settings from before "
                                                      "streams.json changed\n"),
          "a changed entry: " << streamRows(streams, driver.read().live));
    streams[0].config.sdp.port = 5004;
    streams[0].config.mapping.streamID = StreamID::generate();
    const std::string added = streamRows(streams, driver.read().live);
    CHECK(has(added, "dBFS\n         not loaded: run sudo aes67ctl restart"), "a new entry: " << added);
    CHECK(has(added, "receive  239.69.1.1  2 ch  inputs 1-2  no longer in streams.json\n         running, 360000"),
          "a removed entry that still runs: " << added);

    // A send stream that runs, but can't be heard here
    streams = {savedStreams()[1]};
    streams[0].config.networkInterface.clear();
    driver.status = with(status, "\"startFailed\"", "\"running\"");
    driver.list = with(driver.list, ",\n\"notRunningReason\": \"No network interface \\\"en7\\\"\"", "");
    CHECK(has(streamRows(streams, driver.read().live),
              "         running, 48000 packets sent, 2 failed to send, 9 skipped\n"), "send counters");
    streams[0].config.networkInterface = "en7";
    streams[0].result.joined = true;
    driver.list = with(driver.list, "\"networkInterface\": \"\"", "\"networkInterface\": \"en7\"");
    const std::string unheard = streamRows(streams, driver.read().live);
    CHECK(has(unheard, "en7  no packets\n") && has(unheard, "2 failed to send, 9 skipped\n"),
          "sends that fail are the reason, not a permission: " << unheard);
    const std::string failing = driver.status;
    driver.status = with(failing, "\"sendErrors\": 2", "\"sendErrors\": 0");
    const std::string sending = streamRows(streams, driver.read().live);
    CHECK(has(sending, "9 skipped, but none is heard here. Does this terminal"), "sends that work: " << sending);
    driver.status = with(driver.status, "\"packetsSent\": 48000", "\"packetsSent\": 0");
    const std::string unsent = streamRows(streams, driver.read().live);
    CHECK(has(unsent, " 0 packets sent, 9 skipped\n"), "nothing sent yet, so nothing to hear: " << unsent);
}

void testChangedOnDisk() {
    std::cout << "Entries that changed since the driver loaded them" << std::endl;
    constexpr const char* kNotice = ". This is with its settings from before streams.json changed\n";
    FakeDriver driver;
    const ProbedStream loaded = savedStreams()[0];
    CHECK(!has(streamRows({loaded}, driver.read().live), kNotice), "no notice for the same settings");
    const std::vector<std::pair<const char*, void (*)(PersistedStreamConfig&)>> changes{
        {"source address", [](PersistedStreamConfig& s) { s.sdp.sourceAddress = "10.0.0.5"; }},
        {"group", [](PersistedStreamConfig& s) { s.sdp.connectionAddress = "239.69.1.9"; }},
        {"packet time", [](PersistedStreamConfig& s) { s.sdp.ptime = 0.125; }},
        {"TTL", [](PersistedStreamConfig& s) { s.sdp.ttl = 3; }},
        {"DSCP", [](PersistedStreamConfig& s) { s.dscp = 10; }},
        {"trim", [](PersistedStreamConfig& s) { s.trimDb = -6.5; }},
        {"interface", [](PersistedStreamConfig& s) { s.networkInterface = "en9"; }},
        {"first channel", [](PersistedStreamConfig& s) { s.mapping.deviceChannelStart = 4; }},
        {"off", [](PersistedStreamConfig& s) { s.enabled = false; }}};
    for (const auto& [name, change] : changes) {
        ProbedStream changed = loaded;
        change(changed.config);
        const std::string rows = streamRows({changed}, driver.read().live);
        CHECK(has(rows, "         running, 360000 packets received") && has(rows, kNotice), name << ", got: " << rows);
    }

    // The driver has the third as turned off
    ProbedStream turnedOn = savedStreams()[2];
    turnedOn.config.enabled = true;
    driver.status = with(driver.status, "bbbbbbbb-cccc", "cccccccc-cccc");  // so it isn't loaded
    const std::string rows = streamRows({turnedOn}, driver.read().live);
    CHECK(has(rows, std::string("         not running: Turned off in streams.json") + kNotice), "turned on, got: " << rows);
}

void testStreamsAlike() {
    std::cout << "Two streams on one address, and two with one ID" << std::endl;
    FakeDriver driver;
    // The third as a second stream on the address of the first, waiting for an app
    driver.list = with(with(driver.list, "239.69.1.3", "239.69.1.1"), "\"enabled\": false", "\"enabled\": true");
    driver.list = with(driver.list, ",\n\"notRunningReason\": \"Turned off in streams.json\"", "");
    std::vector<ProbedStream> streams = savedStreams();
    streams.erase(streams.begin() + 1);
    streams[1].config.sdp.connectionAddress = "239.69.1.1";
    streams[1].config.enabled = true;
    std::string rows = streamRows(streams, driver.read().live);
    CHECK(has(rows, "inputs 1-2  en0  1000 packets/s, peak -20.0 dBFS\n         running, 360000") &&
              has(rows, "inputs 3  default interface, not probed\n         waiting for an app to use the device\n"),
          "each has its own state, got: " << rows);

    driver = {};
    streams = {savedStreams()[0], savedStreams()[0]};
    rows = streamRows(streams, driver.read().live);
    const size_t copy = rows.find("         not loaded: a stream above has the same streamID");
    CHECK(copy != std::string::npos && rows.find("         running, 360000") < copy && !has(rows, "restart (it"),
          "a restart wouldn't load the second, got: " << rows);
}

void testNoOrOtherVersion() {
    std::cout << "No aesi, and other versions" << std::endl;
    PtpLog log;
    log.lock = "locked to grandmaster G via M, path delay 1.0 us, rate +0.10 ppm";
    FakeDriver driver;
    driver.states[Control::kInfoPropertySelector] = PropertyText::State::Missing;
    LiveAnswer answer = driver.read();
    CHECK(!answer.live, "an older driver has no status");
    expect(driverRows(answer, log), "ptp      " + log.lock + "\n", "an older driver is read from the log, as before");

    for (const char* major : {"2", "0"}) {
        driver = {};
        driver.info = with(driver.info, "\"protocolMajor\": 1", std::string("\"protocolMajor\": ") + major);
        answer = driver.read();
        CHECK(!answer.live, "another major number isn't read");
        expect(driverRows(answer, log),
               std::string("driver   its status has format ") + major + ", and this aes67ctl reads format 1" + kUsesLog +
                   "\nptp      " + log.lock + "\n",
               "it says so");
    }

    driver = {};
    driver.info = with(driver.info, "\"protocolMinor\": ", "\"new\": [1], \"protocolMinor\": 7");
    driver.status = with(driver.status, "\"packetsLost\"", "\"new\": {\"a\": null}, \"packetsLost\"");
    driver.status = with(driver.status, "\"clock\"", "\"new\": 1, \"clock\"");
    driver.list = with(driver.list, "\"readable\"", "\"new\": \"x\", \"readable\"");
    const LiveAnswer newer = driver.read();
    CHECK(newer.live && newer.problem.empty(), "fields of a newer minor version are ignored: " << newer.problem);
    CHECK(driverRows(newer) == driverRows(FakeDriver{}.read()), "and the text is the same");
}

void testOldStatus() {
    std::cout << "An old status" << std::endl;
    FakeDriver driver;
    driver.nowMs = kMadeAt + 3600 * 1000;
    driver.renewedAfter = 4;
    LiveAnswer answer = driver.read();
    CHECK(answer.live && driver.sleeps == 4, "it reads again until there is a new one, slept " << driver.sleeps);
    CHECK(answer.live && answer.live->status.madeAtMs > kMadeAt, "and uses that");

    driver = {};
    driver.nowMs = kMadeAt + 3600 * 1000;
    answer = driver.read();
    CHECK(!answer.live && driver.sleeps < 40, "it gives up soon, slept " << driver.sleeps);
    CHECK(answer.problem == std::string("its status is old, and it makes no new one") + kUsesLog,
          "and says so: " << answer.problem);

    driver = {};
    driver.nowMs = kMadeAt - 3600 * 1000;
    CHECK(!driver.read().live, "one from the future isn't new: the clock was set back");
}

void testPtpStarting() {
    std::cout << "The first status after a restart, from before PTP had started" << std::endl;
    const std::string receives = sample("aess-no-master");
    const std::string starting = with(receives, "\"receiving\": true", "\"receiving\": false");
    FakeDriver driver;
    driver.status = starting;
    driver.renewedAfter = 5;
    driver.renewedAs = receives;
    LiveAnswer answer = driver.read();
    CHECK(answer.live && driver.sleeps == 5, "it waits for the next one, slept " << driver.sleeps);
    CHECK(has(driverRows(answer), "ptp      not locked (no master)\n"), "got: " << driverRows(answer));

    driver = {};
    driver.status = starting;
    driver.renewedAfter = 5;
    answer = driver.read();
    CHECK(driver.sleeps == 5 && has(driverRows(answer), "ptp      not locked (interface not usable)"),
          "a second one that says the same is believed, got: " << driverRows(answer));

    driver = {};
    driver.nowMs = kMadeAt;
    driver.status = starting;
    CHECK(!driver.read().live, "a driver that makes no other has stopped, so the log is used");
}

void testDamaged() {
    std::cout << "Damaged messages" << std::endl;
    const std::string damaged = std::string("its status can't be read (damaged or incomplete)") + kUsesLog;
    const auto refused = [&](const FakeDriver& changed, const std::string& what) {
        FakeDriver driver = changed;
        const LiveAnswer answer = driver.read();
        CHECK(!answer.live && answer.problem == damaged, what << ", got: " << answer.problem);
    };
    const FakeDriver good;
    for (std::string FakeDriver::*message : {&FakeDriver::info, &FakeDriver::status, &FakeDriver::list}) {
        for (const char* text : {"", "{}", "[]", "null", "1", "{\"streams\": 1}"}) {
            FakeDriver driver = good;
            driver.*message = text;
            refused(driver, std::string("<") + text + ">");
        }
        FakeDriver driver = good;
        driver.*message = (good.*message).substr(0, (good.*message).size() / 2);
        refused(driver, "cut in half");
    }
    const std::vector<std::pair<std::string, std::string>> changes{
        {"\"locked\"", "\"lokced\""},           {"\"receiving\": true,", ""},
        {"\"packetsLost\": 3,", ""},            {"\"packetsLost\": 3", "\"packetsLost\": -3"},
        {"\"offsetSamples\": -0.125", "\"offsetSamples\": \"x\""},
        {"11111111-2222", "x1111111-2222"},     {"\"running\"", "\"resting\""},
        {"\"direction\": \"send\"", "\"direction\": 1"},
        {"\"source\": \"ptp\"", "\"source\": null"}};
    for (const auto& [from, to] : changes) {
        FakeDriver driver = good;
        driver.status = with(driver.status, from, to);
        refused(driver, from + " as " + to);
    }
    FakeDriver driver = good;
    driver.list = with(driver.list, "\"readable\": true", "\"readable\": 1");
    refused(driver, "a list with a wrong type");

    for (const uint32_t selector :
         {Control::kInfoPropertySelector, Control::kStatusPropertySelector, Control::kStreamsPropertySelector}) {
        driver = good;
        driver.states[selector] = PropertyText::State::Failed;
        const LiveAnswer answer = driver.read();
        CHECK(!answer.live && answer.problem == std::string("Core Audio gives no answer about its status") + kUsesLog,
              "no answer, got: " << answer.problem);
    }

    // Two messages that don't match: nothing is claimed to run
    driver = good;
    driver.status = with(driver.status, "11111111-2222", "21111111-2222");
    std::vector<ProbedStream> streams = savedStreams();
    streams.resize(1);
    CHECK(has(streamRows(streams, driver.read().live), "         unknown: the driver doesn't say whether it runs\n"),
          "got: " << streamRows(streams, driver.read().live));

    driver = good;
    driver.list = with(driver.list, "No network interface", "No\\u001b[2J interface");
    CHECK(!has(streamRows(savedStreams(), driver.read().live), "\x1b"), "no control characters get to the terminal");
}

void testAdviceAfterSetup() {
    std::cout << "What setup says without a lock" << std::endl;
    FakeDriver driver;
    driver.status = with(sample("aess"), "\"locked\"", "\"acquiring\"");
    Ptp::Settings settings;
    settings.peerDelay = true;
    const auto advice = [&] { return noLockAdvice(ptpFromDriver(driver.read().live->status, {}), settings, "ptp.json", ""); };
    CHECK(advice().size() == 1 && has(advice()[0], "has heard a PTP master"), "the driver hears one");
    driver.status = "{\"madeAtMs\": " + std::to_string(kMadeAt) +
                    ", \"clock\": {\"source\": \"internal\", \"stable\": false, \"domain\": 0}, \"ptp\": {\"state\": "
                    "\"acquiring\", \"domain\": 0, \"receiving\": true, \"isGrandmaster\": false}, \"streams\": []}";
    CHECK(!advice().empty() && has(advice()[0], "the driver hears no PTP master"), "it hears none, also with peerDelay");
    driver.status = with(driver.status, "\"ptp\"", "\"other\"");
    CHECK(advice().empty(), "nothing while the driver runs without PTP");
}

}  // namespace

int main() {
    testSamplePtp();
    testPtpStates();
    testSampleStreams();
    testStreamStates();
    testChangedOnDisk();
    testStreamsAlike();
    testNoOrOtherVersion();
    testOldStatus();
    testPtpStarting();
    testDamaged();
    testAdviceAfterSetup();
    std::cout << "aes67ctl status: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
