//
// TestControlMessages.cpp
// AES67 macOS Driver
// The driver's messages to the apps: exact text, text from the network, and
// the largest messages. The Manager app's tests decode the files in
// Tests/ControlMessages too, so both sides are held to the same text.
//

#include "../NetworkEngine/Control/ControlMessages.h"
#include "../NetworkEngine/StreamConfig.h"
#include <clocale>
#include <cmath>
#include <fstream>
#include <initializer_list>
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
    ptp.pathDelayReport = std::string("being measured, ") + kGrandmaster + " answers Delay_Req";
    ptp.networkInterface = "en0";
    ptp.fixedInterface = true;
    ptp.timeConfirmed = true;
    ptp.largestPossibleErrorNs = 16250.5;
    status.ptp = ptp;
    status.outputLatencySamples = 48;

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
    received.smallestMarginMs = 2.375;
    received.wrongFormat = WrongFormat{97, 576};
    status.streams.push_back({kFirst, StreamState::Running, true, received, "en0", 360500, std::nullopt});
    status.streams.push_back({kSecond, StreamState::StartFailed, false, SendCounters{48000, 2, 6912000, 9},
                              std::nullopt, std::nullopt, 29500});
    status.streams.push_back({kThird, StreamState::WaitingForIO, false, ReceiveCounters{}});
    return status;
}

void testSampleFiles() {
    std::cout << "Each message has exactly the text of its sample file" << std::endl;
    DriverInfo info;
    info.commands = {"reload", "add", "remove", "remap"};
    info.loadID = "0f8fad5b-d9cb-469f-a165-70867728950e";
    checkSample("aesi", toText(info));

    checkSample("aess", toText(sampleStatus()));

    // What a status says only without a lock or without a master
    DriverStatus noMaster;
    noMaster.madeAtMs = 1766400000123;
    noMaster.clock.sampleRate = 48000.0;
    noMaster.ptp = PtpStatus{};
    noMaster.ptp->receiving = true;
    noMaster.ptp->ignoredGrandmaster = std::string("grandmaster ") + kGrandmaster +
                                       " announced from 192.168.1.66 (priority1 128, clockClass 6): "
                                       "not in expectedGrandmasters";
    noMaster.ptp->otherDomain =
        std::string("no master on domain 0; Announces on domain 1 from grandmaster ") + kGrandmaster;
    noMaster.ptp->domainWithClock = 1;
    noMaster.ptp->timeConfirmed = false;
    checkSample("aess-no-master", toText(noMaster));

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

    checkSample("aesd", toText(StreamDescriptions{{{kSecond,
        "v=0\r\no=- 1 3975552000 IN IP4 192.168.1.20\r\ns=Mac to \"desk\"\r\nc=IN IP4 239.69.1.2/32\r\nt=0 0\r\n"
        "m=audio 5004 RTP/AVP 96\r\na=rtpmap:96 L24/48000/8\r\na=ptime:0.125\r\na=recvonly\r\n"}}}));
}

void testDescriptions() {
    std::cout << "A description is whole or left out" << std::endl;
    CHECK(toText(StreamDescriptions{}) == "{\n\"descriptions\": []\n}", toText(StreamDescriptions{}));
    // Each line break is written as four bytes
    const auto described = [](size_t lines) {
        std::string sdp;
        for (size_t i = 0; i < lines; ++i) sdp += "a=xy\r\n";
        const auto json = JsonValue::parse(toText(StreamDescriptions{{{kFirst, sdp}, {kSecond, "v=0\r\n"}}}));
        const auto& all = *json->find("descriptions")->asArray();
        CHECK(*all.back().find("sdp")->asString() == "v=0\r\n", "the next one is there");
        return all.size() == 2 && *all.front().find("sdp")->asString() == sdp;
    };
    static_assert(kMaxDescriptionBytes == 512 * 8, "the counts below are for this limit");
    CHECK(described(512), "one at the limit is whole");
    CHECK(!described(513), "a longer one isn't there");

    // A name in Latin-1, as a hand-edited streams.json can have
    CHECK(toText(StreamDescriptions{{{kFirst, "v=0\r\ns=B\xFChne\r\n"}}}) == toText(StreamDescriptions{}),
          "one that JSON can't hold unchanged isn't there");
    CHECK(toText(StreamDescriptions{{{kFirst, "v=0\r\ns=B\xC3\xBChne\r\n"}}}).find("B\xC3\xBChne") != std::string::npos,
          "one with a name in UTF-8 is");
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

std::string repeated(size_t count, const std::string& text) {
    std::string out;
    for (size_t i = 0; i < count; ++i) out += text;
    return out;
}

void testLongTexts() {
    std::cout << "Long texts are cut between two characters, and marked" << std::endl;
    static_assert(kMaxTextBytes == 128, "the counts below are for 128 bytes");
    const std::string& bad = kReplacement;
    const std::string mark = "\xE2\x80\xA6";
    const std::string n124(124, 'n');
    const std::string two = "\xC3\xA9";
    const std::string four = "\xF0\x90\x80\x80";
    const std::pair<std::string, std::string> cases[] = {
        {n124 + "nnnn", n124 + "nnnn"},              // exactly the limit
        {n124 + "nnnnn", n124 + "n" + mark},         // one over
        {std::string(4000, 'n'), n124 + "n" + mark},
        // The mark leaves 125 bytes, which would split the last character
        {n124 + two + "nnn", n124 + mark},
        {n124 + four + "n", n124 + mark},
        // A character that ends at the limit, and one that would pass it
        {n124 + four, n124 + four},
        {n124 + "n" + four, n124 + "n" + mark},
        // Invalid bytes count as the 3 bytes that replace each
        {std::string(42, '\xFF'), repeated(42, bad)},
        {std::string(43, '\xFF'), repeated(41, bad) + mark},
        {std::string(4000, '\xFF'), repeated(41, bad) + mark},
        // Escaped characters count as they are written
        {std::string(64, '"'), repeated(64, "\\\"")},
        {std::string(65, '"'), repeated(62, "\\\"") + mark},
        {std::string(22, '\x01'), repeated(20, "\\u0001") + mark},
    };
    for (const auto& [name, expected] : cases) {
        const std::string text = nameInText(name);
        CHECK(text == expected, "'" << text << "' instead of '" << expected << "'");
    }

    // A reason may be longer
    const auto reasonFor = [](size_t length) {
        const auto json = JsonValue::parse(toText(StreamList{1, {{JsonValue(), false, std::string(length, 'x')}}}));
        return *json->find("streams")->asArray()->front().find("notRunningReason")->asString();
    };
    CHECK(reasonFor(kMaxReasonBytes) == std::string(kMaxReasonBytes, 'x'), "a reason at its limit is whole");
    CHECK(reasonFor(kMaxReasonBytes + 1) == std::string(kMaxReasonBytes - 3, 'x') + mark, "a longer one is cut");

    // The lists a sender can fill stay out
    auto config = makeConfig(kFirst, "Stage", "239.69.1.1", 2, 0);
    config.sdp.customAttributes["tool"] = "x";
    config.sdp.otherRefClocks = {"local"};
    const std::string text = toText(StreamList{1, {{StreamConfigManager::configToJSON(config), true, std::nullopt}}});
    CHECK(text.find("customAttributes") == std::string::npos && text.find("otherRefClocks") == std::string::npos, text);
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

/// As many streams as the device has channels, each way.
constexpr size_t kMostStreams = 2 * DeviceConfig::kMaxChannels;

/// A stream whose every text that a sender or a user can choose is long.
PersistedStreamConfig largestConfig(char character, size_t index) {
    constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
    const std::string text(1000, character);
    auto config = makeConfig(StreamID::generate(), text, "239.255.255.255", 1,
                             static_cast<uint16_t>(index % DeviceConfig::kMaxChannels));
    config.enabled = false;
    config.description = config.networkInterface = text;
    config.dscp = 63;
    SDPSession& sdp = config.sdp;
    sdp.sessionInfo = sdp.originUsername = sdp.originAddress = sdp.originNetworkType = sdp.originAddressType = text;
    sdp.connectionType = sdp.connectionNetwork = sdp.transport = sdp.sourceAddress = sdp.mediaClockType = text;
    sdp.mediaType = sdp.ptpMasterMAC = sdp.direction = text;
    sdp.sessionID = sdp.sessionVersion = sdp.timeStart = sdp.timeStop = kMost;
    sdp.port = 65535;
    sdp.payloadType = 127;
    sdp.sampleRate = 192000;
    sdp.ptime = 0.33333333333333331;
    sdp.framecount = kMaxFramesPerPacket;
    sdp.ptpDomain = 127;
    sdp.ptpVersion = "IEEE1588-2019";
    sdp.otherRefClocks.assign(kMaxOtherRefClocks, text);
    for (int i = 0; i < 3; ++i) sdp.customAttributes["attribute" + std::to_string(i)] = text;
    return config;
}

size_t checkLargestList(char character) {
    StreamList list;
    list.revision = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < kMostStreams; ++i) {
        list.streams.push_back(
            {StreamConfigManager::configToJSON(largestConfig(character, i)), true, std::string(1000, character)});
    }
    const std::string text = toText(list);
    const auto json = JsonValue::parse(text);
    const JsonValue* streams = json ? json->find("streams") : nullptr;
    CHECK(streams && streams->asArray() && streams->asArray()->size() == kMostStreams,
          "the largest list is valid JSON with every stream");
    return text.size();
}

void testLargestMessages() {
    std::cout << "The largest messages: " << kMostStreams << " streams, every text long" << std::endl;
    // The probe's largest text, in Docs/ControlChannel-Plan.md
    constexpr size_t kMostListBytes = 1'000'000;
    for (const char character : {'n', '\xFF', '\x01', '"'}) {
        const size_t size = checkLargestList(character);
        std::cout << "  aesl, texts of byte " << int{static_cast<unsigned char>(character)} << ": " << size
                  << " bytes" << std::endl;
        CHECK(size < kMostListBytes, "aesl grew to " << size << " bytes");
    }

    constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
    constexpr double kLongNumber = -1.2345678901234567e-300;
    DriverStatus status;
    status.madeAtMs = kMost;
    status.clock = {ClockSource::Internal, kLongNumber, false, std::numeric_limits<uint32_t>::max()};
    const std::string sentence(1000, 'x');
    status.ptp = PtpStatus{PtpState::Acquiring, 255, false, kGrandmaster, false, kLongNumber, kLongNumber,
                           sentence, sentence, sentence, 255, sentence, false, false, kLongNumber};
    const ReceiveCounters counters{kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost, kMost,
                                   kLongNumber, WrongFormat{255, std::numeric_limits<uint32_t>::max()}};
    const std::string longestInterface(15, 'x');  // IFNAMSIZ less the 0
    for (size_t i = 0; i < kMostStreams; ++i) {
        status.streams.push_back({StreamID::generate(), StreamState::WaitingForIO, false, counters,
                                  longestInterface, kMost, kMost});
    }
    const std::string text = toText(status);
    std::cout << "  aess: " << text.size() << " bytes" << std::endl;
    CHECK(text.size() < 220'000, "aess grew to " << text.size() << " bytes");
    CHECK(JsonValue::parse(text).has_value(), "the largest status is valid JSON");

    StreamDescriptions descriptions;
    // Each send stream needs an output channel
    for (size_t i = 0; i < DeviceConfig::kMaxChannels; ++i) {
        descriptions.descriptions.push_back({StreamID::generate(), std::string(kMaxDescriptionBytes, 'x')});
    }
    const std::string longest = toText(descriptions);
    std::cout << "  aesd: " << longest.size() << " bytes" << std::endl;
    CHECK(longest.size() > DeviceConfig::kMaxChannels * kMaxDescriptionBytes && longest.size() < kMostListBytes,
          "aesd grew to " << longest.size() << " bytes");
}

} // namespace

int main() {
    testSampleFiles();
    testEmptyMessages();
    testDescriptions();
    testTextFromTheNetwork();
    testLongTexts();
    testNumbers();
    testLargestMessages();

    std::cout << "\nControl messages: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
