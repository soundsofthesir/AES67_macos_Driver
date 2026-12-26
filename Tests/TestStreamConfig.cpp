/// @file TestStreamConfig.cpp
/// @brief The JSON reader/writer and streams.json save/load (#65, #66, #67).

#include "LongOriginSdp.h"
#include "../NetworkEngine/Json.h"
#include "../NetworkEngine/ReadFile.h"
#include "../NetworkEngine/StreamConfig.h"
#include "../Shared/DeviceIdentity.h"
#include "TestPorts.h"
#include "TestSkip.h"
#include "UnprivilegedUser.h"
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <clocale>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace AES67;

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

std::string testDir() {
    // Per lane, so a second copy running at once doesn't delete this one's files
    const std::string dir = TestSupport::laneTempPath("aes67_streamconfig_", "test");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::string readFile(const std::string& path) {
    std::ifstream file(path);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::string& contents) {
    std::ofstream(path) << contents;
}

PersistedStreamConfig makeConfig(const std::string& name) {
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = "239.69.99.30";
    sdp.port = 55060;
    sdp.numChannels = 2;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = 97;
    sdp.ptime = 1;
    sdp.framecount = 48;
    sdp.ttl = 0;

    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = name;
    mapping.streamChannelCount = 2;
    mapping.deviceChannelCount = 2;
    return StreamConfigManager::createConfig(sdp, mapping, "test");
}

/// A whole streams.json holding these entries (each a JSON object's text).
std::string fileWithEntries(const std::vector<std::string>& entries) {
    std::string json = "{\"version\": \"1.0\", \"streams\": [";
    for (size_t i = 0; i < entries.size(); ++i) {
        json += (i ? ", " : "") + entries[i];
    }
    return json + "]}";
}

std::string entryText(const PersistedStreamConfig& config) {
    return StreamConfigManager::configToJSON(config).dump();
}

/// `text` with the first occurrence of `from` replaced by `to`.
std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

// ---------------------------------------------------------------------------
// JsonValue
// ---------------------------------------------------------------------------

void testJsonParsesDocument() {
    std::cout << "JSON: parses objects, arrays and scalars" << std::endl;
    const auto doc = JsonValue::parse(R"( {"a": [1, -2, 3.5e1, true, false, null], "b": {"c": "d"}, "a2": {}} )");
    CHECK(doc && doc->asObject(), "the document should parse to an object");
    if (!doc) return;
    const JsonValue* a = doc->find("a");
    CHECK(a && a->asArray() && a->asArray()->size() == 6, "\"a\" should be a 6-item array");
    if (!a || !a->asArray() || a->asArray()->size() != 6) return;
    const auto& items = *a->asArray();
    CHECK(items[0].asUInt64() == 1u, "1 reads as unsigned");
    CHECK(items[1].asInt64() == -2 && !items[1].asUInt64(), "-2 reads as signed only");
    CHECK(items[2].asDouble() == 35.0 && !items[2].asInt64(), "3.5e1 reads as a double, not an integer");
    CHECK(items[3].asBool() == true && items[4].asBool() == false && items[5].isNull(), "literals");
    const JsonValue* b = doc->find("b");
    CHECK(b && b->find("c") && *b->find("c")->asString() == "d", "nested object member");
    CHECK(doc->find("missing") == nullptr, "a missing key finds nothing");
    CHECK(items[0].asString() == nullptr && !items[3].asUInt64(), "the wrong type reads as nothing");
}

void testJsonRejectsMalformed() {
    std::cout << "JSON: rejects malformed input without throwing" << std::endl;
    const char* bad[] = {
        "", "{", "[1, 2", "[1,]", "{\"a\": 1,}", "{\"a\" 1}", "{a: 1}", "'x'", "\"unterminated",
        "01", "1.", ".5", "-", "1e", "+1", "tru", "nul", "[1] 2", "\"\\x\"", "\"\\u12\"",
        "\"\\ud800\\uZZZZ\"", "{\"ptime\": .}",
    };
    for (const char* text : bad) {
        std::string error;
        CHECK(!JsonValue::parse(text, &error), "should reject: " << text);
        CHECK(!error.empty(), "a rejection should say why: " << text);
    }

    std::string deep(JsonValue::kMaxDepth + 2, '[');
    deep += std::string(JsonValue::kMaxDepth + 2, ']');
    CHECK(!JsonValue::parse(deep), "nesting deeper than kMaxDepth should be refused");
    std::string ok(JsonValue::kMaxDepth, '[');
    ok += std::string(JsonValue::kMaxDepth, ']');
    CHECK(JsonValue::parse(ok).has_value(), "nesting up to kMaxDepth should parse");
}

void testJsonStrings() {
    std::cout << "JSON: string escapes and round trips" << std::endl;
    const auto doc = JsonValue::parse(R"(["q\"b\\s\/n\nt\tu\u00e9", "\ud83d\ude00"])");
    CHECK(doc.has_value(), "escaped strings should parse");
    if (!doc) return;
    CHECK(*(*doc->asArray())[0].asString() == "q\"b\\s/n\nt\tu\xC3\xA9", "escapes decode, \\u00e9 to UTF-8");
    CHECK(*(*doc->asArray())[1].asString() == "\xF0\x9F\x98\x80", "a surrogate pair decodes to one 4-byte character");

    std::string everyByte;
    for (int c = 0; c < 256; ++c) everyByte += static_cast<char>(c);
    const std::string text = JsonValue::string(everyByte).dump();
    const auto back = JsonValue::parse(text);
    CHECK(back && back->asString() && *back->asString() == everyByte, "every byte value survives dump and parse");
    for (unsigned char c : text) {
        CHECK(c >= 0x20, "dump escapes control characters (found byte " << int(c) << ")");
        if (c < 0x20) break;
    }

    // Half a surrogate pair is one bad character, not a bad document
    const std::string fffd = "\xEF\xBF\xBD";
    const struct { const char* json; std::string expected; } lone[] = {
        {R"("a\ud800")", "a" + fffd},
        {R"("\udc00b")", fffd + "b"},
        {R"("\ud800A")", fffd + "A"},
        {R"("\ud800𐀀")", fffd + "\xF0\x90\x80\x80"},
    };
    for (const auto& c : lone) {
        const auto value = JsonValue::parse(c.json);
        CHECK(value && value->asString() && *value->asString() == c.expected,
              c.json << " should read with U+FFFD for the lone surrogate");
    }

    // Older files were written with raw control characters in strings
    const auto raw = JsonValue::parse("\"a\x01" "b\"");
    CHECK(raw && *raw->asString() == "a\x01" "b", "raw control characters are accepted");
}

void testJsonNumbers() {
    std::cout << "JSON: number ranges and formatting" << std::endl;
    CHECK(JsonValue::parse("18446744073709551615")->asUInt64() == UINT64_MAX, "UINT64_MAX is exact");
    CHECK(!JsonValue::parse("18446744073709551616")->asUInt64(), "UINT64_MAX + 1 doesn't fit");
    CHECK(JsonValue::parse("-9223372036854775808")->asInt64() == INT64_MIN, "INT64_MIN is exact");
    CHECK(!JsonValue::parse("1e999")->asDouble(), "an infinite double reads as nothing");
    CHECK(JsonValue::parse("0.125")->asDouble() == 0.125, "0.125");

    CHECK(JsonValue::number(0.125).dump() == "0.125", "0.125 writes as 0.125");
    CHECK(JsonValue::number(48000.0).dump() == "48000", "48000.0 writes as 48000");
    const double third = 1.0 / 3.0;
    CHECK(JsonValue::parse(JsonValue::number(third).dump())->asDouble() == third, "a double round-trips exactly");
    CHECK(JsonValue::number(std::nan("")).isNull(), "NaN has no JSON form");
    CHECK(JsonValue::number(UINT64_MAX).dump() == "18446744073709551615", "uint64 writes exactly");

    // The host process's locale must not change how numbers read or write
    const std::string previous = std::setlocale(LC_NUMERIC, nullptr);
    if (std::setlocale(LC_NUMERIC, "de_DE.UTF-8")) {
        CHECK(JsonValue::number(0.125).dump() == "0.125", "a German locale still writes 0.125");
        CHECK(JsonValue::parse("0.125")->asDouble() == 0.125, "a German locale still reads 0.125");
        std::setlocale(LC_NUMERIC, previous.c_str());
    }
}

void testJsonDumpLayout() {
    std::cout << "JSON: dump layout" << std::endl;
    const JsonValue doc = JsonValue::object()
        .add("list", JsonValue::array().push(JsonValue::number(1)).push(JsonValue::number(2)))
        .add("empty", JsonValue::array())
        .add("obj", JsonValue::object().add("k", JsonValue::string("v")));
    CHECK(doc.dump() == "{\n  \"list\": [1, 2],\n  \"empty\": [],\n  \"obj\": {\n    \"k\": \"v\"\n  }\n}",
          "pretty print: flat arrays on one line\n" << doc.dump());
    const auto back = JsonValue::parse(doc.dump());
    CHECK(back && back->dump() == doc.dump(), "dump of a parse of a dump is stable");
}

// ---------------------------------------------------------------------------
// streams.json
// ---------------------------------------------------------------------------

void testJsonSorted() {
    std::cout << "JSON objects compare without the order of their members" << std::endl;
    const auto sorted = [](const char* text) { return JsonValue::parse(text)->sorted().dump(0); };
    CHECK(sorted(R"({"b": [{"d": 1, "c": 2}], "a": null})") == sorted(R"({"a": null, "b": [{"c": 2, "d": 1}]})"),
          "the order of members doesn't count, also deeper");
    CHECK(sorted("[1, 2]") != sorted("[2, 1]"), "the order in a list does");
    CHECK(sorted(R"({"a": 1, "a": 2})") == sorted(R"({"a": 2})"), "of a repeated key the last one counts, as for find()");
}

void testAwkwardNamesRoundTrip() {
    std::cout << "#67: brackets, braces, quotes and backslashes in names survive save and load" << std::endl;
    const std::string path = testDir() + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);

    const std::vector<std::string> names = {"Studio [A", "Studio }A", "My \"A\" \\ B", "Back\\slash", "tab\tand\x01" "ctl"};
    std::vector<PersistedStreamConfig> configs;
    for (const auto& name : names) configs.push_back(makeConfig(name));

    for (int round = 1; round <= 3; ++round) {
        CHECK(manager.saveConfig(configs), "round " << round << " should save");
        const LoadedStreamConfig loaded = manager.loadConfig();
        CHECK(loaded.status == LoadedStreamConfig::Status::Loaded, "round " << round << " should load");
        CHECK(loaded.entries.size() == names.size(), "round " << round << ": every entry should come back");
        configs.clear();
        for (size_t i = 0; i < loaded.entries.size() && i < names.size(); ++i) {
            const auto& config = loaded.entries[i].config;
            CHECK(config && config->sdp.sessionName == names[i],
                  "round " << round << ": name " << i << " should be unchanged, got <"
                           << (config ? config->sdp.sessionName : "unreadable") << ">");
            if (config) configs.push_back(*config);
        }
    }
    CHECK(std::filesystem::exists(path) && !std::filesystem::exists(path + ".bak"), "nothing should be treated as corrupt");
}

void testOldFormatStillLoads() {
    std::cout << "Files written by the old writer still load" << std::endl;
    const std::string path = testDir() + "/streams.json";
    writeFile(path, R"({
  "version": "1.0",
  "streams": [
    {
      "enabled": true,
      "description": "",
      "createdTimestamp": 1759400000,
      "modifiedTimestamp": 1759400000,
      "jitterBufferDepth": 512,
      "networkInterface": "en0",
      "sdp": {
        "sessionName": "Intercom 1",
        "sessionInfo": "",
        "sessionID": 1311768467294899695,
        "sessionVersion": 1,
        "originUsername": "-",
        "originAddress": "192.168.1.20",
        "connectionAddress": "239.69.1.1",
        "ttl": 32,
        "port": 5004,
        "payloadType": 98,
        "encoding": "L24",
        "sampleRate": 48000,
        "numChannels": 8,
        "ptime": 0.125,
        "framecount": 6,
        "sourceAddress": "192.168.1.20",
        "ptpDomain": 0,
        "ptpMasterMAC": "",
        "mediaClockType": "direct",
        "direction": "recvonly"
      },
      "mapping": {
        "streamID": "0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0",
        "streamName": "Intercom 1",
        "streamChannelCount": 8,
        "streamChannelOffset": 3,
        "deviceChannelStart": 16,
        "deviceChannelCount": 8,
        "channelMap": []
      }
    }
  ]
})");
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.status == LoadedStreamConfig::Status::Loaded && loaded.entries.size() == 1, "the file should load");
    if (loaded.entries.empty() || !loaded.entries[0].config) {
        CHECK(false, "the entry should be readable");
        return;
    }
    const auto& config = *loaded.entries[0].config;
    CHECK(config.sdp.sessionID == 1311768467294899695ull, "a 64-bit session ID is exact");
    CHECK(config.sdp.ptime == 0.125 && config.sdp.framecount == 6, "packet time");
    CHECK(config.mapping.deviceChannelStart == 16 && config.networkInterface == "en0", "mapping and interface");
    CHECK(config.mapping.streamID.toString() == StreamID("0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0").toString(),
          "stream ID");
    // #41: the jitter buffer is gone. Its setting is read past, and not written again
    CHECK(manager.saveConfig({config}), "should save");
    CHECK(readFile(path).find("jitterBufferDepth") == std::string::npos, "jitterBufferDepth is not written back");
    // #265: streamChannelOffset was never applied. Old files that set it still load, and it is not written again
    CHECK(config.mapping.streamChannelCount == 8 && config.mapping.deviceChannelCount == 8,
          "the mapping around streamChannelOffset is read");
    CHECK(readFile(path).find("streamChannelOffset") == std::string::npos, "streamChannelOffset is not written back");
    CHECK(manager.loadConfig().entries.size() == 1, "and the file still loads");
}

void testBadValuesOnlyLoseTheirEntry() {
    std::cout << "#66: a bad value makes only its own entry unreadable, and nothing throws" << std::endl;
    const std::string dir = testDir();
    const std::string good = entryText(makeConfig("Good"));
    const std::string base = entryText(makeConfig("Bad"));

    struct Case { const char* what; std::string entry; };
    const std::vector<Case> cases = {
        {"sessionID 25 digits", replaced(base, "\"sessionID\": 0", "\"sessionID\": 1234567890123456789012345")},
        {"ptpDomain 99999999999", replaced(base, "\"ptpDomain\": 0", "\"ptpDomain\": 99999999999")},
        {"port 70000", replaced(base, "\"port\": 55060", "\"port\": 70000")},
        {"ttl 256", replaced(base, "\"ttl\": 0", "\"ttl\": 256")},
        {"negative port", replaced(base, "\"port\": 55060", "\"port\": -1")},
        {"fractional channel count", replaced(base, "\"numChannels\": 2", "\"numChannels\": 2.5")},
        {"port as a string", replaced(base, "\"port\": 55060", "\"port\": \"55060\"")},
        {"sdp as an array", replaced(base, "\"sdp\": {", "\"sdp\": [], \"x\": {")},
        {"non-hex stream ID", replaced(base, "\"streamID\": \"", "\"streamID\": \"zzzzzzzz-zzzz-zzzz-zzzz-zzzzzzzzzzzz\", \"x\": \"")},
        {"an entry that isn't an object", "42"},
        {"ptime 1e300 (#75)", replaced(base, "\"ptime\": 1,", "\"ptime\": 1e300,")},
        {"ptime 0 (#75)", replaced(base, "\"ptime\": 1,", "\"ptime\": 0,")},
        {"framecount 4000000000 (#75)", replaced(base, "\"framecount\": 48", "\"framecount\": 4000000000")},
        {"dscp 64 (#48)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"dscp\": 64")},
        {"dscp -1 (#48)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"dscp\": -1")},
        {"dscp as a string (#48)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"dscp\": \"34\"")},
        {"trimDb 20.5 (#172)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"trimDb\": 20.5")},
        {"trimDb -21 (#172)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"trimDb\": -21")},
        {"trimDb as a string (#172)", replaced(base, "\"networkInterface\": \"\"", "\"networkInterface\": \"\", \"trimDb\": \"3\"")},
    };

    for (const auto& c : cases) {
        CHECK(c.entry != base, c.what << ": the test should have changed the entry");
        const std::string path = dir + "/bad.json";
        writeFile(path, fileWithEntries({good, c.entry}));
        StreamConfigManager manager;
        manager.setConfigPath(path);
        LoadedStreamConfig loaded;
        try {
            loaded = manager.loadConfig();
        } catch (const std::exception& e) {
            CHECK(false, c.what << ": threw " << e.what());
            continue;
        }
        CHECK(loaded.status == LoadedStreamConfig::Status::Loaded && loaded.entries.size() == 2,
              c.what << ": the file should still load with both entries");
        if (loaded.entries.size() != 2) continue;
        CHECK(loaded.entries[0].config && loaded.entries[0].config->sdp.sessionName == "Good",
              c.what << ": the good entry should be readable");
        CHECK(!loaded.entries[1].config, c.what << ": the bad entry should be unreadable");
        CHECK(loaded.entries[1].raw.dump() == JsonValue::parse(c.entry)->dump(),
              c.what << ": the bad entry should be kept exactly");
    }
}

void testDscpIsOptionalAndRoundTrips() {
    std::cout << "#48: a stream's DSCP defaults to AF41 and a set value is saved" << std::endl;
    const PersistedStreamConfig standard = makeConfig("Standard");
    CHECK(standard.dscp == 34, "a new stream marks AF41 (34), got " << int(standard.dscp));
    CHECK(entryText(standard).find("dscp") == std::string::npos, "the default is not written");

    const std::string path = testDir() + "/dscp.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    PersistedStreamConfig custom = makeConfig("Custom");
    custom.dscp = 10;
    PersistedStreamConfig top = makeConfig("Top");
    top.dscp = 63;
    CHECK(manager.saveConfig({standard, custom, top}), "should save");
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.entries.size() == 3, "every entry should come back");
    if (loaded.entries.size() != 3) return;
    for (const auto& entry : loaded.entries) CHECK(entry.config, "every entry should be readable");
    if (!loaded.entries[0].config || !loaded.entries[1].config || !loaded.entries[2].config) return;
    CHECK(loaded.entries[0].config->dscp == 34, "no field reads as 34");
    CHECK(loaded.entries[1].config->dscp == 10, "10 is kept, got " << int(loaded.entries[1].config->dscp));
    CHECK(loaded.entries[2].config->dscp == 63, "63 is kept, got " << int(loaded.entries[2].config->dscp));
}

void testTrimIsOptionalAndRoundTrips() {
    std::cout << "#172: a stream's trim defaults to 0 dB and a set value is saved" << std::endl;
    CHECK(entryText(makeConfig("Plain")).find("trimDb") == std::string::npos, "0 dB is not written");

    const std::string path = testDir() + "/trim.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const std::vector<double> trims = {0.0, -6.5, kMinTrimDb, kMaxTrimDb};
    std::vector<PersistedStreamConfig> configs;
    for (const double trim : trims) {
        configs.push_back(makeConfig("Trim"));
        configs.back().trimDb = trim;
    }
    CHECK(manager.saveConfig(configs), "should save");
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.entries.size() == trims.size(), "every entry should come back");
    if (loaded.entries.size() != trims.size()) return;
    for (size_t i = 0; i < trims.size(); ++i) {
        const auto& config = loaded.entries[i].config;
        CHECK(config && config->trimDb == trims[i], trims[i] << " dB should be kept");
        CHECK(config && config->otherFields.empty(), "trimDb is a known field");
    }
}

void testClockReferencesRoundTrip() {
    std::cout << "#376: ptpVersion and further ts-refclk values are saved only when set" << std::endl;
    const PersistedStreamConfig plain = makeConfig("Plain");
    CHECK(entryText(plain).find("ptpVersion") == std::string::npos &&
              entryText(plain).find("otherRefClocks") == std::string::npos,
          "neither is written for a stream without them");

    PersistedStreamConfig announced = makeConfig("Announced");
    announced.sdp.ptpVersion = "IEEE1588-2019";
    announced.sdp.otherRefClocks = {"ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0", "localmac=00-1D-C1-12-34-56"};
    const auto loaded = StreamConfigManager::fromJSON(fileWithEntries({entryText(announced)}));
    CHECK(loaded && loaded->size() == 1 && (*loaded)[0].config, "the entry reads back");
    if (!loaded || loaded->empty() || !(*loaded)[0].config) return;
    CHECK((*loaded)[0].config->sdp.ptpVersion == "IEEE1588-2019", "the PTP version is kept");
    CHECK((*loaded)[0].config->sdp.otherRefClocks == announced.sdp.otherRefClocks, "the references are kept in order");

    const std::string text = entryText(announced);
    const auto badVersion = StreamConfigManager::fromJSON(
        fileWithEntries({replaced(text, "\"IEEE1588-2019\"", "\"IEEE1588-1999\"")}));
    CHECK(badVersion && badVersion->size() == 1 && !(*badVersion)[0].config, "an unknown PTP version is refused");
    const auto notStrings = StreamConfigManager::fromJSON(
        fileWithEntries({replaced(text, "\"localmac=00-1D-C1-12-34-56\"", "7")}));
    CHECK(notStrings && notStrings->size() == 1 && !(*notStrings)[0].config, "references must be strings");
    PersistedStreamConfig tooMany = announced;
    tooMany.sdp.otherRefClocks.assign(kMaxOtherRefClocks + 1, "localmac=00-1D-C1-12-34-56");
    const auto many = StreamConfigManager::fromJSON(fileWithEntries({entryText(tooMany)}));
    CHECK(many && many->size() == 1 && !(*many)[0].config, "more references than the parser keeps are refused");
}

void testLongOriginNumbersRoundTrip() {
    std::cout << "A session ID and version above 64 bits are saved as text, and only then" << std::endl;
    CHECK(entryText(makeConfig("Plain")).find("Text\"") == std::string::npos, "not written for other streams");
    PersistedStreamConfig intercom = makeConfig("Intercom");
    const auto sdp = SDPParser::parseString(TestSupport::longOriginSdp());
    CHECK(sdp.has_value(), "the description is read");
    if (!sdp) return;
    intercom.sdp = *sdp;
    const std::string text = entryText(intercom);
    // Versions before this one need a number here, and keep the texts as fields they don't know
    CHECK(text.find("\"sessionID\": 0,") != std::string::npos && text.find("\"sessionVersion\": 0,") != std::string::npos,
          "an older driver can still load the entry");
    const auto loaded = StreamConfigManager::fromJSON(fileWithEntries({text}));
    CHECK(loaded && loaded->size() == 1 && (*loaded)[0].config, "the entry reads back");
    if (!loaded || loaded->empty() || !(*loaded)[0].config) return;
    CHECK(SDPParser::generate((*loaded)[0].config->sdp) == SDPParser::generate(*sdp), "with the same description");
}

void testSendStreamHasItsOwnSession() {
    std::cout << "A send stream copied from a received one gets a session ID of its own, the same at every load" << std::endl;
    const auto loaded = [](const PersistedStreamConfig& config) {
        const auto entries = StreamConfigManager::fromJSON(fileWithEntries({entryText(config)}));
        CHECK(entries && entries->size() == 1 && (*entries)[0].config, "the entry reads back");
        return entries && !entries->empty() && (*entries)[0].config ? (*entries)[0].config->sdp : SDPSession{};
    };
    PersistedStreamConfig copy = makeConfig("Copy");
    copy.sdp.sessionIDText = TestSupport::kLongID;
    copy.sdp.sessionVersionText = TestSupport::kLongVersion;
    CHECK(loaded(copy).sessionIDText == TestSupport::kLongID, "a receive stream keeps the sender's");
    for (const char* direction : {"sendonly", "sendrecv"}) {
        copy.sdp.direction = direction;
        const SDPSession own = loaded(copy);
        CHECK(own.sessionIDText.empty() && own.sessionVersionText.empty(), direction << ": the sender's are gone");
        CHECK(own.sessionID != 0 && own.sessionID <= UINT32_MAX, direction << ": it has its own");
        CHECK(loaded(copy).sessionID == own.sessionID, direction << ": the same one when it is loaded again");
        PersistedStreamConfig another = copy;
        another.mapping.streamID = StreamID::generate();
        CHECK(loaded(another).sessionID != own.sessionID, direction << ": another stream has another one");
    }
    copy.sdp.sessionID = 4242;
    CHECK(loaded(copy).sessionID == 4242, "an ID that is set stays");
}

void testCorruptFileAndBackupAreLeftAlone() {
    std::cout << "#629: a corrupt file is left in place, and so is the user's .bak" << std::endl;
    const std::string path = testDir() + "/streams.json";
    const std::string text = R"({"version": "1.0", "streams": [{"sdp": {"ptime": .}}]})";
    const std::string good = fileWithEntries({entryText(makeConfig("Good"))});
    writeFile(path, text);
    writeFile(path + ".bak", good);
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.status == LoadedStreamConfig::Status::Corrupt, "\"ptime\": . is not JSON");
    CHECK(readFile(path) == text, "the original file should be left alone");
    CHECK(readFile(path + ".bak") == good, "the backup should be left alone");
    std::filesystem::remove(path + ".bak");
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Corrupt, "still corrupt");
    CHECK(!std::filesystem::exists(path + ".bak"), "and none is made");

    writeFile(path, R"({"version": "1.0"})");
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Corrupt, "no streams array is corrupt");
    std::filesystem::remove(path);
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Missing, "no file is missing, not corrupt");
}

void testKeptEntriesAreWrittenBack() {
    std::cout << "#64: saveConfig writes kept entries back unchanged" << std::endl;
    const std::string path = testDir() + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    PersistedStreamConfig disabled = makeConfig("Disabled");
    disabled.enabled = false;
    const JsonValue kept[] = {
        StreamConfigManager::configToJSON(disabled),
        *JsonValue::parse(R"({"someFutureField": [1, {"x": "y"}], "enabled": false})"),
    };
    CHECK(manager.saveConfig({makeConfig("Running")}, {kept[0], kept[1]}), "should save");
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.entries.size() == 3, "all three entries should be in the file");
    if (loaded.entries.size() != 3) return;
    CHECK(loaded.entries[0].config && loaded.entries[0].config->sdp.sessionName == "Running", "the running stream first");
    CHECK(loaded.entries[1].config && !loaded.entries[1].config->enabled, "the disabled stream stays disabled");
    CHECK(loaded.entries[2].raw.dump() == kept[1].dump(), "an entry we can't read is kept exactly");
}

// #157: nothing in an entry is lost when it is read and saved
void testEveryFieldRoundTrips() {
    std::cout << "#157: an entry keeps its metadata, whole SDP and unknown fields" << std::endl;
    PersistedStreamConfig config = makeConfig("Whole");
    config.description = "By the door";
    config.createdTimestamp = 1759400000;
    config.modifiedTimestamp = 1759400001;
    CHECK(entryText(config).find("customAttributes") == std::string::npos &&
              entryText(config).find("transport") == std::string::npos,
          "SDP fields at their usual values are not written");
    config.sdp.originNetworkType = "IN2";
    config.sdp.originAddressType = "IP6";
    config.sdp.connectionType = "IN3";
    config.sdp.connectionNetwork = "IP5";
    config.sdp.mediaType = "audio2";
    config.sdp.transport = "RTP/AVPF";
    config.sdp.timeStart = 3900000000;
    config.sdp.timeStop = 18446744073709551615ull;
    config.sdp.customAttributes = {{"mid", "primary"}, {"rtcp-mux", ""}};
    std::string text = entryText(config);
    text = replaced(text, "\"enabled\": true", "\"enabled\": true, \"futureField\": {\"x\": [1, 2.50, null]}");
    text = replaced(text, "\"sessionName\"", "\"futureSdp\": 18446744073709551616, \"sessionName\"");
    text = replaced(text, "\"streamID\"", "\"futureMapping\": \"m\", \"streamID\"");

    const std::string path = testDir() + "/streams.json";
    writeFile(path, fileWithEntries({text}));
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const auto loaded = manager.loadConfig();
    CHECK(loaded.entries.size() == 1 && loaded.entries[0].config, "the entry should load");
    if (loaded.entries.size() != 1 || !loaded.entries[0].config) return;
    CHECK(manager.saveConfig({*loaded.entries[0].config}), "should save");
    const auto again = manager.loadConfig();
    CHECK(again.entries.size() == 1 && again.entries[0].config, "the saved entry should load");
    if (again.entries.size() != 1 || !again.entries[0].config) return;

    const PersistedStreamConfig& kept = *again.entries[0].config;
    CHECK(kept.description == "By the door", "the description is kept");
    CHECK(kept.createdTimestamp == 1759400000 && kept.modifiedTimestamp == 1759400001, "the timestamps are kept");
    CHECK(kept.sdp.originNetworkType == "IN2" && kept.sdp.originAddressType == "IP6", "the o= types are kept");
    CHECK(kept.sdp.connectionType == "IN3" && kept.sdp.connectionNetwork == "IP5", "the c= types are kept");
    CHECK(kept.sdp.mediaType == "audio2" && kept.sdp.transport == "RTP/AVPF", "the m= fields are kept");
    CHECK(kept.sdp.timeStart == 3900000000 && kept.sdp.timeStop == 18446744073709551615ull, "the t= times are kept");
    CHECK(kept.sdp.customAttributes == config.sdp.customAttributes, "the other a= lines are kept");

    const JsonValue& raw = again.entries[0].raw;
    const JsonValue* future = raw.find("futureField");
    CHECK(future && future->dump() == JsonValue::parse(R"({"x": [1, 2.50, null]})")->dump(),
          "an unknown field of the entry is kept as written");
    const JsonValue* futureSdp = raw.find("sdp")->find("futureSdp");
    CHECK(futureSdp && futureSdp->dump() == "18446744073709551616", "an unknown field in sdp is kept as written");
    const JsonValue* futureMapping = raw.find("mapping")->find("futureMapping");
    CHECK(futureMapping && futureMapping->dump() == "\"m\"", "an unknown field in mapping is kept as written");

    const std::string once = readFile(path);
    CHECK(manager.saveConfig({kept}) && readFile(path) == once, "saving again changes nothing");
}

// #157: the file's version is read
void testFileVersion() {
    std::cout << "#157: a file of an unknown version is neither loaded nor saved over" << std::endl;
    const std::string path = testDir() + "/streams.json";
    const std::string file = fileWithEntries({entryText(makeConfig("Versioned"))});
    StreamConfigManager manager;
    manager.setConfigPath(path);

    for (const char* known : {"\"version\": \"1.0\", ", "", "\"version\": 1.0, ", "\"version\": 1, "}) {
        writeFile(path, replaced(file, "\"version\": \"1.0\", ", known));
        const auto loaded = manager.loadConfig();
        CHECK(loaded.status == LoadedStreamConfig::Status::Loaded && loaded.entries.size() == 1 && loaded.entries[0].config,
              "a file with <" << known << "> should load");
        CHECK(manager.saveConfig({makeConfig("Saved")}), "a file with <" << known << "> should be saved over");
        CHECK(readFile(path).find("\"version\": \"1.0\"") != std::string::npos, "and be version 1.0 then");
    }

    for (const char* unknown : {"\"1.1\"", "\"2.0\"", "\"10.0\"", "2", "\"next\"", "null"}) {
        const std::string text = replaced(file, "\"1.0\"", unknown);
        writeFile(path, text);
        const auto loaded = manager.loadConfig();
        CHECK(loaded.status == LoadedStreamConfig::Status::UnknownVersion && loaded.entries.empty(),
              "version " << unknown << " should not load");
        CHECK(!StreamConfigManager::fromJSON(text), "nor be read as a list of streams");
        CHECK(!manager.saveConfig({makeConfig("Over")}), "version " << unknown << " should not be saved over");
        CHECK(readFile(path) == text, "version " << unknown << " should stay as it was");
    }
    CHECK(!std::filesystem::exists(path + ".bak"), "it isn't treated as corrupt");
    CHECK(StreamConfigManager::unknownVersion("{\"version\": \"2\\u001b[2J\"}") == std::optional<std::string>("2?[2J"),
          "control characters in a version are not printed");
}

// #169: the device's receive latency
void testLatencySetting() {
    std::cout << "#169: latencyMs is read, checked and kept across saves" << std::endl;
    const std::string path = testDir() + "/streams.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    CHECK(StreamConfigManager::loadLatencyMs() == 8.0, "8 ms without a file");
    const struct {
        const char* text;
        double ms;
    } cases[] = {
        {R"({"streams": []})", 8.0},
        {R"({"latencyMs": 2, "streams": []})", 2.0},
        {R"({"latencyMs": 4.5, "streams": []})", 4.5},
        {R"({"latencyMs": 20, "streams": []})", 20.0},
        {"\xEF\xBB\xBF{\"latencyMs\": 4, \"streams\": []}", 4.0},
        {R"({"latencyMs": 1.99, "streams": []})", 8.0},
        {R"({"latencyMs": 20.01, "streams": []})", 8.0},
        {R"({"latencyMs": 0, "streams": []})", 8.0},
        {R"({"latencyMs": -4, "streams": []})", 8.0},
        {R"({"latencyMs": 1e999, "streams": []})", 8.0},
        {R"({"latencyMs": "4", "streams": []})", 8.0},
        {R"({"latencyMs": null, "streams": []})", 8.0},
        {R"({"latencyMs": 4, "streams": [)", 8.0},
        {R"([4])", 8.0},
        {R"({"version": 1, "latencyMs": 4, "streams": []})", 4.0},
        {R"({"version": "2.0", "latencyMs": 4, "streams": []})", 8.0},  // #157
    };
    for (const auto& c : cases) {
        writeFile(path, c.text);
        const double ms = StreamConfigManager::loadLatencyMs();
        CHECK(ms == c.ms, c.text << " should give " << c.ms << " ms (got " << ms << ")");
    }

    writeFile(path, R"({"version": "1.0", "latencyMs": 4.5, "other": {"a": [1]}, "streams": []})");
    StreamConfigManager manager;
    for (int save = 0; save < 2; ++save) {
        CHECK(manager.saveConfig({makeConfig("Added")}), "should save");
    }
    const auto saved = JsonValue::parse(readFile(path));
    CHECK(saved && saved->asObject() && saved->asObject()->size() == 4, "a save adds no field and loses none");
    CHECK(manager.loadConfig().entries.size() == 1, "the stream is saved");
    CHECK(StreamConfigManager::loadLatencyMs() == 4.5, "a save keeps latencyMs");
    unsetenv("AES67_CONFIG_PATH");
}

// #170: what may steer the device clock
void testClockSourceSetting() {
    std::cout << "#170: clockSource is read, checked and kept across saves" << std::endl;
    using Kind = ClockSourceSetting::Kind;
    const std::string path = testDir() + "/streams.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    CHECK(StreamConfigManager::loadClockSource().kind == Kind::Automatic, "automatic without a file");
    const struct {
        const char* text;
        Kind kind;
        const char* stream;
    } cases[] = {
        {R"({"streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "auto", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "ptp", "streams": []})", Kind::Ptp, ""},
        {R"({"clockSource": "mac", "streams": []})", Kind::Mac, ""},
        {R"({"clockSource": "239.69.1.1:5004", "streams": []})", Kind::Stream, "239.69.1.1:5004"},
        {R"({"clockSource": "239.69.1.1", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "239.69.1.1:0", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "239.69.1.1:65536", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "239.69.1.1:5004 ", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "239.69.1:5004", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "PTP", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": "", "streams": []})", Kind::Automatic, ""},
        {R"({"clockSource": 1, "streams": []})", Kind::Automatic, ""},
        {R"({"version": "2.0", "clockSource": "mac", "streams": []})", Kind::Automatic, ""},
    };
    for (const auto& c : cases) {
        writeFile(path, c.text);
        const ClockSourceSetting setting = StreamConfigManager::loadClockSource();
        CHECK(setting.kind == c.kind && setting.stream == c.stream, c.text << " is read as expected");
    }

    writeFile(path, R"({"version": "1.0", "clockSource": "mac", "streams": []})");
    StreamConfigManager manager;
    CHECK(manager.saveConfig({makeConfig("Added")}), "should save");
    CHECK(StreamConfigManager::loadClockSource().kind == Kind::Mac, "a save keeps clockSource");
    unsetenv("AES67_CONFIG_PATH");
}

// #172: the device's name, and the UID that goes with it
void testDeviceNameSetting() {
    std::cout << "#172: deviceName is read, checked and kept across saves" << std::endl;
    const std::string path = testDir() + "/streams.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    CHECK(StreamConfigManager::loadDeviceName().empty(), "no name without a file");
    const std::string longest(StreamConfigManager::kMaxDeviceNameBytes, 'n');
    const struct {
        std::string text;
        std::string name;
    } cases[] = {
        {R"({"streams": []})", ""},
        {R"({"deviceName": "Stage left Mac", "streams": []})", "Stage left Mac"},
        {R"({"deviceName": "B\u00fchne", "streams": []})", "B\xC3\xBChne"},
        {"{\"deviceName\": \"" + longest + "\", \"streams\": []}", longest},
        {"{\"deviceName\": \"" + longest + "n\", \"streams\": []}", ""},
        {R"({"deviceName": "", "streams": []})", ""},
        {R"({"deviceName": "  ", "streams": []})", ""},
        {R"({"deviceName": "a\nb", "streams": []})", ""},
        {R"({"deviceName": 7, "streams": []})", ""},
        {R"({"version": "2.0", "deviceName": "Newer", "streams": []})", ""},
    };
    for (const auto& c : cases) {
        writeFile(path, c.text);
        const std::string name = StreamConfigManager::loadDeviceName();
        CHECK(name == c.name, c.text << " should give <" << c.name << "> (got <" << name << ">)");
    }

    writeFile(path, R"({"version": "1.0", "deviceName": "Stage left Mac", "streams": []})");
    StreamConfigManager manager;
    CHECK(manager.saveConfig({makeConfig("Added")}), "should save");
    CHECK(StreamConfigManager::loadDeviceName() == "Stage left Mac", "a save keeps deviceName");
    unsetenv("AES67_CONFIG_PATH");

    CHECK(deviceUIDFor("") == "com.aes67.driver.device", "without a name the UID stays as it always was");
    CHECK(deviceUIDFor("Mac A") != deviceUIDFor("Mac B"), "two names have two UIDs");
    CHECK(isDriverDeviceUID(deviceUIDFor("")) && isDriverDeviceUID(deviceUIDFor("Mac A")),
          "the device is recognised with and without a name");
    CHECK(!isDriverDeviceUID("com.aes67.driver.device2") && !isDriverDeviceUID("BuiltInSpeakerDevice"),
          "other devices are not");
}

// #174: whether send streams send RTCP reports
void testRtcpSetting() {
    std::cout << "#174: rtcp is off unless streams.json turns it on, and is kept across saves" << std::endl;
    const std::string path = testDir() + "/streams.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    CHECK(!StreamConfigManager::loadRtcpEnabled(), "off without a file");
    const struct {
        const char* text;
        bool enabled;
    } cases[] = {
        {R"({"streams": []})", false},
        {R"({"rtcp": false, "streams": []})", false},
        {R"({"rtcp": 1, "streams": []})", false},
        {R"({"rtcp": "true", "streams": []})", false},
        {R"({"rtcp": true, "streams": [)", false},
        {R"({"version": "2.0", "rtcp": true, "streams": []})", false},
        {R"({"version": "1.0", "rtcp": true, "streams": []})", true},
    };
    for (const auto& c : cases) {
        writeFile(path, c.text);
        CHECK(StreamConfigManager::loadRtcpEnabled() == c.enabled,
              c.text << " should turn it " << (c.enabled ? "on" : "off"));
    }
    StreamConfigManager manager;
    CHECK(manager.saveConfig({makeConfig("Added")}), "should save");
    CHECK(StreamConfigManager::loadRtcpEnabled(), "a save keeps it");
    unsetenv("AES67_CONFIG_PATH");
}

void testSaveIsAtomic() {
    std::cout << "#65: a failed save leaves the old file intact" << std::endl;
    const std::string dir = testDir();
    const std::string path = dir + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    std::vector<PersistedStreamConfig> configs = {makeConfig("A"), makeConfig("B")};
    CHECK(manager.saveConfig(configs), "the first save should work");
    const std::string before = readFile(path);
    CHECK(before.size() > 200, "the file should be bigger than the write limit below");

    struct stat st{};
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0644, "the file should be readable by everyone (0644)");

    // A full disk, simulated: writes past 200 bytes fail (SIGXFSZ ignored)
    configs.push_back(makeConfig("C"));
    const auto previousHandler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit previousLimit{};
    getrlimit(RLIMIT_FSIZE, &previousLimit);
    rlimit limit = previousLimit;
    limit.rlim_cur = 200;
    setrlimit(RLIMIT_FSIZE, &limit);
    const bool saved = manager.saveConfig(configs);
    setrlimit(RLIMIT_FSIZE, &previousLimit);
    std::signal(SIGXFSZ, previousHandler);

    CHECK(!saved, "saveConfig should report the failed write");
    CHECK(readFile(path) == before, "the old file should be unchanged");
    size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++files;
    }
    CHECK(files == 1, "no temporary file should be left behind (found " << files << " files)");
    CHECK(manager.loadConfig().entries.size() == 2, "the old file should still load");
}

void testAtomicWriteLetsEveryoneRead() {
    std::cout << "#347: writeFileAtomically lets every user read the file and adds no write permission" << std::endl;
    const std::string path = testDir() + "/ptp.json";
    const struct {
        mode_t before;
        mode_t after;
    } cases[] = {{0600, 0644}, {0400, 0444}, {0640, 0644}, {0660, 0664}, {0644, 0644}};
    for (const auto& c : cases) {
        std::filesystem::remove(path);
        writeFile(path, "old\n");
        CHECK(chmod(path.c_str(), c.before) == 0, "the old mode should be set");
        CHECK(StreamConfigManager::writeFileAtomically(path, "new\n"), "the write should succeed");
        struct stat st{};
        CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 07777) == c.after,
              std::oct << c.before << " should become " << c.after << ", got " << (st.st_mode & 07777) << std::dec);
    }
}

void testAtomicSaveFlushesCurrentDirectoryForRelativePath() {
    std::cout << "An atomic save to a relative path uses the current directory" << std::endl;
    const std::string path = "stream-config-relative-save-test.json";
    std::filesystem::remove(path);

    CHECK(StreamConfigManager::writeFileAtomically(path, "relative save\n"),
          "the atomic write and best-effort directory flush should succeed");
    CHECK(readFile(path) == "relative save\n", "the renamed file should contain the new contents");

    std::filesystem::remove(path);
}

void testBrokenFileIsNotSavedOver() {
    std::cout << "#157: a file that can't be understood is not saved over; an empty or missing one is" << std::endl;
    const std::string path = testDir() + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const std::string broken[] = {
        "{\"streams\": [{\"enabled\": tru",
        "{\"version\": \"2.0\", \"streams\": [{\"enabled\": true},",
        "not json",
        "\n",
        "[]",
        "\"streams\"",
        "{}",
        "{\"version\": \"1.0\", \"latencyMs\": 4}",
        "{\"version\": \"1.0\", \"streams\": {\"a\": 1}}",
    };
    for (const auto& text : broken) {
        writeFile(path, text);
        CHECK(!manager.saveConfig({makeConfig("Over")}), "a save over <" << text << "> should fail");
        CHECK(readFile(path) == text, "<" << text << "> should stay as it was without a load first");
        CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Corrupt, "<" << text << "> is corrupt");
        CHECK(!manager.saveConfig({makeConfig("Over")}), "a save after loading <" << text << "> should fail too");
        CHECK(readFile(path) == text, "<" << text << "> should stay");
    }

    writeFile(path, "");
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Missing, "an empty file counts as none");
    CHECK(manager.saveConfig({makeConfig("Fresh")}), "an empty file should be saved over");
    CHECK(manager.loadConfig().entries.size() == 1, "and load then");
    std::filesystem::remove(path);
    CHECK(manager.saveConfig({makeConfig("Fresh")}), "a missing file should be saved");
    CHECK(manager.loadConfig().entries.size() == 1, "and load then");

    // open() works on a directory and read() fails, as on a failing disk
    std::filesystem::remove(path);
    std::filesystem::create_directory(path);
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Corrupt, "a failed read is not a missing file");
    CHECK(!manager.saveConfig({makeConfig("Over")}), "nor something to save over");
}

void testSymlinkedFileLoadsButIsNotSavedOver() {
    std::cout << "#160: a symlinked streams.json loads, and a save leaves the link and its target alone" << std::endl;
    const std::string dir = testDir();
    const std::string realPath = dir + "/real.json";
    const std::string linkPath = dir + "/streams.json";
    const std::string text = fileWithEntries({entryText(makeConfig("Linked"))});
    writeFile(realPath, text);
    std::filesystem::create_symlink(realPath, linkPath);

    StreamConfigManager manager;
    manager.setConfigPath(linkPath);
    CHECK(manager.loadConfig().entries.size() == 1, "the stream should load through the link");
    CHECK(!manager.saveConfig({makeConfig("Over")}), "the save should be refused");
    std::string error;
    CHECK(!StreamConfigManager::writeFileAtomically(linkPath, "over\n", &error) &&
              error.find("is a symlink") != std::string::npos,
          "and so should aes67ctl's, saying why: " << error);
    CHECK(std::filesystem::is_symlink(linkPath) && readFile(realPath) == text, "nothing should have changed");

    std::filesystem::remove(realPath);
    CHECK(!manager.saveConfig({makeConfig("Dangling")}), "a broken symlink should fail the save, not replace the link");
    CHECK(std::filesystem::is_symlink(linkPath) && !std::filesystem::exists(realPath), "the broken link should be left alone");
}

// #629: with two "streams" lists only the last is read, so a save would lose the first
void testRepeatedStreamsListIsNotSavedOver() {
    std::cout << "#629: a file with two \"streams\" lists loads, and is not saved over" << std::endl;
    const std::string path = testDir() + "/streams.json";
    const std::string text = "{\"version\": \"1.0\", \"streams\": [" + entryText(makeConfig("First")) +
                             "], \"streams\": [" + entryText(makeConfig("Last")) + "]}";
    writeFile(path, text);
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.status == LoadedStreamConfig::Status::Loaded && loaded.entries.size() == 1 && loaded.entries[0].config &&
              loaded.entries[0].config->sdp.sessionName == "Last",
          "the last list should load");
    std::string error;
    CHECK(!manager.saveConfig({makeConfig("Over")}, {}, &error) &&
              error.find("more than one \"streams\" list") != std::string::npos,
          "a save should be refused, saying why: " << error);
    CHECK(readFile(path) == text, "the file should stay as it was");
    CHECK(!StreamConfigManager::whyNotLoad(text), "nothing keeps it from being read");
}

// #629: the keepalive service opens the file without waiting, and a pipe
// without a writer then reads like an empty file
void testPipeIsNotAnEmptyFile() {
    std::cout << "#629: a pipe is not read as an empty file" << std::endl;
    const std::string dir = testDir();
    const std::string pipe = dir + "/pipe";
    const std::string link = dir + "/link";
    CHECK(mkfifo(pipe.c_str(), 0644) == 0, "the pipe should be made");
    std::filesystem::create_symlink(pipe, link);
    std::string contents = "old";
    CHECK(readFileUpTo(link, 100, contents, O_NONBLOCK) == kNotRegularFile && contents.empty(),
          "a link to a pipe is refused");
    CHECK(readErrorText(kNotRegularFile, 100) == "it isn't a regular file", "got: " << readErrorText(kNotRegularFile, 100));
    CHECK(readFileUpTo(dir, 100, contents, O_NONBLOCK) == EISDIR, "and so is a directory");

    std::filesystem::remove(link);
    writeFile(dir + "/file", "text");
    std::filesystem::create_symlink(dir + "/file", link);
    CHECK(readFileUpTo(link, 100, contents, O_NONBLOCK) == 0 && contents == "text", "a link to a file is read");
    std::filesystem::remove(link);
    std::filesystem::remove(pipe);
    std::filesystem::remove(dir + "/file");
}

void testDirectoryIsCheckedBeforeSaving() {
    std::cout << "#160: no save in a directory every user can write in; symlinks on the way there are fine" << std::endl;
    const std::string dir = testDir();
    const std::string open = dir + "/open";
    std::filesystem::create_directory(open);
    StreamConfigManager manager;
    manager.setConfigPath(open + "/streams.json");
    CHECK(chmod(open.c_str(), 0777) == 0, "the mode should be set");
    CHECK(!manager.saveConfig({makeConfig("Open")}) && std::filesystem::is_empty(open), "0777 should be refused");
    CHECK(chmod(open.c_str(), 01777) == 0, "the mode should be set");
    CHECK(manager.saveConfig({makeConfig("Sticky")}), "1777, as /tmp has, should be saved in");

    // As /tmp and /var are on macOS
    std::filesystem::create_directory_symlink(open, dir + "/link");
    manager.setConfigPath(dir + "/link/streams.json");
    CHECK(manager.saveConfig({makeConfig("Through")}), "a save through a symlinked directory should work");
    CHECK(manager.loadConfig().entries.size() == 1 && readFile(open + "/streams.json").find("Through") != std::string::npos,
          "and be in the directory it points to");

    if (geteuid() != 0) {
        std::cout << "  (another user's directory and symlink are not tested: that needs root)" << std::endl;
        return;
    }
    constexpr uid_t kOtherUser = 12345;
    CHECK(lchown((dir + "/link").c_str(), kOtherUser, static_cast<gid_t>(-1)) == 0, "the link's owner should change");
    CHECK(!manager.saveConfig({makeConfig("Planted")}), "another user's symlink should be refused");
    manager.setConfigPath(open + "/streams.json");
    CHECK(chown(open.c_str(), kOtherUser, static_cast<gid_t>(-1)) == 0, "the directory's owner should change");
    CHECK(!manager.saveConfig({makeConfig("Theirs")}), "and so should another user's directory");
}

void testFileSizeLimit() {
    std::cout << "#160: a file over the size limit is neither read nor written" << std::endl;
    const std::string path = testDir() + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);

    // The most streams the device has channels for: 128 mono each way, each
    // with as much SDP as fits in one announcement
    std::vector<PersistedStreamConfig> most;
    for (int i = 0; i < 256; ++i) {
        PersistedStreamConfig config = makeConfig("Stream " + std::to_string(i));
        config.sdp.customAttributes["x-info"] = std::string(1448, 'x');
        most.push_back(config);
    }
    CHECK(manager.saveConfig(most) && manager.loadConfig().entries.size() == most.size(), "256 full streams should load");
    CHECK(std::filesystem::file_size(path) < StreamConfigManager::kMaxFileBytes / 4,
          "and take under a quarter of the limit, not " << std::filesystem::file_size(path));

    // Exactly the limit, padded with spaces, then one byte more
    std::string text = fileWithEntries({entryText(makeConfig("Padded"))});
    text.append(StreamConfigManager::kMaxFileBytes - text.size(), ' ');
    writeFile(path, text);
    CHECK(manager.loadConfig().entries.size() == 1, "a file of exactly the limit should load");
    writeFile(path, text + " ");
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Corrupt, "one byte more should be refused");
    CHECK(!manager.isFileMissingOrEmpty(), "but not count as missing");
    CHECK(!manager.saveConfig({makeConfig("Over")}) && std::filesystem::file_size(path) == text.size() + 1,
          "nor be saved over");

    std::filesystem::remove(path);
    PersistedStreamConfig huge = makeConfig("Huge");
    huge.description = std::string(StreamConfigManager::kMaxFileBytes, 'x');
    CHECK(!manager.saveConfig({huge}) && !std::filesystem::exists(path),
          "a save that the next start couldn't read should be refused");
}

void testByteOrderMarkIsIgnored() {
    std::cout << "A UTF-8 byte order mark at the start of the file is ignored" << std::endl;
    const std::string path = testDir() + "/streams.json";
    writeFile(path, "\xEF\xBB\xBF" + fileWithEntries({entryText(makeConfig("BOM"))}));
    StreamConfigManager manager;
    manager.setConfigPath(path);
    const LoadedStreamConfig loaded = manager.loadConfig();
    CHECK(loaded.status == LoadedStreamConfig::Status::Loaded && loaded.entries.size() == 1 && loaded.entries[0].config,
          "the file should load");
}

void testUnreadableFileIsNotMissing() {
    std::cout << "A config file that exists but can't be read is not reported missing" << std::endl;
    const std::string path = testDir() + "/streams.json";
    writeFile(path, fileWithEntries({entryText(makeConfig("Locked"))}));
    chmod(path.c_str(), 0000);
    StreamConfigManager manager;
    manager.setConfigPath(path);
    // The save could replace the file, so only its own care keeps it
    CHECK(TestSupport::UnprivilegedUser::give(path) &&
              TestSupport::UnprivilegedUser::give(std::filesystem::path(path).parent_path()),
          "the file and its directory should change owner");
    LoadedStreamConfig::Status status{};
    bool saved = false;
    std::string whyNot;
    {
        const TestSupport::UnprivilegedUser user;
        whyNot = user.whyNotUsable(path);
        status = manager.loadConfig().status;
        saved = manager.saveConfig({makeConfig("Over")});
    }
    chmod(path.c_str(), 0644);
    if (!whyNot.empty()) {
        TestSkip::skip(whyNot);
        return;
    }
    CHECK(status == LoadedStreamConfig::Status::Corrupt, "an unreadable file should not count as missing");
    CHECK(!saved && readFile(path).find("Locked") != std::string::npos, "nor be saved over (#157)");
}

void testSaveKeepsFilePermissions() {
    std::cout << "Saving keeps the file's permissions; a new file gets 0644" << std::endl;
    const std::string path = testDir() + "/streams.json";
    StreamConfigManager manager;
    manager.setConfigPath(path);
    CHECK(manager.saveConfig({makeConfig("New")}), "the first save should work");
    struct stat st{};
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0644, "a new file should be 0644");
    chmod(path.c_str(), 0640);
    CHECK(manager.saveConfig({makeConfig("Again")}), "the second save should work");
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0640, "a 0640 file should stay 0640");
}

void testConfigPathFromEnvironmentIsAuthoritative() {
    std::cout << "AES67_CONFIG_PATH is used even before the file exists" << std::endl;
    const std::string path = testDir() + "/not-yet.json";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
    StreamConfigManager manager;
    CHECK(manager.getConfigPath() == path, "the manager should use " << path << ", not " << manager.getConfigPath());
    CHECK(StreamConfigManager::getConfigSearchPaths().size() == 1, "nothing else should be searched");
    CHECK(manager.loadConfig().status == LoadedStreamConfig::Status::Missing, "the file doesn't exist yet");
    unsetenv("AES67_CONFIG_PATH");
}

} // namespace

int main() {
    testJsonParsesDocument();
    testJsonRejectsMalformed();
    testJsonStrings();
    testJsonNumbers();
    testJsonDumpLayout();
    testJsonSorted();
    testAwkwardNamesRoundTrip();
    testOldFormatStillLoads();
    testBadValuesOnlyLoseTheirEntry();
    testDscpIsOptionalAndRoundTrips();
    testTrimIsOptionalAndRoundTrips();
    testClockReferencesRoundTrip();
    testLongOriginNumbersRoundTrip();
    testSendStreamHasItsOwnSession();
    testCorruptFileAndBackupAreLeftAlone();
    testKeptEntriesAreWrittenBack();
    testEveryFieldRoundTrips();
    testFileVersion();
    testLatencySetting();
    testClockSourceSetting();
    testDeviceNameSetting();
    testRtcpSetting();
    testSaveIsAtomic();
    testAtomicWriteLetsEveryoneRead();
    testAtomicSaveFlushesCurrentDirectoryForRelativePath();
    testBrokenFileIsNotSavedOver();
    testSymlinkedFileLoadsButIsNotSavedOver();
    testRepeatedStreamsListIsNotSavedOver();
    testPipeIsNotAnEmptyFile();
    testDirectoryIsCheckedBeforeSaving();
    testFileSizeLimit();
    testByteOrderMarkIsIgnored();
    testUnreadableFileIsNotMissing();
    testSaveKeepsFilePermissions();
    testConfigPathFromEnvironmentIsAuthoritative();

    std::filesystem::remove_all(testDir());
    std::cout << "\nStream config: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
