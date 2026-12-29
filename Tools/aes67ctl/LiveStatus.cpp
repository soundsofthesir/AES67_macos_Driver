/// @file LiveStatus.cpp
/// @brief Reads the running driver's own status over its control channel.

#include "LiveStatus.h"
#include "../../NetworkEngine/Control/ControlRequests.h"
#include "../../NetworkEngine/Json.h"
#include <algorithm>
#include <initializer_list>
#include <limits>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr auto kReadAgainAfter = std::chrono::milliseconds(100);
constexpr int kReads = 30;  // 3 s. The driver makes one each second while someone reads
constexpr const char* kUsesLog = ", so the ptp line comes from the log";

/// Reads the fields of one JSON object. ok() is false once one that must be
/// there is missing, or any has the wrong type.
class Fields {
public:
    explicit Fields(const JsonValue* json) : json_(json && json->asObject() ? json : nullptr), ok_(json_ != nullptr) {}

    bool ok() const { return ok_; }
    void fail() { ok_ = false; }

    const JsonValue* find(const char* key) const { return json_ ? json_->find(key) : nullptr; }

    void flag(const char* key, bool& out) { take(find(key) ? find(key)->asBool() : std::nullopt, out); }

    template <typename T>
    void count(const char* key, T& out) {
        const auto value = find(key) ? find(key)->asUInt64() : std::nullopt;
        take(value && *value <= std::numeric_limits<T>::max() ? value : std::nullopt, out);
    }

    /// One of the names that `values` pairs with what they mean
    template <typename T>
    void name(const char* key, std::initializer_list<std::pair<const char*, T>> values, T& out) {
        const std::string* text = find(key) ? find(key)->asString() : nullptr;
        for (const auto& [name, value] : values) {
            if (text && *text == name) {
                out = value;
                return;
            }
        }
        ok_ = false;
    }

    // These may be missing
    void optionalText(const char* key, std::optional<std::string>& out) {
        if (!find(key)) return;
        const std::string* text = find(key)->asString();
        if (text) out = *text;
        ok_ = ok_ && text;
    }
    void optionalNumber(const char* key, std::optional<double>& out) {
        if (!find(key)) return;
        out = find(key)->asDouble();
        ok_ = ok_ && out;
    }

private:
    template <typename Value, typename T>
    void take(const std::optional<Value>& value, T& out) {
        if (value) out = static_cast<T>(*value);
        ok_ = ok_ && value;
    }

    const JsonValue* json_;
    bool ok_;
};

std::optional<int64_t> majorVersion(const std::string& text) {
    const auto json = JsonValue::parse(text);
    const JsonValue* major = json ? json->find("protocolMajor") : nullptr;
    return major ? major->asInt64() : std::nullopt;
}

bool readClock(const JsonValue* json, Control::ClockStatus& clock) {
    Fields fields(json);
    fields.name<Control::ClockSource>("source", {{"internal", Control::ClockSource::Internal},
                                                 {"stream", Control::ClockSource::Stream},
                                                 {"ptp", Control::ClockSource::Ptp}}, clock.source);
    std::optional<double> rate;
    fields.optionalNumber("sampleRate", rate);
    clock.sampleRate = rate.value_or(0.0);
    fields.flag("stable", clock.stable);
    fields.count("domain", clock.domain);
    return fields.ok();
}

bool readPtp(const JsonValue* json, Control::PtpStatus& ptp) {
    Fields fields(json);
    fields.name<Control::PtpState>("state", {{"acquiring", Control::PtpState::Acquiring},
                                             {"locked", Control::PtpState::Locked},
                                             {"holdover", Control::PtpState::Holdover}}, ptp.state);
    fields.count("domain", ptp.domain);
    fields.flag("receiving", ptp.receiving);
    fields.optionalText("grandmaster", ptp.grandmaster);
    fields.flag("isGrandmaster", ptp.isGrandmaster);
    fields.optionalNumber("offsetSamples", ptp.offsetSamples);
    fields.optionalNumber("pathDelayNs", ptp.pathDelayNs);
    fields.optionalText("ignoredGrandmaster", ptp.ignoredGrandmaster);
    fields.optionalText("otherDomain", ptp.otherDomain);
    fields.optionalText("pathDelayReport", ptp.pathDelayReport);
    if (fields.find("timeConfirmed")) fields.flag("timeConfirmed", ptp.timeConfirmed.emplace());
    fields.optionalNumber("largestPossibleErrorNs", ptp.largestPossibleErrorNs);
    return fields.ok();
}

bool readStream(const JsonValue& json, Control::StreamStatus& stream) {
    Fields fields(&json);
    std::optional<std::string> id;
    fields.optionalText("id", id);
    stream.id = StreamID(id.value_or(""));
    if (stream.id.isNull()) fields.fail();
    fields.name<Control::StreamState>("state", {{"running", Control::StreamState::Running},
                                                {"waitingForIO", Control::StreamState::WaitingForIO},
                                                {"startFailed", Control::StreamState::StartFailed}}, stream.state);
    fields.flag("connected", stream.connected);
    bool sends = false;
    fields.name<bool>("direction", {{"send", true}, {"receive", false}}, sends);

    Fields counters(fields.find("counters"));
    if (sends) {
        Control::SendCounters sent;
        counters.count("packetsSent", sent.packetsSent);
        counters.count("sendErrors", sent.sendErrors);
        counters.count("bytesSent", sent.bytesSent);
        counters.count("packetsSkipped", sent.packetsSkipped);
        stream.counters = sent;
    } else {
        Control::ReceiveCounters received;
        counters.count("packetsReceived", received.packetsReceived);
        counters.count("packetsLost", received.packetsLost);
        counters.count("malformedPackets", received.malformedPackets);
        counters.count("outOfOrderPackets", received.outOfOrderPackets);
        counters.count("bytesReceived", received.bytesReceived);
        counters.count("lateDrops", received.lateDrops);
        counters.count("earlyDrops", received.earlyDrops);
        counters.count("foreignDrops", received.foreignDrops);
        counters.count("missedPlayout", received.missedPlayout);
        counters.count("reanchors", received.reanchors);
        if (counters.find("lastPacketAgeMs")) counters.count("lastPacketAgeMs", received.lastPacketAgeMs.emplace());
        stream.counters = received;
    }
    return fields.ok() && counters.ok();
}

std::optional<Control::DriverStatus> parseStatus(const std::string& text) {
    const auto json = JsonValue::parse(text);
    if (!json) return std::nullopt;
    Control::DriverStatus status;
    Fields fields(&*json);
    fields.count("madeAtMs", status.madeAtMs);
    if (!fields.ok() || !readClock(fields.find("clock"), status.clock)) return std::nullopt;
    if (const JsonValue* ptp = fields.find("ptp"); ptp && !readPtp(ptp, status.ptp.emplace())) return std::nullopt;
    const JsonValue* streams = fields.find("streams");
    if (!streams || !streams->asArray()) return std::nullopt;
    for (const auto& item : *streams->asArray()) {
        if (!readStream(item, status.streams.emplace_back())) return std::nullopt;
    }
    return status;
}

std::optional<Control::StreamList> parseList(const std::string& text) {
    const auto json = JsonValue::parse(text);
    if (!json) return std::nullopt;
    Control::StreamList list;
    Fields fields(&*json);
    fields.count("revision", list.revision);
    const JsonValue* streams = fields.find("streams");
    if (!fields.ok() || !streams || !streams->asArray()) return std::nullopt;
    for (const auto& item : *streams->asArray()) {
        Control::ListedStream& stream = list.streams.emplace_back();
        Fields listed(&item);
        listed.flag("readable", stream.readable);
        listed.optionalText("notRunningReason", stream.notRunningReason);
        const JsonValue* entry = listed.find("entry");
        if (!listed.ok() || !entry) return std::nullopt;
        stream.entry = *entry;
    }
    return list;
}

LiveAnswer cannotUse(const std::string& why) { return {std::nullopt, why + kUsesLog}; }

}  // namespace

bool hasCommand(const JsonValue& info, const std::string& name) {
    const JsonValue* const commands = info.find("commands");
    if (!commands || !commands->asArray()) return false;
    return std::any_of(commands->asArray()->begin(), commands->asArray()->end(), [&name](const JsonValue& command) {
        return command.asString() && *command.asString() == name;
    });
}

LiveAnswer readLiveStatus(const LiveSources& sources) {
    using State = PropertyText::State;
    const PropertyText info = sources.read(Control::kInfoPropertySelector);
    if (info.state == State::Missing) return {};
    const std::string noAnswer = "Core Audio gives no answer about its status";
    const std::string damaged = "its status can't be read (damaged or incomplete)";
    if (info.state == State::Failed) return cannotUse(noAnswer);
    const auto major = majorVersion(info.text);
    if (!major) return cannotUse(damaged);
    if (*major != Control::kProtocolMajor) {
        return cannotUse("its status has format " + std::to_string(*major) + ", and this aes67ctl reads format " +
                         std::to_string(Control::kProtocolMajor));
    }

    std::optional<uint64_t> firstMadeAt;
    for (int i = 0; i < kReads; ++i) {
        if (i > 0) sources.sleep(kReadAgainAfter);
        const PropertyText text = sources.read(Control::kStatusPropertySelector);
        if (text.state != State::Read) return cannotUse(noAnswer);
        auto status = parseStatus(text.text);
        if (!status) return cannotUse(damaged);
        const uint64_t madeAt = status->madeAtMs;
        if (!firstMadeAt) firstMadeAt = madeAt;
        if (madeAt == *firstMadeAt) continue;
        // The driver makes both at once, so the list is now new as well
        const PropertyText listText = sources.read(Control::kStreamsPropertySelector);
        if (listText.state != State::Read) return cannotUse(noAnswer);
        auto list = parseList(listText.text);
        if (!list) return cannotUse(damaged);
        const bool canReload = hasCommand(*JsonValue::parse(info.text), Control::kReloadCommand);
        return {LiveStatus{std::move(*status), std::move(*list), canReload}, ""};
    }
    return cannotUse("its status is old, and it makes no new one");
}

}  // namespace Ctl
}  // namespace AES67
