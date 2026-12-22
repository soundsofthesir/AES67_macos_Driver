//
// TestControlMessages.cpp
// AES67 macOS Driver
// The driver's messages to the apps: exact text, text from the network, and
// the largest messages. The Manager app's tests are to decode the files in
// Tests/ControlMessages too, so both sides are held to the same text.
//

#include "../NetworkEngine/Control/ControlMessages.h"
#include "../NetworkEngine/StreamConfig.h"
#include <clocale>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace AES67;
using namespace AES67::Control;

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

const StreamID kFirst(std::string("11111111-2222-3333-4444-555555555555"));
const StreamID kSecond(std::string("66666666-7777-8888-9999-aaaaaaaaaaaa"));
const StreamID kThird(std::string("bbbbbbbb-cccc-dddd-eeee-ffffffffffff"));
constexpr const char* kGrandmaster = "00-1D-C1-FF-FE-D1-7B-F3";
const std::string kReplacement = "\xEF\xBF\xBD";

/// `text` must be what Tests/ControlMessages/<name>.json holds, less the line
/// break at its end.
void checkSample(const std::string& name, const std::string& text) {
    const std::string path = std::string(AES67_CONTROL_MESSAGES_DIR) + "/" + name + ".json";
    std::ifstream file(path, std::ios::binary);
    const std::string expected((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(!expected.empty(), "can't read " << path);
    CHECK(text + "\n" == expected, name << " differs from " << path << ":\n" << text);
}

PersistedStreamConfig makeConfig(const StreamID& id, const std::string& name, const std::string& group,
                                 uint16_t channels, uint16_t start) {
    PersistedStreamConfig config;
    config.createdTimestamp = config.modifiedTimestamp = 1766400000;
    config.sdp.sessionName = name;
    config.sdp.sessionID = config.sdp.sessionVersion = 1;
    config.sdp.originAddress = "192.168.1.20";
    config.sdp.connectionAddress = group;
    config.sdp.numChannels = channels;
    config.mapping.streamID = id;
    config.mapping.streamName = name;
    config.mapping.streamChannelCount = config.mapping.deviceChannelCount = channels;
    config.mapping.deviceChannelStart = start;
    return config;
}

DriverStatus sampleStatus() {
    DriverStatus status;
    status.madeAtMs = 1766400000123;
    status.clock = {ClockSource::Ptp, 48000.0, true, 0x12345678};
    PtpStatus ptp;
    ptp.state = PtpState::Locked;
    ptp.receiving = true;
    ptp.grandmaster = kGrandmaster;
    ptp.offsetSamples = -0.125;
    ptp.pathDelayNs = 1250.5;
    status.ptp = ptp;

    ReceiveCounters received;
    received.packetsReceived = 360000;
    received.packetsLost = 3;
    received.malformedPackets = 1;
    received.outOfOrderPackets = 2;
    received.bytesReceived = 103680000;
    received.lateDrops = 4;
    received.earlyDrops = 5;
    received.foreignDrops = 6;
    received.missedPlayout = 7;
    received.reanchors = 8;
    received.lastPacketAgeMs = 1;
    status.streams.push_back({kFirst, StreamState::Running, true, received});
    status.streams.push_back({kSecond, StreamState::StartFailed, false, SendCounters{}});
    status.streams.push_back({kThird, StreamState::WaitingForIO, false, ReceiveCounters{}});
    return status;
}

void testSampleFiles() {
    std::cout << "Each message has exactly the text of its sample file" << std::endl;
    DriverInfo info;
    info.commands = {"reload", "add"};
    info.loadID = "0f8fad5b-d9cb-469f-a165-70867728950e";
    checkSample("aesi", toText(info));

    checkSample("aess", toText(sampleStatus()));

    auto running = makeConfig(kFirst, "B\xC3\xBChne \"Links\" \\ 1\t\x07", "239.69.1.1", 2, 0);
    running.description = "Stage box";
    running.networkInterface = "en0";
    running.sdp.ptpMasterMAC = kGrandmaster;
    auto failed = makeConfig(kSecond, "Mac to desk", "239.69.1.2", 8, 0);
    failed.sdp.direction = "sendonly";
    failed.sdp.ptime = 0.125;
    failed.sdp.framecount = 6;
    auto disabled = makeConfig(kThird, "Talkback", "239.69.1.3", 1, 2);
    disabled.enabled = false;
    const auto unreadable =
        JsonValue::parse(R"({"enabled": true, "sdp": {"sessionName": "Edited by hand", "port": "5004"}})");

    StreamList list;
    list.revision = 7;
    list.streams.push_back({StreamConfigManager::configToJSON(running), true, std::nullopt});
    list.streams.push_back({StreamConfigManager::configToJSON(failed), true, "No network interface \"en7\""});
    list.streams.push_back({StreamConfigManager::configToJSON(disabled), true, "Turned off in streams.json"});
    list.streams.push_back({*unreadable, false, "Can't read the entry"});
    checkSample("aesl", toText(list));
}

void testEmptyMessages() {
    std::cout << "Messages without streams or PTP" << std::endl;
    CHECK(toText(StreamList{}) == "{\n\"revision\": 0,\n\"streams\": []\n}", toText(StreamList{}));
    const std::string status = toText(DriverStatus{});
    CHECK(status == "{\n\"madeAtMs\": 0,\n\"clock\": {\n\"source\": \"internal\",\n\"sampleRate\": 0,\n"
                    "\"stable\": false,\n\"domain\": 0\n},\n\"streams\": []\n}",
          status);
}

/// The name a message carries for a stream called `name`, as its raw JSON.
std::string nameInText(const std::string& name) {
    const JsonValue entry = JsonValue::object().add("sessionName", JsonValue::string(name));
    const std::string text = toText(StreamList{1, {{entry, true, std::nullopt}}});
    const std::string before = "\"sessionName\": \"";
    const size_t start = text.find(before) + before.size();
    return text.substr(start, text.find("\"\n}", start) - start);
}

void testTextFromTheNetwork() {
    std::cout << "Text from the network is escaped, and always valid UTF-8" << std::endl;
    const std::string& bad = kReplacement;
    const std::pair<std::string, std::string> cases[] = {
        {R"(","enabled":false,"x":")", R"(\",\"enabled\":false,\"x\":\")"},
        {R"(\)", R"(\\)"},
        {std::string("a\0b", 3), R"(a\u0000b)"},
        {"\x01\x1F\b\f\n\r\t", R"(\u0001\u001f\b\f\n\r\t)"},
        // Valid characters of 2, 3 and 4 bytes, and the last ones before a gap
        {"\xC2\x80\xE0\xA0\x80\xF0\x90\x80\x80", "\xC2\x80\xE0\xA0\x80\xF0\x90\x80\x80"},
        {"\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF", "\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF"},
        {"B\xFChne", "B" + bad + "hne"},                      // Latin-1
        {"a\x80", "a" + bad},                                 // continues nothing
        {"\xC3", bad},                                        // cut off
        {"\xE2\x82", bad + bad},                              // cut off
        {"\xF0\x9F\x8E", bad + bad + bad},                    // cut off
        {"\xC3(", bad + "("},                                 // the next character stays
        {"\xE2\x82(", bad + bad + "("},
        {"\xC0\xAF", bad + bad},                              // overlong "/"
        {"\xE0\x9F\xBF", bad + bad + bad},                    // overlong
        {"\xF0\x8F\xBF\xBF", bad + bad + bad + bad},          // overlong
        {"\xED\xA0\x80", bad + bad + bad},                    // a surrogate
        {"\xF4\x90\x80\x80", bad + bad + bad + bad},          // above U+10FFFF
        {"\xFF\xFE", bad + bad},
    };
    for (const auto& [name, expected] : cases) {
        const std::string text = nameInText(name);
        CHECK(text == expected, "'" << text << "' instead of '" << expected << "'");
    }

    // Every other text field, and the keys of an entry kept as the file had it
    StreamList list;
    list.streams.push_back({JsonValue::object().add("k\xFF", JsonValue::array().push(JsonValue::string("v\xFF"))),
                            false, "why\xFF\n"});
    const std::string listText = toText(list);
    CHECK(listText.find("\"k" + bad + "\": [\"v" + bad + "\"]") != std::string::npos, listText);
    CHECK(listText.find("\"notRunningReason\": \"why" + bad + "\\n\"") != std::string::npos, listText);

    DriverStatus status;
    status.ptp = PtpStatus{};
    status.ptp->grandmaster = "g\xFF";
    CHECK(toText(status).find("\"grandmaster\": \"g" + bad + "\"") != std::string::npos, toText(status));

    DriverInfo info;
    info.commands = {"c\xFF"};
    info.loadID = "l\xFF";
    CHECK(toText(info).find("[\"c" + bad + "\"]") != std::string::npos, toText(info));
    CHECK(toText(info).find("\"l" + bad + "\"") != std::string::npos, toText(info));
}

void testNumbers() {
    std::cout << "Numbers: NaN and infinity stay out, whatever the locale" << std::endl;
    for (const double value : {std::nan(""), std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()}) {
        DriverStatus status = sampleStatus();
        status.clock.sampleRate = value;
        status.ptp->offsetSamples = value;
        status.ptp->pathDelayNs = value;
        const auto json = JsonValue::parse(toText(status));
        CHECK(json.has_value(), "valid JSON with " << value);
        if (!json) continue;
        CHECK(!json->find("clock")->find("sampleRate"), "no sample rate for " << value);
        CHECK(!json->find("ptp")->find("offsetSamples") && !json->find("ptp")->find("pathDelayNs"),
              "no PTP offset or path delay for " << value);
    }

    // An entry kept as the file had it can hold a number no double can
    const auto entry = JsonValue::parse(R"({"big": 1e999, "id": 18446744073709551615})");
    const std::string text = toText(StreamList{std::numeric_limits<uint64_t>::max(), {{*entry, false, std::nullopt}}});
    CHECK(text.find("\"big\": null,\n\"id\": 18446744073709551615") != std::string::npos, text);
    CHECK(text.find("\"revision\": 18446744073709551615") != std::string::npos, text);

    const std::string usual = toText(sampleStatus());
    const std::string previous = std::setlocale(LC_ALL, nullptr);
    if (std::setlocale(LC_ALL, "de_DE.UTF-8")) {
        CHECK(toText(sampleStatus()) == usual, "a German locale changes nothing");
        std::setlocale(LC_ALL, previous.c_str());
    } else {
        std::cout << "  (no German locale here)" << std::endl;
    }
}

/// The longest session name an SDP has room for in the largest SAP packet
/// SAPListener reads: 4096 bytes, 8 of them the SAP header.
SDPSession sessionWithLongestName(char character) {
    constexpr size_t kMaxSapSdpBytes = 4096 - 8;
    const std::string before = "v=0\r\no=- 1 1 IN IP4 10.0.0.1\r\ns=";
    const std::string after = "\r\nc=IN IP4 239.69.1.1/32\r\nt=0 0\r\nm=audio 5004 RTP/AVP 96\r\na=rtpmap:96 L24/48000/1\r\n";
    const size_t length = kMaxSapSdpBytes - before.size() - after.size();
    const auto session = SDPParser::parseString(before + std::string(length, character) + after);
    CHECK(session && session->sessionName.size() == length, "the SDP with the longest name is read");
    return session.value_or(SDPSession{});
}

/// As many streams as the device has channels, each way.
constexpr size_t kMostStreams = 2 * DeviceConfig::kMaxChannels;

size_t checkLargestList(char nameCharacter) {
    const SDPSession session = sessionWithLongestName(nameCharacter);
    std::vector<PersistedStreamConfig> configs;
    StreamList list;
    list.revision = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < kMostStreams; ++i) {
        auto config = makeConfig(StreamID::generate(), session.sessionName, "", 1,
                                 static_cast<uint16_t>(i % DeviceConfig::kMaxChannels));
        config.sdp = session;
        config.sdp.direction = i < DeviceConfig::kMaxChannels ? "recvonly" : "sendonly";
        list.streams.push_back({StreamConfigManager::configToJSON(config), true, std::string(200, 'x')});
        configs.push_back(std::move(config));
    }
    CHECK(StreamConfigManager::toJSON(configs).size() <= StreamConfigManager::kMaxFileBytes,
          "streams.json can hold these streams");

    const std::string text = toText(list);
    const auto json = JsonValue::parse(text);
    CHECK(json.has_value(), "the largest list is valid JSON");
    const JsonValue* streams = json ? json->find("streams") : nullptr;
    CHECK(streams && streams->asArray() && streams->asArray()->size() == kMostStreams, "every stream is in it");
    if (streams && streams->asArray() && !streams->asArray()->empty()) {
        const JsonValue* sdp = streams->asArray()->back().find("entry")->find("sdp");
        const std::string* name = sdp ? sdp->find("sessionName")->asString() : nullptr;
        const size_t bytesEach = static_cast<unsigned char>(nameCharacter) < 0x80 ? 1 : kReplacement.size();
        CHECK(name && name->size() == bytesEach * session.sessionName.size(), "the last name is whole");
    }
    return text.size();
}

void testLargestMessages() {
    std::cout << "The largest messages: " << kMostStreams << " streams, the longest names" << std::endl;
    const size_t list = checkLargestList('n');
    std::cout << "  aesl: " << list << " bytes" << std::endl;
    CHECK(list < 2'500'000, "aesl grew to " << list << " bytes");
    const size_t badNames = checkLargestList('\xFF');
    std::cout << "  aesl, no valid UTF-8 in the names: " << badNames << " bytes" << std::endl;
    CHECK(badNames < 7'000'000, "aesl grew to " << badNames << " bytes");

    constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
    constexpr double kLongNumber = -1.2345678901234567e-300;
    DriverStatus status;
    status.madeAtMs = kMost;
    status.clock = {ClockSource::Internal, kLongNumber, false, std::numeric_limits<uint32_t>::max()};
    status.ptp = PtpStatus{PtpState::Acquiring, 255, false, kGrandmaster, false, kLongNumber, kLongNumber};
    const ReceiveCounters counters{kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost};
    for (size_t i = 0; i < kMostStreams; ++i) {
        status.streams.push_back({StreamID::generate(), StreamState::WaitingForIO, false, counters});
    }
    const std::string text = toText(status);
    std::cout << "  aess: " << text.size() << " bytes" << std::endl;
    CHECK(text.size() < 150'000, "aess grew to " << text.size() << " bytes");
    CHECK(JsonValue::parse(text).has_value(), "the largest status is valid JSON");
}

} // namespace

int main() {
    testSampleFiles();
    testEmptyMessages();
    testTextFromTheNetwork();
    testNumbers();
    testLargestMessages();

    std::cout << "\nControl messages: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
