//
// ControlRequests.cpp
// AES67 macOS Driver
//

#include "ControlRequests.h"
#include "ControlMessages.h"
#include "../Json.h"
#include <algorithm>
#include <utility>

namespace AES67::Control {

namespace {

constexpr const char* kStopping = "The driver is stopping";

/// Whether both are the same. The time it takes doesn't tell how much of
/// `given` is right. The key's length is no secret.
bool isSameKey(std::string_view given, std::string_view key) {
    if (key.size() != kKeyCharacters || given.size() != key.size()) return false;
    volatile unsigned char difference = 0;
    for (size_t i = 0; i < key.size(); ++i) {
        difference = static_cast<unsigned char>(difference | (static_cast<unsigned char>(given[i]) ^
                                                              static_cast<unsigned char>(key[i])));
    }
    return difference == 0;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isRequestID(std::string_view id) {
    return !id.empty() && id.size() <= kMaxRequestIDBytes && std::all_of(id.begin(), id.end(), [](char c) {
        return isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
    });
}

} // namespace

bool isKey(std::string_view text) {
    return text.size() == kKeyCharacters &&
           std::all_of(text.begin(), text.end(), [](char c) { return isDigit(c) || (c >= 'a' && c <= 'f'); });
}

std::string makeRequest(std::string_view key, std::string_view id, std::string_view command) {
    return makeRequest(key, id, JsonValue::object().add("command", JsonValue::string(std::string(command))));
}

std::string makeRequest(std::string_view key, std::string_view id, const JsonValue& command) {
    std::string text(key);
    text.append("\n").append(id).append("\n");
    return text + command.dump(0);
}

std::string toText(const std::string& id, const CommandResult& result) {
    JsonValue json = JsonValue::object();
    json.add("id", JsonValue::string(id)).add("applied", JsonValue::boolean(result.applied));
    if (!result.code.empty()) json.add("code", JsonValue::string(result.code));
    if (!result.reason.empty()) json.add("reason", JsonValue::string(safeReason(result.reason)));
    if (result.saved) json.add("saved", JsonValue::boolean(*result.saved));
    if (!result.saveProblem.empty()) json.add("saveProblem", JsonValue::string(safeReason(result.saveProblem)));
    if (!result.added.empty()) {
        JsonValue added = JsonValue::array();
        for (const auto& stream : result.added) {
            added.push(JsonValue::object()
                           .add("streamID", JsonValue::string(stream.id.toString()))
                           .add("sessionName", JsonValue::string(safeName(stream.name)))
                           .add("connectionAddress", JsonValue::string(stream.group))
                           .add("port", JsonValue::number(int{stream.port}))
                           .add("deviceChannelStart", JsonValue::number(int{stream.firstDeviceChannel}))
                           .add("numChannels", JsonValue::number(int{stream.channels})));
        }
        json.add("added", std::move(added));
    }
    if (result.streams) {
        const auto count = [](size_t value) { return JsonValue::number(static_cast<uint64_t>(value)); };
        json.add("streams", JsonValue::object()
                                .add("kept", count(result.streams->kept))
                                .add("stopped", count(result.streams->stopped))
                                .add("started", count(result.streams->started))
                                .add("notLoaded", count(result.streams->notLoaded))
                                .add("unreadable", count(result.streams->unreadable)));
    }
    JsonValue settings = JsonValue::array();
    for (const auto& setting : result.needsRestart) settings.push(JsonValue::string(setting));
    return json.add("needsRestart", std::move(settings)).dump(0);
}

std::optional<std::string> commandOf(std::string_view json) {
    const auto request = JsonValue::parse(json);
    const JsonValue* const command = request ? request->find("command") : nullptr;
    if (!command || !command->asString()) return std::nullopt;
    return *command->asString();
}

RequestQueue::Answer RequestQueue::submit(std::string_view text) {
    if (text.size() > kMaxRequestBytes) return Answer::TooLong;
    const size_t keyEnd = text.find('\n');
    if (!isSameKey(text.substr(0, keyEnd), key_)) return Answer::WrongKey;

    const std::string_view rest = keyEnd == std::string_view::npos ? std::string_view{} : text.substr(keyEnd + 1);
    const size_t idEnd = rest.find('\n');
    const std::string_view id = rest.substr(0, idEnd);
    if (idEnd == std::string_view::npos || !isRequestID(id)) return Answer::Malformed;
    Request request{std::string(id), std::string(rest.substr(idEnd + 1))};
    // Before the lock, as are all results
    Result stopping = refusal(request.id, kStopping);
    Result full = refusal(request.id, "Too many requests are waiting. Try again later");

    std::lock_guard<std::mutex> lock(mutex_);
    if (isKnown(id)) return Answer::Repeated;
    if (closed_) {
        addResult(std::move(stopping));
        return Answer::Answered;
    }
    if (waiting_.size() >= kMaxWaitingRequests) {
        addResult(std::move(full));
        return Answer::Answered;
    }
    waiting_.push_back(std::move(request));
    return Answer::Queued;
}

std::optional<RequestQueue::Request> RequestQueue::next() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (waiting_.empty()) return std::nullopt;
    Request request = std::move(waiting_.front());
    waiting_.pop_front();
    running_ = request.id;
    return request;
}

void RequestQueue::finish(const std::string& id, const CommandResult& result) {
    Result ready{id, toText(id, result)};
    std::lock_guard<std::mutex> lock(mutex_);
    running_.reset();
    addResult(std::move(ready));
}

void RequestQueue::close() {
    std::deque<Request> left;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        left.swap(waiting_);
    }
    std::vector<Result> results;
    for (const auto& request : left) results.push_back(refusal(request.id, kStopping));
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& result : results) addResult(std::move(result));
}

std::string RequestQueue::resultsText() const {
    std::string text = "{\"results\":[";
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& result : results_) {
        if (&result != &results_.front()) text += ',';
        text += result.text;
    }
    return text + "]}";
}

RequestQueue::Result RequestQueue::refusal(const std::string& id, const char* why) {
    return {id, toText(id, CommandResult::refused(why))};
}

void RequestQueue::addResult(Result result) {
    results_.push_back(std::move(result));
    if (results_.size() > kMaxResults) results_.pop_front();
}

bool RequestQueue::isKnown(std::string_view id) const {
    const auto hasID = [&](const auto& item) { return item.id == id; };
    return running_ == id || std::any_of(waiting_.begin(), waiting_.end(), hasID) ||
           std::any_of(results_.begin(), results_.end(), hasID);
}

} // namespace AES67::Control
