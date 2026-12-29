//
// ControlMessages.cpp
// AES67 macOS Driver
//

#include "ControlMessages.h"
#include <cstddef>
#include <limits>
#include <string_view>
#include <utility>

namespace AES67::Control {

namespace {

/// Bytes in the valid UTF-8 character that `text` starts with, or 0 if it
/// starts with none (RFC 3629: no overlong forms, no surrogates, nothing
/// above U+10FFFF).
size_t characterLength(std::string_view text) {
    const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    const unsigned char first = byte(0);
    if (first < 0x80) return 1;

    size_t length = 0;
    // What the second byte may be; every later one is 0x80 to 0xBF
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    if (first >= 0xC2 && first <= 0xDF) {
        length = 2;
    } else if (first >= 0xE0 && first <= 0xEF) {
        length = 3;
        if (first == 0xE0) low = 0xA0;
        if (first == 0xED) high = 0x9F;
    } else if (first >= 0xF0 && first <= 0xF4) {
        length = 4;
        if (first == 0xF0) low = 0x90;
        if (first == 0xF4) high = 0x8F;
    } else {
        return 0;
    }
    if (text.size() < length || byte(1) < low || byte(1) > high) return 0;
    for (size_t i = 2; i < length; ++i) {
        if (byte(i) < 0x80 || byte(i) > 0xBF) return 0;
    }
    return length;
}

/// Bytes that JsonValue writes for a character of `length` bytes starting
/// with `first`.
size_t writtenLength(char first, size_t length) {
    switch (first) {
        case '"':
        case '\\':
        case '\b':
        case '\f':
        case '\n':
        case '\r':
        case '\t': return 2;
        default: return static_cast<unsigned char>(first) < 0x20 ? 6 : length;
    }
}

/// `text` as a message may hold it: each byte that isn't part of a valid
/// character as U+FFFD, and cut to `limit` bytes as written (see
/// kMaxTextBytes). The JSON writer passes bytes through, and Core Audio's text
/// type and the apps' JSON readers refuse a whole message for one bad byte.
std::string safeText(std::string_view text, size_t limit = kMaxTextBytes) {
    constexpr std::string_view kReplacement = "\xEF\xBF\xBD";
    constexpr std::string_view kCutMark = "\xE2\x80\xA6";
    std::string out;
    size_t written = 0;
    size_t cutAt = 0;  // how much of `out` leaves room for the mark
    while (!text.empty()) {
        const size_t length = characterLength(text);
        const std::string_view character = length == 0 ? kReplacement : text.substr(0, length);
        written += writtenLength(character[0], character.size());
        if (written > limit) {
            out.resize(cutAt);
            out += kCutMark;
            break;
        }
        out += character;
        if (written + kCutMark.size() <= limit) cutAt = out.size();
        text.remove_prefix(length == 0 ? 1 : length);
    }
    return out;
}

JsonValue textValue(std::string_view text) { return JsonValue::string(safeText(text)); }

/// Lists in an entry's "sdp" with no limit of their own that no app needs
/// (see ListedStream::entry).
bool isLeftOut(std::string_view key) { return key == "customAttributes" || key == "otherRefClocks"; }

/// A streams.json entry fit for a message: safe texts, and null for a number
/// too large for a double, which JSON readers may refuse.
JsonValue safeEntry(const JsonValue& value) {
    if (const std::string* text = value.asString()) return textValue(*text);
    if (const JsonValue::Array* items = value.asArray()) {
        JsonValue result = JsonValue::array();
        for (const auto& item : *items) result.push(safeEntry(item));
        return result;
    }
    if (const JsonValue::Object* members = value.asObject()) {
        JsonValue result = JsonValue::object();
        for (const auto& member : *members) {
            if (!isLeftOut(member.key)) result.add(safeText(member.key), safeEntry(member.value));
        }
        return result;
    }
    if (value.type() == JsonValue::Type::Number && !value.asDouble()) return JsonValue();
    return value;
}

/// Adds `value` unless there is none or it isn't finite.
void addIfFinite(JsonValue& json, const char* key, std::optional<double> value) {
    if (!value) return;
    JsonValue number = JsonValue::number(*value);
    if (!number.isNull()) json.add(key, std::move(number));
}

/// One line per field and no indentation: these are read by programs, and
/// the largest are long.
std::string compact(const JsonValue& json) { return json.dump(0); }

const char* nameOf(ClockSource source) {
    switch (source) {
        case ClockSource::Internal: return "internal";
        case ClockSource::Stream: return "stream";
        case ClockSource::Ptp: return "ptp";
    }
    return "internal";
}

const char* nameOf(PtpState state) {
    switch (state) {
        case PtpState::Acquiring: return "acquiring";
        case PtpState::Locked: return "locked";
        case PtpState::Holdover: return "holdover";
    }
    return "acquiring";
}

const char* nameOf(StreamState state) {
    switch (state) {
        case StreamState::Running: return "running";
        case StreamState::WaitingForIO: return "waitingForIO";
        case StreamState::StartFailed: return "startFailed";
    }
    return "startFailed";
}

JsonValue toJSON(const ClockStatus& clock) {
    JsonValue json = JsonValue::object();
    json.add("source", JsonValue::string(nameOf(clock.source)));
    addIfFinite(json, "sampleRate", clock.sampleRate);
    json.add("stable", JsonValue::boolean(clock.stable))
        .add("domain", JsonValue::number(static_cast<uint64_t>(clock.domain)));
    return json;
}

JsonValue toJSON(const PtpStatus& ptp) {
    JsonValue json = JsonValue::object();
    json.add("state", JsonValue::string(nameOf(ptp.state)))
        .add("domain", JsonValue::number(static_cast<uint64_t>(ptp.domain)))
        .add("receiving", JsonValue::boolean(ptp.receiving));
    if (ptp.grandmaster) json.add("grandmaster", textValue(*ptp.grandmaster));
    json.add("isGrandmaster", JsonValue::boolean(ptp.isGrandmaster));
    addIfFinite(json, "offsetSamples", ptp.offsetSamples);
    addIfFinite(json, "pathDelayNs", ptp.pathDelayNs);
    const auto addSentence = [&json](const char* key, const std::optional<std::string>& text) {
        if (text) json.add(key, JsonValue::string(safeText(*text, kMaxReasonBytes)));
    };
    addSentence("ignoredGrandmaster", ptp.ignoredGrandmaster);
    addSentence("otherDomain", ptp.otherDomain);
    if (ptp.domainWithClock) {
        json.add("domainWithClock", JsonValue::number(static_cast<uint64_t>(*ptp.domainWithClock)));
    }
    addSentence("pathDelayReport", ptp.pathDelayReport);
    if (ptp.networkInterface) json.add("networkInterface", textValue(*ptp.networkInterface));
    json.add("fixedInterface", JsonValue::boolean(ptp.fixedInterface));
    if (ptp.timeConfirmed) json.add("timeConfirmed", JsonValue::boolean(*ptp.timeConfirmed));
    addIfFinite(json, "largestPossibleErrorNs", ptp.largestPossibleErrorNs);
    return json;
}

JsonValue toJSON(const ReceiveCounters& counters) {
    JsonValue json = JsonValue::object();
    json.add("packetsReceived", JsonValue::number(counters.packetsReceived))
        .add("packetsLost", JsonValue::number(counters.packetsLost))
        .add("malformedPackets", JsonValue::number(counters.malformedPackets))
        .add("outOfOrderPackets", JsonValue::number(counters.outOfOrderPackets))
        .add("bytesReceived", JsonValue::number(counters.bytesReceived))
        .add("lateDrops", JsonValue::number(counters.lateDrops))
        .add("earlyDrops", JsonValue::number(counters.earlyDrops))
        .add("foreignDrops", JsonValue::number(counters.foreignDrops))
        .add("missedPlayout", JsonValue::number(counters.missedPlayout))
        .add("reanchors", JsonValue::number(counters.reanchors));
    if (counters.lastPacketAgeMs) json.add("lastPacketAgeMs", JsonValue::number(*counters.lastPacketAgeMs));
    addIfFinite(json, "smallestMarginMs", counters.smallestMarginMs);
    if (const auto& wrong = counters.wrongFormat) {
        json.add("wrongFormat", JsonValue::object()
                                    .add("payloadType", JsonValue::number(static_cast<uint64_t>(wrong->payloadType)))
                                    .add("payloadBytes", JsonValue::number(static_cast<uint64_t>(wrong->payloadBytes))));
    }
    return json;
}

JsonValue toJSON(const SendCounters& counters) {
    return JsonValue::object()
        .add("packetsSent", JsonValue::number(counters.packetsSent))
        .add("sendErrors", JsonValue::number(counters.sendErrors))
        .add("bytesSent", JsonValue::number(counters.bytesSent))
        .add("packetsSkipped", JsonValue::number(counters.packetsSkipped));
}

JsonValue toJSON(const StreamStatus& stream) {
    const bool sends = std::holds_alternative<SendCounters>(stream.counters);
    JsonValue json = JsonValue::object();
    json.add("id", JsonValue::string(stream.id.toString()))
        .add("direction", JsonValue::string(sends ? "send" : "receive"))
        .add("state", JsonValue::string(nameOf(stream.state)))
        .add("connected", JsonValue::boolean(stream.connected));
    if (stream.networkInterface) json.add("networkInterface", textValue(*stream.networkInterface));
    if (stream.runningForMs) json.add("runningForMs", JsonValue::number(*stream.runningForMs));
    if (stream.nextTryInMs) json.add("nextTryInMs", JsonValue::number(*stream.nextTryInMs));
    json.add("counters", std::visit([](const auto& counters) { return toJSON(counters); }, stream.counters));
    return json;
}

JsonValue toJSON(const ListedStream& stream) {
    JsonValue json = JsonValue::object();
    json.add("entry", safeEntry(stream.entry)).add("readable", JsonValue::boolean(stream.readable));
    if (stream.notRunningReason) {
        json.add("notRunningReason", JsonValue::string(safeText(*stream.notRunningReason, kMaxReasonBytes)));
    }
    return json;
}

template <typename Stream>
JsonValue toJSON(const std::vector<Stream>& streams) {
    JsonValue json = JsonValue::array();
    for (const auto& stream : streams) json.push(toJSON(stream));
    return json;
}

} // namespace

std::string toText(const DriverInfo& info) {
    JsonValue commands = JsonValue::array();
    for (const auto& command : info.commands) commands.push(textValue(command));
    return compact(JsonValue::object()
                       .add("protocolMajor", JsonValue::number(info.protocolMajor))
                       .add("protocolMinor", JsonValue::number(info.protocolMinor))
                       .add("commands", std::move(commands))
                       .add("loadID", textValue(info.loadID)));
}

std::string toText(const DriverStatus& status) {
    JsonValue json = JsonValue::object();
    json.add("madeAtMs", JsonValue::number(status.madeAtMs)).add("clock", toJSON(status.clock));
    if (status.ptp) json.add("ptp", toJSON(*status.ptp));
    if (status.outputLatencySamples) {
        json.add("outputLatencySamples", JsonValue::number(uint64_t{*status.outputLatencySamples}));
    }
    json.add("streams", toJSON(status.streams));
    return compact(json);
}

std::string toText(const StreamList& list) {
    return compact(JsonValue::object()
                       .add("revision", JsonValue::number(list.revision))
                       .add("streams", toJSON(list.streams)));
}

std::string safeReason(const std::string& text) { return safeText(text, kMaxReasonBytes); }
std::string safeName(const std::string& text) { return safeText(text); }

bool isUtf8(std::string_view text) {
    while (!text.empty()) {
        const size_t length = characterLength(text);
        if (length == 0) return false;
        text.remove_prefix(length);
    }
    return true;
}

std::string toText(const StreamDescriptions& descriptions) {
    JsonValue json = JsonValue::array();
    for (const auto& description : descriptions.descriptions) {
        // One that isn't valid UTF-8 can't be written as it is announced
        if (safeText(description.sdp, std::numeric_limits<size_t>::max()) != description.sdp) continue;
        JsonValue sdp = JsonValue::string(description.sdp);
        if (sdp.dump(0).size() > kMaxDescriptionBytes + 2) continue;  // 2 for the quotes
        json.push(JsonValue::object()
                      .add("id", JsonValue::string(description.id.toString()))
                      .add("sdp", std::move(sdp)));
    }
    return compact(JsonValue::object().add("descriptions", std::move(json)));
}

} // namespace AES67::Control
