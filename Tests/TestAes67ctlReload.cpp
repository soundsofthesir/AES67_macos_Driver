/// @file TestAes67ctlReload.cpp
/// @brief How aes67ctl asks the driver for a reload (#27), with a stand-in
/// that runs the driver's own request queue. Needs no driver.

#include "../Tools/aes67ctl/Reload.h"
#include "../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace AES67;
using namespace AES67::Ctl;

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

using State = ReloadAnswer::State;

const std::string kKey(Control::kKeyCharacters, 'a');
const std::string kNewKey(Control::kKeyCharacters, 'b');

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

/// Stands in for the driver, its key file and Core Audio
struct FakeDriver {
    PropertyText info{PropertyText::State::Read, R"({"protocolMajor": 1, "protocolMinor": 1, "commands": ["reload"]})"};
    std::string driverKey = kKey;
    std::vector<std::optional<std::string>> keyFile{kKey};  ///< what each read gives; the last one stays
    bool passesRequests = true;
    int answersAfter = 3;  ///< sleeps until the driver runs the request. -1: never
    Control::CommandResult result;
    std::optional<std::string> resultsText;  ///< in place of the queue's

    size_t keyReads = 0;
    std::vector<std::string> written;
    int sleeps = 0;

    ReloadAnswer reload() {
        Control::RequestQueue queue;
        queue.setKey(driverKey);
        ReloadSources sources;
        sources.read = [&](uint32_t selector) -> PropertyText {
            if (selector == Control::kInfoPropertySelector) return info;
            return {PropertyText::State::Read, resultsText.value_or(queue.resultsText())};
        };
        sources.readKey = [&](std::string* problem) {
            const auto key = keyFile[std::min(keyReads++, keyFile.size() - 1)];
            if (!key) *problem = "No such file or directory";
            return key;
        };
        sources.write = [&](const std::string& request) {
            written.push_back(request);
            if (!passesRequests) return RequestAnswer::Failed;
            return queue.submit(request) == Control::RequestQueue::Answer::WrongKey ? RequestAnswer::WrongKey
                                                                                    : RequestAnswer::Taken;
        };
        sources.newID = [] { return "request-1"; };
        sources.sleep = [&](std::chrono::milliseconds) {
            if (++sleeps != answersAfter) return;
            const auto request = queue.next();
            CHECK(request && Control::commandOf(request->json) == Control::kReloadCommand, "the request is a reload");
            if (request) queue.finish(request->id, result);
        };
        return reloadStreams(sources);
    }
};

Control::CommandResult applied(size_t kept, size_t stopped, size_t started, size_t notLoaded = 0,
                               size_t unreadable = 0) {
    Control::CommandResult result;
    result.applied = true;
    result.streams = Control::CommandResult::Streams{kept, stopped, started, notLoaded, unreadable};
    return result;
}

void testApplied() {
    std::cout << "The driver reloads" << std::endl;
    FakeDriver driver;
    driver.result = applied(3, 1, 2);
    driver.result.needsRestart = {"latencyMs", "ptp.json"};
    const ReloadAnswer answer = driver.reload();
    CHECK(answer.state == State::Applied && answer.problem.empty(), "it is applied, got: " << answer.problem);
    CHECK(driver.written.size() == 1, "one request, got " << driver.written.size());
    const auto lines = reloadLines(answer.result);
    CHECK(lines.size() == 2 && lines[0] == "2 streams started, 1 stopped, 3 unchanged" &&
              has(lines[1], "only used after a restart: latencyMs, ptp.json. Run: sudo aes67ctl restart"),
          "both are named, got: " << (lines.empty() ? "nothing" : lines.back()));
    const auto notLoaded = reloadLines(applied(0, 0, 1, 1));
    CHECK(notLoaded.size() == 2 && notLoaded[0] == "1 stream started, 0 stopped, 0 unchanged" &&
              has(notLoaded[1], "1 stream not loaded"),
          "a stream that isn't loaded is named");
}

void testNotAvailable() {
    std::cout << "A driver that can't reload is asked nothing" << std::endl;
    const auto check = [](FakeDriver driver, const std::string& why) {
        const ReloadAnswer answer = driver.reload();
        CHECK(answer.state == State::Unavailable && has(answer.problem, why), why << ", got: " << answer.problem);
        CHECK(driver.written.empty() && driver.sleeps == 0, "nothing is written: " << why);
        CHECK(!has(answer.problem, kKey), "the key isn't in the message");
    };
    FakeDriver driver;
    driver.info = {PropertyText::State::Missing, ""};
    check(driver, "too old to reload");
    driver.info = {PropertyText::State::Failed, ""};
    check(driver, "no answer about the driver");
    driver.info = {PropertyText::State::Read, "{"};
    check(driver, "can't be read");
    driver.info = {PropertyText::State::Read, R"({"protocolMajor": 2, "commands": ["reload"]})"};
    check(driver, "different versions");
    driver.info = {PropertyText::State::Read, R"({"protocolMajor": 1, "commands": []})"};
    check(driver, "takes no changes");
    driver.info = {PropertyText::State::Read, R"({"protocolMajor": 1})"};
    check(driver, "takes no changes");

    driver = {};
    driver.keyFile = {std::nullopt};
    check(driver, "key can't be read: No such file");
    for (const std::string& text : {std::string(), kKey.substr(1), std::string(Control::kKeyCharacters, 'G')}) {
        driver.keyFile = {text};
        check(driver, "doesn't have a key");
    }
}

void testKeyOfAnEarlierLoad() {
    std::cout << "A key that Core Audio's restart replaced" << std::endl;
    FakeDriver driver;
    driver.driverKey = kNewKey;
    driver.keyFile = {kKey, kNewKey};
    driver.result = applied(1, 0, 0);
    CHECK(driver.reload().state == State::Applied && driver.written.size() == 2, "the key is read again");

    driver = {};
    driver.driverKey = kNewKey;
    const ReloadAnswer answer = driver.reload();
    CHECK(answer.state == State::Unavailable && has(answer.problem, "refused the key") && !has(answer.problem, kKey),
          "a wrong key, got: " << answer.problem);
    CHECK(driver.written.size() == 2 && driver.sleeps == 0, "it tries twice at most, and waits for nothing");
}

void testNoResult() {
    std::cout << "Refused, and no answer" << std::endl;
    FakeDriver driver;
    driver.result = Control::CommandResult::refused("streams.json isn't \x1b[2Jvalid");
    ReloadAnswer answer = driver.reload();
    CHECK(answer.state == State::Refused && has(answer.problem, "streams.json isn't") && !has(answer.problem, "\x1b"),
          "the driver's reason, got: " << answer.problem);

    driver = {};
    driver.answersAfter = -1;
    answer = driver.reload();
    CHECK(answer.state == State::NoAnswer && has(answer.problem, "within 10 s, so it isn't known whether it read the file"),
          "got: " << answer.problem);
    CHECK(driver.written.size() == 1, "it isn't asked again");
    CHECK(driver.sleeps == 99, "it waits 10 s, got " << driver.sleeps << " looks");

    driver = {};
    driver.passesRequests = false;
    answer = driver.reload();
    CHECK(answer.state == State::Unavailable && has(answer.problem, "didn't pass"), "got: " << answer.problem);
    CHECK(driver.written.size() == 1, "a write that failed isn't repeated");

    // Another program's result, and texts that aren't results
    for (const char* text : {R"({"results": [{"id": "request-2", "applied": true}]})", R"({"results": [{}, 3]})", "{", "[]"}) {
        driver = {};
        driver.resultsText = text;
        CHECK(driver.reload().state == State::NoAnswer, "no result in " << text);
    }
}

// What `aes67ctl reload` prints. It exits with 0 if printReload() is true, else with 1
void testTextAndExitCode() {
    std::cout << "What the command prints and how it ends" << std::endl;
    const auto check = [](FakeDriver driver, bool succeeds, const std::string& out, const std::string& err) {
        std::ostringstream printed;
        std::ostringstream problems;
        CHECK(printReload(driver.reload(), printed, problems) == succeeds, "the wrong exit code for: " << out << err);
        CHECK(printed.str() == out, "got: " << printed.str());
        CHECK(problems.str() == err, "got: " << problems.str());
    };
    const std::string restart =
        ". To load the file with a restart, which interrupts all sound: sudo aes67ctl restart\n";
    FakeDriver driver;
    driver.result = applied(3, 1, 2);
    check(driver, true, "reload   2 streams started, 1 stopped, 3 unchanged\n", "");
    driver.result = applied(3, 1, 0, 1);
    check(driver, false,
          "reload   0 streams started, 1 stopped, 3 unchanged\n"
          "reload   1 stream not loaded. aes67ctl status shows which\n", "");
    driver.result = applied(3, 1, 0, 1, 1);
    check(driver, false,
          "reload   0 streams started, 1 stopped, 3 unchanged\n"
          "reload   1 entry in streams.json can't be read, so its stream doesn't run. A field is missing, has the "
          "wrong type or doesn't fit. The driver's log names the field, and the stream if its entry has a name\n", "");
    driver.result = applied(0, 0, 0, 5, 2);
    check(driver, false,
          "reload   0 streams started, 0 stopped, 0 unchanged\n"
          "reload   2 entries in streams.json can't be read, so their streams don't run. A field is missing, has the "
          "wrong type or doesn't fit. The driver's log names the field, and the stream if its entry has a name\n"
          "reload   3 streams not loaded. aes67ctl status shows which\n", "");
    driver.result = Control::CommandResult::refused("streams.json isn't valid JSON");
    check(driver, false, "", "not reloaded: streams.json isn't valid JSON\n");
    driver.answersAfter = -1;
    check(driver, false, "",
          "the driver gave no result within 10 s, so it isn't known whether it read the file" + restart);
    driver.info = {PropertyText::State::Missing, ""};
    check(driver, false, "", "not reloaded: the driver isn't loaded, or is too old to reload" + restart);
}

void testRestartToo() {
    std::cout << "What a reload isn't enough for" << std::endl;
    Control::CommandResult result = applied(0, 0, 0);
    CHECK(whyRestartToo(result, true).empty(), "nothing waits for a restart");
    result.needsRestart = {"latencyMs"};
    CHECK(whyRestartToo(result, true).empty(), "a setting the command didn't touch");
    result.needsRestart = {"latencyMs", "ptp.json"};
    CHECK(has(whyRestartToo(result, true), "ptp.json") && whyRestartToo(result, false).empty(),
          "ptp.json, only if it sets up PTP, got: " << whyRestartToo(result, true));
    result.needsRestart = {"sampleRate"};
    CHECK(has(whyRestartToo(result, false), "sample rate"), "the new stream can't play at the device's rate");
}

SavedStreamEntry stream(Setup::Direction direction, const std::string& group, double packetMs, double rate = 48000) {
    Setup::StreamRequest request;
    request.direction = direction;
    request.group = group;
    request.networkInterface = "lo0";
    request.channels = 2;
    std::string error;
    auto config = Setup::buildStream(request, "127.0.0.1", &error);
    CHECK(config, "can't make a stream: " << error);
    config->sdp.ptime = packetMs;
    config->sdp.sampleRate = static_cast<decltype(config->sdp.sampleRate)>(rate);
    SavedStreamEntry entry;
    entry.config = *config;
    return entry;
}

void testLongerPackets() {
    std::cout << "A warning before a send stream with longer packets" << std::endl;
    const auto send = [](double ms, double rate = 48000) {
        return stream(Setup::Direction::Send, "239.69.1.2", ms, rate);
    };
    const OutputLatency oneMs{48, 48000.0};
    const std::string warning = longerPacketsText({send(1), send(4)}, oneMs);
    CHECK(has(warning, "239.69.1.2 have 192 samples") && has(warning, "(48)"), "longer, got: " << warning);
    CHECK(longerPacketsText({send(1)}, oneMs).empty(), "not for the same length");
    CHECK(longerPacketsText({send(0.125)}, oneMs).empty(), "nor for shorter packets");
    CHECK(!longerPacketsText({send(1)}, OutputLatency{0, 48000.0}).empty(), "the first send stream makes it longer");
    CHECK(longerPacketsText({send(4)}, OutputLatency{192, 48000.0}).empty(),
          "a latency that stayed after a stream was removed counts");
    CHECK(longerPacketsText({stream(Setup::Direction::Receive, "239.69.1.1", 4)}, oneMs).empty(),
          "a receive stream has no part in it");
    auto off = send(4);
    off.config->enabled = false;
    CHECK(longerPacketsText({off}, oneMs).empty(), "nor has one that is turned off");
    CHECK(longerPacketsText({send(4, 96000)}, oneMs).empty(), "nor one at another rate, which isn't loaded");
    CHECK(longerPacketsText({send(4)}, std::nullopt).empty() && longerPacketsText({}, oneMs).empty(),
          "nothing without a latency or a stream");
}

}  // namespace

int main() {
    std::cout << "=== aes67ctl reload tests (#27) ===" << std::endl;
    testApplied();
    testNotAvailable();
    testKeyOfAnEarlierLoad();
    testNoResult();
    testTextAndExitCode();
    testRestartToo();
    testLongerPackets();
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
