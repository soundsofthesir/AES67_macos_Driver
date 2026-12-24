/// @file TestStreamSetup.cpp
/// @brief streams.json entries built from a few choices (aes67ctl setup).

#include "../Driver/SDPParser.h"
#include "../NetworkEngine/StreamSetup.h"
#include "../NetworkEngine/PTP/PtpSettings.h"
#include <iostream>
#include <optional>
#include <string>

using namespace AES67;
using namespace AES67::Setup;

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

constexpr const char* kAddress = "192.0.2.10";

StreamRequest sendRequest(const std::string& group = "239.69.1.2") {
    StreamRequest request;
    request.direction = Direction::Send;
    request.group = group;
    request.networkInterface = "en9";
    return request;
}

StreamRequest receiveRequest(const std::string& group = "239.69.1.1") {
    StreamRequest request = sendRequest(group);
    request.direction = Direction::Receive;
    return request;
}

PersistedStreamConfig build(const StreamRequest& request) {
    std::string error;
    auto config = buildStream(request, kAddress, &error);
    if (!config) std::cerr << "  unexpected error: " << error << std::endl;
    return config.value_or(PersistedStreamConfig{});
}

/// What the driver reads back from the file text
std::vector<SavedStreamEntry> reread(const std::vector<SavedStreamEntry>& entries) {
    return StreamConfigManager::fromJSON(toFileText(entries)).value_or(std::vector<SavedStreamEntry>{});
}

void testSendStreamDefaults() {
    std::cout << "A send stream defaults to the Mac's stereo output" << std::endl;
    const auto added = addStream({}, build(sendRequest()), nullptr);
    CHECK(added && added->size() == 1, "one entry is added");
    const auto read = reread(*added);
    CHECK(read.size() == 1 && read[0].config, "the driver reads the entry back");
    if (read.size() != 1 || !read[0].config) return;
    const PersistedStreamConfig& c = *read[0].config;
    CHECK(c.sdp.direction == "sendonly", "the driver transmits it");
    CHECK(c.sdp.numChannels == 2 && c.mapping.deviceChannelStart == 0 && c.mapping.deviceChannelCount == 2,
          "device outputs 1-2 (the Mac's stereo) go out");
    CHECK(c.sdp.encoding == "L24" && c.sdp.sampleRate == 48000 && c.sdp.ptime == 1 && c.sdp.framecount == 48,
          "L24, 48 kHz, 1 ms packets");
    CHECK(c.sdp.sourceAddress == kAddress && c.sdp.originAddress == kAddress, "the source is the interface's address");
    CHECK(c.sdp.sessionID != 0, "it has a session ID");
    CHECK(!c.mapping.streamID.isNull(), "it has a stream ID");
    CHECK(c.networkInterface == "en9", "it is bound to the interface");
    CHECK(c.sdp.port == 5004 && c.sdp.ttl == 32, "port 5004, TTL 32");
    CHECK(c.sdp.sessionName == "239.69.1.2", "it is named after its group by default");
}

void testNameMustFitTheAnnouncement() {
    std::cout << "#160: a send stream's name must leave its announcement in one packet" << std::endl;
    StreamRequest request = sendRequest();
    request.name = std::string(512, 'n');
    std::string error;
    CHECK(buildStream(request, kAddress, &error), "512 bytes fit: " << error);
    request.name = std::string(1448, 'n');
    CHECK(!buildStream(request, kAddress, &error) && error.find("name is too long") != std::string::npos,
          "1448 don't: " << error);
    request.direction = Direction::Receive;
    CHECK(buildStream(request, kAddress, &error), "a receive stream isn't announced");
}

void testEachStreamGetsItsOwnIDs() {
    std::cout << "Each built stream has its own stream and session ID" << std::endl;
    const auto a = build(sendRequest());
    const auto b = build(sendRequest());
    CHECK(a.mapping.streamID != b.mapping.streamID, "stream IDs differ");
    CHECK(a.sdp.sessionID != b.sdp.sessionID, "session IDs differ");
}

void testReceiveStream() {
    std::cout << "A receive stream needs no address and lands on device inputs" << std::endl;
    StreamRequest request = receiveRequest();
    request.channels = 1;
    std::string error;
    const auto config = buildStream(request, "", &error);
    CHECK(config.has_value(), "an interface without an address is fine for receiving: " << error);
    if (!config) return;
    CHECK(config->sdp.direction == "recvonly", "the driver receives it");
    CHECK(config->mapping.deviceChannelStart == 0 && config->sdp.numChannels == 1, "one channel on input 1");
}

void testReceiveFormat() {
    std::cout << "#580: a receive stream added by its group can have another format" << std::endl;
    const JsonValue plain = StreamConfigManager::configToJSON(build(receiveRequest()));
    const JsonValue* const saved = plain.find("sdp");
    const std::string text = saved ? saved->dump() : "";
    CHECK(text == R"({
  "sessionName": "239.69.1.1",
  "sessionInfo": "",
  "sessionID": 0,
  "sessionVersion": 0,
  "originUsername": "-",
  "originAddress": "",
  "connectionAddress": "239.69.1.1",
  "ttl": 32,
  "port": 5004,
  "payloadType": 97,
  "encoding": "L24",
  "sampleRate": 48000,
  "numChannels": 2,
  "ptime": 1,
  "framecount": 48,
  "sourceAddress": "",
  "ptpDomain": 0,
  "ptpMasterMAC": "",
  "mediaClockType": "direct=0",
  "direction": "recvonly"
})", "without a format it is saved as before: " << text);

    StreamRequest request = receiveRequest();
    request.payloadType = 98;
    request.encoding = "L16";
    request.sampleRate = 96000;
    request.packetTimeMs = 0.125;
    const auto read = reread({{build(request), StreamConfigManager::configToJSON(build(request))}});
    CHECK(read.size() == 1 && read[0].config, "the driver reads the entry back");
    if (read.size() == 1 && read[0].config) {
        const SDPSession& sdp = read[0].config->sdp;
        CHECK(sdp.payloadType == 98 && sdp.encoding == "L16" && sdp.sampleRate == 96000 && sdp.ptime == 0.125 &&
                  sdp.framecount == 12,
              "with the format asked for, and 12 frames in a packet");
    }
    request = receiveRequest();
    request.packetTimeMs = 0.333;
    CHECK(build(request).sdp.framecount == 16, "333 us is 16 frames");

    const auto refused = [](const StreamRequest& wrong, const std::string& expectedError) {
        std::string error;
        CHECK(!buildStream(wrong, "", &error) && error.find(expectedError) != std::string::npos,
              "expected <" << expectedError << ">, got <" << error << ">");
    };
    request = receiveRequest();
    request.encoding = "AM824";
    refused(request, "Unsupported encoding: AM824");
    request = receiveRequest();
    request.payloadType = 11;
    refused(request, "Payload type must be 96-127");
    request = receiveRequest();
    request.packetTimeMs = 20;
    refused(request, "Packet time (ptime)");
    request = receiveRequest();
    request.sampleRate = 32000;
    refused(request, "the device can't run at 32 kHz");
    request = receiveRequest();
    request.sampleRate = 96000;
    request.channels = 8;
    refused(request, "8 channels don't fit in one packet");
    request.packetTimeMs = 0.25;
    CHECK(build(request).sdp.framecount == 24, "8 channels at 96 kHz fit in shorter packets");
}

void testInvalidRequests() {
    std::cout << "Requests that can't be a stream are refused with a reason" << std::endl;
    const auto refused = [](StreamRequest request, const std::string& address, const std::string& expected) {
        std::string error;
        const bool built = buildStream(request, address, &error).has_value();
        CHECK(!built, "refused: " << expected);
        CHECK(error.find(expected) != std::string::npos, "error names the problem (got '" << error << "')");
    };
    refused(sendRequest("192.168.1.1"), kAddress, "not an IPv4 multicast");
    refused(sendRequest("239.1"), kAddress, "not an IPv4 multicast");
    StreamRequest wide = sendRequest();
    wide.channels = 9;
    refused(wide, kAddress, "1 to 8 channels");
    StreamRequest none = sendRequest();
    none.channels = 0;
    refused(none, kAddress, "1 to 8 channels");
    StreamRequest past = sendRequest();
    past.firstDeviceChannel = 127;
    refused(past, kAddress, "128 channels");
    StreamRequest noInterface = sendRequest();
    noInterface.networkInterface.clear();
    refused(noInterface, kAddress, "interface is required");
    refused(sendRequest(), "", "has no IPv4 address");
    StreamRequest noPort = sendRequest();
    noPort.port = 0;
    refused(noPort, kAddress, "port");
}

void testAddReplacesTheSameStream() {
    std::cout << "Adding a stream on the same group, port and direction replaces it" << std::endl;
    auto entries = addStream({}, build(sendRequest()), nullptr);
    entries = addStream(*entries, build(receiveRequest("239.69.1.2")), nullptr);  // same group, other direction
    CHECK(entries && entries->size() == 2, "a receive stream on the same group is a different stream");
    StreamRequest mono = sendRequest();
    mono.channels = 1;
    entries = addStream(*entries, build(mono), nullptr);
    CHECK(entries && entries->size() == 2, "the send stream is replaced, not duplicated");
    const auto read = reread(*entries);
    CHECK(read.size() == 2 && read[1].config && read[1].config->sdp.numChannels == 1, "the new one is written");
}

void testReplacingKeepsTheTrim() {
    std::cout << "#172: adding a stream again keeps its trim, and gives it to no other stream" << std::endl;
    PersistedStreamConfig trimmed = build(sendRequest("239.69.1.2"));
    trimmed.trimDb = -6.5;
    auto entries = addStream({}, trimmed, nullptr);
    entries = addStream(entries.value_or(std::vector<SavedStreamEntry>{}), build(receiveRequest("239.69.1.2")), nullptr);
    entries = addStream(entries.value_or(std::vector<SavedStreamEntry>{}), build(sendRequest("239.69.1.2")), nullptr);
    auto read = reread(entries.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(read.size() == 2 && read[0].config && read[0].config->trimDb == 0.0, "the receive stream has none");
    CHECK(read.size() == 2 && read[1].config && read[1].config->trimDb == -6.5, "the send stream keeps it");

    // Now as the first of two parts, and again: the parts are taken out first
    for (int i = 0; i < 2; ++i) {
        StreamRequest wide = sendRequest("239.69.1.2");
        wide.channels = 16;
        entries = addSendStream(entries.value_or(std::vector<SavedStreamEntry>{}), wide, kAddress, nullptr);
        read = reread(entries.value_or(std::vector<SavedStreamEntry>{}));
        CHECK(read.size() == 3 && read[1].config && read[1].config->trimDb == -6.5, "the first part keeps it");
        CHECK(read.size() == 3 && read[2].config && read[2].config->trimDb == 0.0, "the second part has none");
    }
}

/// The session IDs of the send streams in `entries`
std::vector<uint64_t> sessionIDs(const std::optional<std::vector<SavedStreamEntry>>& entries) {
    std::vector<uint64_t> ids;
    for (const auto& entry : reread(entries.value_or(std::vector<SavedStreamEntry>{}))) {
        if (entry.config && directionOf(entry) == Direction::Send) ids.push_back(entry.config->sdp.sessionID);
    }
    return ids;
}

void testReplacingKeepsTheSessionID() {
    std::cout << "#629: a send stream that is added again keeps its session ID, with a higher version" << std::endl;
    using IDs = std::vector<uint64_t>;
    PersistedStreamConfig saved = build(sendRequest());
    saved.sdp.sessionID = 1000;
    saved.sdp.sessionVersion = 7;
    const std::vector<SavedStreamEntry> file = addStream({}, saved, nullptr).value_or(std::vector<SavedStreamEntry>{});

    StreamRequest mono = sendRequest();
    mono.channels = 1;
    const auto again = addSendStream(file, mono, kAddress, nullptr);
    CHECK(sessionIDs(again) == IDs{1000}, "the ID is kept, also with another channel count");
    CHECK(again && again->size() == 1 && (*again)[0].config && (*again)[0].config->sdp.sessionVersion == 8,
          "and the version goes up");
    CHECK(sessionIDs(addStream(file, build(mono), nullptr)) == IDs{1000}, "addStream() keeps it too");

    StreamRequest otherPort = sendRequest();
    otherPort.port = 5006;
    otherPort.firstDeviceChannel = 8;
    const auto two = sessionIDs(addSendStream(file, otherPort, kAddress, nullptr));
    CHECK(two.size() == 2 && two[0] == 1000 && two[1] != 1000, "a stream on another port gets its own");

    StreamRequest wide = sendRequest();
    wide.channels = 24;
    const auto split = addSendStream(file, wide, kAddress, nullptr);
    CHECK(sessionIDs(split) == (IDs{1000, 1001, 1002}), "the parts of a split count on from it");
    CHECK(sessionIDs(addSendStream(split.value_or(file), wide, kAddress, nullptr)) == (IDs{1000, 1001, 1002}),
          "and keep theirs when the split is added again");
    CHECK(sessionIDs(addSendStream(split.value_or(file), mono, kAddress, nullptr)) == IDs{1000},
          "one stream in its place has the first part's");
    const auto single = addSendStream(split.value_or(file), mono, kAddress, nullptr);
    CHECK(sessionIDs(addSendStream(single.value_or(file), wide, kAddress, nullptr)) == (IDs{1000, 1001, 1002}),
          "and split again, the parts have the same IDs as before");

    // Another send stream has the ID that the second part would get
    StreamRequest neighbour = sendRequest("239.69.1.40");
    neighbour.firstDeviceChannel = 100;
    PersistedStreamConfig other = build(neighbour);
    other.sdp.sessionID = 1001;
    const auto both = addStream(file, other, nullptr).value_or(std::vector<SavedStreamEntry>{});
    const auto ids = sessionIDs(addSendStream(both, wide, kAddress, nullptr));
    CHECK(ids.size() == 4 && ids[0] == 1001 && ids[1] != 1000 && ids[1] != 1001 && ids[2] != 1001 && ids[3] != 1001,
          "the split gets new IDs rather than one in use");
    CHECK(sessionIDs(addSendStream(both, mono, kAddress, nullptr)) == (IDs{1001, 1000}), "which one stream needs not");

    // An entry that can't be read holds its ID too, as a newer version may run it
    const auto unreadable = StreamConfigManager::fromJSON(R"({"version": "1.0", "streams": [
        {"enabled": true, "sdp": {"sessionName": "Odd", "port": "not a number", "sessionID": 1001,
         "connectionAddress": "239.69.1.50", "direction": "sendonly"}, "mapping": {}}
    ]})");
    CHECK(unreadable && unreadable->size() == 1 && !(*unreadable)[0].config, "the entry can't be read");
    const auto withOdd = addStream(unreadable.value_or(std::vector<SavedStreamEntry>{}), saved, nullptr);
    const auto fresh = sessionIDs(addSendStream(withOdd.value_or(file), wide, kAddress, nullptr));
    CHECK(fresh.size() == 3 && fresh[0] != 1000 && fresh[0] != 1001 && fresh[1] != 1001 && fresh[2] != 1001,
          "so the split gets new IDs");
    CHECK(sessionIDs(addSendStream(withOdd.value_or(file), mono, kAddress, nullptr)) == IDs{1000},
          "and one stream keeps its own");
}

void testReplacingKeepsTheSourceAddress() {
    std::cout << "#629: a receive stream that is added again keeps its source address" << std::endl;
    InterfaceOf interfaceOf;
    const auto sourceAfter = [&interfaceOf](const std::string& savedInterface, const std::string& savedSource,
                                            const PersistedStreamConfig& added) {
        PersistedStreamConfig saved = build(receiveRequest());
        saved.networkInterface = savedInterface;
        saved.sdp.sourceAddress = savedSource;
        const auto entries = addStream({{saved, StreamConfigManager::configToJSON(saved)}}, added, nullptr, interfaceOf);
        const auto read = reread(entries.value_or(std::vector<SavedStreamEntry>{}));
        return read.size() == 1 && read[0].config ? read[0].config->sdp.sourceAddress : std::string("not added");
    };
    const PersistedStreamConfig plain = build(receiveRequest());
    CHECK(sourceAfter("en9", "192.0.2.5", plain) == "192.0.2.5", "on the same interface");
    for (const std::string setting : {"", "auto", "192.0.2.7"}) {
        CHECK(sourceAfter(setting, "192.0.2.5", plain) == "192.0.2.5", "and if the old one was set to <" << setting << ">");
        std::string now = "en9";
        interfaceOf = [&](const std::string& asked, const std::string& group) {
            return asked == setting && group == "239.69.1.1" ? now : std::string("wrong question");
        };
        CHECK(sourceAfter(setting, "192.0.2.5", plain) == "192.0.2.5", "<" << setting << "> is en9 now");
        now = "";
        CHECK(sourceAfter(setting, "192.0.2.5", plain) == "192.0.2.5", "where <" << setting << "> is can't be told");
        now = "en8";
        CHECK(sourceAfter(setting, "192.0.2.5", plain).empty(), "not if <" << setting << "> is another interface now");
        interfaceOf = nullptr;
    }
    CHECK(sourceAfter("en8", "192.0.2.5", plain).empty(), "not from another interface, where the sender has another");
    CHECK(sourceAfter("en9", "0.0.0.0", plain).empty() && sourceAfter("en9", "odd", plain).empty(),
          "nor one that means any sender");

    PersistedStreamConfig given = plain;
    given.sdp.sourceAddress = "192.0.2.6";
    CHECK(sourceAfter("en9", "192.0.2.5", given) == "192.0.2.6", "a new one wins");
    PersistedStreamConfig announced = plain;
    announced.sdp.originAddress = "192.0.2.6";
    CHECK(sourceAfter("en9", "192.0.2.5", announced).empty(), "and so does another sender's description");
    announced.sdp.originAddress = "192.0.2.5";
    CHECK(sourceAfter("en9", "192.0.2.5", announced) == "192.0.2.5", "but not the same sender's");
}

void testAddRefusesOverlappingChannels() {
    std::cout << "Adding a stream whose device channels another stream uses is refused" << std::endl;
    auto entries = addStream({}, build(sendRequest("239.69.1.2")), nullptr);
    std::string error;
    const auto clash = addStream(*entries, build(sendRequest("239.69.1.3")), &error);
    CHECK(!clash.has_value(), "outputs 1-2 are taken");
    CHECK(error.find("1-2") != std::string::npos, "the error names the channels (got '" << error << "')");
    StreamRequest escape = sendRequest("239.69.1.2");
    escape.name = "Evil\x1b[2J";
    CHECK(!addStream(addStream({}, build(escape), nullptr).value_or(std::vector<SavedStreamEntry>{}),
                     build(sendRequest("239.69.1.3")), &error) &&
              error.find("are used by Evil?[2J") != std::string::npos,
          "a saved name can't put escape codes in the error (#554)");
    StreamRequest next = sendRequest("239.69.1.3");
    next.firstDeviceChannel = 2;
    CHECK(addStream(*entries, build(next), nullptr).has_value(), "outputs 3-4 are free");
    CHECK(addStream(*entries, build(receiveRequest()), nullptr).has_value(), "inputs are separate from outputs");
}

// #517: the driver reserves a disabled stream's channels
void testDisabledStreamHoldsItsChannels() {
    std::cout << "#517: a disabled stream's channels are refused, and adding it again replaces it" << std::endl;
    StreamRequest parked = receiveRequest("239.69.2.20");
    parked.name = "Parked";
    SavedStreamEntry disabled{build(parked), {}};
    disabled.config->enabled = false;
    disabled.raw = StreamConfigManager::configToJSON(*disabled.config);

    std::string error;
    CHECK(!addStream({disabled}, build(receiveRequest("239.69.2.21")), &error), "inputs 1-2 are held");
    CHECK(error.find("1-2") != std::string::npos && error.find("disabled stream Parked") != std::string::npos,
          "the error names the channels and the disabled stream (got '" << error << "')");
    CHECK(addStream({disabled}, build(sendRequest()), nullptr).has_value(), "outputs 1-2 are free");

    const auto replaced = addStream({disabled}, build(parked), &error);
    CHECK(replaced.has_value(), "the same group and port replaces the disabled stream: " << error);
    if (!replaced) return;
    const auto read = reread(*replaced);
    CHECK(read.size() == 1 && read[0].config && read[0].config->enabled, "with one that is enabled");
}

// #517: older versions could put a stream on a disabled one's channels. Adding
// that stream again must still work.
void testStreamAlreadyOnDisabledChannelsStays() {
    std::cout << "#517: a stream already on a disabled one's channels can be added again there" << std::endl;
    StreamRequest parked = receiveRequest("239.69.2.20");  // inputs 1-2
    parked.name = "Parked";
    SavedStreamEntry disabled{build(parked), {}};
    disabled.config->enabled = false;
    const SavedStreamEntry running{build(receiveRequest("239.69.2.21")), {}};
    StreamRequest elsewhere = receiveRequest("239.69.2.21");
    elsewhere.firstDeviceChannel = 2;
    const SavedStreamEntry moving{build(elsewhere), {}};
    StreamRequest half = receiveRequest("239.69.2.21");
    half.channels = 1;
    const SavedStreamEntry onInput1{build(half), {}};

    const PersistedStreamConfig again = build(receiveRequest("239.69.2.21"));
    std::string error;
    const std::vector<std::vector<SavedStreamEntry>> files{{disabled, running}, {running, disabled}};
    for (const auto& file : files) {
        const auto added = addStream(file, again, &error);
        CHECK(added && added->size() == 2, "it stays on inputs 1-2, in either file order: " << error);
    }
    const auto refused = [&again](const std::vector<SavedStreamEntry>& file, const char* what) {
        std::string reason;
        CHECK(!addStream(file, again, &reason) && reason.find("disabled stream Parked") != std::string::npos,
              what << " is refused (got '" << reason << "')");
    };
    refused({disabled}, "a new stream");
    refused({disabled, moving}, "a stream that moves there from inputs 3-4");
    refused({disabled, onInput1}, "a stream that had only input 1");
    SavedStreamEntry off = running;
    off.config->enabled = false;
    refused({disabled, off}, "a stream that was disabled there too");
}

void testFirstFreeChannel() {
    std::cout << "The first free device channels are found per direction" << std::endl;
    StreamRequest mono = receiveRequest("239.69.2.10");
    mono.channels = 1;
    CHECK(firstFreeChannel({}, mono) == 0, "no streams: input 1");

    auto entries = addStream({}, build(mono), nullptr);
    StreamRequest second = receiveRequest("239.69.2.11");
    second.channels = 1;
    CHECK(firstFreeChannel(*entries, second) == 1, "input 1 taken: input 2");
    CHECK(firstFreeChannel(*entries, mono) == 0, "the stream being replaced frees its own channels");
    CHECK(firstFreeChannel(*entries, sendRequest()) == 0, "outputs are separate from inputs");

    StreamRequest later = receiveRequest("239.69.2.12");
    later.channels = 1;
    later.firstDeviceChannel = 2;  // input 3, leaving input 2 free
    entries = addStream(*entries, build(later), nullptr);
    CHECK(firstFreeChannel(*entries, second) == 1, "a mono stream fills the gap at input 2");
    StreamRequest stereo = receiveRequest("239.69.2.13");
    CHECK(firstFreeChannel(*entries, stereo) == 3, "a stereo stream skips the 1-channel gap: inputs 4-5");

    SavedStreamEntry disabled{build(mono), {}};
    disabled.config->enabled = false;
    CHECK(firstFreeChannel({disabled}, second) == 1, "a disabled stream holds its channels");
    CHECK(firstFreeChannel({disabled}, mono) == 0, "unless it is the stream being replaced");

    std::vector<SavedStreamEntry> full;
    for (int i = 0; i < 16; ++i) {
        StreamRequest eight = receiveRequest("239.69.3." + std::to_string(i + 1));
        eight.channels = 8;
        eight.firstDeviceChannel = static_cast<uint16_t>(i * 8);
        full = *addStream(full, build(eight), nullptr);
    }
    CHECK(!firstFreeChannel(full, second).has_value(), "all 128 inputs taken: none free");
}

/// `entries` with another stream, at `rate`
std::vector<SavedStreamEntry> withStream(const std::vector<SavedStreamEntry>& entries, StreamRequest request,
                                         uint32_t rate) {
    request.firstDeviceChannel = firstFreeChannel(entries, request).value_or(0);
    PersistedStreamConfig config = build(request);
    config.sdp.sampleRate = rate;
    return addStream(entries, config, nullptr).value_or(entries);
}

void testAddingAtAnotherRateSilencesSavedStreams() {
    std::cout << "#515: a new 48 kHz stream takes the device from saved streams at another rate" << std::endl;
    CHECK(!startRate({}), "no streams, no rate");
    const auto high = withStream({}, receiveRequest(), 96000);
    CHECK(startRate(high) == 96000u, "the first stream's rate without one at 48 kHz");
    const auto both = withStream(high, sendRequest(), 48000);
    CHECK(startRate(both) == 48000u, "48 kHz wins, whatever the order");

    const std::string why = silencedByRate(high, both);
    CHECK(why.find("239.69.1.1 on 239.69.1.1:5004") != std::string::npos && why.find("96 kHz") != std::string::npos &&
              why.find("start at 48 kHz") != std::string::npos,
          "it names the stream and both rates, got: " << why);
    CHECK(silencedByRate({}, both).empty(), "nothing saved before: nothing to silence");
    CHECK(silencedByRate(both, withStream(both, sendRequest("239.69.1.9"), 48000)).empty(),
          "the 96 kHz stream is silent already");
    CHECK(silencedByRate(high, withStream(high, receiveRequest(), 48000)).empty(), "the stream itself is replaced");
    CHECK(silencedByRate(high, withStream(high, sendRequest(), 44100)).empty(), "the device stays at 96 kHz");

    auto off = high;
    off.front().config->enabled = false;
    CHECK(silencedByRate(off, withStream(off, sendRequest(), 48000)).empty(), "a disabled stream doesn't play anyway");
    const auto odd = withStream({}, receiveRequest(), 32000);
    CHECK(silencedByRate(odd, withStream(odd, sendRequest(), 48000)).empty(), "nor does one the device can't run at");
}

void testRateClash() {
    std::cout << "#580: a stream at another rate than the device's would be silent" << std::endl;
    const auto normal = withStream({}, receiveRequest(), 48000);
    CHECK(rateClash({}, 96000).empty(), "no streams, no clash");
    CHECK(rateClash(normal, 48000).empty(), "nor at the same rate");
    const std::string why = rateClash(withStream(normal, receiveRequest("239.69.1.9"), 96000), 96000);
    CHECK(why.find("it is 96 kHz") == 0 && why.find("run the device at 48 kHz") != std::string::npos, "got: " << why);
    CHECK(rateClash(withStream(normal, receiveRequest(), 96000), 96000).empty(), "the only stream is replaced");
}

void testClockSourceOf() {
    std::cout << "#515: clockSource is read from the file text as the driver reads it" << std::endl;
    const auto of = [](const std::string& value, const std::string& version = "1.0") {
        return clockSourceOf("{\"version\": \"" + version + "\", \"clockSource\": " + value + ", \"streams\": []}");
    };
    using Kind = ClockSourceSetting::Kind;
    CHECK(of("\"mac\"").kind == Kind::Mac && of("\"ptp\"").kind == Kind::Ptp, "mac and ptp");
    CHECK(of("\"239.69.1.1:5004\"").stream == "239.69.1.1:5004", "a stream");
    CHECK(of("\"MAC\"").kind == Kind::Automatic && of("1").kind == Kind::Automatic, "a value the driver ignores");
    CHECK(of("\"mac\", \"clockSource\": \"ptp\"").kind == Kind::Ptp, "the last one if it is there twice (#629)");
    CHECK(of("\"mac\"", "2.0").kind == Kind::Automatic, "a version the driver doesn't load");
    CHECK(clockSourceOf("").kind == Kind::Automatic && clockSourceOf("{\"streams\": []}").kind == Kind::Automatic, "none");
}

void testUnreadableEntriesAreKept() {
    std::cout << "Entries this version can't read are kept as written" << std::endl;
    const std::string file = R"({"version": "1.0", "streams": [
        {"enabled": true, "future": "field", "sdp": {"sessionName": "Odd", "port": "not a number",
         "connectionAddress": "239.69.9.9", "direction": "sendonly"}, "mapping": {}}
    ]})";
    const auto existing = StreamConfigManager::fromJSON(file);
    CHECK(existing && existing->size() == 1 && !(*existing)[0].config, "the entry is unreadable");
    if (!existing) return;
    CHECK(directionOf((*existing)[0]) == Direction::Send, "its direction is read from the raw entry");
    const auto entries = addStream(*existing, build(sendRequest()), nullptr);
    CHECK(entries && entries->size() == 2, "it stays");
    const std::string text = toFileText(*entries);
    CHECK(text.find("\"future\"") != std::string::npos && text.find("not a number") != std::string::npos,
          "it is written back unchanged");

    size_t removed = 0;
    const auto left = removeStreams(*entries, "239.69.9.9", &removed);
    CHECK(removed == 1 && left.size() == 1, "an unreadable entry can still be removed by group");
}

void testRemoveByGroup() {
    std::cout << "Removing a group removes every stream on it" << std::endl;
    auto entries = addStream({}, build(sendRequest("239.69.1.2")), nullptr);
    entries = addStream(*entries, build(receiveRequest("239.69.1.2")), nullptr);
    StreamRequest other = receiveRequest("239.69.1.1");
    other.firstDeviceChannel = 2;
    entries = addStream(*entries, build(other), nullptr);
    CHECK(entries && entries->size() == 3, "three streams are set up");
    if (!entries) return;
    size_t removed = 0;
    const auto left = removeStreams(*entries, "239.69.1.2", &removed);
    CHECK(removed == 2 && left.size() == 1, "both directions on the group go (removed " << removed << ")");
    removeStreams(left, "239.69.7.7", &removed);
    CHECK(removed == 0, "an unknown group removes nothing");
}

void testPtpFile() {
    std::cout << "ptp.json text is what the driver's PTP settings read" << std::endl;
    std::string error;
    const auto text = ptpFileText(std::nullopt, "en9", 3, true, &error);
    CHECK(text.has_value(), "text for a new file (" << error << ")");
    if (!text) return;
    CHECK(text->find("servo") == std::string::npos && text->find("dscp") == std::string::npos &&
              text->find("kernelSendTime") == std::string::npos && text->find("grandmaster") == std::string::npos,
          "with no optional settings");
    const auto settings = Ptp::Settings::parse(*text, &error);
    CHECK(error.empty(), "it parses: " << error);
    CHECK(settings.enabled && settings.networkInterface == "en9" && settings.domain == 3 && settings.unicastDelayRequests,
          "enabled on en9, domain 3, hybrid");
}

// #196: setup writes ptp.json anew, and must not lose the optional settings
void testPtpFileKeepsTheOptionalSettings() {
    std::cout << "A rewritten ptp.json keeps dscp, kernelSendTime, grandmaster and servo" << std::endl;
    std::string error;
    const std::string before = R"({"enabled": false, "interface": "en0", "domain": 1, "hybrid": true,
        "dscp": 10, "kernelSendTime": true, "grandmaster": true, "peerDelay": true,
        "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"],
        "servo": {"windowSeconds": 40.50, "lockThresholdNs": 1.5e5, "later": ["x"]}})";
    const auto text = ptpFileText(before, "en9", 3, false, &error);
    CHECK(text.has_value(), "rewritten (" << error << ")");
    if (!text) return;
    const auto settings = Ptp::Settings::parse(*text, &error);
    CHECK(error.empty() && settings.enabled && settings.networkInterface == "en9" && settings.domain == 3 &&
              !settings.unicastDelayRequests,
          "with the new interface, domain and mode (" << error << ")");
    CHECK(settings.servo.windowSeconds == 40.5 && settings.servo.lockThresholdNs == 150000.0,
          "and the old servo settings");
    CHECK(settings.dscp == 10 && settings.kernelSendTime, "and the old DSCP and send time settings");
    CHECK(settings.grandmaster, "and whether the Mac may be the grandmaster (#380)");
    CHECK(settings.peerDelay, "and peer-to-peer delay (#349)");
    CHECK(!ptpFileText(before, "en9", 3, true, &error) && error.find("peerDelay") != std::string::npos,
          "which hybrid mode can't be added to (" << error << ")");
    CHECK(settings.expectedGrandmasters.size() == 1, "and the only grandmaster to follow (#150)");
    CHECK(text->find("40.50") != std::string::npos && text->find("1.5e5") != std::string::npos &&
              text->find("later") != std::string::npos,
          "as they were written, with those the driver doesn't know: " << *text);
    CHECK(ptpFileText(*text, "en9", 3, false, &error) == text, "rewriting it again changes nothing");
    CHECK(ptpFileText("\xEF\xBB\xBF" + before, "en9", 3, false, &error) == text,
          "a byte order mark is skipped (#629): " << error);

    const struct {
        const char* existing;
        const char* reason;
    } refused[] = {
        {"", "not valid JSON"},
        {" \n", "not valid JSON"},
        {"not json", "not valid JSON"},
        {R"({"dscp": 64})", "\"dscp\" must be 0 to 63"},
        {R"({"kernelSendTime": 1})", "\"kernelSendTime\" must be true or false"},
        {R"({"servo": {"windowSeconds": 40, "holdoverLimitSeconds": 40}})", "must be below \"windowSeconds\""},
        {R"({"servo": {"windowSeconds": 64,}})", "not valid JSON"},
        {"[]", "not a JSON object"},
        {R"({"servo": {"windowSeconds": 1}})", "must be 32 to 128"},
        {R"({"servo": 5})", "must be an object"},
    };
    for (const auto& r : refused) {
        error.clear();
        CHECK(!ptpFileText(r.existing, "en9", 3, false, &error) && error.find(r.reason) != std::string::npos,
              "refused, nothing to write: " << r.existing << " (" << error << ")");
    }
}

// #590: setup --no-ptp without a stream turns PTP off, and only that
void testPtpFileOff() {
    std::cout << "PTP is turned off in ptp.json, and the other fields stay" << std::endl;
    std::string error;
    const std::string before = R"({"interface": "en0", "enabled": true, "domain": 5, "hybrid": true, "dscp": 10,
        "grandmaster": true, "later": "x", "servo": {"windowSeconds": 40.50}, "enabled": true})";
    const auto text = ptpFileTextOff(before, &error);
    CHECK(text.has_value(), "text for a file with PTP on (" << error << ")");
    if (!text) return;
    CHECK(text->find("\"enabled\"") == text->rfind("\"enabled\"") && text->find("40.50") != std::string::npos &&
              text->find("later") != std::string::npos,
          "a repeated \"enabled\" goes, and the rest is as written: " << *text);
    const auto off = Ptp::Settings::parse(*text, &error);
    CHECK(error.empty() && !off.enabled && off.networkInterface == "en0" && off.domain == 5 &&
              off.unicastDelayRequests && off.grandmaster,
          "the driver reads it as off, with the same settings (" << error << ")");
    CHECK(ptpFileTextOff(*text, &error) == text, "turning it off again changes nothing");
    // The driver refuses a list in a field it doesn't know, so only the text is checked
    const auto list = ptpFileTextOff(R"({"enabled": true, "later": ["x"]})", &error);
    CHECK(list && list->find("[\"x\"]") != std::string::npos, "a list stays too: " << list.value_or(error));
    for (const char* bad : {"", "not json", "[]"}) {
        error.clear();
        CHECK(!ptpFileTextOff(bad, &error) && error.rfind("not ", 0) == 0, "refused: " << bad << " (" << error << ")");
    }
}

// #27: setup --keep, for the Settings of AES67 Manager
void testPtpFileChange() {
    std::cout << "one setting of ptp.json changes, and each other one stays" << std::endl;
    const std::string before = R"({"enabled": true, "interface": "en0", "domain": 5, "hybrid": true, "dscp": 10,
        "kernelSendTime": true, "grandmaster": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"],
        "servo": {"windowSeconds": 40.50}, "later": "x"})";
    const auto old = JsonValue::parse(before);
    struct Case {
        PtpChange change;
        std::vector<std::pair<std::string, std::string>> changed;
    };
    const std::vector<Case> cases = {
        {{false, {}, {}, {}, {}}, {{"enabled", "false"}}},
        {{{}, "en7", {}, {}, {}}, {{"interface", "\"en7\""}}},
        {{{}, {}, 3, {}, {}}, {{"domain", "3"}}},
        {{{}, {}, {}, false, {}}, {{"hybrid", "false"}}},
        {{true, {}, {}, {}, false}, {{"grandmaster", "false"}}},
        {{true, "en7", 0, false, false},
         {{"interface", "\"en7\""}, {"domain", "0"}, {"hybrid", "false"}, {"grandmaster", "false"}}},
    };
    for (const auto& c : cases) {
        std::string error;
        const auto text = ptpFileTextWith(before, c.change, &error);
        const auto now = text ? JsonValue::parse(*text) : std::nullopt;
        CHECK(now && now->asObject()->size() == old->asObject()->size(), "written, with as many fields: " << error);
        if (!now) continue;
        for (const auto& member : *old->asObject()) {
            std::string expected = member.value.dump(0);
            for (const auto& [key, value] : c.changed) {
                if (key == member.key) expected = value;
            }
            const JsonValue* const field = now->find(member.key);
            CHECK(field && field->dump(0) == expected, member.key << " is " << expected << " in " << *text);
        }
    }
    std::string error;
    const auto fresh = ptpFileTextWith(std::nullopt, {false, "en7", {}, {}, {}}, &error);
    CHECK(fresh && !Ptp::Settings::parse(*fresh, &error).enabled && error.empty() &&
              fresh->find("\"en7\"") != std::string::npos,
          "a new file, with PTP off, keeps the interface");
    error.clear();
    CHECK(!ptpFileTextWith(R"({"enabled": true, "interface": "en0", "peerDelay": true})", {{}, {}, {}, true, {}}, &error) &&
              !error.empty(),
          "what the driver refuses isn't written: " << error);
    for (const char* bad : {"", "not json", "[]"}) {
        CHECK(!ptpFileTextWith(bad, {false, {}, {}, {}, {}}, &error), "refused: " << bad);
    }
}

void testLatencyText() {
    std::cout << "a new receive latency leaves the streams and the other settings of streams.json" << std::endl;
    const std::string before = R"({"version": "1.0", "latencyMs": 8, "rtcp": true, "clockSource": "auto", "deviceName": "Desk",
        "other": {"a": [1]}, "streams": [{"sdp": {"sessionID": 18446744073709551615}, "later": 1.50}, 7]})";
    const auto entries = StreamConfigManager::fromJSON(before);
    const std::string text = toFileText(entries.value_or(std::vector<SavedStreamEntry>{}), before, {4.5, false});
    const auto old = JsonValue::parse(before);
    const auto now = JsonValue::parse(text);
    CHECK(now && now->asObject()->size() == old->asObject()->size(), "as many fields: " << text);
    if (!now) return;
    for (const auto& member : *old->asObject()) {
        const std::string expected = member.key == "latencyMs" ? "4.5" : member.value.dump(0);
        const JsonValue* const field = now->find(member.key);
        CHECK(field && field->dump(0) == expected, member.key << " is " << expected << " in " << text);
    }
    CHECK(toFileText({}, "", {4, false}).find("\"latencyMs\": 4,") != std::string::npos, "a new file has it too");
}

void testClockSourceText() {
    std::cout << "\"clockSource\" goes back to \"auto\", and every other setting and stream stays" << std::endl;
    const std::string before = R"({"version": "1.0", "clockSource": "239.1.1.1:5004", "latencyMs": 4.5, "rtcp": true,
        "other": {"a": [1]}, "streams": [{"sdp": {"sessionID": 18446744073709551615}, "later": 1.50}, 7]})";
    const auto entries = StreamConfigManager::fromJSON(before);
    CHECK(!clockSourceOf(before).usesPtp(), "it keeps PTP off");
    const std::string text = toFileText(entries.value_or(std::vector<SavedStreamEntry>{}), before, {std::nullopt, true});
    CHECK(clockSourceOf(text).kind == ClockSourceSetting::Kind::Automatic, "and doesn't now: " << text);
    const auto old = JsonValue::parse(before);
    const auto now = JsonValue::parse(text);
    CHECK(now && now->asObject()->size() == old->asObject()->size(), "as many fields: " << text);
    if (!now) return;
    for (const auto& member : *old->asObject()) {
        const std::string expected = member.key == "clockSource" ? "\"auto\"" : member.value.dump(0);
        const JsonValue* const field = now->find(member.key);
        CHECK(field && field->dump(0) == expected, member.key << " is " << expected << " in " << text);
    }
}

// #591: --ptp-grandmaster and --no-ptp-grandmaster change one setting
void testPtpFileGrandmaster() {
    std::cout << "Turning the grandmaster on or off keeps the other fields of ptp.json" << std::endl;
    std::string error;
    const auto fresh = ptpFileTextGrandmaster(std::nullopt, "en9", std::nullopt, false, true, &error);
    CHECK(fresh.has_value(), "text for a new file (" << error << ")");
    if (!fresh) return;
    auto settings = Ptp::Settings::parse(*fresh, &error);
    CHECK(error.empty() && settings.enabled && settings.grandmaster && settings.networkInterface == "en9" &&
              settings.domain == 0 && !settings.unicastDelayRequests,
          "PTP on en9, domain 0, with the grandmaster on (" << error << ")");

    const std::string before = R"({"enabled": false, "interface": "en0", "domain": 5, "hybrid": true, "dscp": 10,
        "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"], "later": 7, "servo": {"windowSeconds": 40.50}})";
    const auto on = ptpFileTextGrandmaster(before, "en9", std::nullopt, false, true, &error);
    CHECK(on.has_value(), "text for a file with settings (" << error << ")");
    if (!on) return;
    settings = Ptp::Settings::parse(*on, &error);
    CHECK(error.empty() && settings.enabled && settings.grandmaster && settings.networkInterface == "en9" &&
              settings.domain == 5 && settings.unicastDelayRequests && settings.dscp == 10 &&
              settings.expectedGrandmasters.size() == 1 && settings.servo.windowSeconds == 40.5,
          "the driver reads the same settings, with the grandmaster on (" << error << ")");
    CHECK(on->find("\"later\": 7") != std::string::npos, "a field this version doesn't know stays: " << *on);

    // A later setup without the option
    const auto later = ptpFileText(on, "en9", 5, true, &error);
    CHECK(later && Ptp::Settings::parse(*later).grandmaster, "a later setup leaves it on (" << error << ")");

    // setup without the option writes the members in another order
    const auto first = ptpFileTextGrandmaster(ptpFileText(std::nullopt, "en9", 0, false, &error), "en9", std::nullopt,
                                              false, true, &error);
    const auto again = first ? ptpFileText(first, "en9", 0, false, &error) : std::nullopt;
    CHECK(first && again && first != again && isSamePtpFile(first, *again), "the same settings need no restart");
    CHECK(!isSamePtpFile(first, *ptpFileText(first, "en9", 1, false, &error)), "another domain does");
    CHECK(!isSamePtpFile(std::nullopt, *again) && !isSamePtpFile("{", *again), "no file or a damaged one isn't the same");

    const auto off = ptpFileTextGrandmaster(on, "en9", 3, false, false, &error);
    CHECK(off.has_value(), "text to turn it off (" << error << ")");
    if (!off) return;
    settings = Ptp::Settings::parse(*off, &error);
    CHECK(error.empty() && settings.enabled && !settings.grandmaster && settings.domain == 3 &&
              settings.unicastDelayRequests && settings.dscp == 10,
          "off again, on the domain that was given (" << error << ")");
    CHECK(off->find("\"grandmaster\"") == off->rfind("\"grandmaster\""), "and named once: " << *off);

    for (const char* bad : {"", "[]", R"({"dscp": 64})", R"({"peerDelay": true, "hybrid": true})"}) {
        error.clear();
        CHECK(!ptpFileTextGrandmaster(bad, "en9", std::nullopt, false, true, &error) && !error.empty(),
              "refused: " << bad << " (" << error << ")");
    }
}

// #590: setup --receive on the group of a stream added as announced made it silent
void testReplacedReceiveFormat() {
    std::cout << "A receive stream with another format is noticed before it is replaced" << std::endl;
    const PersistedStreamConfig wanted = build(receiveRequest());
    const auto replaced = [&wanted](const PersistedStreamConfig& saved) {
        const std::vector<SavedStreamEntry> existing{SavedStreamEntry{saved, {}}};
        return replacedReceiveFormat(existing, wanted);
    };
    CHECK(replacedReceiveFormat({}, wanted).empty(), "nothing is saved");
    PersistedStreamConfig saved = build(receiveRequest());
    saved.sdp.sessionName = "Desk";
    saved.sdp.sourceAddress = "192.0.2.5";
    CHECK(replaced(saved).empty(), "the same format: " << replaced(saved));

    PersistedStreamConfig announced = saved;
    announced.sdp.numChannels = 8;
    announced.sdp.payloadType = 98;
    const std::string text = replaced(announced);
    CHECK(text == "239.69.1.1:5004 has the receive stream Desk (8 ch, L24, 48 kHz, 1 ms packets, payload type 98), "
                  "and the new one is 2 ch, L24, 48 kHz, 1 ms packets, payload type 97",
          "both formats are named: " << text);

    PersistedStreamConfig other = saved;
    other.sdp.payloadType = 98;
    CHECK(!replaced(other).empty(), "another payload type");
    other = saved;
    other.sdp.encoding = "L16";
    CHECK(!replaced(other).empty(), "another encoding");
    other = saved;
    other.sdp.sampleRate = 96000;
    CHECK(!replaced(other).empty(), "another rate");
    other = saved;
    other.sdp.ptime = 0.125;
    CHECK(!replaced(other).empty(), "another packet time");
    other = announced;
    other.enabled = false;
    CHECK(!replaced(other).empty(), "a disabled stream counts too");

    other = announced;
    other.sdp.port = 5006;
    CHECK(replaced(other).empty(), "another port isn't replaced");
    other = announced;
    other.sdp.connectionAddress = "239.69.1.9";
    CHECK(replaced(other).empty(), "nor another group");
    other = announced;
    other.sdp.direction = "sendonly";
    CHECK(replaced(other).empty(), "nor a send stream");
}

}  // namespace

void testHasEnabledSend() {
    const SavedStreamEntry send{build(sendRequest()), {}};
    const SavedStreamEntry receive{build(receiveRequest()), {}};
    SavedStreamEntry disabledSend{build(sendRequest("239.69.1.3")), {}};
    disabledSend.config->enabled = false;
    const SavedStreamEntry unreadable{std::nullopt, {}};

    CHECK(!hasEnabledSend({}), "no streams: no IO needed");
    CHECK(!hasEnabledSend({receive}), "receive streams run only while an app uses the device");
    CHECK(!hasEnabledSend({disabledSend, unreadable}), "the driver runs neither a disabled nor an unreadable send");
    CHECK(hasEnabledSend({receive, send}), "an enabled send stream needs IO kept running");
}

// #171: a send stream wider than 8 channels is written as 8-channel parts
StreamRequest deskRequest(uint16_t channels) {
    StreamRequest request = sendRequest("239.69.1.2");
    request.name = "Desk";
    request.channels = channels;
    request.port = 5006;
    return request;
}

/// The readable send entries of `entries`, as the driver reads them back
std::vector<PersistedStreamConfig> sends(const std::vector<SavedStreamEntry>& entries) {
    std::vector<PersistedStreamConfig> result;
    for (const auto& entry : reread(entries)) {
        if (entry.config && directionOf(entry) == Direction::Send) result.push_back(*entry.config);
    }
    return result;
}

bool isPart(const PersistedStreamConfig& c, const std::string& name, const std::string& group, uint16_t channels,
            uint16_t deviceStart) {
    return c.sdp.sessionName == name && c.sdp.connectionAddress == group && c.sdp.port == 5006 &&
           c.sdp.numChannels == channels && c.mapping.deviceChannelStart == deviceStart &&
           c.mapping.deviceChannelCount == channels && c.sdp.direction == "sendonly";
}

void testWideSendIsSplitIntoParts() {
    std::cout << "#171: a send stream over 8 channels is written as 8-channel parts" << std::endl;
    std::string error;
    const auto sixteen = addSendStream({}, deskRequest(16), kAddress, &error);
    CHECK(sixteen.has_value(), "16 channels are added: " << error);
    const auto two = sends(sixteen.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(two.size() == 2 && isPart(two[0], "Desk 1-8", "239.69.1.2", 8, 0) &&
              isPart(two[1], "Desk 9-16", "239.69.1.3", 8, 8),
          "16 channels are Desk 1-8 on .2, outputs 1-8, and Desk 9-16 on .3, outputs 9-16, both on port 5006");

    const auto twelve = addSendStream({}, deskRequest(12), kAddress, &error);
    const auto parts = sends(twelve.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(parts.size() == 2 && isPart(parts[0], "Desk 1-8", "239.69.1.2", 8, 0) &&
              isPart(parts[1], "Desk 9-12", "239.69.1.3", 4, 8),
          "12 channels are Desk 1-8 and Desk 9-12");
    CHECK(two.size() == 2 && (two[1].sdp.sessionID == two[0].sdp.sessionID + 1u || two[1].sdp.sessionID == 1u),
          "the second part's session ID follows the first's");

    const auto nine = sends(addSendStream({}, deskRequest(9), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(nine.size() == 2 && isPart(nine[0], "Desk 1-8", "239.69.1.2", 8, 0) &&
              isPart(nine[1], "Desk 9", "239.69.1.3", 1, 8),
          "9 channels are Desk 1-8 and Desk 9");

    const auto eight = addSendStream({}, deskRequest(8), kAddress, &error);
    const auto one = sends(eight.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(one.size() == 1 && isPart(one[0], "Desk", "239.69.1.2", 8, 0), "8 channels are one stream named Desk");

    StreamRequest offset = deskRequest(10);
    offset.firstDeviceChannel = 4;
    const auto shifted = sends(addSendStream({}, offset, kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(shifted.size() == 2 && isPart(shifted[0], "Desk 1-8", "239.69.1.2", 8, 4) &&
              isPart(shifted[1], "Desk 9-10", "239.69.1.3", 2, 12),
          "parts follow on from the first device channel");
}

void testSplitPastTheAddressRangeIsRefused() {
    std::cout << "#171: parts that would need an address past .255 are refused, and nothing is added" << std::endl;
    const auto existing = addStream({}, build(sendRequest("239.69.1.40")), nullptr);
    StreamRequest request = deskRequest(16);
    request.group = "239.69.1.255";
    std::string error;
    CHECK(!sendParts(request, &error) && error.find("go past 239.69.1.255") != std::string::npos,
          "16 channels from .255 need .256 (got '" << error << "')");
    error.clear();
    CHECK(!addSendStream(existing.value_or(std::vector<SavedStreamEntry>{}), request, kAddress, &error) &&
              error.find("go past") != std::string::npos,
          "addSendStream refuses it (got '" << error << "')");
    request.group = "239.69.1.254";
    CHECK(sendParts(request, &error).has_value(), "16 channels from .254 end on .255");
    request.channels = 17;
    CHECK(!sendParts(request, &error), "17 channels from .254 would need .256");
}

void testReAddingASplitStreamReplacesItsParts() {
    std::cout << "#171: adding a split stream again replaces all its parts" << std::endl;
    std::string error;
    StreamRequest other = sendRequest("239.69.1.40");
    other.firstDeviceChannel = 100;
    auto entries = addStream({}, build(other), nullptr);
    entries = addStream(entries.value_or(std::vector<SavedStreamEntry>{}), build(receiveRequest("239.69.1.3")), nullptr);
    entries = addSendStream(entries.value_or(std::vector<SavedStreamEntry>{}), deskRequest(24), kAddress, &error);
    CHECK(entries && entries->size() == 5, "24 channels add three parts beside two other streams: " << error);

    entries = addSendStream(entries.value_or(std::vector<SavedStreamEntry>{}), deskRequest(12), kAddress, &error);
    auto now = sends(entries.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(entries && entries->size() == 4 && now.size() == 3 && isPart(now[1], "Desk 1-8", "239.69.1.2", 8, 0) &&
              isPart(now[2], "Desk 9-12", "239.69.1.3", 4, 8),
          "12 channels again leave Desk 1-8 and Desk 9-12, and the third part is gone");

    entries = addSendStream(entries.value_or(std::vector<SavedStreamEntry>{}), deskRequest(9), kAddress, &error);
    now = sends(entries.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(entries && entries->size() == 4 && now.size() == 3 && isPart(now[2], "Desk 9", "239.69.1.3", 1, 8),
          "9 channels again replace Desk 9-12 with Desk 9");

    entries = addSendStream(entries.value_or(std::vector<SavedStreamEntry>{}), deskRequest(2), kAddress, &error);
    now = sends(entries.value_or(std::vector<SavedStreamEntry>{}));
    CHECK(entries && entries->size() == 3 && now.size() == 2 && isPart(now[1], "Desk", "239.69.1.2", 2, 0),
          "2 channels again replace both parts with one stream");
    CHECK(now.size() == 2 && now[0].sdp.connectionAddress == "239.69.1.40", "the other send stream is kept");
    CHECK(entries && entries->size() == 3 && directionOf((*entries)[0]) == Direction::Send &&
              directionOf((*entries)[1]) == Direction::Receive,
          "the receive stream on .3 is kept");
}

// #517: as testStreamAlreadyOnDisabledChannelsStays(), for the parts that
// addSendStream() replaces
void testSplitAlreadyOnDisabledChannelsStays() {
    std::cout << "#517: a split stream already on a disabled one's channels can be added again" << std::endl;
    StreamRequest parked = sendRequest("239.69.1.40");
    parked.name = "Parked";
    parked.firstDeviceChannel = 8;  // outputs 9-10, in the second part
    SavedStreamEntry disabled{build(parked), {}};
    disabled.config->enabled = false;

    std::string error;
    CHECK(!addSendStream({disabled}, deskRequest(16), kAddress, &error) &&
              error.find("disabled stream Parked") != std::string::npos,
          "a new split stream is refused (got '" << error << "')");

    auto file = addSendStream({}, deskRequest(16), kAddress, &error).value_or(std::vector<SavedStreamEntry>{});
    file.push_back(disabled);
    const auto again = addSendStream(file, deskRequest(16), kAddress, &error);
    CHECK(again && again->size() == 3, "both parts are replaced where they are: " << error);

    StreamRequest moved = deskRequest(16);
    moved.firstDeviceChannel = 16;
    file = addSendStream({}, moved, kAddress, &error).value_or(std::vector<SavedStreamEntry>{});
    file.push_back(disabled);
    CHECK(!addSendStream(file, deskRequest(16), kAddress, &error) &&
              error.find("disabled stream Parked") != std::string::npos,
          "a split stream that moves there is refused (got '" << error << "')");
}

void testSplitNeverTakesAnotherStreamsAddress() {
    std::cout << "#171: a later part never replaces another stream on its address and port" << std::endl;
    const auto refused = [](const std::vector<SavedStreamEntry>& existing, const std::string& expected) {
        std::string error;
        const auto added = addSendStream(existing, deskRequest(16), kAddress, &error);
        CHECK(!added && error.find(expected) != std::string::npos,
              "refused: " << expected << " (got '" << error << "')");
    };
    StreamRequest monitor = sendRequest("239.69.1.3");
    monitor.name = "Monitor";
    monitor.port = 5006;
    monitor.firstDeviceChannel = 100;
    const auto withMonitor = addStream({}, build(monitor), nullptr).value_or(std::vector<SavedStreamEntry>{});
    refused(withMonitor, "239.69.1.3:5006 has the send stream Monitor");

    StreamRequest listen = receiveRequest("239.69.1.3");
    listen.port = 5006;
    refused(addStream({}, build(listen), nullptr).value_or(std::vector<SavedStreamEntry>{}),
            "239.69.1.3:5006 has the receive stream 239.69.1.3");

    StreamRequest sameName = monitor;
    sameName.name = "Desk";
    const auto withDesk = addStream({}, build(sameName), nullptr).value_or(std::vector<SavedStreamEntry>{});
    refused(withDesk, "has the send stream Desk");
    StreamRequest escape = monitor;
    escape.name = "Evil\x1b[2J";
    refused(addStream({}, build(escape), nullptr).value_or(std::vector<SavedStreamEntry>{}),
            "has the send stream Evil?[2J");
    std::string error;
    const auto narrow = sends(addSendStream(withDesk, deskRequest(2), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(narrow.size() == 2 && narrow[0].sdp.connectionAddress == "239.69.1.3",
          "an unsplit stream of the same name on the next address isn't a part: adding 2 channels keeps it");

    monitor.port = 5004;
    const auto otherPort = addStream({}, build(monitor), nullptr).value_or(std::vector<SavedStreamEntry>{});
    CHECK(addSendStream(otherPort, deskRequest(16), kAddress, &error).has_value(),
          "a stream on the same address but another port is left alone: " << error);

    StreamRequest old = deskRequest(2);
    old.name = "Old";
    const auto onFirst = addStream({}, build(old), nullptr).value_or(std::vector<SavedStreamEntry>{});
    const auto replaced = sends(addSendStream(onFirst, deskRequest(16), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(replaced.size() == 2 && replaced[0].sdp.sessionName == "Desk 1-8",
          "a stream on the group that was given is replaced, as for an unsplit stream");
}

void testRemoveSplitTakesEveryPart() {
    std::cout << "#316: removing a split stream by its group removes every part" << std::endl;
    std::string error;
    auto entries = addSendStream({}, deskRequest(16), kAddress, &error);
    CHECK(entries && entries->size() == 2, "16 channels are two parts: " << error);
    if (!entries) return;
    StreamRequest unrelated = sendRequest("239.69.1.9");
    unrelated.firstDeviceChannel = 16;  // past the 16 channels of Desk
    entries = addStream(*entries, build(unrelated), nullptr);
    CHECK(entries && entries->size() == 3, "an unrelated stream is added too");
    if (!entries) return;
    size_t removed = 0;
    const auto left = removeStreams(*entries, "239.69.1.2", &removed);
    CHECK(removed == 2 && left.size() == 1 && left[0].config && left[0].config->sdp.connectionAddress == "239.69.1.9",
          "both parts go and the unrelated stream stays (removed " << removed << ", left " << left.size() << ")");

    // An entry this version can't read is kept, and must not crash the part check
    const auto odd = StreamConfigManager::fromJSON(R"({"version": "1.0", "streams": [
        {"enabled": true, "sdp": {"sessionName": "Odd", "port": "not a number",
         "connectionAddress": "239.69.1.3", "direction": "sendonly"}, "mapping": {}}
    ]})");
    CHECK(odd && odd->size() == 1 && !(*odd)[0].config, "the unreadable entry is read");
    if (!odd || odd->size() != 1) return;
    std::vector<SavedStreamEntry> withOdd = *entries;
    withOdd.push_back((*odd)[0]);
    size_t removedWithOdd = 0;
    const auto kept = removeStreams(withOdd, "239.69.1.2", &removedWithOdd);
    CHECK(removedWithOdd == 2 && kept.size() == 2 && !kept.back().config,
          "with an unreadable entry on the next group, the parts still go and it is kept (removed "
              << removedWithOdd << ", kept " << kept.size() << ")");
}

void testRemoveSplitFoundFromAnyPart() {
    std::cout << "#316: a split is found past another send on its group, and from any of its parts" << std::endl;
    std::string error;
    // Another send on the first part's group, on another port, comes first
    StreamRequest other = sendRequest("239.69.1.2");
    other.name = "Other";
    other.firstDeviceChannel = 40;  // clear of Desk's channels
    auto entries = addStream({}, build(other), nullptr);
    CHECK(entries && entries->size() == 1, "the other send is added first");
    if (!entries) return;
    entries = addSendStream(*entries, deskRequest(16), kAddress, &error);
    CHECK(entries && entries->size() == 3, "the split is added after it: " << error);
    if (!entries) return;
    size_t removed = 0;
    const auto left = removeStreams(*entries, "239.69.1.2", &removed);
    CHECK(removed == 3 && left.empty(),
          "removing by the first part's group takes the split whole (removed " << removed << ", left " << left.size() << ")");

    // Removing by a later part's group takes the whole split too
    StreamRequest unrelated = sendRequest("239.69.1.9");
    unrelated.firstDeviceChannel = 16;
    entries = addSendStream({}, deskRequest(16), kAddress, &error);
    if (!entries) return;
    entries = addStream(*entries, build(unrelated), nullptr);
    if (!entries) return;
    const auto byLater = removeStreams(*entries, "239.69.1.3", &removed);
    CHECK(removed == 2 && byLater.size() == 1 && byLater[0].config &&
              byLater[0].config->sdp.connectionAddress == "239.69.1.9",
          "removing by the second part's group takes both parts (removed " << removed << ", left " << byLater.size() << ")");
}

/// One entry this version can't read ("numChannels" is text), with `sdp`'s
/// fields (JSON members) besides; nullopt if the text doesn't give one
std::optional<SavedStreamEntry> unreadableSend(const std::string& sdp) {
    const auto entries = StreamConfigManager::fromJSON(
        R"({"version": "1.0", "streams": [{"enabled": true, "sdp": {"direction": "sendonly", "numChannels": "eight", )" +
        sdp + R"(}, "mapping": {}}]})");
    if (!entries || entries->size() != 1 || (*entries)[0].config) return std::nullopt;
    return (*entries)[0];
}

/// `entries` with a send stream on 239.69.1.9 that isn't part of anything
std::vector<SavedStreamEntry> withUnrelated(const std::vector<SavedStreamEntry>& entries) {
    StreamRequest unrelated = sendRequest("239.69.1.9");
    unrelated.firstDeviceChannel = 100;
    return addStream(entries, build(unrelated), nullptr).value_or(std::vector<SavedStreamEntry>{});
}

void testRemoveNineChannelSplit() {
    std::cout << "#316: a 9-channel split (8 and 1) is removed whole from either part" << std::endl;
    std::string error;
    const auto entries = withUnrelated(addSendStream({}, deskRequest(9), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(entries.size() == 3, "Desk 1-8, Desk 9 and an unrelated stream: " << error);
    for (const std::string group : {"239.69.1.2", "239.69.1.3"}) {
        size_t removed = 0;
        const auto left = removeStreams(entries, group, &removed);
        CHECK(removed == 2 && left.size() == 1 && left[0].config && left[0].config->sdp.connectionAddress == "239.69.1.9",
              "removing " << group << " takes both parts and leaves the unrelated stream (removed " << removed << ")");
    }
}

void testRemoveThreeAndMorePartSplits() {
    std::cout << "#316: a split of three or more parts is removed whole from any part" << std::endl;
    std::string error;
    const auto three = withUnrelated(addSendStream({}, deskRequest(24), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(three.size() == 4, "24 channels are three parts: " << error);
    for (const std::string group : {"239.69.1.2", "239.69.1.3", "239.69.1.4"}) {
        size_t removed = 0;
        const auto left = removeStreams(three, group, &removed);
        CHECK(removed == 3 && left.size() == 1, "removing " << group << " takes all three parts (removed " << removed << ")");
    }
    const auto five = addSendStream({}, deskRequest(36), kAddress, &error).value_or(std::vector<SavedStreamEntry>{});
    const auto parts = sends(five);
    CHECK(parts.size() == 5 && isPart(parts[4], "Desk 33-36", "239.69.1.6", 4, 32), "36 channels are five parts");
    bool follows = parts.size() == 5;
    for (size_t i = 1; follows && i < parts.size(); ++i) {
        const uint32_t expected = parts[0].sdp.sessionID + static_cast<uint32_t>(i);
        follows = parts[i].sdp.sessionID == (expected >= parts[0].sdp.sessionID ? expected : expected + 1u);
    }
    CHECK(follows, "each part's session ID is the first's plus its number, past the second part too");
    size_t removed = 0;
    removeStreams(five, "239.69.1.5", &removed);
    CHECK(removed == 5, "removing the fourth part's group takes all five (removed " << removed << ")");
}

void testNamedLikeASplitIsNotOne() {
    std::cout << "#316: streams only named like parts of a split are separate" << std::endl;
    StreamRequest first = deskRequest(8);
    first.name = "Bus 1-8";
    StreamRequest second = deskRequest(8);
    second.group = "239.69.1.3";
    second.name = "Bus 9-16";
    second.firstDeviceChannel = 8;
    // Session IDs that don't follow on, as two streams set up by hand have
    const auto pair = [&](uint32_t secondOffset) {
        PersistedStreamConfig a = build(first);
        PersistedStreamConfig b = build(second);
        a.sdp.sessionID = 1000;
        b.sdp.sessionID = 1000 + secondOffset;
        auto both = addStream({}, a, nullptr).value_or(std::vector<SavedStreamEntry>{});
        return addStream(both, b, nullptr).value_or(std::vector<SavedStreamEntry>{});
    };
    const auto entries = reread(pair(7));
    CHECK(entries.size() == 2, "Bus 1-8 on .2 and Bus 9-16 on .3, same port");
    for (const std::string group : {"239.69.1.2", "239.69.1.3"}) {
        size_t removed = 0;
        const auto left = removeStreams(entries, group, &removed);
        CHECK(removed == 1 && left.size() == 1, "removing " << group << " takes only its own entry (removed " << removed << ")");
    }
    StreamRequest bus = deskRequest(16);
    bus.name = "Bus";
    std::string error;
    CHECK(!addSendStream(entries, bus, kAddress, &error) && error.find("has the send stream Bus 9-16") != std::string::npos,
          "adding Bus as 16 channels doesn't take Bus 9-16 as its part (got '" << error << "')");

    // Session IDs that follow on are what make them one split
    const auto linked = reread(pair(1));
    size_t removed = 0;
    removeStreams(linked, "239.69.1.2", &removed);
    CHECK(removed == 2, "with session IDs that follow on they are one split (removed " << removed << ")");
}

void testRemoveSplitWithoutItsFirstPart() {
    std::cout << "#316: a split whose first part is missing or can't be read is still removed whole" << std::endl;
    std::string error;
    const auto three = withUnrelated(addSendStream({}, deskRequest(24), kAddress, &error).value_or(std::vector<SavedStreamEntry>{}));
    CHECK(three.size() == 4 && three[0].config, "three parts and an unrelated stream: " << error);
    if (three.size() != 4 || !three[0].config) return;

    const std::vector<SavedStreamEntry> missing(three.begin() + 1, three.end());
    size_t removed = 0;
    auto left = removeStreams(missing, "239.69.1.4", &removed);
    CHECK(removed == 2 && left.size() == 1, "without the first part, removing the third takes the second (removed " << removed << ")");

    const auto odd = unreadableSend(R"("sessionName": "Desk 1-8", "connectionAddress": "239.69.1.2", "port": 5006, "sessionID": )" +
                                    std::to_string(three[0].config->sdp.sessionID));
    CHECK(odd.has_value(), "an unreadable first part is built");
    if (!odd) return;
    std::vector<SavedStreamEntry> withOdd = missing;
    withOdd.insert(withOdd.begin(), *odd);
    left = removeStreams(withOdd, "239.69.1.3", &removed);
    CHECK(removed == 3 && left.size() == 1 && left[0].config && left[0].config->sdp.connectionAddress == "239.69.1.9",
          "an unreadable first part goes with the part removed (removed " << removed << ")");

    const auto garbled = unreadableSend(R"("sessionName": "Desk 1-8", "connectionAddress": "239.69.1.2", "port": "x")");
    CHECK(garbled.has_value(), "a first part without a readable port is built");
    if (!garbled) return;
    withOdd[0] = *garbled;
    left = removeStreams(withOdd, "239.69.1.3", &removed);
    CHECK(removed == 2 && left.size() == 2 && !left[0].config,
          "a first part that can't be linked is kept; the readable parts still go (removed " << removed << ")");

    // add replaces an unreadable first part it can link, as remove takes it
    withOdd[0] = *odd;
    const auto readded = addSendStream(withOdd, deskRequest(16), kAddress, &error);
    CHECK(readded && readded->size() == 3 && sends(*readded).size() == 3,
          "adding Desk again replaces all three old parts, the unreadable one too: " << error);
}

void testSplitRefusesAnUnreadableEntry() {
    std::cout << "#316: a later part's group holding an entry that can't be read is refused" << std::endl;
    const auto odd = unreadableSend(R"("sessionName": "Odd", "connectionAddress": "239.69.1.3", "port": 5006)");
    CHECK(odd.has_value(), "the unreadable entry is built");
    if (!odd) return;
    std::string error;
    CHECK(!addSendStream({*odd}, deskRequest(16), kAddress, &error) &&
              error.find("239.69.1.3:5006 has an entry that can't be read") != std::string::npos,
          "refused (got '" << error << "')");
}

void testRangeNamedStreamIsNotAPart() {
    std::cout << "#316: a stream named with a range that no split uses is not a part" << std::endl;
    StreamRequest desk = deskRequest(3);
    desk.group = "239.69.1.3";
    desk.name = "Desk 3-5";
    desk.firstDeviceChannel = 100;
    const auto existing = addStream({}, build(desk), nullptr).value_or(std::vector<SavedStreamEntry>{});
    std::string error;
    CHECK(!addSendStream(existing, deskRequest(16), kAddress, &error) &&
              error.find("has the send stream Desk 3-5") != std::string::npos,
          "Desk 3-5 on the next group isn't replaced as a part of Desk (got '" << error << "')");
    const auto narrow = addSendStream(existing, deskRequest(2), kAddress, &error);
    CHECK(narrow && narrow->size() == 2, "adding Desk as 2 channels keeps it: " << error);
}

// A stream as a Dante or RAVENNA device announces it over SAP
SDPSession announcedSession() {
    const auto sdp = SDPParser::parseString(
        "v=0\r\n"
        "o=- 99 3 IN IP4 10.46.70.20\r\n"
        "s=Stage Box 1-8\r\n"
        "c=IN IP4 239.69.12.1/32\r\n"
        "t=0 0\r\n"
        "m=audio 5010 RTP/AVP 98\r\n"
        "a=rtpmap:98 L24/96000/4\r\n"
        "a=ptime:0.250\r\n"
        "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0\r\n"
        "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-AB-CD-EF:0\r\n"
        "a=mediaclk:direct=1234\r\n"
        "a=sendonly\r\n");
    return sdp.value_or(SDPSession{});
}

void testAnnouncedReceive() {
    std::cout << "#376: a receive stream added from an announcement keeps what was announced" << std::endl;
    const SDPSession announced = announcedSession();
    CHECK(announced.sessionName == "Stage Box 1-8", "the test SDP parses");
    std::string error;
    const auto config = buildAnnouncedReceive(announced, "en10", 4, &error);
    CHECK(config.has_value(), "it is built: " << error);
    if (!config) return;
    const SDPSession& sdp = config->sdp;
    CHECK(sdp.direction == "recvonly", "the driver receives it, though the sender announced sendonly");
    CHECK(sdp.connectionAddress == "239.69.12.1" && sdp.port == 5010 && sdp.payloadType == 98,
          "its address, port and payload type");
    CHECK(sdp.encoding == "L24" && sdp.sampleRate == 96000 && sdp.numChannels == 4 && sdp.ptime == 0.25,
          "its format");
    CHECK(sdp.ptpMasterMAC == "00-1D-C1-FF-FE-12-34-56" && sdp.otherRefClocks.size() == 1 &&
              sdp.mediaClockType == "direct=1234",
          "its clock references and media clock");
    CHECK(config->networkInterface == "en10" && config->mapping.deviceChannelStart == 4 &&
              config->mapping.deviceChannelCount == 4,
          "on inputs 5-8 of en10");

    const auto reloaded = reread({{*config, StreamConfigManager::configToJSON(*config)}});
    CHECK(reloaded.size() == 1 && reloaded[0].config && reloaded[0].config->sdp.otherRefClocks == sdp.otherRefClocks,
          "the second grandmaster survives streams.json");
}

void testAnnouncedReceiveRefusals() {
    std::cout << "#376: announcements the driver can't receive are refused" << std::endl;
    std::string error;
    SDPSession unicast = announcedSession();
    unicast.connectionAddress = "10.46.70.20";
    CHECK(!buildAnnouncedReceive(unicast, "en10", 0, &error) && error.find("not IPv4 multicast") != std::string::npos,
          "a unicast stream, got: " << error);

    CHECK(!buildAnnouncedReceive(announcedSession(), "en10", 125, &error) &&
              error.find("don't fit") != std::string::npos,
          "channels past the device's 128 inputs, got: " << error);
    CHECK(!buildAnnouncedReceive(announcedSession(), "", 0, &error), "no interface");

    SDPSession am824 = announcedSession();
    am824.encoding = "AM824";
    CHECK(!buildAnnouncedReceive(am824, "en10", 0, &error) && error.find("can't receive") != std::string::npos,
          "an encoding the driver doesn't decode, got: " << error);
    SDPSession wide = announcedSession();
    wide.numChannels = 64;
    wide.ptime = 1;
    CHECK(!buildAnnouncedReceive(wide, "en10", 0, &error), "packets bigger than the receiver takes");

    SDPSession escape = announcedSession();
    escape.connectionAddress = "\x1b]0;owned\x07";
    CHECK(!buildAnnouncedReceive(escape, "en10", 0, &error) && error.find('\x1b') == std::string::npos,
          "an address from the network can't put escape codes in the error");
}

int main() {
    testSendStreamDefaults();
    testNameMustFitTheAnnouncement();
    testEachStreamGetsItsOwnIDs();
    testReceiveStream();
    testReceiveFormat();
    testInvalidRequests();
    testAddReplacesTheSameStream();
    testReplacingKeepsTheTrim();
    testReplacingKeepsTheSessionID();
    testReplacingKeepsTheSourceAddress();
    testAddRefusesOverlappingChannels();
    testDisabledStreamHoldsItsChannels();
    testStreamAlreadyOnDisabledChannelsStays();
    testFirstFreeChannel();
    testAddingAtAnotherRateSilencesSavedStreams();
    testRateClash();
    testClockSourceOf();
    testUnreadableEntriesAreKept();
    testRemoveByGroup();
    testRemoveSplitTakesEveryPart();
    testRemoveSplitFoundFromAnyPart();
    testPtpFile();
    testPtpFileKeepsTheOptionalSettings();
    testPtpFileOff();
    testPtpFileChange();
    testLatencyText();
    testClockSourceText();
    testPtpFileGrandmaster();
    testReplacedReceiveFormat();
    testHasEnabledSend();
    testWideSendIsSplitIntoParts();
    testSplitPastTheAddressRangeIsRefused();
    testReAddingASplitStreamReplacesItsParts();
    testSplitAlreadyOnDisabledChannelsStays();
    testSplitNeverTakesAnotherStreamsAddress();
    testRemoveNineChannelSplit();
    testRemoveThreeAndMorePartSplits();
    testNamedLikeASplitIsNotOne();
    testRemoveSplitWithoutItsFirstPart();
    testSplitRefusesAnUnreadableEntry();
    testRangeNamedStreamIsNotAPart();
    testAnnouncedReceive();
    testAnnouncedReceiveRefusals();
    std::cout << "Stream setup: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
