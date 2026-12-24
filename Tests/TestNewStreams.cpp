//
// TestNewStreams.cpp
// AES67 macOS Driver
// The streams that a request adds (#27): where they go, and why one can't
// be added. Nothing here opens a socket.
//

#include "../NetworkEngine/ChannelAllocator.h"
#include "../NetworkEngine/NewStreams.h"
#include "../NetworkEngine/StreamSetup.h"
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace AES67;
namespace Code = Control::RefusalCode;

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

using Entries = std::vector<SavedStreamEntry>;

AddSite siteWith(uint32_t rate, const std::string& address) {
    return {rate, [address](const std::string&, const std::string&) { return address; }};
}
const AddSite kSite = siteWith(48000, "192.168.1.20");

SavedStreamEntry entry(Setup::Direction direction, const std::string& group, uint16_t first, uint16_t channels,
                       uint16_t port = 5004) {
    Setup::StreamRequest request;
    request.direction = direction;
    request.group = group;
    request.port = port;
    request.firstDeviceChannel = first;
    request.channels = channels;
    request.networkInterface = "en0";
    request.name = "Old " + std::to_string(first + 1);
    std::string error;
    const auto config = Setup::buildStream(request, "192.168.1.20", &error);
    CHECK(config, "can't make a stream: " << error);
    return {*config, StreamConfigManager::configToJSON(*config)};
}

SavedStreamEntry receives(const std::string& group, uint16_t first, uint16_t channels, uint16_t port = 5004) {
    return entry(Setup::Direction::Receive, group, first, channels, port);
}
SavedStreamEntry sends(const std::string& group, uint16_t first, uint16_t channels, uint16_t port = 5004) {
    return entry(Setup::Direction::Send, group, first, channels, port);
}

/// As an entry that this version can't read, but whose place is known.
SavedStreamEntry unreadable(SavedStreamEntry entry) {
    entry.config.reset();
    return entry;
}

Control::AddRequest send(uint16_t channels) {
    Control::AddRequest request;
    request.networkInterface = "en0";
    Control::NewSend stream;
    stream.name = "Mix";
    stream.channels = channels;
    request.stream = stream;
    return request;
}

Control::AddRequest sendTo(const std::string& group, uint16_t channels = 2, uint16_t port = 5004) {
    Control::AddRequest request = send(channels);
    std::get<Control::NewSend>(request.stream).group = group;
    std::get<Control::NewSend>(request.stream).port = port;
    return request;
}

std::string sdpText(const std::string& connection, int channels, int rate = 48000, int port = 5004,
                    const std::string& more = "") {
    return "v=0\r\no=- 1 1 IN IP4 192.168.1.9\r\ns=Stage box\r\n" + connection + "t=0 0\r\nm=audio " +
           std::to_string(port) + " RTP/AVP 97\r\na=rtpmap:97 L24/" + std::to_string(rate) + "/" +
           std::to_string(channels) + "\r\na=ptime:1\r\n" + more;
}

Control::AddRequest receive(const std::string& sdp) {
    Control::AddRequest request;
    request.networkInterface = "en0";
    request.stream = Control::NewReceive{sdp};
    return request;
}
Control::AddRequest receiveFrom(const std::string& group, int channels, int rate = 48000) {
    return receive(sdpText("c=IN IP4 " + group + "/32\r\n", channels, rate));
}

Control::AddRequest at(Control::AddRequest request, uint16_t first) {
    request.firstDeviceChannel = first;
    return request;
}

std::vector<PersistedStreamConfig> planned(const Control::AddRequest& request, const Entries& existing,
                                           const AddSite& site = kSite) {
    auto plan = planStreams(request, existing, site);
    if (const auto* const refusal = std::get_if<Control::Refusal>(&plan)) {
        CHECK(false, "should be added, got: " << refusal->reason);
        return {};
    }
    return std::get<std::vector<PersistedStreamConfig>>(std::move(plan));
}

void expectRefused(const char* what, const Control::AddRequest& request, const Entries& existing, const char* code,
                   const std::string& reason, const AddSite& site = kSite) {
    const auto plan = planStreams(request, existing, site);
    const auto* const refusal = std::get_if<Control::Refusal>(&plan);
    CHECK(refusal && refusal->code == code && refusal->reason.find(reason) != std::string::npos,
          what << ", got: " << (refusal ? refusal->code + ": " + refusal->reason : "no refusal"));
}

/// "address:port first+channels", for each stream.
std::string places(const std::vector<PersistedStreamConfig>& streams) {
    std::string text;
    for (const auto& stream : streams) {
        text += (text.empty() ? "" : ", ") + stream.sdp.connectionAddress + ":" + std::to_string(stream.sdp.port) + " " +
                std::to_string(stream.mapping.deviceChannelStart) + "+" + std::to_string(stream.sdp.numChannels);
    }
    return text;
}

void testReceive() {
    std::cout << "A receive stream is what its SDP says, on the first free inputs" << std::endl;
    const Entries existing = {receives("239.69.9.1", 0, 2), sends("239.69.9.2", 2, 8), receives("239.69.9.3", 4, 2)};
    const auto two = planned(receiveFrom("239.69.1.1", 2), existing);
    CHECK(places(two) == "239.69.1.1:5004 2+2", "outputs aren't in the way of inputs: " << places(two));
    CHECK(two.size() == 1 && two[0].sdp.sessionName == "Stage box" && two[0].networkInterface == "en0" &&
              two[0].sdp.direction == "recvonly" && two[0].enabled && !two[0].mapping.streamID.isNull(),
          "it can be loaded as it is");
    CHECK(places(planned(receiveFrom("239.69.1.1", 8), existing)) == "239.69.1.1:5004 6+8", "8 don't fit in the gap");
    CHECK(places(planned(at(receiveFrom("239.69.1.1", 2), 126), existing)) == "239.69.1.1:5004 126+2", "the last two");
    // The same address the other way, and another port of the same one
    CHECK(places(planned(receiveFrom("239.69.9.2", 2), existing)) == "239.69.9.2:5004 2+2", "what this Mac sends");
    CHECK(!planned(receive(sdpText("c=IN IP4 239.69.9.1/32\r\n", 2, 48000, 5006)), existing).empty(), "another port");
    CHECK(places(planned(receive(sdpText("c=IN IP4 192.168.1.20\r\n", 2, 48000, 5006)), existing)) ==
              "192.168.1.20:5006 2+2",
          "a unicast stream to this Mac");
}

void testChannelsInUse() {
    std::cout << "Channels in use, too few free ones, and streams that aren't loaded" << std::endl;
    auto off = receives("239.69.9.1", 0, 2);
    off.config->enabled = false;
    const Entries existing = {off, unreadable(receives("239.69.9.2", 2, 2))};
    CHECK(places(planned(receiveFrom("239.69.1.1", 2), existing)) == "239.69.1.1:5004 4+2", "they hold their channels");
    expectRefused("one that is off", at(receiveFrom("239.69.1.1", 2), 1), existing, Code::kChannels,
                  "in use by \"Old 1\"");
    expectRefused("one that can't be read", at(receiveFrom("239.69.1.1", 2), 3), existing, Code::kChannels,
                  "in use by \"Old 3\"");
    expectRefused("past the last", at(receiveFrom("239.69.1.1", 2), 127), existing, Code::kChannels,
                  "Inputs 128 to 129 aren't all there: the device has 128 inputs");
    expectRefused("an output", at(send(2), 1), {sends("239.69.9.1", 2, 1)}, Code::kChannels, "Output 3 is in use");

    Entries full;
    for (uint16_t i = 0; i < 16; ++i) full.push_back(receives("239.69.9." + std::to_string(i + 1), i * 8, i == 15 ? 7 : 8));
    expectRefused("one is free", receiveFrom("239.69.1.1", 2), full, Code::kChannels,
                  "needs 2 inputs in a row, and only 1 are free");
    CHECK(places(planned(receiveFrom("239.69.1.1", 1), full)) == "239.69.1.1:5004 127+1", "which one channel fits in");
    full.erase(full.begin());
    full[3] = receives("239.69.9.50", 33, 6);
    expectRefused("8 and 3 are free, but not in a row", receiveFrom("239.69.1.1", 9), full, Code::kChannels,
                  "aren't next to each other");
    // A session-level address, as some senders write it
    expectRefused("a session with more channels than are free",
                  receive("v=0\r\no=- 1 1 IN IP4 192.168.1.9\r\ns=All\r\nc=IN IP4 239.69.1.1/32\r\nt=0 0\r\n"
                          "m=audio 5004 RTP/AVP 97\r\na=rtpmap:97 L24/48000/16\r\na=ptime:0.125\r\n"),
                  full, Code::kChannels, "needs 16 inputs in a row");
}

void testMoves() {
    std::cout << "Which channels a stream can move to" << std::endl;
    const Entries existing{receives("239.69.9.1", 0, 2), receives("239.69.9.2", 4, 8), sends("239.69.9.3", 2, 2),
                           unreadable(receives("239.69.9.4", 20, 1)), receives("239.69.9.5", 0, 3)};
    const auto why = [&](size_t moved, uint16_t first) {
        const auto refusal = whyNotMove(existing, existing[moved], first);
        CHECK(!refusal || refusal->code == Code::kChannels, "the code: " << (refusal ? refusal->code : ""));
        return refusal ? refusal->reason : "";
    };
    const auto expect = [&](size_t moved, uint16_t first, const std::string& reason) {
        CHECK(why(moved, first) == reason, moved << " to " << first << ": got '" << why(moved, first) << "'");
    };
    expect(0, 12, "");
    expect(0, 126, "");
    expect(0, 0, "");
    // The last entry lists 1 too, but the first one holds it
    expect(0, 1, "Inputs 1 to 3 are in use by \"Old 1\"");
    expect(1, 5, "");
    expect(1, 12, "");
    expect(1, 13, "Input 21 is in use by \"Old 21\"");
    expect(1, 2, "Inputs 1 to 3 are in use by \"Old 1\"");
    expect(0, 3, "Inputs 5 to 12 are in use by \"Old 5\"");
    expect(0, 11, "Inputs 5 to 12 are in use by \"Old 5\"");
    expect(0, 127, "Inputs 128 to 129 aren't all there: the device has 128 inputs");
    // Outputs are another set, and two streams on the same inputs can be told apart
    expect(2, 4, "");
    expect(4, 1, "Inputs 1 to 2 are in use by \"Old 1\"");
    expect(4, 21, "");
    const auto unread = whyNotMove(existing, existing[3], 40);
    CHECK(unread && unread->code == Code::kStream && unread->reason.find("\"Old 21\" can't be moved") == 0,
          "an entry that can't be read stays: " << (unread ? unread->reason : ""));
}

void testRefusals() {
    std::cout << "What can't be added, each with its reason" << std::endl;
    const Entries existing = {receives("239.69.9.1", 0, 2), sends("239.69.9.2", 0, 2)};
    expectRefused("no interface", send(2), existing, Code::kInterface, "en0 isn't there", siteWith(48000, ""));
    expectRefused("nor for a receive stream", receiveFrom("239.69.1.1", 2), existing, Code::kInterface, "en0 isn't there",
                  siteWith(48000, ""));
    expectRefused("a receive stream at another rate", receiveFrom("239.69.1.1", 2, 96000), existing, Code::kRate, "96");
    auto fast = send(2);
    std::get<Control::NewSend>(fast.stream).sampleRate = 44100;
    expectRefused("a send stream at another rate", fast, existing, Code::kRate, "44.1");
    CHECK(places(planned(receiveFrom("239.69.1.1", 2, 96000), {}, siteWith(96000, "192.168.1.20"))) == "239.69.1.1:5004 0+2",
          "the device's rate counts");
    expectRefused("a receive stream that is there", receiveFrom("239.69.9.1", 2), existing, Code::kExists,
                  "239.69.9.1:5004 already has the receive stream \"Old 1\"");
    expectRefused("a send stream that is there", sendTo("239.69.9.2"), existing, Code::kExists, "send stream \"Old 1\"");
    expectRefused("one that can't be read", sendTo("239.69.9.2"), {unreadable(existing[1])}, Code::kExists, "send stream");
    expectRefused("the second part's address is one this Mac receives", sendTo("239.69.9.0", 16), existing, Code::kExists,
                  "239.69.9.1:5004 already has the receive stream");
    expectRefused("unicast needs a port of its own", receive(sdpText("c=IN IP4 192.168.1.20\r\n", 2)), existing,
                  Code::kExists, "Port 5004 is in use by");

    // inet_pton() of macOS takes a leading 0, that of Linux doesn't
    for (const auto& request : {sendTo("239.069.9.2"), receiveFrom("239.069.9.1", 2)}) {
        const auto plan = planStreams(request, existing, kSite);
        CHECK(std::holds_alternative<Control::Refusal>(plan), "the same address in another form is the same");
    }

    for (const char* group : {"192.168.1.9", "255.255.255.255", "0.0.0.0", "224.0.1", "nonsense"}) {
        expectRefused(group, sendTo(group), existing, Code::kStream, "can't be added");
    }
    expectRefused("the parts go past the last address", sendTo("239.69.1.255", 16), existing, Code::kStream, "can't be added");
    for (const char* group : {"0.0.0.0", "255.255.255.255", "127.0.0.1x"}) {
        expectRefused("no address to receive from", receiveFrom(group, 2), existing, Code::kStream, "");
    }
    expectRefused("not an SDP", receive("hello"), existing, Code::kStream, "The SDP can't be used");
    for (const double ms : {0.0001, 1000.0, 1e300}) {
        auto odd = send(2);
        std::get<Control::NewSend>(odd.stream).packetTimeMs = ms;
        expectRefused(("a packet time of " + std::to_string(ms) + " ms").c_str(), odd, existing, Code::kStream, "can't be added");
    }
}

Control::AddRequest replacing(const SavedStreamEntry& old, Control::AddRequest request) {
    request.networkInterface.clear();
    std::get<Control::NewReceive>(request.stream).replaced = savedStreamID(old);
    return request;
}

void testReplace() {
    std::cout << "A stream that replaces another keeps its ID, its place and what the user chose" << std::endl;
    auto old = receives("239.69.9.1", 4, 8);
    old.config->trimDb = -6.5;
    old.config->description = "From the hall";
    old.config->createdTimestamp = 12345;
    old.config->modifiedTimestamp = 12345;
    old.config->sdp.ptpDomain = 3;
    old.config->otherFields.push_back({"colour", JsonValue::string("red")});
    old.config->otherMappingFields.push_back({"label", JsonValue::string("a")});
    old.config->otherSdpFields.push_back({"note", JsonValue::string("b")});
    const Entries existing{receives("239.69.9.2", 0, 2), old, receives("239.69.9.3", 14, 2), sends("239.69.9.1", 2, 2)};
    const auto two = planned(replacing(old, receiveFrom("239.69.9.1", 2)), existing);
    CHECK(places(two) == "239.69.9.1:5004 4+2" && two.size() == 1, "on its first input: " << places(two));
    if (two.size() != 1) return;
    PersistedStreamConfig expected = *old.config;
    expected.sdp = two[0].sdp;
    expected.mapping = two[0].mapping;
    expected.modifiedTimestamp = two[0].modifiedTimestamp;
    // configToJSON() has the fields of all three kinds, but the SDP's own are a part of the new description
    CHECK(StreamConfigManager::configToJSON(two[0]).dump(0) == StreamConfigManager::configToJSON(expected).dump(0),
          "all but the description and the channels stays: " << StreamConfigManager::configToJSON(two[0]).dump(0));
    CHECK(two[0].mapping.streamID == old.config->mapping.streamID && two[0].modifiedTimestamp > 12345 &&
              two[0].sdp.sessionName == "Stage box" && two[0].sdp.numChannels == 2 &&
              two[0].mapping.streamName == "Stage box" && two[0].sdp.ptpDomain != 3,
          "and the description is the new one");
    CHECK(two[0].otherMappingFields.size() == 1 && two[0].otherSdpFields.size() == 1, "with the fields of both parts");

    std::cout << "  Inputs" << std::endl;
    const auto placeOf = [&](int channels) {
        std::string text = sdpText("c=IN IP4 239.69.9.1/32\r\n", channels);
        const std::string packetTime = "a=ptime:1";
        text.replace(text.find(packetTime), packetTime.size(), "a=ptime:0.125");  // so that a packet has room for them
        return places(planned(replacing(old, receive(text)), existing));
    };
    CHECK(placeOf(10) == "239.69.9.1:5004 4+10", "it can grow where there is room: " << placeOf(10));
    // 2 to 13 are free with its own
    CHECK(placeOf(12) == "239.69.9.1:5004 2+12", "its own old ones count as free: " << placeOf(12));
    CHECK(placeOf(16) == "239.69.9.1:5004 16+16", "else the first free ones: " << placeOf(16));
    CHECK(places(planned(at(replacing(old, receiveFrom("239.69.9.1", 2)), 11), existing)) == "239.69.9.1:5004 11+2",
          "where the request says, over its own old end");
    expectRefused("where the request says, but not free", at(replacing(old, receiveFrom("239.69.9.1", 2)), 13), existing,
                  Code::kChannels, "Inputs 15 to 16 are in use by \"Old 15\"");
    expectRefused("no room for so many", replacing(old, receiveFrom("239.69.9.1", 120)), existing, Code::kChannels,
                  "needs 120 inputs in a row");

    std::cout << "  What can't be replaced" << std::endl;
    const auto refuse = [&](const char* what, const SavedStreamEntry& entry, const std::string& reason) {
        expectRefused(what, replacing(entry, receiveFrom("239.69.9.1", 2)), existing, Code::kStream, reason);
    };
    refuse("another address", existing[2], "The SDP is for 239.69.9.1:5004, and \"Old 15\" is on 239.69.9.3:5004");
    refuse("a send stream on the same address", existing[3], "\"Old 3\" can't be replaced: it is a send stream");
    expectRefused("another port", replacing(old, receive(sdpText("c=IN IP4 239.69.9.1/32\r\n", 2, 48000, 5006))), existing,
                  Code::kStream, "The SDP is for 239.69.9.1:5006");
    expectRefused("an entry that can't be read", replacing(old, receiveFrom("239.69.9.1", 2)), {unreadable(old)}, Code::kStream,
                  "its entry in streams.json can't be read");
    expectRefused("one that isn't there", replacing(receives("239.69.9.1", 0, 2), receiveFrom("239.69.9.1", 2)), existing,
                  Code::kNotFound, "no stream with the ID");
    expectRefused("another rate", replacing(old, receiveFrom("239.69.9.1", 2, 96000)), existing, Code::kRate, "96");
    expectRefused("no SDP", replacing(old, receive("hello")), existing, Code::kStream, "The SDP can't be used");
    expectRefused("a copy of it is there too", replacing(old, receiveFrom("239.69.9.1", 2)),
                  {old, receives("239.69.9.1", 20, 2)}, Code::kExists, "\"Old 21\"");
    expectRefused("its interface has gone", replacing(old, receiveFrom("239.69.9.1", 2)), existing, Code::kInterface,
                  "en0 isn't there", siteWith(48000, ""));
}

void testNamesInReasons() {
    std::cout << "A reason has no marks that hide or reorder text, whatever the sender wrote" << std::endl;
    auto old = receives("239.69.9.1", 0, 2);
    old.config->sdp.sessionName = "\u202EA\u2028\u2029\u202A\u202B\u202C\u202D\u2066\u2067\u2068\u2069B\u200Fc\u2013\u05D0\xE2";
    expectRefused("the name of the one in the way", at(receiveFrom("239.69.1.1", 2), 0), {old}, Code::kChannels,
                  "in use by \"AB\u200Fc\u2013\u05D0\xE2\"");
}

void testReplaceInterface() {
    std::cout << "The interface stays unless the request names one, and the source filter goes by it" << std::endl;
    AddSite site{48000, [](const std::string& setting, const std::string&) -> std::string {
        return setting == "en7" ? "" : "192.168.1.20";
    }};
    site.interfaceOf = [](const std::string& setting, const std::string&) -> std::string {
        return setting.empty() || setting == "auto" ? "en0" : setting;
    };
    // The SDP's sender is 192.168.1.9
    const auto after = [&](const std::string& saved, const std::string& source, const std::string& asked,
                           const std::string& more = "") {
        auto old = receives("239.69.9.1", 4, 8);
        old.config->networkInterface = saved;
        old.config->sdp.sourceAddress = source;
        auto request = replacing(old, receive(sdpText("c=IN IP4 239.69.9.1/32\r\n", 2, 48000, 5004, more)));
        request.networkInterface = asked;
        const auto stream = planned(request, {old}, site);
        return stream.empty() ? "" : stream[0].networkInterface + " " + stream[0].sdp.sourceAddress;
    };
    CHECK(after("en1", "192.168.1.9", "") == "en1 192.168.1.9", "both stay: " << after("en1", "192.168.1.9", ""));
    CHECK(after("", "192.168.1.9", "") == " 192.168.1.9", "so does an empty setting");
    CHECK(after("auto", "192.168.1.9", "") == "auto 192.168.1.9", "and \"auto\"");
    CHECK(after("en1", "192.168.1.9", "en0") == "en0 ", "another network has other addresses");
    CHECK(after("auto", "192.168.1.9", "en0") == "en0 192.168.1.9", "the same one by its name");
    CHECK(after("auto", "192.168.1.9", "en1") == "en1 ", "another one than \"auto\" gives");
    CHECK(after("en1", "192.168.1.8", "") == "en1 ", "the new SDP is another sender's");
    const std::string filter = "a=source-filter: incl IN IP4 239.69.9.1 192.168.1.7\r\n";
    CHECK(after("en1", "192.168.1.9", "", filter) == "en1 192.168.1.7", "the new SDP has one of its own");
    auto gone = receives("239.69.9.1", 4, 8);
    gone.config->networkInterface = "en7";
    expectRefused("the old one isn't there now", replacing(gone, receiveFrom("239.69.9.1", 2)), {gone}, Code::kInterface,
                  "en7 isn't there", site);
    // As streams.json can have anything there
    gone.config->networkInterface = "e\u202En\n" + std::string(300, 'x');
    AddSite none = site;
    none.addressFor = [](const std::string&, const std::string&) { return std::string(); };
    expectRefused("a setting that is no name", replacing(gone, receiveFrom("239.69.9.1", 2)), {gone}, Code::kInterface,
                  "The network interface en?" + std::string(125, 'x') + "... isn't there", none);
}

void testSend() {
    std::cout << "A send stream, in parts of 8 channels" << std::endl;
    const auto one = planned(send(2), {});
    CHECK(places(one) == "239.69.20.1:5004 0+2", "the first free address, by the interface's: " << places(one));
    CHECK(one.size() == 1 && one[0].sdp.sessionName == "Mix" && one[0].sdp.ptime == 1.0 && one[0].sdp.sampleRate == 48000 &&
              one[0].sdp.direction == "sendonly" && one[0].sdp.ttl == 32,
          "with what the driver chooses");
    const auto parts = planned(at(send(20), 100), {});
    CHECK(places(parts) == "239.69.20.1:5004 100+8, 239.69.20.2:5004 108+8, 239.69.20.3:5004 116+4",
          "got: " << places(parts));
    CHECK(parts.size() == 3 && parts[0].sdp.sessionName == "Mix 1-8" && parts[2].sdp.sessionName == "Mix 17-20" &&
              parts[1].sdp.sessionID == parts[0].sdp.sessionID + 1,
          "named and numbered as aes67ctl does it");
    CHECK(places(planned(sendTo("239.1.2.3", 9, 6000), {})) == "239.1.2.3:6000 0+8, 239.1.2.4:6000 8+1",
          "at the address it asks for");
    const auto at96 = planned(send(2), {}, siteWith(96000, "192.168.1.20"));
    CHECK(at96.size() == 1 && at96[0].sdp.sampleRate == 96000 && at96[0].sdp.ptime == standardPacketTimeMs(96000),
          "the device's rate, with its standard packet time");
}

void testAuto() {
    std::cout << "\"auto\" is saved as it is, and means the interface with the route to the stream" << std::endl;
    // As on a Mac with a route of its own for one group
    const AddSite site{48000, [](const std::string&, const std::string& destination) -> std::string {
        if (destination == "239.69.1.9") return "10.0.0.9";
        return destination == "239.69.1.10" ? "" : "192.168.1.20";
    }};
    const auto onAuto = [](Control::AddRequest request) {
        request.networkInterface = "auto";
        return request;
    };
    const auto chosen = planned(onAuto(send(2)), {}, site);
    CHECK(places(chosen) == "239.69.20.1:5004 0+2" && chosen.size() == 1 && chosen[0].networkInterface == "auto" &&
              chosen[0].sdp.originAddress == "192.168.1.20",
          "a send stream without an address: " << places(chosen));
    const auto routed = planned(onAuto(sendTo("239.69.1.9")), {}, site);
    CHECK(routed.size() == 1 && routed[0].sdp.originAddress == "10.0.0.9", "one whose group has another route");
    const auto received = planned(onAuto(receiveFrom("239.69.1.1", 2)), {}, site);
    CHECK(received.size() == 1 && received[0].networkInterface == "auto", "a receive stream");
    for (const auto& request : {sendTo("239.69.1.10"), receiveFrom("239.69.1.10", 2)}) {
        expectRefused("no interface for it", onAuto(request), {}, Code::kInterface, "no network interface with an IPv4", site);
    }
}

void testFreeAddresses() {
    std::cout << "A free address is one that no stream here has" << std::endl;
    const Entries existing = {receives("239.69.20.1", 0, 2), sends("239.69.20.3", 0, 2, 6000),
                              unreadable(sends("239.69.20.4", 2, 2))};
    CHECK(freeSendGroup(existing, 1, "192.168.1.20") == "239.69.20.2", "on any port and in both directions");
    CHECK(freeSendGroup(existing, 2, "192.168.1.20") == "239.69.20.5", "two in a row");
    CHECK(freeSendGroup(existing, 16, "10.0.0.7") == "239.69.7.1", "another Mac starts elsewhere");
    Entries full;
    for (int i = 1; i <= 254; ++i) full.push_back(sends("239.69.255." + std::to_string(i), 0, 1));
    CHECK(freeSendGroup(full, 1, "10.0.0.255") == "239.69.0.1", "then the next range, and round");
    full.pop_back();
    CHECK(freeSendGroup(full, 1, "10.0.0.255") == "239.69.255.254" && freeSendGroup(full, 2, "10.0.0.255") == "239.69.0.1",
          "never a run over the end, as .255 and .0 aren't used");
}

} // namespace

int main() {
    std::cout << "=== New stream tests (#27) ===" << std::endl;
    testReceive();
    testChannelsInUse();
    testMoves();
    testRefusals();
    testReplace();
    testReplaceInterface();
    testNamesInReasons();
    testSend();
    testAuto();
    testFreeAddresses();
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
