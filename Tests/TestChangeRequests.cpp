//
// TestChangeRequests.cpp
// AES67 macOS Driver
// The text of the requests "add", "remove" and "remap" (#27) and of their results. The
// samples in Tests/ControlMessages are for the Manager app's tests too, so
// both sides are held to the same text.
//

#include "../NetworkEngine/Control/ChangeRequests.h"
#include "../NetworkEngine/Control/ControlRequests.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <variant>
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
const std::string kKey(kKeyCharacters, 'a');

std::string sample(const std::string& name) {
    const std::string path = std::string(AES67_CONTROL_MESSAGES_DIR) + "/" + name + ".json";
    std::ifstream file(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(!text.empty() && text.back() == '\n', "can't read " << path);
    if (!text.empty()) text.pop_back();
    return text;
}

void checkSample(const std::string& name, const std::string& text) {
    CHECK(text == sample(name), name << " differs from its sample:\n" << text);
}

template <typename Request>
std::string reasonOf(const std::variant<Request, Refusal>& parsed) {
    const auto* const refusal = std::get_if<Refusal>(&parsed);
    if (!refusal) return "";
    CHECK(refusal->code == RefusalCode::kRequest, "the code of a request that can't be used: " << refusal->code);
    CHECK(refusal->reason.find(kKey) == std::string::npos, "the key is in the reason");
    return refusal->reason;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// ---------------------------------------------------------------------------
// Samples
// ---------------------------------------------------------------------------

AddRequest sampleReceive() {
    AddRequest request;
    request.revision = 7;
    request.networkInterface = "en0";
    request.stream = NewReceive{"v=0\r\no=- 1 1 IN IP4 192.168.1.20\r\ns=B\xC3\xBChne \"Links\"\r\n"
                                "c=IN IP4 239.69.1.1/32\r\nt=0 0\r\nm=audio 5004 RTP/AVP 97\r\n"
                                "a=rtpmap:97 L24/48000/2\r\na=ptime:1\r\na=recvonly\r\n"};
    return request;
}

// The interface and the channels are left as they are
AddRequest sampleReplace() {
    AddRequest request = sampleReceive();
    request.networkInterface.clear();
    std::get<NewReceive>(request.stream).replaced = kFirst;
    return request;
}

AddRequest sampleSend() {
    AddRequest request;
    request.revision = 7;
    request.networkInterface = "en0";
    request.firstDeviceChannel = 8;
    NewSend send;
    send.name = "Mac to desk";
    send.channels = 12;
    send.group = "239.69.20.1";
    send.packetTimeMs = 0.125;
    send.sampleRate = 48000;
    request.stream = send;
    return request;
}

void testSamples() {
    std::cout << "Each request and result has exactly the text of its sample" << std::endl;
    checkSample("aesq-add-receive", toJSON(sampleReceive()).dump(0));
    checkSample("aesq-add-send", toJSON(sampleSend()).dump(0));
    checkSample("aesq-add-replace", toJSON(sampleReplace()).dump(0));
    checkSample("aesq-remove", toJSON(RemoveRequest{8, {kFirst, kThird}}).dump(0));
    // And read, each gives the same request again. The last one is as the Manager app writes it
    for (const char* name : {"aesq-add-receive", "aesq-add-send", "aesq-add-replace", "aesq-add-send-app"}) {
        const auto parsed = parseAdd(sample(name));
        const auto* const request = std::get_if<AddRequest>(&parsed);
        CHECK(request && toJSON(*request).dump(0) == sample(name), name << " can't be read: " << reasonOf(parsed));
    }
    const auto removed = parseRemove(sample("aesq-remove"));
    const auto* const remove = std::get_if<RemoveRequest>(&removed);
    CHECK(remove && remove->revision == 8 && remove->streams == (std::vector<StreamID>{kFirst, kThird}),
          "aesq-remove can't be read: " << reasonOf(removed));

    checkSample("aesq-remap", toJSON(RemapRequest{9, kFirst, 16}).dump(0));
    const auto moved = parseRemap(sample("aesq-remap"));
    const auto* const remap = std::get_if<RemapRequest>(&moved);
    CHECK(remap && remap->revision == 9 && remap->stream == kFirst && remap->firstDeviceChannel == 16,
          "aesq-remap can't be read: " << reasonOf(moved));

    // One result of each kind, as "aesq" has them together
    RequestQueue queue;
    CommandResult result;
    result.applied = true;
    result.streams = CommandResult::Streams{3, 1, 2, 4, 1};
    result.needsRestart = {"latencyMs"};
    queue.finish("reloaded", result);

    result = {};
    result.applied = true;
    result.saved = true;
    result.added = {{kFirst, "B\xC3\xBChne \"Links\"", "239.69.1.1", 5004, 4, 2}};
    result.streams = CommandResult::Streams{3, 0, 1, 0, 0};
    queue.finish("added", result);
    result.added = {{kSecond, "Mac to desk 1-8", "239.69.20.1", 5004, 8, 8},
                    {kThird, "Mac to desk 9-12", "239.69.20.2", 5004, 16, 4}};
    result.streams->started = 2;
    queue.finish("added-in-parts", result);
    result.added.resize(1);
    result.streams->started = 1;
    result.saved = false;
    result.saveProblem = "Failed to replace streams.json: No space left on device";
    queue.finish("not-saved", result);

    result = {};
    result.applied = true;
    result.saved = true;
    result.streams = CommandResult::Streams{3, 1, 0, 1, 0};
    queue.finish("removed", result);
    queue.finish("refused", CommandResult::refused(Refusal{RefusalCode::kListChanged,
                                                           "The streams have changed meanwhile. Look at them again first"}));
    queue.finish("no-code", CommandResult::refused("Too many requests are waiting. Try again"));
    checkSample("aesq-results", queue.resultsText());
}

void testRemapResults() {
    std::cout << "The results of \"remap\" have exactly the text of their sample" << std::endl;
    RequestQueue queue;
    CommandResult result;
    result.applied = true;
    result.saved = true;
    result.streams = CommandResult::Streams{4, 0, 0, 1, 0};
    queue.finish("moved", result);
    result.saved = false;
    result.saveProblem = "Failed to replace streams.json: No space left on device";
    queue.finish("moved-not-saved", result);
    // One that couldn't be loaded, and now it is
    result.saved = true;
    result.saveProblem.clear();
    result.streams = CommandResult::Streams{4, 0, 1, 0, 0};
    queue.finish("moved-and-started", result);
    const auto refused = [&queue](const char* id, const char* code, const char* reason) {
        queue.finish(id, CommandResult::refused(Refusal{code, reason}));
    };
    refused("channels-in-use", RefusalCode::kChannels, "Inputs 17 to 24 are in use by \"Stage box\"");
    refused("past-the-last", RefusalCode::kChannels,
            "Inputs 128 to 129 aren't all there: the device has 128 inputs");
    refused("not-found", RefusalCode::kNotFound,
            "There is no stream with the ID 11111111-2222-3333-4444-555555555555");
    refused("not-readable", RefusalCode::kStream,
            "\"Stage box\" can't be moved: its entry in streams.json can't be read");
    checkSample("aesq-remap-results", queue.resultsText());
}

void testReplaceResults() {
    std::cout << "The results of an \"add\" that replaces a stream have exactly the text of their sample" << std::endl;
    RequestQueue queue;
    CommandResult result;
    result.applied = true;
    result.saved = true;
    result.added = {{kFirst, "B\xC3\xBChne \"Links\"", "239.69.1.1", 5004, 4, 2}};
    result.streams = CommandResult::Streams{3, 1, 1, 0, 0};
    queue.finish("replaced", result);
    // More channels than there is room for where it was
    result.added[0].firstDeviceChannel = 16;
    result.added[0].channels = 8;
    queue.finish("replaced-on-other-inputs", result);
    result.saved = false;
    result.saveProblem = "Failed to replace streams.json: No space left on device";
    queue.finish("replaced-not-saved", result);
    // It was turned off, and still is
    result.saved = true;
    result.saveProblem.clear();
    result.streams = CommandResult::Streams{3, 0, 0, 0, 0};
    queue.finish("replaced-while-off", result);
    const auto refused = [&queue](const char* id, const char* code, const char* reason) {
        queue.finish(id, CommandResult::refused(Refusal{code, reason}));
    };
    refused("not-found", RefusalCode::kNotFound,
            "There is no stream with the ID 11111111-2222-3333-4444-555555555555");
    refused("another-address", RefusalCode::kStream,
            "The SDP is for 239.69.1.2:5004, and \"Stage box\" is on 239.69.1.1:5004");
    refused("a-send-stream", RefusalCode::kStream, "\"Mac to desk\" can't be replaced: it is a send stream");
    refused("not-readable", RefusalCode::kStream,
            "\"Stage box\" can't be replaced: its entry in streams.json can't be read");
    refused("no-room", RefusalCode::kChannels,
            "The stream needs 8 inputs in a row, and the free ones aren't next to each other");
    refused("not-started", RefusalCode::kNotStarted,
            "\"Stage box\" is as it was before. The new one didn't start: The driver couldn't start the stream");
    checkSample("aesq-add-replace-results", queue.resultsText());
}

// ---------------------------------------------------------------------------
// What a request may have in it
// ---------------------------------------------------------------------------

using Change = std::pair<const char*, JsonValue>;

/// `sample` with one field changed or added.
std::string with(const std::string& name, const Change& change) {
    const auto json = JsonValue::parse(sample(name));
    CHECK(json && json->asObject(), name << " should be JSON");
    JsonValue changed = JsonValue::object();
    bool found = false;
    for (const auto& member : *json->asObject()) {
        const bool isIt = member.key == change.first;
        found = found || isIt;
        changed.add(member.key, isIt ? change.second : member.value);
    }
    if (!found) changed.add(change.first, change.second);
    return changed.dump(0);
}

std::string without(const std::string& name, const std::string& field) {
    const auto json = JsonValue::parse(sample(name));
    JsonValue changed = JsonValue::object();
    for (const auto& member : *json->asObject()) {
        if (member.key != field) changed.add(member.key, member.value);
    }
    return changed.dump(0);
}

void testFieldsOfAdd() {
    std::cout << "A field that is missing, unknown or out of range refuses \"add\"" << std::endl;
    const auto text = [](const std::string& value) { return JsonValue::string(value); };
    const auto number = [](auto value) { return JsonValue::number(value); };
    const std::vector<std::pair<const char*, std::vector<Change>>> refused = {
        {"aesq-add-send",
         {{"direction", text("sendrecv")}, {"direction", text("")}, {"direction", number(1)},
          {"revision", number(-1)}, {"revision", number(1.5)}, {"revision", text("7")},
          {"networkInterface", text("")}, {"networkInterface", text("en0 ")}, {"networkInterface", text("../en0")},
          {"networkInterface", text(std::string(kMaxInterfaceBytes + 1, 'e'))},
          {"networkInterface", text("192.168.1.2")},
          {"deviceChannelStart", number(-1)}, {"deviceChannelStart", number(128)}, {"deviceChannelStart", text("1")},
          {"deviceChannelStart", number(65536)}, {"deviceChannelStart", JsonValue::boolean(false)},
          {"sessionName", text("")}, {"sessionName", text("  ")}, {"sessionName", text("a\nb")},
          {"sessionName", text("a\x1b[2J")}, {"sessionName", text("a\x7f")}, {"sessionName", text("a\xC2\x9B" "2J")},
          // Line and paragraph separators, and the first and last mark for the text direction of each kind
          {"sessionName", text("a\u2028b")}, {"sessionName", text("a\u2029")}, {"sessionName", text("\u202Aab")},
          {"sessionName", text("a\u202Egpj.b")}, {"sessionName", text("a\u2066b")}, {"sessionName", text("\u2013\u2069")},
          {"sessionName", text(std::string("a\0b", 3))}, {"sessionName", text(std::string(kMaxNewNameBytes + 1, 'n'))},
          {"numChannels", number(0)}, {"numChannels", number(129)}, {"numChannels", number(65537)},
          {"numChannels", number(2.5)},
          {"connectionAddress", text("")}, {"connectionAddress", text(std::string(16, '1'))},
          {"port", number(0)}, {"port", number(65536)}, {"port", number(-1)},
          {"ptime", number(0)}, {"ptime", number(-1.0)}, {"ptime", text("1")},
          {"sampleRate", number(0)}, {"sampleRate", number(4294967296.0)},
          {"ttl", number(256)}, {"ttl", number(-1)},
          // The one for the other direction, and one of a later driver
          {"sdp", text("v=0")}, {"latencyMs", number(4)}}},
        {"aesq-add-receive",
         {{"sdp", text("")}, {"sdp", number(1)}, {"sdp", text(std::string(kMaxNewSdpBytes + 1, 's'))},
          {"sdp", text("v=0\r\ns=a\x1b[2J\r\n")}, {"sdp", text(std::string("v=0\0", 4))},
          {"sessionName", text("Name")}, {"numChannels", number(2)}, {"port", number(5004)}}},
    };
    for (const auto& [name, changes] : refused) {
        for (const auto& change : changes) {
            const auto reason = reasonOf(parseAdd(with(name, change)));
            CHECK(has(reason, std::string("\"") + change.first + "\""),
                  name << " with " << change.first << " " << change.second.dump(0).substr(0, 60)
                       << " should be refused by name, got: '" << reason << "'");
        }
    }
    for (const char* field : {"direction", "revision", "networkInterface", "sessionName", "numChannels"}) {
        CHECK(has(reasonOf(parseAdd(without("aesq-add-send", field))), field), "it needs " << field);
    }
    CHECK(has(reasonOf(parseAdd(without("aesq-add-receive", "sdp"))), "sdp"), "it needs an SDP");

    // An interface can only stay if there is one
    CHECK(has(reasonOf(parseAdd(without("aesq-add-receive", "networkInterface"))), "networkInterface"),
          "a new receive stream needs an interface");
    for (const Change& change : std::vector<Change>{
             {"replacesStreamID", text("")}, {"replacesStreamID", text("no ID")}, {"replacesStreamID", number(1)},
             {"replacesStreamID", text("00000000-0000-0000-0000-000000000000")}, {"networkInterface", text("")},
             {"networkInterface", text("192.168.1.2")}, {"deviceChannelStart", number(128)}}) {
        const auto reason = reasonOf(parseAdd(with("aesq-add-replace", change)));
        CHECK(has(reason, change.first), change.first << " should be refused by name, got: '" << reason << "'");
    }
    CHECK(has(reasonOf(parseAdd(with("aesq-add-send", {"replacesStreamID", text(kFirst.toString())}))), "replacesStreamID"),
          "a send stream replaces none");

    // The limits themselves are allowed, and so is what the driver can choose itself
    const std::vector<std::pair<const char*, std::vector<Change>>> taken = {
        {"aesq-add-send",
         {{"revision", number(uint64_t{UINT64_MAX})}, {"networkInterface", text(std::string(kMaxInterfaceBytes, 'e'))},
          {"deviceChannelStart", number(127)}, {"sessionName", text(std::string(kMaxNewNameBytes, 'n'))},
          {"sessionName", text("\xE6\x97\xA5\xE6\x9C\xAC \"1\" \\")}, {"numChannels", number(128)},
          // The characters next to the marks, and right-to-left text as it is
          {"sessionName", text("\u2027\u202F\u2065\u206A")}, {"sessionName", text("\u05D0\u05D1 1")},
          {"networkInterface", text("auto")},
          {"connectionAddress", text("239.255.255.255")}, {"port", number(65535)}, {"ttl", number(0)}}},
        {"aesq-add-receive",
         {{"sdp", text(std::string(kMaxNewSdpBytes, 's'))}, {"sdp", text("v=0\ns=\ta\n")}, {"deviceChannelStart", number(0)}}},
    };
    for (const auto& [name, changes] : taken) {
        for (const auto& change : changes) {
            const auto reason = reasonOf(parseAdd(with(name, change)));
            CHECK(reason.empty(), name << " with " << change.first << " should be taken: " << reason);
        }
    }
    const auto least = parseAdd(R"({"command": "add", "direction": "send", "revision": 0, "networkInterface": "en0",
                                    "sessionName": "Mix", "numChannels": 2})");
    const auto* const request = std::get_if<AddRequest>(&least);
    CHECK(request && !request->firstDeviceChannel, "the channels are left to the driver: " << reasonOf(least));
    const auto* const send = request ? std::get_if<NewSend>(&request->stream) : nullptr;
    CHECK(send && !send->group && send->port == 5004 && !send->packetTimeMs && !send->sampleRate && send->ttl == 32,
          "and so are the address, the packet time and the rate");
}

void testTextThatIsNoRequest() {
    std::cout << "Text that isn't UTF-8, isn't JSON or repeats a field" << std::endl;
    const std::string good = sample("aesq-remove");
    std::string deep(2000, '[');
    for (const std::string& text : {std::string(), std::string("[]"), good.substr(0, good.size() - 1), deep,
                                    std::string("{\"command\": \"remove\", \"streamIDs\": ") + deep}) {
        CHECK(has(reasonOf(parseRemove(text)), "JSON") && has(reasonOf(parseAdd(text)), "JSON"),
              "not JSON: " << text.substr(0, 40));
    }
    // A lone byte, an overlong form, half a surrogate pair, past the last character, and one cut off
    for (const char* bytes : {"\xff", "\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xE6\x97"}) {
        std::string text = sample("aesq-add-send");
        text.replace(text.find("Mac"), 3, bytes);
        CHECK(has(reasonOf(parseAdd(text)), "UTF-8"), "invalid UTF-8 should be refused");
    }
    std::string twice = good;
    twice.replace(twice.find("\"revision\""), 0, "\"revision\": 1,\n");
    CHECK(has(reasonOf(parseRemove(twice)), "\"revision\" twice"), "got: " << reasonOf(parseRemove(twice)));
}

void testRemove() {
    std::cout << "\"remove\" takes 1 to 256 different IDs" << std::endl;
    const auto ids = [](std::vector<std::string> texts) {
        JsonValue list = JsonValue::array();
        for (auto& text : texts) list.push(JsonValue::string(std::move(text)));
        return Change{"streamIDs", std::move(list)};
    };
    const std::string id = kFirst.toString();
    std::vector<std::string> many;
    for (size_t i = 0; i < kMaxRemovedStreams; ++i) many.push_back(StreamID::generate().toString());
    CHECK(reasonOf(parseRemove(with("aesq-remove", ids(many)))).empty(), "256 are taken");
    many.push_back(id);
    for (const Change& change :
         {ids(many), ids({}), ids({id, id}), ids({""}), ids({"no ID"}), ids({id + "0"}), ids({id.substr(1)}), ids({kKey}),
          ids({"00000000-0000-0000-0000-000000000000"}), Change{"streamIDs", JsonValue::string(id)},
          Change{"streamIDs", JsonValue::array().push(JsonValue::number(1))}}) {
        CHECK(has(reasonOf(parseRemove(with("aesq-remove", change))), "\"streamIDs\""),
              "should be refused: " << change.second.dump(0).substr(0, 80));
    }
    CHECK(has(reasonOf(parseRemove(without("aesq-remove", "revision"))), "revision"), "it needs a revision");
    CHECK(has(reasonOf(parseRemove(with("aesq-remove", {"direction", JsonValue::string("send")}))), "direction"),
          "an unknown field is refused");
}

void testRemap() {
    std::cout << "\"remap\" takes one ID and a first channel from 0 to 127" << std::endl;
    const auto text = [](const std::string& value) { return JsonValue::string(value); };
    const auto number = [](auto value) { return JsonValue::number(value); };
    const std::string id = kFirst.toString();
    for (const Change& change : std::vector<Change>{
             {"streamID", text("")}, {"streamID", text("no ID")}, {"streamID", text(id + "0")}, {"streamID", text(kKey)},
             {"streamID", text("00000000-0000-0000-0000-000000000000")}, {"streamID", number(1)},
             {"streamID", JsonValue::array().push(text(id))},
             {"deviceChannelStart", number(-1)}, {"deviceChannelStart", number(128)}, {"deviceChannelStart", number(65536)},
             {"deviceChannelStart", number(1.5)}, {"deviceChannelStart", text("1")},
             {"revision", number(-1)}, {"revision", text("9")},
             {"numChannels", number(2)}, {"streamIDs", JsonValue::array().push(text(id))}}) {
        const auto reason = reasonOf(parseRemap(with("aesq-remap", change)));
        CHECK(has(reason, std::string("\"") + change.first + "\""),
              change.first << " " << change.second.dump(0) << " should be refused by name, got: '" << reason << "'");
    }
    for (const char* field : {"revision", "streamID", "deviceChannelStart"}) {
        CHECK(has(reasonOf(parseRemap(without("aesq-remap", field))), field), "it needs " << field);
    }
    for (const int first : {0, 127}) {
        CHECK(reasonOf(parseRemap(with("aesq-remap", {"deviceChannelStart", number(first)}))).empty(), first << " is taken");
    }
}

void testNoKeyInReasons() {
    std::cout << "A reason has no key in it, wherever an asker put one" << std::endl;
    const JsonValue key = JsonValue::string(kKey);
    CHECK(has(reasonOf(parseAdd(with("aesq-add-send", {kKey.c_str(), key}))), "doesn't know the field"), "a field's name");
    for (const char* field : {"direction", "revision", "networkInterface", "sessionName", "connectionAddress", "ptime"}) {
        const auto parsed = parseAdd(with("aesq-add-send", {field, key}));
        // As a name of 64 bytes it is what the user asked for
        CHECK(!reasonOf(parsed).empty() || std::string(field) == "sessionName", field);
    }
}

} // namespace

int main() {
    std::cout << "=== Change request tests (#27) ===" << std::endl;
    testSamples();
    testFieldsOfAdd();
    testTextThatIsNoRequest();
    testRemapResults();
    testReplaceResults();
    testRemove();
    testRemap();
    testNoKeyInReasons();
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
