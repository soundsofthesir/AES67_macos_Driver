//
// TestControlRequests.cpp
// AES67 macOS Driver
// Requests that change the driver (#27): which are taken, and their results.
//

#include "../NetworkEngine/Control/ControlRequests.h"
#include "../NetworkEngine/Json.h"
#include <iostream>
#include <string>
#include <vector>

using namespace AES67;
using namespace AES67::Control;
using Answer = RequestQueue::Answer;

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

const std::string kKey(kKeyCharacters, 'a');

std::string request(const std::string& id, const std::string& key = kKey) { return makeRequest(key, id, "reload"); }

std::vector<JsonValue> resultsIn(const RequestQueue& queue) {
    const auto json = JsonValue::parse(queue.resultsText());
    const JsonValue* results = json ? json->find("results") : nullptr;
    CHECK(results && results->asArray(), "the results should be JSON: " << queue.resultsText());
    return results && results->asArray() ? *results->asArray() : std::vector<JsonValue>{};
}

std::string textIn(const JsonValue& json, const char* key) {
    const JsonValue* value = json.find(key);
    return value && value->asString() ? *value->asString() : "";
}

CommandResult applied() {
    CommandResult result;
    result.applied = true;
    return result;
}

void testWrongRequestsLeaveNothing() {
    std::cout << "A request without the key, too long or without an ID leaves nothing" << std::endl;
    RequestQueue queue;
    queue.setKey(kKey);
    CHECK(queue.submit(request("before")) == Answer::Queued, "the right key is taken");
    queue.finish(queue.next()->id, applied());
    const std::string before = queue.resultsText();

    std::string lastWrong = kKey;
    lastWrong.back() = 'b';
    for (const std::string& key : {std::string(), std::string("a"), lastWrong, kKey + "a", kKey + " ",
                                   std::string(kKeyCharacters, 'A'), std::string(kKeyCharacters, '\0')}) {
        CHECK(queue.submit(request("one", key)) == Answer::WrongKey, "the key '" << key << "' is wrong");
    }
    CHECK(queue.submit("") == Answer::WrongKey, "an empty request has no key");
    // Refused for its length before its key is looked at, so also with the right one
    CHECK(queue.submit(request("one") + std::string(kMaxRequestBytes, ' ')) == Answer::TooLong, "too long");
    CHECK(queue.submit(std::string(kMaxRequestBytes + 1, 'x')) == Answer::TooLong, "too long, without a key");
    for (const std::string& rest : {"", "\n", "\nid", "\n\n{}", "\na b\n{}", "\na\"b\n{}", "\nid\r\n{}"}) {
        CHECK(queue.submit(kKey + rest) == Answer::Malformed, "'" << rest << "' has no ID that can be used");
    }
    CHECK(queue.submit(request(std::string(kMaxRequestIDBytes + 1, 'i'))) == Answer::Malformed, "the ID is too long");
    CHECK(!queue.next() && queue.resultsText() == before, "nothing is queued, and the results are as they were");
    CHECK(before.find(kKey) == std::string::npos, "the key is never in the results");
}

void testNoKey() {
    std::cout << "Without a key every request is refused" << std::endl;
    RequestQueue queue;
    CHECK(queue.submit(request("one", "")) == Answer::WrongKey && queue.submit(request("one")) == Answer::WrongKey,
          "no key is right, nor is none");
    CHECK(!isKey("") && !isKey(std::string(kKeyCharacters, 'g')) && isKey(kKey), "isKey()");
}

void testRepeatedID() {
    std::cout << "A repeated ID isn't run again" << std::endl;
    RequestQueue queue;
    queue.setKey(kKey);
    CHECK(queue.submit(request("one")) == Answer::Queued && queue.submit(request("one")) == Answer::Repeated,
          "while it waits");
    const auto running = queue.next();
    CHECK(running && running->id == "one" && commandOf(running->json) == "reload", "the request is whole");
    CHECK(queue.submit(request("one")) == Answer::Repeated && !queue.next(), "while it runs");
    queue.finish("one", CommandResult::refused("Not now"));
    const std::string results = queue.resultsText();
    CHECK(queue.submit(request("one")) == Answer::Repeated && !queue.next() && queue.resultsText() == results,
          "and once it has a result, which stays");
}

void testFullQueue() {
    std::cout << "A full queue refuses, and the last 32 results stay" << std::endl;
    RequestQueue queue;
    queue.setKey(kKey);
    CHECK(queue.submit(request("running")) == Answer::Queued && queue.next(), "one runs");
    for (size_t i = 0; i < kMaxWaitingRequests; ++i) {
        CHECK(queue.submit(request("wait-" + std::to_string(i))) == Answer::Queued, "request " << i << " waits");
    }
    CHECK(queue.submit(request("late")) == Answer::Answered, "one more is refused");
    auto results = resultsIn(queue);
    CHECK(results.size() == 1 && textIn(results[0], "id") == "late" && results[0].find("applied")->asBool() == false &&
              !textIn(results[0], "reason").empty(),
          "with a result that says why: " << queue.resultsText());

    queue.finish("running", applied());
    CHECK(queue.next()->id == "wait-0" && queue.submit(request("later")) == Answer::Queued, "then there is room again");

    for (size_t i = 0; i < kMaxResults; ++i) queue.finish("old-" + std::to_string(i), applied());
    results = resultsIn(queue);
    CHECK(results.size() == kMaxResults && textIn(results[0], "id") == "old-0", "the oldest results go first");
}

void testClose() {
    std::cout << "Once the driver stops, what waits is refused" << std::endl;
    RequestQueue queue;
    queue.setKey(kKey);
    queue.submit(request("running"));
    queue.next();
    queue.submit(request("waiting"));
    queue.close();
    CHECK(!queue.next(), "nothing more runs");
    queue.finish("running", applied());
    CHECK(queue.submit(request("late")) == Answer::Answered, "a later one is refused too");
    const auto results = resultsIn(queue);
    CHECK(results.size() == 3 && textIn(results[0], "id") == "waiting" && !textIn(results[0], "reason").empty() &&
              results[1].find("applied")->asBool() == true && textIn(results[2], "id") == "late",
          "each has its result: " << queue.resultsText());
}

void testResultText() {
    std::cout << "A result's text" << std::endl;
    CommandResult result = applied();
    result.streams = CommandResult::Streams{3, 1, 2, 4};
    result.needsRestart = {"latencyMs", "ptp.json"};
    CHECK(toText("an-id", result) == "{\n\"id\": \"an-id\",\n\"applied\": true,\n\"streams\": {\n\"kept\": 3,\n"
                                     "\"stopped\": 1,\n\"started\": 2,\n\"notLoaded\": 4,\n\"unreadable\": 0\n},\n"
                                     "\"needsRestart\": [\"latencyMs\", \"ptp.json\"]\n}",
          toText("an-id", result));
    const auto refused = JsonValue::parse(toText("b", CommandResult::refused("bad \xff " + std::string(2000, 'x'))));
    CHECK(refused && textIn(*refused, "reason").size() <= 512 &&
              textIn(*refused, "reason").rfind("bad \xEF\xBF\xBD x", 0) == 0,
          "a reason is cut, and valid UTF-8");
}

void testCommand() {
    std::cout << "Only JSON with a command is a request" << std::endl;
    for (const char* text : {"", "reload", "[]", "{}", "{\"command\": 1}", "{\"command\": \"reload\""}) {
        CHECK(!commandOf(text), "'" << text << "' has no command");
    }
    CHECK(commandOf("{\"command\": \"other\", \"new\": 1}") == "other", "unknown fields don't matter");
}

} // namespace

int main() {
    std::cout << "=== Control request tests (#27) ===" << std::endl;
    testWrongRequestsLeaveNothing();
    testNoKey();
    testRepeatedID();
    testFullQueue();
    testClose();
    testResultText();
    testCommand();
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
