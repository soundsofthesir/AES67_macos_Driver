//
// TestControlChannel.cpp
// AES67 macOS Driver
// What apps read from the driver (#27): "aesi", "aess", "aesl" and "aesd", and the
// thread that makes them. The device tests make the calls the HAL makes.
//
// Packets stay on this host: TTL 0, on the loopback interface.
//

#include "../Driver/AES67Device.h"
#include "../NetworkEngine/Control/ControlChannel.h"
#include "../NetworkEngine/Control/PtpStatusFrom.h"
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
#include <pthread/qos.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace AES67 {
struct AES67DeviceTestAccess {
    static bool noticesSent(const AES67Device& d) { return d.halNotifier_.idle(); }
    static bool sleeping(const AES67Device& d) { return d.controlChannel_.sleeping(); }
};
}  // namespace AES67

using namespace AES67;
using namespace AES67::TestSupport;
using Access = AES67DeviceTestAccess;
using std::chrono::milliseconds;
using TestWait::waitUntil;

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

// ---------------------------------------------------------------------------
// The channel on its own, with short times
// ---------------------------------------------------------------------------

struct FakeDriver {
    std::atomic<int> made{0};
    std::atomic<int> notices{0};
    std::atomic<int> streams{0};
    std::atomic<int> descriptions{0};
    std::atomic<bool> fails{false};
    std::atomic<qos_class_t> qos{QOS_CLASS_UNSPECIFIED};

    Control::ControlChannel::Sources sources() {
        return {[this] {
                    if (fails) throw std::runtime_error("no status");
                    Control::DriverStatus status;
                    status.madeAtMs = static_cast<uint64_t>(++made);
                    qos = qos_class_self();
                    return status;
                },
                [this] { return std::vector<Control::ListedStream>(static_cast<size_t>(streams.load())); },
                [this] { ++notices; },
                [this] {
                    return Control::StreamDescriptions{
                        std::vector<Control::StreamDescription>(static_cast<size_t>(descriptions.load()))};
                }};
    }
};

std::string statusMade(int number) {
    Control::DriverStatus status;
    status.madeAtMs = static_cast<uint64_t>(number);
    return Control::toText(status);
}

std::string listWith(uint64_t revision, size_t streams) {
    return Control::toText(Control::StreamList{revision, std::vector<Control::ListedStream>(streams)});
}

std::string descriptionsOf(size_t streams) {
    return Control::toText(Control::StreamDescriptions{std::vector<Control::StreamDescription>(streams)});
}

void testFirstReads() {
    std::cout << "The first read has a whole message, also before the thread has made one" << std::endl;
    FakeDriver driver;
    driver.streams = 2;
    driver.descriptions = 1;
    Control::ControlChannel channel("load-1", driver.sources());
    CHECK(channel.statusText() == Control::toText(Control::DriverStatus{}), "before the start: a status without streams");
    CHECK(channel.streamsText() == Control::toText(Control::StreamList{}), "and an empty list");
    CHECK(channel.descriptionsText() == descriptionsOf(0), "and no descriptions");

    channel.start();
    CHECK(driver.made >= 1, "start() makes the first texts before it returns");
    CHECK(channel.streamsText() == listWith(1, 2), "so the first read after it has the streams");
    CHECK(channel.descriptionsText() == descriptionsOf(1), "and the descriptions");
    CHECK(driver.notices == 0, "and nobody is told of a list that nobody can have read");

    Control::DriverInfo info;
    info.loadID = "load-1";
    CHECK(channel.infoText() == Control::toText(info), "\"aesi\" has the load ID and no commands");
}

void testThreadSleepsWithoutReaders() {
    std::cout << "The thread sleeps without readers, and a read wakes it" << std::endl;
    const Control::ControlChannelTimes real;
    CHECK(real.refresh == milliseconds(1000) && real.keepOn == milliseconds(10000), "once a second, for 10 s");

    // On a busy Mac the thread can wait long for its turn. So either one read
    // counts for the whole test, or the test reads until the thread has run
    const milliseconds wholeTest = std::chrono::hours(1);
    for (const int text : {0, 1, 2}) {
        FakeDriver driver;
        Control::ControlChannel channel("load", driver.sources(), {milliseconds(5), wholeTest});
        channel.start();
        CHECK(waitUntil([&] { return channel.sleeping(); }), "it sleeps after the start");
        CHECK(driver.made == 1, "and has made nothing but the first texts (" << driver.made << ")");
        if (text == 1) {
            channel.streamsText();
        } else if (text == 2) {
            channel.descriptionsText();
        } else {
            CHECK(channel.statusText() == statusMade(1), "the read that wakes it gets the old text");
        }
        CHECK(waitUntil([&] { return driver.made >= 3; }), "one read keeps it making texts");
        CHECK(driver.qos == QOS_CLASS_UTILITY, "at utility priority (" << driver.qos << ")");
    }

    FakeDriver driver;
    Control::ControlChannel channel("load", driver.sources(), {milliseconds(5), milliseconds(100)});
    channel.start();
    CHECK(waitUntil([&] {
              channel.statusText();
              return driver.made >= 3;
          }),
          "reads keep it making texts");
    CHECK(waitUntil([&] { return channel.sleeping(); }), "until nobody has read for a while");

    // Asleep it waits without a time limit. So any text made meanwhile would
    // be counted here, next to the one for the change
    const int before = driver.made;
    channel.infoText();
    channel.listMayHaveChanged();
    CHECK(waitUntil([&] { return channel.sleeping() && driver.made > before; }), "a change of the list wakes it too");
    CHECK(driver.made == before + 1, "for one pass (" << driver.made - before << ")");
}

void testListIsReportedOnlyIfItChanged() {
    std::cout << "The list has another revision, and is reported, only when it changed" << std::endl;
    FakeDriver driver;
    // Readers never keep it going here, so each pass is for a change
    Control::ControlChannel channel("load", driver.sources(), {milliseconds(5), milliseconds(0)});
    channel.start();
    const auto pass = [&] {
        const int before = driver.made;
        channel.listMayHaveChanged();
        CHECK(waitUntil([&] { return driver.made > before && channel.sleeping(); }), "the thread should make a pass");
    };
    pass();
    CHECK(driver.notices == 0 && channel.streamsText() == listWith(0, 0), "the same list is no news");
    driver.streams = 3;
    pass();
    CHECK(driver.notices == 1 && channel.streamsText() == listWith(1, 3), "another one is");
    pass();
    CHECK(driver.notices == 1 && channel.streamsText() == listWith(1, 3), "once");
    driver.streams = 0;
    pass();
    CHECK(driver.notices == 2 && channel.streamsText() == listWith(2, 0), "the first list again has a new revision");
    driver.descriptions = 1;
    pass();
    CHECK(channel.descriptionsText() == descriptionsOf(1), "a pass makes the descriptions too");
    CHECK(driver.notices == 2 && channel.streamsText() == listWith(2, 0), "which are no part of the list");
}

void testFailedPassKeepsTheLastTexts() {
    std::cout << "A pass that throws leaves the last texts, and is made again" << std::endl;
    FakeDriver driver;
    driver.fails = true;
    driver.streams = 1;
    Control::ControlChannel channel("load", driver.sources(), {milliseconds(5), milliseconds(0)});
    channel.start();
    CHECK(channel.streamsText() == listWith(0, 0), "the texts are still those from before the start");
    driver.fails = false;
    CHECK(waitUntil([&] { return channel.streamsText() == listWith(1, 1); }), "a later pass makes them");
}

void testReadsDoNotWaitForTheThread() {
    std::cout << "A read returns while the thread waits for a lock, and after it has stopped" << std::endl;
    std::mutex busy;
    std::atomic<bool> waiting{false};
    std::atomic<bool> started{false};
    Control::ControlChannel channel("load",
                                    {[&] {
                                         if (started) waiting = true;
                                         std::lock_guard<std::mutex> lock(busy);
                                         return Control::DriverStatus{};
                                     },
                                     [] { return std::vector<Control::ListedStream>{}; }, [] {}},
                                    {milliseconds(1), milliseconds(10000)});
    channel.start();
    started = true;
    {
        std::lock_guard<std::mutex> hold(busy);
        channel.statusText();
        CHECK(waitUntil([&] { return waiting.load(); }), "the thread should get to the lock");
        mustFinish("a read while the thread waits", [&] { return channel.statusText() + channel.streamsText(); });
    }
    channel.stop();
    CHECK(channel.statusText() == Control::toText(Control::DriverStatus{}), "the last text can still be read");
}

// ---------------------------------------------------------------------------
// The device
// ---------------------------------------------------------------------------

uint16_t testPort(int lane0Port) { return rowPort(kControlChannelRtpRow, lane0Port); }

constexpr const char* kRxGroup = "239.69.93.1";
constexpr const char* kTxGroup = "239.69.93.2";
constexpr const char* kStuckGroup = "239.69.93.3";
constexpr const char* kExtraGroup = "239.69.93.4";
constexpr const char* kNoInterface = "nosuch0";

SDPSession makeSDP(const std::string& name, const char* group, int port) {
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = group;
    sdp.port = testPort(port);
    sdp.numChannels = 2;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadTypeL24;
    sdp.ptime = 1;
    sdp.framecount = kFramesPerPacket;
    sdp.ttl = 0;
    return sdp;
}

ChannelMapping makeMapping(uint16_t deviceStart) {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = 2;
    mapping.deviceChannelStart = deviceStart;
    mapping.deviceChannelCount = 2;
    return mapping;
}

std::string savedEntry(SDPSession sdp, uint16_t deviceStart, const char* direction, const std::string& interface,
                       bool enabled = true) {
    sdp.direction = direction;
    PersistedStreamConfig config = StreamConfigManager::createConfig(sdp, makeMapping(deviceStart));
    config.networkInterface = interface;
    config.enabled = enabled;
    return StreamConfigManager::configToJSON(config).dump();
}

// A receive stream, one turned off and one that can't be read
std::vector<std::string> someEntries() {
    return {savedEntry(makeSDP("Stage box", kRxGroup, 18000), 0, "recvonly", "lo0"),
            savedEntry(makeSDP("Turned off", kExtraGroup, 18006), 4, "recvonly", "lo0", false),
            "{\"enabled\": true, \"sdp\": {\"sessionName\": \"By hand\"}}"};
}

void useStreams(const std::string& name, const std::vector<std::string>& entries) {
    const std::string path = laneTempPath("aes67_controlchannel_", name + ".json");
    std::ofstream file(path);
    file << "{\"version\": \"1.0\", \"streams\": [";
    for (size_t i = 0; i < entries.size(); ++i) file << (i ? ", " : "") << entries[i];
    file << "]}";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
}

// Stands in for the HAL: counts the notices about the device's messages, and
// reads the list from inside each one about it, unless a test turns that off
struct Hal {
    static inline std::atomic<const AES67Device*> device{nullptr};
    static inline std::atomic<int> listNotices{0};
    static inline std::atomic<int> otherMessageNotices{0};
    static inline std::atomic<bool> readsLists{true};
    static inline std::mutex mutex;
    static inline std::string listRead;

    static OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID object, UInt32 count,
                                      const AudioObjectPropertyAddress* addresses);

    static std::string lastListRead() {
        std::lock_guard<std::mutex> lock(mutex);
        return listRead;
    }
};

AudioObjectPropertyAddress addressOf(AudioObjectPropertySelector selector) {
    return {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

// A message as an app reads it. "" if the device gives none
std::string readMessage(const aspl::Object& object, AudioObjectPropertySelector selector) {
    const AudioObjectPropertyAddress address = addressOf(selector);
    CFStringRef text = nullptr;
    UInt32 size = 0;
    if (object.GetPropertyData(object.GetID(), 0, &address, 0, nullptr, sizeof(text), &size, &text) !=
            kAudioHardwareNoError ||
        !text) {
        return "";
    }
    std::string result(static_cast<size_t>(CFStringGetMaximumSizeForEncoding(CFStringGetLength(text),
                                                                             kCFStringEncodingUTF8)) + 1, '\0');
    const bool copied = CFStringGetCString(text, result.data(), static_cast<CFIndex>(result.size()),
                                           kCFStringEncodingUTF8);
    CFRelease(text);
    return copied ? std::string(result.c_str()) : "";
}

OSStatus Hal::propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
                                const AudioObjectPropertyAddress* addresses) {
    for (UInt32 i = 0; i < count; ++i) {
        const AudioObjectPropertySelector selector = addresses[i].mSelector;
        if (selector == Control::kStatusPropertySelector || selector == Control::kInfoPropertySelector) {
            ++otherMessageNotices;
        } else if (selector == Control::kStreamsPropertySelector) {
            if (readsLists) {
                std::string text = readMessage(*device.load(), selector);
                std::lock_guard<std::mutex> lock(mutex);
                listRead = std::move(text);
            }
            ++listNotices;
        }
    }
    return kAudioHardwareNoError;
}

// A device and, once it is set up, a HAL that hears its notices
struct Rig {
    std::shared_ptr<aspl::Context> context =
        std::make_shared<aspl::Context>(std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop));
    std::shared_ptr<AES67Device> device = std::make_shared<AES67Device>(context);
    AudioServerPlugInHostInterface host{};

    Rig() {
        device->Initialize();
        Hal::device = device.get();
        Hal::listNotices = 0;
        Hal::otherMessageNotices = 0;
        Hal::readsLists = true;
        host.PropertiesChanged = &Hal::propertiesChanged;
        context->Host = &host;
    }
    ~Rig() {
        device.reset();
        context->Host = nullptr;
    }

    StreamManager& manager() { return *device->GetStreamManager(); }
    std::string info() const { return readMessage(*device, Control::kInfoPropertySelector); }
    std::string status() const { return readMessage(*device, Control::kStatusPropertySelector); }
    std::string descriptions() const { return readMessage(*device, Control::kDescriptionsPropertySelector); }
    std::string list() const { return readMessage(*device, Control::kStreamsPropertySelector); }
    bool asleep() const {
        return waitUntil([this] { return Access::sleeping(*device); });
    }
};

JsonValue parsed(const std::string& text) {
    std::string error;
    const auto json = JsonValue::parse(text, &error);
    CHECK(json, "a message should be JSON: " << error << " in " << text);
    return json.value_or(JsonValue::object());
}

uint64_t numberIn(const JsonValue& json, const char* key) {
    const JsonValue* value = json.find(key);
    return value ? value->asUInt64().value_or(0) : 0;
}

uint64_t madeAt(const std::string& status) { return numberIn(parsed(status), "madeAtMs"); }

// What "aesl" should be now, given the revision it has
std::string expectedList(Rig& rig, const std::string& text) {
    return Control::toText(Control::StreamList{numberIn(parsed(text), "revision"), rig.manager().listStreams()});
}

// What "aess" should be now, given the times in it
std::string expectedStatus(Rig& rig, const std::string& text, Control::ClockSource source) {
    const JsonValue json = parsed(text);
    Control::DriverStatus status;
    status.madeAtMs = numberIn(json, "madeAtMs");
    status.clock = {source, rig.device->GetSampleRate(), rig.device->GetClockIsStable(), rig.device->GetClockDomain()};
    status.streams = rig.manager().streamStatuses();
    const JsonValue* streams = json.find("streams");
    if (!streams || !streams->asArray() || streams->asArray()->size() != status.streams.size()) return "";
    for (size_t i = 0; i < status.streams.size(); ++i) {
        if (status.streams[i].runningForMs) {
            status.streams[i].runningForMs = numberIn((*streams->asArray())[i], "runningForMs");
        }
        const JsonValue* counters = (*streams->asArray())[i].find("counters");
        auto* received = std::get_if<Control::ReceiveCounters>(&status.streams[i].counters);
        if (counters && received && received->lastPacketAgeMs) {
            received->lastPacketAgeMs = numberIn(*counters, "lastPacketAgeMs");
        }
    }
    return Control::toText(status);
}

void testMessagesOfADevice() {
    std::cout << "A device gives the four messages, read only" << std::endl;
    useStreams("messages", someEntries());
    Rig rig;
    const AES67Device& device = *rig.device;

    const auto properties = device.GetCustomProperties();
    for (const auto selector : {Control::kInfoPropertySelector, Control::kStatusPropertySelector,
                                Control::kStreamsPropertySelector, Control::kDescriptionsPropertySelector}) {
        const AudioObjectPropertyAddress address = addressOf(selector);
        CHECK(device.HasProperty(device.GetID(), 0, &address), "the device should have the property");
        Boolean settable = true;
        CHECK(device.IsPropertySettable(device.GetID(), 0, &address, &settable) == kAudioHardwareNoError && !settable,
              "nobody can write it");
        CFStringRef text = CFSTR("{}");
        CHECK(rig.device->SetPropertyData(device.GetID(), 0, &address, 0, nullptr, sizeof(text), &text) !=
                  kAudioHardwareNoError,
              "a write is refused");
        CHECK(std::any_of(properties.begin(), properties.end(),
                          [&](const AudioServerPlugInCustomPropertyInfo& info) {
                              return info.mSelector == selector &&
                                     info.mPropertyDataType == kAudioServerPlugInCustomPropertyDataTypeCFString;
                          }),
              "Core Audio is told of it, as text");
    }

    // The first reads: from the load, and whole
    const std::string list = rig.list();
    CHECK(numberIn(parsed(list), "revision") == 1 && list == expectedList(rig, list), "the list on load: " << list);
    CHECK(parsed(list).find("streams")->asArray()->size() == 3, "with the streams that aren't loaded");
    const std::string status = rig.status();
    CHECK(madeAt(status) > 0 && status == expectedStatus(rig, status, Control::ClockSource::Internal),
          "the status on load: " << status);

    const JsonValue info = parsed(rig.info());
    Control::DriverInfo expected;
    if (const JsonValue* id = info.find("loadID"); id && id->asString()) expected.loadID = *id->asString();
    CHECK(expected.loadID.size() == 36 && rig.info() == Control::toText(expected), "\"aesi\": " << rig.info());
    useStreams("messages2", {});
    CHECK(Rig().info() != rig.info(), "another load has another ID");
}

void testStatusOfARunningStream() {
    std::cout << "The status has what the streams and the clock report" << std::endl;
    useStreams("running", someEntries());
    Rig rig;
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    LoopbackSender sender(kRxGroup, testPort(18000), "lo0");
    const uint8_t junk[4] = {};
    for (uint16_t i = 0; i < 30; ++i) {
        if (i % 10 != 5) sender.sendL24(i, 1000u + i * kFramesPerPacket, 2, 0.25f);  // three are lost
    }
    sender.sendRaw(junk, sizeof(junk));

    // The counters stop once every packet was read, and "connected" 1 s later.
    // Each read keeps the thread going
    std::string status;
    std::string expected;
    const bool same = waitUntil(
        [&] {
            status = rig.status();
            expected = expectedStatus(rig, status, Control::ClockSource::Stream);
            const auto streams = rig.manager().streamStatuses();
            const auto* counters = std::get_if<Control::ReceiveCounters>(&streams.at(0).counters);
            return counters && counters->packetsReceived == 27 && counters->packetsLost == 3 &&
                   counters->malformedPackets == 1 && counters->lastPacketAgeMs && status == expected;
        },
        std::chrono::seconds(15));
    CHECK(same, "\"aess\" should be\n" << expected << "\nbut is\n" << status);
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    CHECK(waitUntil([&] {
              const auto json = parsed(rig.status());
              const JsonValue* streams = json.find("streams");
              const JsonValue* state = streams->asArray()->at(0).find("state");
              return *state->asString() == "waitingForIO";
          }),
          "without IO the stream waits for it");
    // The pass that made this status made the list too
    CHECK(numberIn(parsed(rig.list()), "revision") == 1 && waitUntil([&] { return Access::noticesSent(*rig.device); }) &&
              Hal::listNotices == 0,
          "starting and stopping audio doesn't change the list");
    CHECK(Hal::otherMessageNotices == 0, "Core Audio is never told of a new status");
}

void testArrivalMargin() {
    std::cout << "The status has the smallest margin of the last second while packets arrive" << std::endl;
    useStreams("margin", someEntries());
    Rig rig;
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    LoopbackSender sender(kRxGroup, testPort(18000), "lo0");
    const auto hasMargin = [&] {
        const JsonValue json = parsed(rig.status());
        const JsonValue* counters = json.find("streams")->asArray()->at(0).find("counters");
        const JsonValue* margin = counters->find("smallestMarginMs");
        return margin && margin->asDouble();
    };
    uint16_t sequence = 0;
    CHECK(waitUntil(
              [&] {
                  sender.sendL24(sequence, 1000u + sequence * kFramesPerPacket, 2, 0.25f);
                  ++sequence;
                  return hasMargin();
              },
              std::chrono::seconds(15)),
          "a stream with packets should have a margin: " << rig.status());

    // Stopped with packets in its last whole second, which the receiver keeps
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    for (const auto& stream : rig.manager().streamStatuses()) {
        const auto* counters = std::get_if<Control::ReceiveCounters>(&stream.counters);
        CHECK(!counters || !counters->smallestMarginMs, "a stopped stream has none");
    }
}

// A stream's status by its place in "aess", as an app reads it
JsonValue streamIn(const std::string& status, size_t index) {
    const JsonValue json = parsed(status);
    const JsonValue* streams = json.find("streams");
    const bool found = streams && streams->asArray() && streams->asArray()->size() > index;
    CHECK(found, "stream " << index << " should be in " << status);
    return found ? (*streams->asArray())[index] : JsonValue::object();
}

std::string textIn(const JsonValue& json, const char* key) {
    const JsonValue* value = json.find(key);
    return value && value->asString() ? *value->asString() : "";
}

void testWhatARunningStreamUses() {
    std::cout << "The status has a running stream's interface, for how long it runs, and a wrong format" << std::endl;
    useStreams("uses", someEntries());
    Rig rig;
    const auto stream = [&] { return streamIn(rig.status(), 0); };
    CHECK(!stream().find("networkInterface") && !stream().find("runningForMs"), "a waiting stream has neither");

    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    CHECK(waitUntil([&] { return textIn(stream(), "networkInterface") == "lo0"; }), "it runs on lo0: " << rig.status());
    CHECK(waitUntil([&] { return numberIn(stream(), "runningForMs") >= 1000; }), "for longer and longer");

    LoopbackSender sender(kRxGroup, testPort(18000), "lo0");
    const auto wrongFormat = [&]() -> std::optional<std::pair<uint64_t, uint64_t>> {
        const JsonValue json = stream();
        const JsonValue* wrong = json.find("counters")->find("wrongFormat");
        if (!wrong) return std::nullopt;
        return std::pair(numberIn(*wrong, "payloadType"), numberIn(*wrong, "payloadBytes"));
    };
    const auto malformed = [&] {
        const JsonValue json = stream();
        return numberIn(*json.find("counters"), "malformedPackets");
    };
    const auto sendRtp = [&](uint8_t version, uint8_t payloadType, size_t bytes) {
        std::vector<uint8_t> packet(12 + bytes);
        packet[0] = static_cast<uint8_t>(version << 6);
        packet[1] = payloadType;
        sender.sendRaw(packet.data(), packet.size());
    };
    using Format = std::pair<uint64_t, uint64_t>;
    CHECK(!wrongFormat(), "no wrong format before a packet");
    sendRtp(2, kPayloadTypeL24, kFramesPerPacket * 4 * 3);
    CHECK(waitUntil([&] { return wrongFormat() == Format(kPayloadTypeL24, kFramesPerPacket * 4 * 3); }),
          "4 channels in place of 2: the size: " << rig.status());
    sendRtp(2, 11, 100);
    CHECK(waitUntil([&] { return wrongFormat() == Format(11, 100); }), "another payload type: " << rig.status());
    sendRtp(1, 12, 100);
    CHECK(waitUntil([&] { return malformed() == 3; }) && !wrongFormat(), "what may not be RTP has no format");
    sendRtp(2, 11, 100);
    CHECK(waitUntil([&] { return wrongFormat().has_value(); }), "a wrong format again");

    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    CHECK(waitUntil([&] { return textIn(stream(), "state") == "waitingForIO"; }), "it waits again");
    CHECK(!stream().find("networkInterface") && !stream().find("runningForMs") && !wrongFormat(),
          "a stopped stream has none of them: " << rig.status());
}

void testInterfaceLeftToTheDriver() {
    std::cout << "The status names the interface also where the entry names none" << std::endl;
    SDPSession toThisMac = makeSDP("Unicast", "127.0.0.1", 18002);
    SDPSession fromAnywhere = makeSDP("From anywhere", "127.0.0.1", 18008);
    useStreams("default", {savedEntry(toThisMac, 0, "sendonly", ""), savedEntry(fromAnywhere, 0, "recvonly", "lo0")});
    Rig rig;
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    int sending = 0;
    int receiving = 0;
    for (const auto& stream : rig.manager().streamStatuses()) {
        CHECK(stream.state == Control::StreamState::Running, "both run");
        if (std::holds_alternative<Control::SendCounters>(stream.counters)) {
            ++sending;
            CHECK(stream.networkInterface == "lo0", "the route's: " << stream.networkInterface.value_or("none"));
        } else {
            ++receiving;
            CHECK(!stream.networkInterface, "a unicast receiver takes packets from every interface");
        }
    }
    CHECK(sending == 1 && receiving == 1, sending << " sending, " << receiving << " receiving");
    CHECK(rig.descriptions() == descriptionsOf(0), "a unicast stream isn't announced: " << rig.descriptions());
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
}

void testAppsUsingTheDevice() {
    std::cout << "The status has the processes that run IO" << std::endl;
    useStreams("apps", {});
    Rig rig;
    const AudioObjectID id = rig.device->GetID();
    const auto client = [&](UInt32 clientID, pid_t process, bool add) {
        AudioServerPlugInClientInfo info{};
        info.mClientID = clientID;
        info.mProcessID = process;
        info.mIsNativeEndian = true;
        CHECK((add ? rig.device->AddClient(id, &info) : rig.device->RemoveClient(id, &info)) == kAudioHardwareNoError,
              "client " << clientID << " should be " << (add ? "added" : "removed"));
    };
    const auto expectUsers = [&](const std::string& processes, const char* when) {
        CHECK(waitUntil([&] { return rig.status().find("\"usedBy\": [" + processes + "]") != std::string::npos; }),
              when << ": [" << processes << "] in " << rig.status());
    };
    client(1, 700, true);
    client(2, 600, true);
    client(3, 700, true);  // a second one of the same app
    client(4, 0, true);    // Core Audio doesn't know its process
    expectUsers("", "with clients that only look at the device");
    for (const UInt32 each : {1, 2, 3, 4}) {
        CHECK(rig.device->StartIO(id, each) == kAudioHardwareNoError, "IO should start");
    }
    expectUsers("600, 700", "with IO");
    CHECK(rig.device->StopIO(id, 1) == kAudioHardwareNoError, "IO should stop");
    CHECK(rig.device->StopIO(id, 2) == kAudioHardwareNoError, "IO should stop");
    expectUsers("700", "after one app has stopped");
    CHECK(rig.device->StopIO(id, 3) == kAudioHardwareNoError, "IO should stop");
    CHECK(rig.device->StopIO(id, 4) == kAudioHardwareNoError, "IO should stop");
    expectUsers("", "after all have");
    CHECK(rig.device->StartIO(id, 2) == kAudioHardwareNoError, "IO should start");
    expectUsers("600", "with IO again");
    client(2, 600, false);
    expectUsers("", "after the client has gone");
    CHECK(rig.device->StopIO(id, 2) == kAudioHardwareNoError, "IO should stop");
}

// Each device here gets a single read, after the change, so only the driver's
// own notice of the change can have made the text that it returns
void testDescriptionsFollowTheStreams() {
    std::cout << "The descriptions are those announced now, also if nobody has read for long" << std::endl;
    const auto afterChange = [](const char* what, const std::function<void(StreamManager&, const StreamID&)>& change) {
        useStreams("descriptions", {savedEntry(makeSDP("To desk", kTxGroup, 18002), 0, "sendonly", "lo0"),
                                    savedEntry(makeSDP("Stage box", kRxGroup, 18000), 0, "recvonly", "lo0"),
                                    savedEntry(makeSDP("Stuck", kStuckGroup, 18004), 2, "sendonly", kNoInterface)});
        Rig rig;
        Hal::readsLists = false;
        CHECK(rig.asleep(), "the thread should sleep before " << what);
        StreamID sending = StreamID::null();
        for (const auto& stream : rig.manager().streamStatuses()) {
            if (stream.state == Control::StreamState::Running) sending = stream.id;
        }
        CHECK(!sending.isNull(), "one stream should send");
        change(rig.manager(), sending);
        CHECK(rig.asleep(), "the thread should sleep after " << what);
        const std::string text = rig.descriptions();
        const JsonValue json = parsed(text);
        const JsonValue* all = json.find("descriptions");
        std::vector<std::string> found;
        for (const auto& each : all && all->asArray() ? *all->asArray() : JsonValue::Array{}) {
            CHECK(textIn(each, "id") == sending.toString(), what << ": under its ID: " << text);
            found.push_back(textIn(each, "sdp"));
        }
        return found;
    };

    const auto loaded = afterChange("no change", [](StreamManager&, const StreamID&) {});
    CHECK(loaded.size() == 1, "only the stream that sends has one (" << loaded.size() << ")");
    if (loaded.size() == 1) {
        const auto sdp = SDPParser::parseString(loaded[0]);
        CHECK(sdp && sdp->sessionName == "To desk" && sdp->connectionAddress == kTxGroup && sdp->numChannels == 2 &&
                  sdp->originAddress == "127.0.0.1",
              "the driver's own parser reads it, with the address now: " << loaded[0]);
    }

    const auto clocked = afterChange("a new grandmaster", [](StreamManager& manager, const StreamID&) {
        manager.setPtpGrandmaster(StreamManager::PtpGrandmaster{"00-1D-C1-FF-FE-12-34-56", 3});
    });
    CHECK(clocked.size() == 1 && clocked[0].find("00-1D-C1-FF-FE-12-34-56:3\r\n") != std::string::npos,
          "it names the new grandmaster: " << (clocked.empty() ? "none" : clocked[0]));

    const auto removed =
        afterChange("a removal", [](StreamManager& manager, const StreamID& id) { manager.removeStream(id); });
    CHECK(removed.empty(), "a stream that has gone has none");
}

void testSendStreams() {
    std::cout << "A send stream has its own counters, and a failed start its reason" << std::endl;
    // The running one is announced on the real SAP port, on lo0 only, as in TestHalExceptions
    useStreams("send", {savedEntry(makeSDP("To desk", kTxGroup, 18002), 0, "sendonly", "lo0"),
                        savedEntry(makeSDP("Stuck", kStuckGroup, 18004), 2, "sendonly", kNoInterface)});
    Rig rig;
    CHECK(waitUntil([&] {
              for (const auto& stream : rig.manager().streamStatuses()) {
                  if (std::get<Control::SendCounters>(stream.counters).packetsSent > 0) return true;
              }
              return false;
          }),
          "the stream should send");
    using Counters = Control::SendCounters;
    int sending = 0;
    int stuck = 0;
    for (const auto& stream : rig.manager().streamStatuses()) {
        const Counters counters = std::get<Counters>(stream.counters);
        if (stream.state == Control::StreamState::Running) {
            ++sending;
            CHECK(!stream.nextTryInMs && stream.runningForMs && stream.networkInterface == "lo0", "it runs on lo0");
            CHECK(stream.connected && counters.packetsSent > 0 && counters.bytesSent >= kFramesPerPacket * 2 * 3,
                  "sent: " << counters.packetsSent << " packets, " << counters.bytesSent << " bytes");
        } else {
            ++stuck;
            CHECK(stream.state == Control::StreamState::StartFailed && !stream.connected && counters.packetsSent == 0,
                  "a stream without its interface hasn't started");
            CHECK(stream.nextTryInMs && *stream.nextTryInMs <= 30000 && !stream.runningForMs && !stream.networkInterface,
                  "and is tried again");
        }
    }
    CHECK(sending == 1 && stuck == 1, sending << " sending, " << stuck << " stuck");
    const std::string list = rig.list();
    CHECK(list == expectedList(rig, list) && list.find(kNoInterface) != std::string::npos,
          "the list says why: " << list);
}

void testReadsWhileTheStreamsAreLocked() {
    std::cout << "A read returns while streamsMutex_ is held" << std::endl;
    useStreams("locked", someEntries());
    Rig rig;
    CHECK(rig.asleep(), "the thread should sleep");
    std::string first;
    std::string second;
    {
        std::lock_guard<std::mutex> hold(rig.manager().streamsMutexForTesting());
        mustFinish("reading all three", [&] {
            first = rig.status();
            return rig.info() + rig.list();
        });
        // Now the thread itself is on its way to that lock
        CHECK(waitUntil([&] { return !Access::sleeping(*rig.device); }), "the read should wake the thread");
        mustFinish("reading again", [&] {
            second = rig.status();
            return rig.info() + rig.list();
        });
    }
    CHECK(madeAt(first) > 0 && first == second, "both reads get the last text");
    CHECK(waitUntil([&] { return madeAt(rig.status()) > madeAt(first); }), "a new one follows once the lock is free");
}

void testCoreAudioIsToldOfAnotherList() {
    std::cout << "Core Audio is told of each change to the list" << std::endl;
    useStreams("told", someEntries());
    Rig rig;
    CHECK(rig.asleep(), "the thread should sleep");
    int told = 0;
    const auto expectNews = [&](const char* what) {
        CHECK(waitUntil([&] { return Hal::listNotices > told; }), what << " should be told");
        // Reading from inside the notice gets the new list
        CHECK(waitUntil([&] {
                  const std::string read = Hal::lastListRead();
                  return read == expectedList(rig, read);
              }),
              what << ": the list read is " << Hal::lastListRead());
        told = Hal::listNotices;
    };
    CHECK(Hal::listNotices == 0, "nothing is told before a change");

    StreamManager& manager = rig.manager();
    const StreamID added = manager.addStream(makeSDP("Added", kTxGroup, 18002), makeMapping(8), "lo0");
    CHECK(!added.isNull(), "the stream should be added");
    expectNews("a new stream");
    CHECK(manager.updateMapping(added, makeMapping(12)), "the stream should move");
    expectNews("a move");
    CHECK(manager.removeStream(added), "the stream should go");
    expectNews("a removal");

    // Not an edit: without its interface the receiver can't start with IO
    const StreamID stuck = manager.addStream(makeSDP("Stuck", kStuckGroup, 18004), makeMapping(8), kNoInterface);
    CHECK(!stuck.isNull(), "a receiver is added without its interface while there is no IO");
    expectNews("a new stream");
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    expectNews("a failed start");
    CHECK(Hal::lastListRead().find(kNoInterface) != std::string::npos, "with the reason: " << Hal::lastListRead());
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    expectNews("a reason that no longer holds");
    CHECK(Hal::otherMessageNotices == 0, "Core Audio is never told of a new status");
}

// Reads keep the thread going, and it would then find any change by itself
void testCoreAudioIsToldWithNobodyReading() {
    std::cout << "Core Audio is told of a change also with nobody reading" << std::endl;
    useStreams("unread", {});
    Rig rig;
    Hal::readsLists = false;
    int told = 0;
    const auto expectNews = [&](const char* what) {
        CHECK(waitUntil([&] { return Hal::listNotices > told; }), what << " should be told");
        CHECK(rig.asleep(), "the thread should sleep again after " << what);
        told = Hal::listNotices;
    };
    CHECK(rig.asleep(), "the thread should sleep");

    const StreamID stuck =
        rig.manager().addStream(makeSDP("Stuck", kStuckGroup, 18004), makeMapping(8), kNoInterface);
    CHECK(!stuck.isNull(), "a receiver is added without its interface while there is no IO");
    expectNews("a new stream");
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    expectNews("a failed start");
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
    expectNews("a reason that no longer holds");
}

void testReadsDuringEdits() {
    std::cout << "Reads during adds and removes" << std::endl;
    useStreams("edits", someEntries());
    Rig rig;
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
    std::atomic<bool> done{false};
    std::atomic<int> broken{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 2; ++i) {
        readers.emplace_back([&] {
            while (!done) {
                for (const std::string& text : {rig.info(), rig.status(), rig.list(), rig.descriptions()}) {
                    if (!JsonValue::parse(text)) ++broken;
                }
            }
        });
    }
    for (int i = 0; i < 40; ++i) {
        const StreamID id = rig.manager().addStream(makeSDP("Edit", kTxGroup, 18002), makeMapping(8), "lo0");
        CHECK(!id.isNull(), "the stream should be added");
        rig.manager().updateMapping(id, makeMapping(i % 2 ? 10 : 12));
        CHECK(rig.manager().removeStream(id), "the stream should go");
        // What a send stream and an app that comes and goes add to the messages
        const StreamID sent = rig.manager().createTxStream("Sent", kExtraGroup, testPort(18006), 2, makeMapping(8),
                                                           {"lo0", 0});
        CHECK(!sent.isNull() && rig.manager().removeStream(sent), "a send stream should come and go");
        AudioServerPlugInClientInfo app{};
        app.mClientID = 9;
        app.mProcessID = 900;
        CHECK(rig.device->AddClient(rig.device->GetID(), &app) == kAudioHardwareNoError &&
                  rig.device->StartIO(rig.device->GetID(), 9) == kAudioHardwareNoError &&
                  rig.device->StopIO(rig.device->GetID(), 9) == kAudioHardwareNoError &&
                  rig.device->RemoveClient(rig.device->GetID(), &app) == kAudioHardwareNoError,
              "an app should come and go");
    }
    done = true;
    for (auto& reader : readers) reader.join();
    CHECK(broken == 0, broken << " texts were not JSON");
    CHECK(waitUntil([&] {
              const std::string list = rig.list();
              return list == expectedList(rig, list);
          }),
          "the last list should be the one after the last edit");
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
}

void testReadsWhileTheDeviceGoes() {
    std::cout << "Reads while the device is destroyed" << std::endl;
    for (int i = 0; i < 10; ++i) {
        useStreams("teardown", someEntries());
        Rig rig;
        const AudioObjectID id = rig.device->GetID();
        std::atomic<int> reads{0};
        std::thread reader([&] {
            // As libASPL does for each call: a reference for as long as it takes
            while (const auto object = rig.context->Dispatcher->FindObject(id)) {
                if (readMessage(*object, Control::kStatusPropertySelector).empty() ||
                    readMessage(*object, Control::kStreamsPropertySelector).empty()) {
                    break;
                }
                ++reads;
            }
        });
        CHECK(waitUntil([&] { return reads > 0; }), "the reader should read");
        rig.manager().addStream(makeSDP("Late", kTxGroup, 18002), makeMapping(8), "lo0");  // so the thread is busy
        const int before = reads;
        rig.device.reset();
        mustFinish("the reader", [&] {
            reader.join();
            return true;
        });
        CHECK(reads >= before, "every read before the end had a text");
    }
}

void testPtp() {
    std::cout << "What the status says about PTP" << std::endl;
    const auto identity = [](uint8_t last) {
        return Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, last}};
    };
    PtpClockSource::Status status;
    Ptp::Candidate master;
    master.sender.clock = identity(1);
    master.announce.grandmasterIdentity = identity(2);
    status.receiver.state = Ptp::Servo::State::Locked;
    status.receiver.master = master;
    status.receiver.grandmaster = identity(2);
    status.receiver.pathDelayNs = 1500.0;
    status.receiver.ignoredGrandmaster = "grandmaster X";
    status.active = true;
    status.phaseErrorSamples = -0.25;

    Control::PtpStatus ptp = Control::ptpStatusFrom(status, 3, true, false, false, 0);
    CHECK(ptp.state == Control::PtpState::Locked && ptp.domain == 3 && ptp.receiving && !ptp.isGrandmaster, "locked");
    CHECK(ptp.grandmaster == identity(2).toString(), "to the grandmaster, not to the clock it hears it from");
    CHECK(ptp.offsetSamples == -0.25 && ptp.pathDelayNs == 1500.0, "with the offset and the path delay");
    CHECK(ptp.pathDelayReport == "waiting for " + identity(1).toString() + " to answer Delay_Req",
          "and how measuring it goes: " << ptp.pathDelayReport.value_or("nothing"));
    CHECK(!ptp.networkInterface, "no interface if the kernel chose it");
    status.receiver.networkInterface = "en7";
    CHECK(Control::ptpStatusFrom(status, 3, true, false, false, 0).networkInterface == "en7", "or the one it uses");
    CHECK(!ptp.ignoredGrandmaster && !ptp.otherDomain && !ptp.domainWithClock, "an ignored grandmaster doesn't matter while locked");
    CHECK(!Control::ptpStatusFrom(status, 3, true, true, false, 0).pathDelayReport, "nothing measures it to the master with peerDelay");

    ptp = Control::ptpStatusFrom(status, 3, false, false, false, 0);
    CHECK(ptp.state == Control::PtpState::Acquiring && !ptp.receiving && !ptp.grandmaster && !ptp.offsetSamples &&
              !ptp.networkInterface,
          "without the interface, what was true before it went is left out");
    CHECK(!ptp.fixedInterface && Control::ptpStatusFrom(status, 3, false, false, true, 0).fixedInterface,
          "but not whether ptp.json names it");

    status.receiver.state = Ptp::Servo::State::Acquiring;
    status.receiver.master.reset();
    status.receiver.grandmaster.reset();
    status.receiver.otherDomain = Ptp::OtherDomain{1, identity(4), 0};
    status.active = false;
    ptp = Control::ptpStatusFrom(status, 3, true, false, false, 0);
    CHECK(ptp.ignoredGrandmaster == "grandmaster X" && !ptp.pathDelayReport && !ptp.pathDelayNs && !ptp.offsetSamples,
          "without a master: the ignored one, and no path delay");
    CHECK(ptp.otherDomain == "no master on domain 3; Announces on domain 1 from grandmaster " + identity(4).toString(),
          "and the domain that has one: " << ptp.otherDomain.value_or("nothing"));
    CHECK(ptp.domainWithClock && *ptp.domainWithClock == 1, "as a number too");

    // A device with PTP on, on an interface that isn't there: opens no socket
    const std::string path = laneTempPath("aes67_controlchannel_", "ptp_settings.json");
    std::ofstream(path) << "{\"enabled\": true, \"domain\": 5, \"interface\": \"" << kNoInterface << "\"}";
    setenv("AES67_PTP_CONFIG_PATH", path.c_str(), 1);
    useStreams("ptp", {});
    {
        Rig rig;
        const JsonValue json = parsed(rig.status());
        const JsonValue* message = json.find("ptp");
        CHECK(message && numberIn(*message, "domain") == 5 && message->find("receiving")->asBool() == false,
              "a device with PTP says so: " << rig.status());
        CHECK(*json.find("clock")->find("source")->asString() == "internal", "PTP doesn't have the clock yet");
    }
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1);
}

} // namespace

int main() {
    std::cout << "=== Control channel tests (#27) ===" << std::endl;
    // No test may pick up this Mac's own ptp.json. Each device test sets its own streams.json
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1);
    setenv("AES67_CONFIG_PATH", "/nonexistent/aes67-streams.json", 1);

    testFirstReads();
    testThreadSleepsWithoutReaders();
    testListIsReportedOnlyIfItChanged();
    testFailedPassKeepsTheLastTexts();
    testReadsDoNotWaitForTheThread();
    testMessagesOfADevice();
    testStatusOfARunningStream();
    testArrivalMargin();
    testWhatARunningStreamUses();
    testInterfaceLeftToTheDriver();
    testAppsUsingTheDevice();
    testSendStreams();
    testDescriptionsFollowTheStreams();
    testReadsWhileTheStreamsAreLocked();
    testCoreAudioIsToldOfAnotherList();
    testCoreAudioIsToldWithNobodyReading();
    testReadsDuringEdits();
    testReadsWhileTheDeviceGoes();
    testPtp();

    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
