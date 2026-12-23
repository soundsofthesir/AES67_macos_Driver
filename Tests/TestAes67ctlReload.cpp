/// @file TestAes67ctlReload.cpp
/// @brief How aes67ctl asks the driver for a reload and for other changes
/// (#27), with a stand-in that runs the driver's own request queue. Needs no driver.

#include "../Tools/aes67ctl/DriverChange.h"
#include "../Tools/aes67ctl/Reload.h"
#include "../NetworkEngine/ChannelAllocator.h"
#include "../NetworkEngine/Control/ChangeRequests.h"
#include "../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <variant>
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
        return ask([](const ReloadSources& sources) { return reloadStreams(sources); }, Control::kReloadCommand);
    }
    ReloadAnswer change(const DriverCommand& command) {
        return ask([&](const ReloadSources& sources) { return askDriver(sources, command.name, command.request); },
                   command.name);
    }

    ReloadAnswer ask(const std::function<ReloadAnswer(const ReloadSources&)>& run, const std::string& command) {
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
            CHECK(request && Control::commandOf(request->json) == command, "the request is a " << command);
            if (request) queue.finish(request->id, result);
        };
        return run(sources);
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

// ---------------------------------------------------------------------------
// add and remove
// ---------------------------------------------------------------------------

/// The entry as the file has it.
SavedStreamEntry saved(SavedStreamEntry entry) {
    entry.raw = StreamConfigManager::configToJSON(*entry.config);
    return entry;
}

SavedStreamEntry sendTo(const std::string& group) { return saved(stream(Setup::Direction::Send, group, 1)); }
SavedStreamEntry receiveFrom(const std::string& group) { return saved(stream(Setup::Direction::Receive, group, 1)); }

void testCommandForAnAdd() {
    std::cout << "The driver adds a stream that is only new" << std::endl;
    const std::vector<SavedStreamEntry> before{sendTo("239.69.1.1"), receiveFrom("239.69.1.2")};
    const auto addTo = [&](const SavedStreamEntry& entry) {
        auto after = before;
        after.push_back(entry);
        return commandFor(before, after, 7);
    };
    const auto send = addTo(sendTo("239.69.1.3"));
    const auto sent = Control::parseAdd(send ? send->request.dump(0) : "");
    const auto* const request = std::get_if<Control::AddRequest>(&sent);
    CHECK(request && send->name == Control::kAddCommand && request->revision == 7 && request->networkInterface == "lo0" &&
              request->firstDeviceChannel == uint16_t{0},
          "the driver can read the request for a send stream");
    const auto* const newSend = request ? std::get_if<Control::NewSend>(&request->stream) : nullptr;
    CHECK(newSend && newSend->group == "239.69.1.3" && newSend->channels == 2 && newSend->packetTimeMs == 1.0 &&
              newSend->sampleRate == 48000u,
          "and it has everything that was asked for");

    // A receive stream goes as an SDP. One added by its address has no sender's description
    const auto entry = receiveFrom("239.69.1.3");
    const auto receive = addTo(entry);
    const auto received = Control::parseAdd(receive ? receive->request.dump(0) : "");
    const auto* const added = std::get_if<Control::AddRequest>(&received);
    const auto* const newReceive = added ? std::get_if<Control::NewReceive>(&added->stream) : nullptr;
    CHECK(newReceive && has(newReceive->sdp, "239.69.1.3") && has(newReceive->sdp, "L24/48000/2"),
          "the request for a receive stream has an SDP");

    // What a request has no field for would be lost, so aes67ctl writes the file itself
    auto off = entry;
    off.config->enabled = false;
    auto trimmed = entry;
    trimmed.config->trimDb = -6.0;
    CHECK(!addTo(saved(off)) && !addTo(saved(trimmed)), "a stream with settings that a request can't have");
}

void testCommandForOtherChanges() {
    std::cout << "The driver removes streams by their IDs, and replaces none" << std::endl;
    const std::vector<SavedStreamEntry> before{sendTo("239.69.1.1"), receiveFrom("239.69.1.2"), receiveFrom("239.69.1.3")};
    const auto remove = commandFor(before, {before[1]}, 9);
    const auto parsed = Control::parseRemove(remove ? remove->request.dump(0) : "");
    const auto* const request = std::get_if<Control::RemoveRequest>(&parsed);
    CHECK(request && request->revision == 9 && request->streams.size() == 2 &&
              request->streams[0] == savedStreamID(before[0]) && request->streams[1] == savedStreamID(before[2]),
          "both that go, by ID");
    CHECK(!commandFor(before, before, 9), "nothing to do");
    CHECK(!commandFor(before, {before[0], before[1], receiveFrom("239.69.1.3")}, 9), "one takes another's place");
    CHECK(!commandFor({before[0]}, {before[0], before[1], before[2]}, 9), "two new ones");

    auto noID = before;
    noID[2].config.reset();
    noID[2].raw = JsonValue::object().add("odd", JsonValue::boolean(true));
    CHECK(!commandFor(noID, {noID[0], noID[1]}, 9), "an entry without an ID");
    auto same = before;
    same[2].config->mapping.streamID = same[1].config->mapping.streamID;
    same[2] = saved(same[2]);
    CHECK(!commandFor(same, {same[0], same[1]}, 9), "two entries with one ID");
}

void testListRevision() {
    std::cout << "The revision, only of a driver that has both commands" << std::endl;
    PropertyText info{PropertyText::State::Read, R"({"protocolMajor": 1, "commands": ["reload", "add", "remove"]})"};
    PropertyText list{PropertyText::State::Read, R"({"revision": 12, "streams": []})"};
    ReloadSources sources;
    sources.read = [&](uint32_t selector) { return selector == Control::kInfoPropertySelector ? info : list; };
    CHECK(listRevision(sources) == uint64_t{12}, "it is read from the list");
    for (const char* text : {"{", "{}", R"({"revision": -1})"}) {
        list.text = text;
        CHECK(!listRevision(sources), "no revision in " << text);
    }
    list = {PropertyText::State::Failed, ""};
    CHECK(!listRevision(sources), "no list");
    list = {PropertyText::State::Read, R"({"revision": 12})"};
    for (const char* text : {R"({"protocolMajor": 1, "commands": ["reload"]})",
                             R"({"protocolMajor": 1, "commands": ["reload", "add"]})",
                             R"({"protocolMajor": 2, "commands": ["reload", "add", "remove"]})"}) {
        info.text = text;
        CHECK(!listRevision(sources), "today's way with " << text);
    }
    info = {PropertyText::State::Missing, ""};
    CHECK(!listRevision(sources), "and without a driver");
}

void testAskForAChange() {
    std::cout << "The driver's answer to a change" << std::endl;
    const DriverCommand command = *commandFor({}, {sendTo("239.69.1.1")}, 1);
    FakeDriver driver;
    ReloadAnswer answer = driver.change(command);
    CHECK(answer.state == State::Unavailable && driver.written.empty(), "one that only reloads isn't asked");
    const PropertyText info{PropertyText::State::Read, R"({"protocolMajor": 1, "commands": ["reload", "add", "remove"]})"};
    driver = {};
    driver.info = info;
    driver.result = applied(1, 0, 1);
    driver.result.saved = true;
    answer = driver.change(command);
    CHECK(answer.state == State::Applied && answer.result.saved == true && answer.result.streams->started == 1, "it is saved");
    driver.sleeps = 0;
    driver.result.saved = false;
    CHECK(driver.change(command).result.saved == false, "it isn't saved, which aes67ctl then does");
    driver.sleeps = 0;
    driver.result = Control::CommandResult::refused(Control::Refusal{Control::RefusalCode::kExists, "It is there already"});
    answer = driver.change(command);
    CHECK(answer.state == State::Refused && answer.problem == "It is there already", "got: " << answer.problem);
    driver.answersAfter = -1;
    answer = driver.change(command);
    CHECK(answer.state == State::NoAnswer && has(answer.problem, "whether it made the change"), "got: " << answer.problem);
}

/// Stands in for this Mac: the file, its lock and the driver.
struct FakeMac {
    std::vector<SavedStreamEntry> file;
    ReloadAnswer answer;
    std::function<void()> whileAsked = [] {};  ///< what the driver does with the file
    bool takesChanges = true;
    bool canSave = true;

    bool locked = false;
    int asked = 0;
    int saves = 0;
    std::string calls;  ///< what came after the change, in turn
    std::ostringstream out;
    std::ostringstream err;

    bool change(const ChangeMaker& make, bool applies = true) {
        ChangeSteps steps;
        steps.revision = [&] { return takesChanges ? std::make_optional<uint64_t>(7) : std::nullopt; };
        steps.lock = [&] {
            CHECK(!locked, "the lock is taken once at a time");
            return locked = true;
        };
        steps.unlock = [&] { locked = false; };
        steps.load = [&]() -> std::optional<std::vector<SavedStreamEntry>> {
            CHECK(locked, "the file is read under the lock");
            return file;
        };
        steps.save = [&](const std::vector<SavedStreamEntry>& entries) {
            CHECK(locked, "the file is written under the lock");
            ++saves;
            if (canSave) file = entries;
            return canSave;
        };
        steps.warn = [&](const std::vector<SavedStreamEntry>&) { calls += "warn "; };
        steps.ask = [&](const DriverCommand&) {
            CHECK(!locked, "the driver can take the lock");
            ++asked;
            whileAsked();
            return answer;
        };
        steps.finish = [&](const ReloadAnswer&) { calls += "finish "; return true; };
        steps.apply = [&](const std::vector<SavedStreamEntry>&, bool warns) {
            CHECK(!locked, "the driver can read the file");
            calls += warns ? "apply-and-warn " : "apply ";
            return true;
        };
        return changeStreams(make, applies, steps, out);
    }
};

ReloadAnswer answered(State state, const std::string& problem = "") { return {state, problem, {}}; }

/// Adds a new stream each time it is asked to, as aes67ctl add does.
ChangeMaker adding(const std::string& group, std::ostream& out) {
    return [group, &out](std::vector<SavedStreamEntry> saved, bool) {
        auto after = saved;
        after.push_back(sendTo(group));
        return StreamsChange{std::move(saved), after, [&out] { out << "added" << std::endl; }};
    };
}

void testAddThroughTheDriver() {
    std::cout << "An add: by the driver, or in the file if that didn't do it" << std::endl;
    const auto check = [](FakeMac& mac, const std::string& calls, int saves, const std::string& out) {
        CHECK(mac.change(adding("239.69.1.3", mac.out)), "it is done: " << out);
        CHECK(mac.asked <= 1 && mac.calls == calls && mac.saves == saves && mac.out.str() == out,
              "got " << mac.calls << mac.saves << " saves: " << mac.out.str());
    };
    {
        FakeMac mac;
        mac.answer = answered(State::Applied);
        mac.answer.result.saved = true;
        check(mac, "warn finish ", 0, "added\n");
    }
    {
        FakeMac mac;
        mac.answer = answered(State::Refused, "Someone edited it");
        check(mac, "warn apply ", 1, "driver   refused: Someone edited it\nadded\n");
    }
    {
        FakeMac mac;
        mac.answer = answered(State::Unavailable, "the driver refused the key");
        check(mac, "warn apply ", 1, "driver   not asked: the driver refused the key\nadded\n");
    }
    {
        FakeMac mac;
        mac.takesChanges = false;
        check(mac, "apply-and-warn ", 1, "added\n");
        CHECK(mac.asked == 0, "an older driver isn't asked");
    }
    FakeMac mac;
    CHECK(mac.change(adding("239.69.1.3", mac.out), false) && mac.asked == 0 && mac.saves == 1 && mac.calls.empty(),
          "with --no-restart only the file changes");
}

void testAddThatWasNotSaved() {
    std::cout << "A stream that the driver added and couldn't save keeps its ID" << std::endl;
    const auto old = receiveFrom("239.69.1.3");  // the same address, the other way
    const StreamID driversID = StreamID::generate();
    // As the driver writes it
    Control::CommandResult result = applied(1, 0, 1);
    result.saved = false;
    result.saveProblem = "No space left";
    result.added = {{driversID, "Name", "239.69.1.3", 5004, 0, 2}};
    FakeDriver driver;
    driver.info = {PropertyText::State::Read, R"({"protocolMajor": 1, "commands": ["reload", "add", "remove"]})"};
    driver.result = result;
    FakeMac mac;
    mac.file = {old};
    mac.answer = driver.change(*commandFor({}, {sendTo("239.69.1.3")}, 7));
    CHECK(mac.answer.result.added.size() == 1, "the new stream is read from the result");
    CHECK(mac.change(adding("239.69.1.3", mac.out)) && mac.asked == 1 && mac.saves == 1, "aes67ctl writes the file");
    CHECK(mac.file.size() == 2 && savedStreamID(mac.file[0]) == savedStreamID(old), "the other one stays as it was");
    CHECK(mac.file.size() == 2 && savedStreamID(mac.file[1]) == driversID && mac.file[1].config->mapping.streamID == driversID,
          "the new one has the driver's ID");
    CHECK(mac.out.str() == "driver   made the change and couldn't save it: No space left\nadded\n", "got: " << mac.out.str());

    FakeMac full;
    full.answer = mac.answer;
    full.canSave = false;
    CHECK(!full.change(adding("239.69.1.3", full.out)) && full.calls == "warn " && !has(full.out.str(), "added"),
          "if the file can't be written either, it fails");
}

void testRemoveThroughTheDriver() {
    std::cout << "A remove, also if the driver gives no answer" << std::endl;
    const std::vector<SavedStreamEntry> both{sendTo("239.69.1.1"), receiveFrom("239.69.1.1"), sendTo("239.69.1.2")};
    const auto run = [&](FakeMac& mac, Removal& removal) {
        mac.file = both;
        return mac.change(removalOf("239.69.1.1", removal, mac.out, mac.err));
    };
    const std::string noAnswer = "driver   the driver gave no result\n";
    {
        FakeMac mac;
        mac.answer = answered(State::NoAnswer, "the driver gave no result");
        // It was only slow, and has done it before aes67ctl reads the file again
        mac.whileAsked = [&mac] { mac.file.erase(mac.file.begin(), mac.file.begin() + 2); };
        Removal removal;
        CHECK(run(mac, removal), "it is no error that they are gone: " << mac.err.str());
        CHECK(mac.out.str() == noAnswer + "removed  2 streams\n" && mac.asked == 1, "got: " << mac.out.str());
        CHECK(mac.file.size() == 1 && removal.left.size() == 1 && mac.calls == "warn apply ", "the other one stays");
    }
    {
        FakeMac mac;
        mac.answer = answered(State::NoAnswer, "the driver gave no result");
        Removal removal;
        CHECK(run(mac, removal) && mac.file.size() == 1 && mac.saves == 1, "if it didn't, aes67ctl does");
        CHECK(mac.out.str() == noAnswer + "removed  2 streams\n", "got: " << mac.out.str());
    }
    {
        FakeMac mac;
        mac.answer = answered(State::Refused, "The streams have changed");
        mac.whileAsked = [&mac] { mac.file.erase(mac.file.begin(), mac.file.begin() + 2); };
        Removal removal;
        CHECK(!run(mac, removal) && mac.err.str() == "no stream on 239.69.1.1\n" && mac.saves == 0,
              "after a refusal someone else removed them");
    }
    FakeMac mac;
    mac.answer = answered(State::Applied);
    mac.answer.result.saved = true;
    Removal removal;
    CHECK(run(mac, removal) && mac.saves == 0 && mac.calls == "warn finish " && removal.count == 2, "the driver did it");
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
    testCommandForAnAdd();
    testCommandForOtherChanges();
    testListRevision();
    testAskForAChange();
    testAddThroughTheDriver();
    testAddThatWasNotSaved();
    testRemoveThroughTheDriver();
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
