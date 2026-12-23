//
// ChangeRequests.cpp
// AES67 macOS Driver
//

#include "ChangeRequests.h"
#include "ControlMessages.h"
#include "../LogText.h"
#include "../StreamChannelMapper.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <set>
#include <utility>

namespace AES67::Control {

namespace {

constexpr const char* kReceive = "receive";
constexpr const char* kSend = "send";
constexpr const char* kReplaced = "replacesStreamID";
constexpr size_t kIDCharacters = 36;     // as in "11111111-2222-3333-4444-555555555555"
constexpr size_t kMaxAddressBytes = 15;  // "239.255.255.255"
/// Of a field's name in a reason. Shorter than the key, should an asker put that there
constexpr size_t kMaxQuotedName = 32;

/// The ID in `value`, null if it has none.
StreamID idIn(const JsonValue* value) {
    const std::string* const text = value ? value->asString() : nullptr;
    return text && text->size() == kIDCharacters ? StreamID(*text) : StreamID::null();
}

/// Whether a user can read all of `text`: no control characters, and not only spaces.
bool isPlainText(const std::string& text) {
    return text.find_first_not_of(' ') != std::string::npos && forLog(text, text.size()) == text;
}

/// Whether `text` has a line or paragraph separator (U+2028, U+2029) or a mark
/// that changes the direction of what follows (U+202A to U+202E, U+2066 to
/// U+2069). They can make a name look like another one in an app.
bool hasHiddenMarks(const std::string& text) {
    for (size_t at = text.find('\xE2'); at != std::string::npos; at = text.find('\xE2', at + 1)) {
        const std::string mark = text.substr(at, 3);
        if ((mark >= "\xE2\x80\xA8" && mark <= "\xE2\x80\xAE") || (mark >= "\xE2\x81\xA6" && mark <= "\xE2\x81\xA9")) return true;
    }
    return false;
}

/// An SDP has line breaks, and some senders put tabs in it.
bool hasOtherControls(const std::string& sdp) {
    std::string text = sdp;
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\r' || c == '\n' || c == '\t'; }, ' ');
    return forLog(text, text.size()) != text;
}

/// Reads a request's fields, and remembers the first that is wrong.
class Fields {
public:
    explicit Fields(std::string_view text) {
        if (!isUtf8(text)) {
            refuse("The request isn't valid UTF-8");
            return;
        }
        auto json = JsonValue::parse(text);
        if (!json || !json->asObject()) {
            refuse("The request isn't a JSON object");
            return;
        }
        json_ = std::move(*json);
    }

    /// Refuses any other field, and one that is there twice.
    void allowOnly(std::initializer_list<std::string_view> names) {
        if (problem_) return;
        std::set<std::string_view> seen;
        for (const auto& member : *json_.asObject()) {
            const std::string quoted = "\"" + forLog(member.key, kMaxQuotedName) + "\"";
            if (std::find(names.begin(), names.end(), member.key) == names.end()) {
                refuse("This driver doesn't know the field " + quoted + " here");
            } else if (!seen.insert(member.key).second) {
                refuse("The request has the field " + quoted + " twice");
            }
        }
    }

    bool has(const char* name) const { return json_.find(name) != nullptr; }

    std::string text(const char* name, size_t maxBytes) {
        const JsonValue* const value = json_.find(name);
        const std::string* const text = value ? value->asString() : nullptr;
        if (!text || text->empty() || text->size() > maxBytes) {
            refuse(quote(name) + " must be text of 1 to " + std::to_string(maxBytes) + " bytes");
            return "";
        }
        return *text;
    }

    uint64_t number(const char* name, uint64_t min, uint64_t max) {
        const JsonValue* const value = json_.find(name);
        const auto number = value ? value->asUInt64() : std::nullopt;
        if (number && *number >= min && *number <= max) return *number;
        refuse(quote(name) + " must be a whole number from " + std::to_string(min) + " to " + std::to_string(max));
        return min;
    }

    double positive(const char* name) {
        const JsonValue* const value = json_.find(name);
        const auto number = value ? value->asDouble() : std::nullopt;
        if (number && std::isfinite(*number) && *number > 0.0) return *number;
        refuse(quote(name) + " must be a number above 0");
        return 1.0;
    }

    StreamID streamID(const char* name) {
        const StreamID id = idIn(json_.find(name));
        if (id.isNull()) refuse(quote(name) + " must be the ID of a stream");
        return id;
    }

    uint16_t deviceChannel(const char* name) {
        return static_cast<uint16_t>(number(name, 0, StreamChannelMapper::kMaxDeviceChannels - 1));
    }

    const JsonValue::Array& list(const char* name, size_t max) {
        static const JsonValue::Array kNone;
        const JsonValue* const value = json_.find(name);
        const auto* const items = value ? value->asArray() : nullptr;
        if (items && !items->empty() && items->size() <= max) return *items;
        refuse(quote(name) + " must be a list of 1 to " + std::to_string(max));
        return kNone;
    }

    void refuse(const std::string& why) {
        if (!problem_) problem_ = Refusal{RefusalCode::kRequest, why};
    }
    const std::optional<Refusal>& problem() const { return problem_; }

private:
    static std::string quote(const char* name) { return std::string("\"") + name + "\""; }

    JsonValue json_{JsonValue::object()};
    std::optional<Refusal> problem_;
};

NewReceive readReceive(Fields& fields) {
    fields.allowOnly({"command", "revision", "direction", "networkInterface", "deviceChannelStart", "sdp", kReplaced});
    NewReceive stream{fields.text("sdp", kMaxNewSdpBytes)};
    if (fields.has(kReplaced)) stream.replaced = fields.streamID(kReplaced);
    if (hasOtherControls(stream.sdp)) fields.refuse("\"sdp\" has a control character in it");
    return stream;
}

NewSend readSend(Fields& fields) {
    fields.allowOnly({"command", "revision", "direction", "networkInterface", "deviceChannelStart", "sessionName",
                      "numChannels", "connectionAddress", "port", "ptime", "sampleRate", "ttl"});
    NewSend stream;
    stream.name = fields.text("sessionName", kMaxNewNameBytes);
    if (!isPlainText(stream.name)) fields.refuse("\"sessionName\" must not be blank or have control characters in it");
    if (hasHiddenMarks(stream.name)) {
        fields.refuse("\"sessionName\" must not have line separators or marks for the text direction in it");
    }
    stream.channels =
        static_cast<uint16_t>(fields.number("numChannels", 1, StreamChannelMapper::kMaxDeviceChannels));
    if (fields.has("connectionAddress")) stream.group = fields.text("connectionAddress", kMaxAddressBytes);
    if (fields.has("port")) stream.port = static_cast<uint16_t>(fields.number("port", 1, UINT16_MAX));
    if (fields.has("ptime")) stream.packetTimeMs = fields.positive("ptime");
    if (fields.has("sampleRate")) {
        stream.sampleRate = static_cast<uint32_t>(fields.number("sampleRate", 1, UINT32_MAX));
    }
    if (fields.has("ttl")) stream.ttl = static_cast<uint8_t>(fields.number("ttl", 0, UINT8_MAX));
    return stream;
}

} // namespace

JsonValue toJSON(const AddRequest& request) {
    JsonValue json = JsonValue::object();
    const auto* const send = std::get_if<NewSend>(&request.stream);
    json.add("command", JsonValue::string(kAddCommand))
        .add("revision", JsonValue::number(request.revision))
        .add("direction", JsonValue::string(send ? kSend : kReceive));
    if (!request.networkInterface.empty()) json.add("networkInterface", JsonValue::string(request.networkInterface));
    if (request.firstDeviceChannel) json.add("deviceChannelStart", JsonValue::number(int{*request.firstDeviceChannel}));
    if (!send) {
        const auto& receive = std::get<NewReceive>(request.stream);
        if (receive.replaced) json.add(kReplaced, JsonValue::string(receive.replaced->toString()));
        return json.add("sdp", JsonValue::string(receive.sdp));
    }
    json.add("sessionName", JsonValue::string(send->name)).add("numChannels", JsonValue::number(int{send->channels}));
    if (send->group) json.add("connectionAddress", JsonValue::string(*send->group));
    json.add("port", JsonValue::number(int{send->port}));
    if (send->packetTimeMs) json.add("ptime", JsonValue::number(*send->packetTimeMs));
    if (send->sampleRate) json.add("sampleRate", JsonValue::number(uint64_t{*send->sampleRate}));
    return json.add("ttl", JsonValue::number(int{send->ttl}));
}

JsonValue toJSON(const RemoveRequest& request) {
    JsonValue ids = JsonValue::array();
    for (const auto& id : request.streams) ids.push(JsonValue::string(id.toString()));
    return JsonValue::object()
        .add("command", JsonValue::string(kRemoveCommand))
        .add("revision", JsonValue::number(request.revision))
        .add("streamIDs", std::move(ids));
}

JsonValue toJSON(const RemapRequest& request) {
    return JsonValue::object()
        .add("command", JsonValue::string(kRemapCommand))
        .add("revision", JsonValue::number(request.revision))
        .add("streamID", JsonValue::string(request.stream.toString()))
        .add("deviceChannelStart", JsonValue::number(int{request.firstDeviceChannel}));
}

std::variant<AddRequest, Refusal> parseAdd(std::string_view json) {
    Fields fields(json);
    AddRequest request;
    const std::string direction = fields.text("direction", std::string_view(kReceive).size());
    if (direction == kSend) {
        request.stream = readSend(fields);
    } else if (direction == kReceive) {
        request.stream = readReceive(fields);
    } else {
        fields.refuse("\"direction\" must be \"receive\" or \"send\"");
    }
    request.revision = fields.number("revision", 0, UINT64_MAX);
    const auto* const receive = std::get_if<NewReceive>(&request.stream);
    if (fields.has("networkInterface") || !receive || !receive->replaced) {
        request.networkInterface = fields.text("networkInterface", kMaxInterfaceBytes);
    }
    if (!std::all_of(request.networkInterface.begin(), request.networkInterface.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        })) {
        fields.refuse("\"networkInterface\" must be the name of an interface, such as \"en0\", or \"auto\"");
    }
    if (fields.has("deviceChannelStart")) {
        request.firstDeviceChannel = fields.deviceChannel("deviceChannelStart");
    }
    if (fields.problem()) return *fields.problem();
    return request;
}

std::variant<RemoveRequest, Refusal> parseRemove(std::string_view json) {
    Fields fields(json);
    fields.allowOnly({"command", "revision", "streamIDs"});
    RemoveRequest request;
    request.revision = fields.number("revision", 0, UINT64_MAX);
    for (const auto& item : fields.list("streamIDs", kMaxRemovedStreams)) {
        const StreamID id = idIn(&item);
        if (id.isNull()) fields.refuse("\"streamIDs\" has something that isn't the ID of a stream");
        if (std::find(request.streams.begin(), request.streams.end(), id) != request.streams.end()) {
            fields.refuse("\"streamIDs\" has the same ID twice");
        }
        request.streams.push_back(id);
    }
    if (fields.problem()) return *fields.problem();
    return request;
}

std::variant<RemapRequest, Refusal> parseRemap(std::string_view json) {
    Fields fields(json);
    fields.allowOnly({"command", "revision", "streamID", "deviceChannelStart"});
    RemapRequest request;
    request.revision = fields.number("revision", 0, UINT64_MAX);
    request.stream = fields.streamID("streamID");
    request.firstDeviceChannel = fields.deviceChannel("deviceChannelStart");
    if (fields.problem()) return *fields.problem();
    return request;
}

} // namespace AES67::Control
