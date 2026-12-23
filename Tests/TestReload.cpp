//
// TestReload.cpp
// AES67 macOS Driver
// Requests to a running device, and reading streams.json again without a
// restart (#27). The tests make the calls the HAL makes.
//
// Packets stay on this host: TTL 0, on the loopback interface. The files are in
// a directory of the test's own below /private/tmp.
//

#include "../Driver/AES67Device.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Control/ControlKey.h"
#include "../NetworkEngine/Json.h"
#include "../NetworkEngine/StreamConfig.h"
#include "RxTestSupport.h"
#include "TestPorts.h"
#include "TestWait.h"
#include <aspl/Context.hpp>
#include <aspl/Tracer.hpp>
#include <CoreAudio/AudioHardwareBase.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;
using TestWait::waitUntil;

namespace {

std::atomic<int> checksPassed{0};  // checks run on several threads
std::atomic<int> checksFailed{0};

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

// Runs `body` on another thread. A deadlock ends the test instead of hanging it.
template <typename Body>
auto mustFinish(const char* what, Body body) {
    auto result = std::async(std::launch::async, std::move(body));
    if (result.wait_for(std::chrono::seconds(20)) != std::future_status::ready) {
        std::cerr << "  FAIL: " << what << " did not return" << std::endl;
        _exit(EXIT_FAILURE);
    }
    return result.get();
}

std::string root;  // for streams.json, ptp.json and the control directory

// ---------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------

constexpr const char* kPlaying = "239.69.92.1";
constexpr const char* kSending = "239.69.92.2";
constexpr const char* kOther = "239.69.92.3";
constexpr const char* kExtra = "239.69.92.4";
constexpr int kFirstPort = 14000;
constexpr const char* kNoInterface = "nosuch0";

PersistedStreamConfig makeStream(const std::string& name, const char* group, uint16_t deviceStart,
                                 const char* direction) {
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = group;
    sdp.port = rowPort(kReloadRtpRow, kFirstPort);
    sdp.numChannels = 2;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadTypeL24;
    sdp.ptime = 1;
    sdp.framecount = kFramesPerPacket;
    sdp.ttl = 0;
    sdp.direction = direction;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = mapping.deviceChannelCount = 2;
    mapping.deviceChannelStart = deviceStart;
    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, mapping);
    config.networkInterface = "lo0";
    return config;
}

PersistedStreamConfig receiver(const std::string& name, const char* group, uint16_t deviceStart) {
    return makeStream(name, group, deviceStart, "recvonly");
}

PersistedStreamConfig sender(const std::string& name, const char* group, uint16_t deviceStart) {
    return makeStream(name, group, deviceStart, "sendonly");
}

PersistedStreamConfig withPacketTime(PersistedStreamConfig config, double ms) {
    config.sdp.ptime = ms;
    config.sdp.framecount = framesPerPacket(config.sdp);
    return config;
}

std::string streamsPath() { return root + "/streams.json"; }

void writeFile(const std::string& path, const std::string& text) { std::ofstream(path) << text; }

void writeStreams(const std::vector<PersistedStreamConfig>& streams, JsonValue::Object settings = {}) {
    writeFile(streamsPath(), StreamConfigManager::toJSON(streams, {}, settings));
}

// ---------------------------------------------------------------------------
// The device
// ---------------------------------------------------------------------------

AudioObjectPropertyAddress addressOf(AudioObjectPropertySelector selector) {
    return {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

std::atomic<int> resultNotices{0};

OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
                           const AudioObjectPropertyAddress* addresses) {
    for (UInt32 i = 0; i < count; ++i) {
        if (addresses[i].mSelector == Control::kRequestsPropertySelector) ++resultNotices;
    }
    return kAudioHardwareNoError;
}

struct Rig {
    std::shared_ptr<aspl::Context> context =
        std::make_shared<aspl::Context>(std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop));
    std::shared_ptr<AES67Device> device = std::make_shared<AES67Device>(context);
    AudioServerPlugInHostInterface host{};
    std::string key;

    Rig() {
        device->Initialize();
        resultNotices = 0;
        host.PropertiesChanged = &propertiesChanged;
        context->Host = &host;
        std::ifstream file(root + "/control/key");
        key.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    ~Rig() {
        device.reset();
        context->Host = nullptr;
    }

    StreamManager& manager() { return *device->GetStreamManager(); }

    std::string read(AudioObjectPropertySelector selector) const {
        const AudioObjectPropertyAddress address = addressOf(selector);
        CFStringRef text = nullptr;
        UInt32 size = 0;
        if (device->GetPropertyData(device->GetID(), 0, &address, 0, nullptr, sizeof(text), &size, &text) !=
                kAudioHardwareNoError ||
            !text) {
            return "";
        }
        std::string result(static_cast<size_t>(CFStringGetMaximumSizeForEncoding(CFStringGetLength(text),
                                                                                 kCFStringEncodingUTF8)) + 1, '\0');
        CFStringGetCString(text, result.data(), static_cast<CFIndex>(result.size()), kCFStringEncodingUTF8);
        CFRelease(text);
        return result.c_str();
    }

    OSStatus writeValue(CFTypeRef value) {
        const AudioObjectPropertyAddress address = addressOf(Control::kRequestsPropertySelector);
        return device->SetPropertyData(device->GetID(), 0, &address, 0, nullptr, sizeof(value), &value);
    }
    OSStatus write(const std::string& text) {
        CFStringRef value = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()),
                                                    static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false);
        const OSStatus status = writeValue(value);
        CFRelease(value);
        return status;
    }

    std::string results() const { return read(Control::kRequestsPropertySelector); }

    // The result with this ID once it is there
    std::optional<JsonValue> resultOf(const std::string& id) const {
        std::optional<JsonValue> found;
        waitUntil([&] {
            const auto json = JsonValue::parse(results());
            const JsonValue* all = json ? json->find("results") : nullptr;
            if (!all || !all->asArray()) return false;
            for (const auto& result : *all->asArray()) {
                if (*result.find("id")->asString() == id) found = result;
            }
            return found.has_value();
        });
        return found;
    }

    // Asks for a reload and gives its result
    JsonValue reload() {
        const std::string id = StreamID::generate().toString();
        CHECK(write(Control::makeRequest(key, id, Control::kReloadCommand)) == kAudioHardwareNoError,
              "the request should be taken");
        const auto result = resultOf(id);
        CHECK(result, "the reload should have a result: " << results());
        return result.value_or(JsonValue::object());
    }

    uint32_t latency() const { return device->GetOutputStream()->GetLatency(); }
};

bool wasApplied(const JsonValue& result) {
    const JsonValue* applied = result.find("applied");
    return applied && applied->asBool().value_or(false);
}

std::string reasonIn(const JsonValue& result) {
    const JsonValue* reason = result.find("reason");
    return reason && reason->asString() ? *reason->asString() : "";
}

// "kept stopped started notLoaded"
std::string countsIn(const JsonValue& result) {
    const JsonValue* streams = result.find("streams");
    if (!streams) return "none";
    std::string text;
    for (const char* key : {"kept", "stopped", "started", "notLoaded"}) {
        text += (text.empty() ? "" : " ") + std::to_string(streams->find(key)->asUInt64().value_or(999));
    }
    return text;
}

std::string restartIn(const JsonValue& result) {
    const JsonValue* settings = result.find("needsRestart");
    return settings ? settings->dump(0) : "none";
}

Control::ReceiveCounters received(StreamManager& manager, const StreamID& id) {
    for (const auto& stream : manager.streamStatuses()) {
        if (stream.id == id) return std::get<Control::ReceiveCounters>(stream.counters);
    }
    return {};
}

Control::SendCounters sent(StreamManager& manager, const StreamID& id) {
    for (const auto& stream : manager.streamStatuses()) {
        if (stream.id == id) return std::get<Control::SendCounters>(stream.counters);
    }
    return {};
}

void startIO(Rig& rig) {
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
}
void stopIO(Rig& rig) {
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

void testRefusedWrites() {
    std::cout << "A write without the key, or that isn't a request, leaves nothing" << std::endl;
    writeStreams({});
    Rig rig;
    CHECK(Control::isKey(rig.key), "the driver writes a key");
    const auto info = JsonValue::parse(rig.read(Control::kInfoPropertySelector));
    CHECK(info && info->find("commands")->dump(0) == "[\"reload\"]", "and says that it takes a reload");
    const AudioObjectPropertyAddress address = addressOf(Control::kRequestsPropertySelector);
    Boolean settable = false;
    CHECK(rig.device->IsPropertySettable(rig.device->GetID(), 0, &address, &settable) == kAudioHardwareNoError &&
              settable,
          "\"aesq\" can be written");

    CHECK(wasApplied(rig.reload()), "the key works");
    const std::string before = rig.results();
    const std::string right = Control::makeRequest(rig.key, "refused", "reload");
    const std::string wrong = Control::makeRequest(std::string(Control::kKeyCharacters, '0'), "refused", "reload");
    CHECK(rig.write(wrong) == kAudioDevicePermissionsError, "a wrong key");
    CHECK(rig.write("{\"command\": \"reload\"}") == kAudioDevicePermissionsError, "no key");
    CHECK(rig.write("") == kAudioDevicePermissionsError, "nothing");
    CHECK(rig.write(right + std::string(Control::kMaxRequestBytes, ' ')) == kAudioHardwareIllegalOperationError,
          "too long");
    CHECK(rig.write(rig.key + "\nno ID here") == kAudioHardwareIllegalOperationError, "no ID");
    // Half a surrogate pair has no UTF-8
    const UniChar half = 0xD800;
    CFStringRef start = CFStringCreateWithCString(nullptr, right.c_str(), kCFStringEncodingUTF8);
    CFMutableStringRef broken = CFStringCreateMutableCopy(nullptr, 0, start);
    CFStringAppendCharacters(broken, &half, 1);
    CHECK(rig.writeValue(broken) == kAudioHardwareIllegalOperationError, "text that isn't valid");
    CFRelease(broken);
    CFRelease(start);
    CHECK(rig.writeValue(nullptr) == kAudioHardwareIllegalOperationError, "no value");
    CHECK(rig.writeValue(kCFBooleanTrue) == kAudioHardwareIllegalOperationError, "a value that isn't text");
    CFStringRef text = CFSTR("x");
    CHECK(rig.device->SetPropertyData(rig.device->GetID(), 0, &address, 0, nullptr, 4, &text) ==
              kAudioHardwareBadPropertySizeError,
          "a value of another size");

    // A request after all of these, so that one of them that was queued had its turn
    rig.reload();
    CHECK(rig.results().rfind(before.substr(0, before.size() - 2), 0) == 0 &&
              rig.results().find("refused") == std::string::npos,
          "none of them has a result: " << rig.results());
    CHECK(rig.results().find(rig.key) == std::string::npos, "the key can't be read back");

    // With the key, but nothing that the driver can do
    CHECK(rig.write(Control::makeRequest(rig.key, "unknown", "explode")) == kAudioHardwareNoError, "taken");
    CHECK(reasonIn(rig.resultOf("unknown").value_or(JsonValue::object())).find("explode") != std::string::npos,
          "an unknown command is refused with a reason: " << rig.results());
    CHECK(rig.write(rig.key + "\nnojson\n{") == kAudioHardwareNoError, "taken");
    CHECK(!reasonIn(rig.resultOf("nojson").value_or(JsonValue::object())).empty(), "so is what isn't JSON");
}

void testNoKeyWithoutTheDirectory() {
    std::cout << "Without a good directory the driver is read only" << std::endl;
    const std::string directory = root + "/control";
    writeStreams({receiver("Stage box", kPlaying, 0)});
    const auto expectReadOnly = [&](const char* what) {
        Rig rig;
        const auto info = JsonValue::parse(rig.read(Control::kInfoPropertySelector));
        CHECK(info && info->find("commands")->asArray()->empty(), what << ": no commands");
        CHECK(rig.key.empty() && rig.write(Control::makeRequest("", "id", "reload")) == kAudioDevicePermissionsError,
              what << ": every change is refused");
        CHECK(rig.results() == "{\"results\":[]}", what << ": without a result");
        CHECK(rig.read(Control::kStreamsPropertySelector).find("Stage box") != std::string::npos &&
                  rig.read(Control::kStatusPropertySelector).find("waitingForIO") != std::string::npos,
              what << ": the status goes on");
    };
    std::filesystem::remove_all(directory);
    expectReadOnly("no directory");
    CHECK(mkdir(directory.c_str(), 0755) == 0 && chmod(directory.c_str(), 0755) == 0, "can't make the directory");
    expectReadOnly("a directory others can read");
    CHECK(chmod(directory.c_str(), 0700) == 0, "can't set the mode");
}

void testWritesWhileTheStreamsAreLocked() {
    std::cout << "A write returns while streamsMutex_ is held, a full queue refuses, and an ID runs once" << std::endl;
    writeStreams({});
    Rig rig;
    const auto request = [&](const std::string& id) { return Control::makeRequest(rig.key, id, "reload"); };
    {
        std::lock_guard<std::mutex> hold(rig.manager().streamsMutexForTesting());
        // One of them can be running, so one more than the queue holds
        mustFinish("writing", [&] {
            for (size_t i = 0; i <= Control::kMaxWaitingRequests + 1; ++i) {
                CHECK(rig.write(request("r" + std::to_string(i))) == kAudioHardwareNoError, "the write is taken");
            }
            return true;
        });
        const std::string results = mustFinish("reading the results", [&] { return rig.results(); });
        CHECK(results.find("Too many") != std::string::npos, "the last one is refused: " << results);
        CHECK(waitUntil([] { return resultNotices > 0; }), "Core Audio is told of that result");
    }
    CHECK(wasApplied(rig.resultOf("r0").value_or(JsonValue::object())) &&
              wasApplied(rig.resultOf("r15").value_or(JsonValue::object())) && rig.resultOf("r16"),
          "those that waited run: " << rig.results());

    // The same ID again, with another file
    writeStreams({receiver("New", kPlaying, 0)});
    CHECK(rig.write(request("r0")) == kAudioHardwareNoError, "a repeated ID is no error");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(rig.manager().getStreamCount() == 0, "but it isn't run again");
    CHECK(countsIn(rig.reload()) == "0 0 1 0" && rig.manager().getStreamCount() == 1, "another ID is");
}

void testDeviceGoesWhileRequestsWait() {
    std::cout << "The device goes while a request runs and others wait" << std::endl;
    writeStreams({receiver("Stage box", kPlaying, 0)});
    for (int i = 0; i < 10; ++i) {
        Rig rig;
        for (int k = 0; k < 5; ++k) rig.write(Control::makeRequest(rig.key, "r" + std::to_string(k), "reload"));
        mustFinish("the end of the device", [&] {
            rig.device.reset();
            return true;
        });
    }
    CHECK(true, "");
}

// ---------------------------------------------------------------------------
// The reload
// ---------------------------------------------------------------------------

void testOnlyChangedStreamsStop() {
    std::cout << "A reload stops only streams that are gone or different" << std::endl;
    auto playing = receiver("Playing", kPlaying, 0);
    const auto sending = sender("Sending", kSending, 0);
    auto other = receiver("Other", kOther, 2);
    const auto gone = receiver("Gone", kExtra, 4);
    writeStreams({playing, sending, other, gone});
    Rig rig;
    startIO(rig);

    // Packets go on through every reload below
    std::atomic<bool> done{false};
    std::atomic<uint32_t> packets{0};
    std::thread stageBox([&] {
        LoopbackSender out(kPlaying, playing.sdp.port, "lo0");
        SendPacer pacer;
        while (!done) {
            const uint32_t n = packets++;
            out.sendL24(static_cast<uint16_t>(n), 1000 + n * kFramesPerPacket, 2, 0.25f);
            pacer.wait();
        }
    });
    const StreamID playingID = playing.mapping.streamID;
    const StreamID sendingID = sending.mapping.streamID;
    CHECK(waitUntil([&] {
              return received(rig.manager(), playingID).packetsReceived > 50 &&
                     sent(rig.manager(), sendingID).packetsSent > 50;
          }),
          "both should run");
    const uint64_t sentBefore = sent(rig.manager(), sendingID).packetsSent;

    CHECK(countsIn(rig.reload()) == "4 0 0 0", "the same file changes nothing");

    // Another description, and the same channels written in another way, aren't another stream
    playing.description = "By the door";
    playing.modifiedTimestamp += 100;
    playing.mapping.streamName = "Renamed";
    other.mapping.deviceChannelStart = 4;  // the channels of the one that goes
    const auto added = receiver("Added", kExtra, 2);  // with the group of the one that goes, and the other's channels
    writeStreams({added, other, sending, playing});
    const JsonValue result = rig.reload();
    CHECK(wasApplied(result) && countsIn(result) == "2 2 2 0" && restartIn(result) == "[]",
          "one gone, one moved, one new: " << result.dump(0));
    const std::string list = rig.read(Control::kStreamsPropertySelector);
    CHECK(list.find("Added") != std::string::npos && list.find("Gone") == std::string::npos &&
              list.find("By the door") != std::string::npos,
          "the list has them once the result is there: " << list);
    const auto moved = rig.manager().getMapping(other.mapping.streamID);
    CHECK(moved && moved->deviceChannelStart == 4, "the other stream has its new channels");

    const uint64_t receivedBefore = received(rig.manager(), playingID).packetsReceived;
    CHECK(waitUntil([&] { return received(rig.manager(), playingID).packetsReceived > receivedBefore + 50; }),
          "packets still arrive");
    CHECK(waitUntil([&] { return sent(rig.manager(), sendingID).packetsSent > sentBefore + 50; }),
          "and are still sent");
    done = true;
    stageBox.join();
    // The counters start at 0 with each start of a stream
    CHECK(waitUntil([&] { return received(rig.manager(), playingID).packetsReceived == packets.load(); }),
          "it should have all " << packets << " packets, but has "
                                << received(rig.manager(), playingID).packetsReceived);
    CHECK(received(rig.manager(), playingID).packetsLost == 0, "none is lost");
    CHECK(sent(rig.manager(), sendingID).packetsSkipped == 0, "none is skipped");
    stopIO(rig);
}

void testAFileThatCannotBeUsed() {
    std::cout << "A damaged file changes nothing" << std::endl;
    const auto stream = receiver("Stage box", kPlaying, 0);
    writeStreams({stream});
    Rig rig;
    const std::string list = rig.read(Control::kStreamsPropertySelector);
    const std::pair<const char*, const char*> files[] = {
        {"{\"version\": \"1.0\", \"streams\": [", "isn't valid JSON"},
        {"{\"version\": \"1.0\"}", "no \"streams\" array"},
        {"{\"version\": \"9.0\", \"streams\": []}", "version \"9.0\""},
    };
    for (const auto& [text, reason] : files) {
        writeFile(streamsPath(), text);
        const JsonValue result = rig.reload();
        CHECK(!wasApplied(result) && reasonIn(result).find(reason) != std::string::npos &&
                  reasonIn(result).rfind("streams.json ", 0) == 0,
              "it is refused with a reason: " << result.dump(0));
        CHECK(rig.read(Control::kStreamsPropertySelector) == list, "the streams are as they were");
    }
    std::filesystem::remove(streamsPath());
    CHECK(mkdir(streamsPath().c_str(), 0700) == 0, "can't make a directory");
    CHECK(reasonIn(rig.reload()) == "streams.json can't be read" && rig.manager().getStreamCount() == 1,
          "nor does one that can't be read");
    std::filesystem::remove(streamsPath());

    // One bad entry is no reason to refuse the rest
    writeFile(streamsPath(), "{\"version\": \"1.0\", \"streams\": [{\"enabled\": true}, " +
                                 StreamConfigManager::configToJSON(stream).dump() + "]}");
    CHECK(countsIn(rig.reload()) == "1 0 0 0", "the stream plays on next to an entry that can't be read");
    std::filesystem::remove(streamsPath());
    CHECK(countsIn(rig.reload()) == "0 1 0 0", "without a file there are no streams, as at a load");
}

void testStreamsThatDoNotLoad() {
    std::cout << "Streams that can't be loaded or started at a reload" << std::endl;
    const auto first = receiver("First", kPlaying, 0);
    writeStreams({first});
    Rig rig;
    startIO(rig);
    auto clash = receiver("Clash", kOther, 1);
    auto off = receiver("Off", kSending, 6);
    off.enabled = false;
    auto stuck = receiver("Stuck", kExtra, 4);
    stuck.networkInterface = kNoInterface;
    writeStreams({first, clash, off, stuck});
    const JsonValue result = rig.reload();
    CHECK(countsIn(result) == "1 0 1 1", "one clashes and one waits for its interface: " << result.dump(0));
    CHECK(rig.manager().hasStream(stuck.mapping.streamID) &&
              waitUntil([&] { return rig.manager().getStartRetryCount() > 0; }),
          "the one without its interface is tried again, as after a restart");

    // The one in the way goes: then the other is loaded
    auto turnedOff = first;
    turnedOff.enabled = false;
    writeStreams({turnedOff, clash});
    CHECK(countsIn(rig.reload()) == "0 2 1 0" && rig.manager().hasStream(clash.mapping.streamID), "it is loaded now");
    stopIO(rig);
}

void testLatency() {
    std::cout << "The reported output latency only grows at a reload" << std::endl;
    const auto shorter = sender("Short", kSending, 0);
    const auto longer = withPacketTime(sender("Long", kOther, 2), 4.0);
    writeStreams({shorter});
    Rig rig;
    CHECK(rig.latency() == 48, "the packets of the stream: " << rig.latency());
    writeStreams({shorter, longer});
    CHECK(countsIn(rig.reload()) == "1 0 1 0" && rig.latency() == 192, "a longer one: " << rig.latency());
    writeStreams({shorter});
    CHECK(countsIn(rig.reload()) == "1 1 0 0" && rig.latency() == 192, "it stays when that goes: " << rig.latency());
    writeStreams({});
    CHECK(countsIn(rig.reload()) == "0 1 0 0" && rig.latency() == 192, "and with none: " << rig.latency());
    CHECK(Rig().latency() == 0, "the next load starts anew");
}

void testSettingsThatNeedARestart() {
    std::cout << "The result names the settings that wait for a restart" << std::endl;
    const auto stream = receiver("Stage box", kPlaying, 0);
    writeStreams({stream}, {{"latencyMs", JsonValue::number(8.0)}, {"rtcp", JsonValue::boolean(false)}});
    Rig rig;
    CHECK(restartIn(rig.reload()) == "[]", "none changed");
    writeStreams({stream}, {{"latencyMs", JsonValue::number(4.0)}, {"rtcp", JsonValue::boolean(true)},
                            {"clockSource", JsonValue::string("mac")}, {"deviceName", JsonValue::string("Desk")}});
    writeFile(root + "/ptp.json", "{ \"enabled\": false }");
    const JsonValue result = rig.reload();
    CHECK(wasApplied(result) &&
              restartIn(result) == "[\"latencyMs\", \"rtcp\", \"clockSource\", \"deviceName\", \"ptp.json\"]",
          "each of them: " << result.dump(0));
    std::filesystem::remove(root + "/ptp.json");

    // At a load the device takes the rate of its streams, which a reload can't
    auto at96 = stream;
    at96.sdp.sampleRate = 96000;
    at96.sdp.framecount = framesPerPacket(at96.sdp);
    writeStreams({at96}, {{"latencyMs", JsonValue::number(8.0)}, {"rtcp", JsonValue::boolean(false)}});
    const JsonValue other = rig.reload();
    CHECK(countsIn(other) == "0 1 0 1" && restartIn(other) == "[\"sampleRate\"]", "the rate: " << other.dump(0));
}

// For ThreadSanitizer: what the IO thread, the receive threads and readers use
// while streams come and go
void testReloadsDuringIO() {
    std::cout << "Reloads while audio runs" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    const auto sending = sender("Sending", kSending, 0);
    writeStreams({playing, sending});
    Rig rig;
    startIO(rig);
    std::atomic<bool> done{false};
    std::thread io([&] {
        constexpr UInt32 kFrames = 256;
        std::vector<float> samples(kFrames * AES67Device::kNumChannels);
        while (!done) {
            Float64 sampleTime = 0;
            UInt64 hostTime = 0;
            UInt64 seed = 0;
            rig.device->GetZeroTimeStamp(rig.device->GetID(), 0, &sampleTime, &hostTime, &seed);
            const Float64 now = static_cast<Float64>(rig.device->GetMediaClock().snapshot().sampleAt(hostTimeNow()));
            AudioServerPlugInIOCycleInfo cycle{};
            cycle.mInputTime.mSampleTime = cycle.mOutputTime.mSampleTime = now;
            rig.device->DoIOOperation(rig.device->GetID(), rig.device->GetInputStream()->GetID(), 0,
                                      kAudioServerPlugInIOOperationReadInput, kFrames, &cycle, samples.data(), nullptr);
            rig.device->DoIOOperation(rig.device->GetID(), rig.device->GetOutputStream()->GetID(), 0,
                                      kAudioServerPlugInIOOperationWriteMix, kFrames, &cycle, samples.data(), nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::thread packets([&] {
        LoopbackSender out(kPlaying, playing.sdp.port, "lo0");
        for (uint32_t n = 0; !done; ++n) {
            out.sendL24(static_cast<uint16_t>(n), n * kFramesPerPacket, 2, 0.25f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    std::thread reader([&] {
        while (!done) {
            for (const auto selector : {Control::kStatusPropertySelector, Control::kStreamsPropertySelector,
                                        Control::kRequestsPropertySelector}) {
                CHECK(JsonValue::parse(rig.read(selector)), "every text is JSON");
            }
            rig.write("no key");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    for (int i = 0; i < 12; ++i) {
        const auto start = static_cast<uint16_t>(4 + 2 * (i % 3));
        if (i % 2 == 0) {
            writeStreams({playing, sending, receiver("In", kOther, start), withPacketTime(sender("Out", kExtra, start),
                                                                                          i % 4 ? 4.0 : 2.0)});
        } else {
            writeStreams({playing, sending});
        }
        const std::string counts = countsIn(rig.reload());
        CHECK(counts == (i % 2 == 0 ? "2 0 2 0" : "2 2 0 0"), "reload " << i << ": " << counts);
    }
    done = true;
    for (std::thread* thread : {&io, &packets, &reader}) thread->join();
    stopIO(rig);
}

} // namespace

int main() {
    std::cout << "=== Reload tests (#27) ===" << std::endl;
    // In /private/tmp a new directory has the group wheel, which the key's must have
    std::string path = "/private/tmp/aes67_reload_XXXXXX";
    if (!mkdtemp(path.data()) || mkdir((path + "/control").c_str(), 0700) != 0) {
        std::cerr << "can't make a directory in /private/tmp" << std::endl;
        return 1;
    }
    root = path;
    setenv("AES67_CONFIG_PATH", streamsPath().c_str(), 1);
    setenv("AES67_PTP_CONFIG_PATH", (root + "/ptp.json").c_str(), 1);

    testRefusedWrites();
    testNoKeyWithoutTheDirectory();
    testWritesWhileTheStreamsAreLocked();
    testDeviceGoesWhileRequestsWait();
    testOnlyChangedStreamsStop();
    testAFileThatCannotBeUsed();
    testStreamsThatDoNotLoad();
    testLatency();
    testSettingsThatNeedARestart();
    testReloadsDuringIO();

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
