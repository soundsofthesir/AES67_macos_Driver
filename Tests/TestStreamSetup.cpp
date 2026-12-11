/// @file TestStreamSetup.cpp
/// @brief streams.json entries built from a few choices (aes67ctl setup).

#include "../NetworkEngine/StreamSetup.h"
#include "../NetworkEngine/PTP/PtpSettings.h"
#include <iostream>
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

void testAddRefusesOverlappingChannels() {
    std::cout << "Adding a stream whose device channels another stream uses is refused" << std::endl;
    auto entries = addStream({}, build(sendRequest("239.69.1.2")), nullptr);
    std::string error;
    const auto clash = addStream(*entries, build(sendRequest("239.69.1.3")), &error);
    CHECK(!clash.has_value(), "outputs 1-2 are taken");
    CHECK(error.find("1-2") != std::string::npos, "the error names the channels (got '" << error << "')");
    StreamRequest next = sendRequest("239.69.1.3");
    next.firstDeviceChannel = 2;
    CHECK(addStream(*entries, build(next), nullptr).has_value(), "outputs 3-4 are free");
    CHECK(addStream(*entries, build(receiveRequest()), nullptr).has_value(), "inputs are separate from outputs");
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
    CHECK(firstFreeChannel({disabled}, second) == 0, "a disabled stream holds no channels");

    std::vector<SavedStreamEntry> full;
    for (int i = 0; i < 16; ++i) {
        StreamRequest eight = receiveRequest("239.69.3." + std::to_string(i + 1));
        eight.channels = 8;
        eight.firstDeviceChannel = static_cast<uint16_t>(i * 8);
        full = *addStream(full, build(eight), nullptr);
    }
    CHECK(!firstFreeChannel(full, second).has_value(), "all 128 inputs taken: none free");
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
    const auto settings = Ptp::Settings::parse(ptpFileText("en9", 3, true), &error);
    CHECK(error.empty(), "it parses: " << error);
    CHECK(settings.enabled && settings.networkInterface == "en9" && settings.domain == 3 && settings.unicastDelayRequests,
          "enabled on en9, domain 3, hybrid");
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

int main() {
    testSendStreamDefaults();
    testEachStreamGetsItsOwnIDs();
    testReceiveStream();
    testInvalidRequests();
    testAddReplacesTheSameStream();
    testAddRefusesOverlappingChannels();
    testFirstFreeChannel();
    testUnreadableEntriesAreKept();
    testRemoveByGroup();
    testRemoveSplitTakesEveryPart();
    testRemoveSplitFoundFromAnyPart();
    testPtpFile();
    testHasEnabledSend();
    testWideSendIsSplitIntoParts();
    testSplitPastTheAddressRangeIsRefused();
    testReAddingASplitStreamReplacesItsParts();
    testSplitNeverTakesAnotherStreamsAddress();
    std::cout << "Stream setup: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
