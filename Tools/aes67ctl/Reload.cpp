/// @file Reload.cpp
/// @brief Asks the running driver for a change.

#include "Reload.h"
#include "../../Driver/SDPParser.h"
#include "../../NetworkEngine/Control/ControlMessages.h"
#include "../../NetworkEngine/Json.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <cmath>

namespace AES67 {
namespace Ctl {

namespace {

constexpr auto kLookAgainAfter = std::chrono::milliseconds(100);
constexpr int kLooks = 100;           // 10 s
constexpr size_t kMaxReason = 512;    // of the driver's text
constexpr size_t kMaxSetting = 64;    // of a setting's name, or an address

using State = ReloadAnswer::State;

ReloadAnswer failed(State state, const std::string& problem) { return {state, problem, {}}; }

/// Reads the counts of a result; false if one is missing.
bool readStreams(const JsonValue* json, Control::CommandResult::Streams& streams) {
    const auto read = [json](const char* name, size_t& count) {
        const JsonValue* const value = json ? json->find(name) : nullptr;
        const auto number = value ? value->asUInt64() : std::nullopt;
        count = static_cast<size_t>(number.value_or(0));
        return number.has_value();
    };
    return read("kept", streams.kept) && read("stopped", streams.stopped) && read("started", streams.started) &&
           read("notLoaded", streams.notLoaded) && read("unreadable", streams.unreadable);
}

/// Reads what tells the new streams of a result apart.
std::vector<Control::AddedStream> readAdded(const JsonValue* json) {
    std::vector<Control::AddedStream> added;
    if (!json || !json->asArray()) return added;
    for (const auto& item : *json->asArray()) {
        const JsonValue* const id = item.find("streamID");
        const JsonValue* const group = item.find("connectionAddress");
        const JsonValue* const port = item.find("port");
        const auto number = port ? port->asUInt64() : std::nullopt;
        if (!id || !id->asString() || !group || !group->asString() || !number || *number > UINT16_MAX) continue;
        Control::AddedStream stream;
        stream.id = StreamID(*id->asString());
        stream.group = forLog(*group->asString(), kMaxSetting);
        stream.port = static_cast<uint16_t>(*number);
        if (!stream.id.isNull()) added.push_back(std::move(stream));
    }
    return added;
}

ReloadAnswer readResult(const JsonValue& json) {
    const JsonValue* const applied = json.find("applied");
    if (!applied || !applied->asBool()) return failed(State::NoAnswer, "the driver's result can't be read");
    if (!*applied->asBool()) {
        const JsonValue* const reason = json.find("reason");
        return failed(State::Refused, reason && reason->asString() ? forLog(*reason->asString(), kMaxReason)
                                                                   : "the driver refused, without a reason");
    }
    ReloadAnswer answer;
    answer.state = State::Applied;
    answer.result.applied = true;
    Control::CommandResult::Streams streams;
    if (readStreams(json.find("streams"), streams)) answer.result.streams = streams;
    if (const JsonValue* const saved = json.find("saved")) answer.result.saved = saved->asBool();
    const JsonValue* const saveProblem = json.find("saveProblem");
    if (saveProblem && saveProblem->asString()) answer.result.saveProblem = forLog(*saveProblem->asString(), kMaxReason);
    answer.result.added = readAdded(json.find("added"));
    const JsonValue* const settings = json.find("needsRestart");
    if (settings && settings->asArray()) {
        for (const auto& setting : *settings->asArray()) {
            if (setting.asString()) answer.result.needsRestart.push_back(forLog(*setting.asString(), kMaxSetting));
        }
    }
    return answer;
}

/// The result with this ID, once the driver has it.
std::optional<ReloadAnswer> findResult(const PropertyText& text, const std::string& id) {
    const auto json = text.state == PropertyText::State::Read ? JsonValue::parse(text.text) : std::nullopt;
    const JsonValue* const results = json ? json->find("results") : nullptr;
    if (!results || !results->asArray()) return std::nullopt;
    for (const auto& result : *results->asArray()) {
        const JsonValue* const found = result.find("id");
        if (found && found->asString() && *found->asString() == id) return readResult(result);
    }
    return std::nullopt;
}

/// Sends the request, with the key read again if the driver refuses the first one. "" if it took it.
std::string send(const ReloadSources& sources, const std::string& id, const JsonValue& request) {
    for (int i = 0; i < 2; ++i) {
        std::string problem;
        const auto key = sources.readKey(&problem);
        if (!key) return "the driver's key can't be read: " + problem;
        // Any other file must not go to Core Audio
        if (!Control::isKey(*key)) return "the driver's key file doesn't have a key";
        switch (sources.write(Control::makeRequest(*key, id, request))) {
            case RequestAnswer::Taken: return "";
            case RequestAnswer::Failed: return "Core Audio didn't pass the request on";
            case RequestAnswer::WrongKey: break;
        }
    }
    return "the driver refused the key";
}

std::string countText(size_t count, const char* one, const char* more) {
    return std::to_string(count) + " " + (count == 1 ? one : more);
}

}  // namespace

std::string whyNoCommand(const PropertyText& info, const std::string& command) {
    if (info.state == PropertyText::State::Missing) return "the driver isn't loaded, or is too old to reload";
    if (info.state == PropertyText::State::Failed) return "Core Audio gives no answer about the driver";
    const auto json = JsonValue::parse(info.text);
    const JsonValue* const major = json ? json->find("protocolMajor") : nullptr;
    if (!major || !major->asInt64()) return "what the driver says can't be read";
    if (*major->asInt64() != Control::kProtocolMajor) return "the driver and this aes67ctl are of different versions";
    // An older driver, or one without a key
    return hasCommand(*json, command) ? "" : "the driver takes no changes while it runs";
}

ReloadAnswer reloadStreams(const ReloadSources& sources) {
    const std::string command = Control::kReloadCommand;
    return askDriver(sources, command, JsonValue::object().add("command", JsonValue::string(command)));
}

ReloadAnswer askDriver(const ReloadSources& sources, const std::string& command, const JsonValue& request) {
    if (const std::string why = whyNoCommand(sources.read(Control::kInfoPropertySelector), command); !why.empty()) {
        return failed(State::Unavailable, why);
    }
    const std::string id = sources.newID();
    if (const std::string why = send(sources, id, request); !why.empty()) return failed(State::Unavailable, why);
    for (int i = 0; i < kLooks; ++i) {
        if (i > 0) sources.sleep(kLookAgainAfter);
        if (const auto answer = findResult(sources.read(Control::kRequestsPropertySelector), id)) return *answer;
    }
    return failed(State::NoAnswer, std::string("the driver gave no result within 10 s, so it isn't known whether it ") +
                                       (command == Control::kReloadCommand ? "read the file" : "made the change"));
}

std::vector<std::string> reloadLines(const Control::CommandResult& result) {
    std::vector<std::string> lines;
    if (result.streams) {
        const auto& streams = *result.streams;
        lines.push_back(countText(streams.started, "stream", "streams") + " started, " +
                        std::to_string(streams.stopped) + " stopped, " + std::to_string(streams.kept) + " unchanged");
        if (streams.unreadable > 0) {
            const bool one = streams.unreadable == 1;
            lines.push_back(countText(streams.unreadable, "entry", "entries") + " in streams.json can't be read, so " +
                            (one ? "its stream doesn't" : "their streams don't") +
                            " run. A field is missing, has the wrong type or doesn't fit. The driver's log "
                            "names the field, and the stream if its entry has a name");
        }
        if (streams.notLoaded > streams.unreadable) {
            lines.push_back(countText(streams.notLoaded - streams.unreadable, "stream", "streams") +
                            " not loaded. aes67ctl status shows which");
        }
    }
    std::string settings;
    for (const auto& setting : result.needsRestart) settings += (settings.empty() ? "" : ", ") + setting;
    if (!settings.empty()) {
        lines.push_back("changed, but only used after a restart: " + settings + ". Run: sudo aes67ctl restart");
    }
    return lines;
}

bool printReload(const ReloadAnswer& answer, std::ostream& out, std::ostream& err) {
    if (answer.state == State::Applied) {
        for (const auto& line : reloadLines(answer.result)) out << "reload   " << line << std::endl;
        return !answer.result.streams || answer.result.streams->notLoaded == 0;
    }
    err << (answer.state == State::NoAnswer ? "" : "not reloaded: ") << answer.problem;
    // A restart with a file that the driver refuses would stop its streams
    if (answer.state != State::Refused) {
        err << ". To load the file with a restart, which interrupts all sound: sudo aes67ctl restart";
    }
    err << std::endl;
    return false;
}

std::string whyRestartToo(const Control::CommandResult& result, bool setsUpPtp) {
    std::string why;
    for (const auto& setting : result.needsRestart) {
        if (setting == "sampleRate") return "the device has to take the sample rate of the streams";
        if (setsUpPtp && setting == "ptp.json") why = "ptp.json changed since the driver read it";
    }
    return why;
}

std::string longerPacketsText(const std::vector<SavedStreamEntry>& entries, const std::optional<OutputLatency>& now) {
    if (!now) return "";
    uint32_t longest = 0;
    std::string group;
    for (const auto& entry : entries) {
        if (!entry.config || !entry.config->enabled || Setup::directionOf(entry) != Setup::Direction::Send) continue;
        const SDPSession& sdp = entry.config->sdp;
        // The driver doesn't load a stream at another rate
        if (std::abs(static_cast<double>(sdp.sampleRate) - now->sampleRate) >= 1.0) continue;
        if (const uint32_t frames = framesPerPacket(sdp); frames > longest) {
            longest = frames;
            group = sdp.connectionAddress;
        }
    }
    if (longest <= now->frames) return "";
    return "the packets of the send stream on " + forLog(group, 64) + " have " + std::to_string(longest) +
           " samples, more than the output latency of AES67 Device (" + std::to_string(now->frames) +
           "). Sound to and from the device can stop for a moment";
}

}  // namespace Ctl
}  // namespace AES67
