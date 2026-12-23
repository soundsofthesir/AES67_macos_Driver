//
// ControlRequests.h
// AES67 macOS Driver
// Requests that change the driver, and their results: "aesq" (Docs/ControlChannel-Plan.md).
//

#pragma once

#include "Refusal.h"
#include "../Json.h"
#include "../../Shared/Types.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace AES67::Control {

/// The device's custom Core Audio property for requests, a CFString. A write
/// is one request, a read gives the last results.
inline constexpr uint32_t kRequestsPropertySelector = 0x61657371;  ///< 'aesq'

/// The command that reads streams.json again without a restart.
inline constexpr const char* kReloadCommand = "reload";

/// A longer request is refused before its key is looked at.
inline constexpr size_t kMaxRequestBytes = 64u << 10;
inline constexpr size_t kMaxRequestIDBytes = 64;
inline constexpr size_t kMaxWaitingRequests = 16;
inline constexpr size_t kMaxResults = 32;
/// The key: 32 random bytes in hexadecimal.
inline constexpr size_t kKeyCharacters = 64;

/// Whether `text` has the form of a key. A program checks that before it sends
/// what it read from the key file.
bool isKey(std::string_view text);

/// A request as it is written to "aesq": the key, the ID and the JSON, with a
/// line break between them. The ID has its own line so that the driver can
/// answer a request that it can't queue without reading the JSON.
/// @param id 1 to kMaxRequestIDBytes letters, digits and hyphens, another one for each request
std::string makeRequest(std::string_view key, std::string_view id, std::string_view command);
/// The same for a command with fields of its own (ChangeRequests.h).
std::string makeRequest(std::string_view key, std::string_view id, const JsonValue& command);

/// A stream that "add" made. The names and the numbers are those of "aesl".
struct AddedStream {
    StreamID id;
    std::string name;
    std::string group;
    uint16_t port{0};
    uint16_t firstDeviceChannel{0};  ///< from 0
    uint16_t channels{0};
};

/// What a command did.
struct CommandResult {
    struct Streams {
        size_t kept{0};       ///< the same as before: they play on
        size_t stopped{0};    ///< gone from the file, or different in it
        size_t started{0};    ///< new in the file, or different in it
        size_t notLoaded{0};  ///< turned on in the file but not loaded, or not readable: "aesl" says why
        size_t unreadable{0};  ///< how many of those are entries that can't be read
    };
    bool applied{false};
    std::string code;                       ///< why it wasn't applied, one of RefusalCode or ""
    std::string reason;                     ///< the same in words for the user
    /// Whether streams.json has the change, after "add" and "remove". Without
    /// that the streams are changed only until the next reload or restart.
    std::optional<bool> saved;
    std::string saveProblem;                ///< why it isn't saved, in words for the user
    std::vector<AddedStream> added;
    std::vector<std::string> needsRestart;  ///< settings that changed and wait for a restart of Core Audio
    std::optional<Streams> streams;

    static CommandResult refused(std::string why) { return refused(Refusal{"", std::move(why)}); }
    static CommandResult refused(Refusal refusal) {
        CommandResult result;
        result.code = std::move(refusal.code);
        result.reason = std::move(refusal.reason);
        return result;
    }
};

/// One result as it is in "aesq".
std::string toText(const std::string& id, const CommandResult& result);

/// The requests that wait and the last results.
///
/// submit() is called from Core Audio's property setter, where a slow call can
/// stop the device's sound. It reads no JSON and no file, and its lock is held
/// only to copy a text. Any thread but an audio thread may call in here.
class RequestQueue {
public:
    struct Request {
        std::string id;
        std::string json;
    };

    enum class Answer {
        Queued,    ///< next() gives it
        Answered,  ///< its result is there already: the queue is full or closed
        Repeated,  ///< a request with this ID waits, runs or has a result. It isn't run again
        TooLong,
        WrongKey,
        Malformed,  ///< it has the key, but no ID that can be used
    };

    /// Without a key every request is refused. Call it before any other thread
    /// uses the queue.
    void setKey(std::string key) { key_ = std::move(key); }

    /// Takes a request, or keeps nothing of it: TooLong, WrongKey and Malformed
    /// leave the queue and the results as they were.
    Answer submit(std::string_view text);

    /// The next request to run, if any. Its ID stays known until finish().
    std::optional<Request> next();
    void finish(const std::string& id, const CommandResult& result);

    /// Refuses what waits and all that comes later. The one that runs may finish.
    void close();

    /// The results, the oldest first: {"results": [...]}.
    std::string resultsText() const;

private:
    struct Result {
        std::string id;
        std::string text;
    };
    static Result refusal(const std::string& id, const char* why);
    void addResult(Result result);            // with mutex_ held
    bool isKnown(std::string_view id) const;  // with mutex_ held

    std::string key_;
    mutable std::mutex mutex_;
    std::deque<Request> waiting_;
    std::optional<std::string> running_;
    std::deque<Result> results_;
    bool closed_{false};
};

/// The "command" of a request's JSON, or nullopt if that isn't valid.
std::optional<std::string> commandOf(std::string_view json);

} // namespace AES67::Control
