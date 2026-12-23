//
// TestReload.cpp
// AES67 macOS Driver
// Requests to a running device, and reading streams.json again without a
// restart (#27). The tests make the calls the HAL makes.
//
// Packets stay on this host: TTL 0, on the loopback interface. The files are in
// a directory of the test's own below /private/tmp.
//

#include "ArtistSdp.h"
#include "../Driver/AES67Device.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Control/ControlKey.h"
#include "../NetworkEngine/Json.h"
#include "../NetworkEngine/StreamConfig.h"
#include "RxTestSupport.h"
#include "TestPorts.h"
#include "Version.h"
#include "TestWait.h"
#include <aspl/Context.hpp>
#include <aspl/Plugin.hpp>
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
#include <map>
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

std::string textOf(const std::string& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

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

std::atomic<int> changesAsked{0};

// From now on the host is asked for each change of the device, as in Core
// Audio. It only counts them. Without an owner libASPL makes them at once
std::shared_ptr<aspl::Plugin> publish(Rig& rig) {
    changesAsked = 0;
    rig.host.RequestDeviceConfigurationChange = [](AudioServerPlugInHostRef, AudioObjectID, UInt64, void*) -> OSStatus {
        ++changesAsked;
        return kAudioHardwareNoError;
    };
    auto plugin = std::make_shared<aspl::Plugin>(rig.context);
    plugin->AddDevice(rig.device);
    return plugin;
}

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

// Every property of the device, its streams and its controls that the HAL reads,
// and those that it sets
void testPropertiesWhileTheStreamsAreLocked() {
    std::cout << "No property waits for streamsMutex_" << std::endl;
    writeStreams({receiver("Stage box", kPlaying, 0), sender("Sending", kSending, 0)});
    Rig rig;
    const auto plugin = publish(rig);
    AES67Device& device = *rig.device;

    constexpr AudioObjectPropertySelector kSelectors[] = {
        kAudioObjectPropertyBaseClass, kAudioObjectPropertyClass, kAudioObjectPropertyOwner,
        kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyName, kAudioObjectPropertyManufacturer,
        kAudioObjectPropertyElementName, kAudioObjectPropertyIdentify, kAudioObjectPropertySerialNumber,
        kAudioObjectPropertyFirmwareVersion, kAudioObjectPropertyControlList,
        kAudioObjectPropertyCustomPropertyInfoList, kAudioDevicePropertyConfigurationApplication,
        kAudioDevicePropertyDeviceUID, kAudioDevicePropertyModelUID, kAudioDevicePropertyTransportType,
        kAudioDevicePropertyRelatedDevices, kAudioDevicePropertyClockDomain, kAudioDevicePropertyDeviceIsAlive,
        kAudioDevicePropertyDeviceIsRunning, kAudioDevicePropertyDeviceCanBeDefaultDevice,
        kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioDevicePropertyLatency, kAudioDevicePropertyStreams,
        kAudioDevicePropertySafetyOffset, kAudioDevicePropertyNominalSampleRate,
        kAudioDevicePropertyAvailableNominalSampleRates, kAudioDevicePropertyIcon, kAudioDevicePropertyIsHidden,
        kAudioDevicePropertyPreferredChannelsForStereo, kAudioDevicePropertyPreferredChannelLayout,
        kAudioDevicePropertyZeroTimeStampPeriod, kAudioDevicePropertyClockAlgorithm, kAudioDevicePropertyClockIsStable,
        kAudioStreamPropertyIsActive, kAudioStreamPropertyDirection, kAudioStreamPropertyTerminalType,
        kAudioStreamPropertyStartingChannel, kAudioStreamPropertyVirtualFormat,
        kAudioStreamPropertyAvailableVirtualFormats, kAudioStreamPropertyPhysicalFormat,
        kAudioStreamPropertyAvailablePhysicalFormats, kAudioControlPropertyScope, kAudioControlPropertyElement,
        kAudioLevelControlPropertyScalarValue, kAudioLevelControlPropertyDecibelValue,
        kAudioLevelControlPropertyDecibelRange, kAudioLevelControlPropertyConvertScalarToDecibels,
        kAudioLevelControlPropertyConvertDecibelsToScalar, kAudioBooleanControlPropertyValue,
        kVersionPropertySelector, Control::kInfoPropertySelector, Control::kStatusPropertySelector,
        Control::kStreamsPropertySelector, Control::kDescriptionsPropertySelector,
        Control::kRequestsPropertySelector, AES67Device::kWantsControlsRestoredSelector,
    };
    aspl::Object* const objects[] = {&device, device.GetInputStream().get(), device.GetOutputStream().get(),
                                     device.GetInputVolumeControl().get(), device.GetOutputVolumeControl().get(),
                                     device.GetInputMuteControl().get(), device.GetOutputMuteControl().get()};
    const auto set = [](aspl::Object& object, AudioObjectPropertySelector selector, const auto& value) {
        const AudioObjectPropertyAddress address = addressOf(selector);
        return object.SetPropertyData(object.GetID(), 0, &address, 0, nullptr, sizeof(value), &value);
    };

    std::lock_guard<std::mutex> hold(rig.manager().streamsMutexForTesting());
    const auto rates = mustFinish("reading the available rates", [&] { return device.GetAvailableSampleRates(); });
    CHECK(rates.size() == 1 && rates[0].mMinimum == 48000.0, "only the streams' rate, got " << rates.size());
    const int reads = mustFinish("reading every property", [&] {
        int count = 0;
        for (aspl::Object* object : objects) {
            for (const auto selector : kSelectors) {
                for (const auto scope : {kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeInput,
                                         kAudioObjectPropertyScopeOutput}) {
                    for (const AudioObjectPropertyElement element : {0u, 1u}) {
                        const AudioObjectPropertyAddress address{selector, scope, element};
                        if (!object->HasProperty(object->GetID(), 0, &address)) continue;
                        Boolean settable = false;
                        object->IsPropertySettable(object->GetID(), 0, &address, &settable);
                        UInt32 size = 0;
                        object->GetPropertyDataSize(object->GetID(), 0, &address, 0, nullptr, &size);
                        std::vector<UInt8> data(std::max<size_t>(size, 64));
                        UInt32 used = 0;
                        object->GetPropertyData(object->GetID(), 0, &address, 0, nullptr,
                                                static_cast<UInt32>(data.size()), &used, data.data());
                        ++count;
                    }
                }
            }
        }
        return count;
    });
    CHECK(reads > 100, "it should have read them, got " << reads);
    mustFinish("setting every property", [&] {
        CHECK(set(device, kAudioDevicePropertyNominalSampleRate, Float64{48000.0}) == kAudioHardwareNoError,
              "the rate it has");
        CHECK(set(device, kAudioDevicePropertyNominalSampleRate, Float64{96000.0}) != kAudioHardwareNoError,
              "a rate the streams don't have is refused");
        for (const auto& stream : {device.GetInputStream(), device.GetOutputStream()}) {
            const auto format = stream->GetPhysicalFormat();
            set(*stream, kAudioStreamPropertyPhysicalFormat, format);
            set(*stream, kAudioStreamPropertyVirtualFormat, format);
            set(*stream, kAudioStreamPropertyIsActive, UInt32{1});
        }
        for (const auto& volume : {device.GetInputVolumeControl(), device.GetOutputVolumeControl()}) {
            set(*volume, kAudioLevelControlPropertyScalarValue, Float32{0.5f});
            set(*volume, kAudioLevelControlPropertyDecibelValue, Float32{-6.0f});
        }
        for (const auto& mute : {device.GetInputMuteControl(), device.GetOutputMuteControl()}) {
            set(*mute, kAudioBooleanControlPropertyValue, UInt32{1});
        }
        return true;
    });
}

void testRateChangeIsOnlyAsked() {
    std::cout << "Setting the rate only asks for the change, also while streamsMutex_ is held" << std::endl;
    writeStreams({});
    Rig rig;
    const auto plugin = publish(rig);
    std::lock_guard<std::mutex> hold(rig.manager().streamsMutexForTesting());
    mustFinish("setting the rate", [&] {
        const AudioObjectPropertyAddress address = addressOf(kAudioDevicePropertyNominalSampleRate);
        const Float64 rate = 96000.0;
        CHECK(rig.device->SetPropertyData(rig.device->GetID(), 0, &address, 0, nullptr, sizeof(rate), &rate) ==
                  kAudioHardwareNoError,
              "it is taken");
        return true;
    });
    CHECK(changesAsked == 1, "Core Audio is asked once, got " << changesAsked);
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

// The descriptions, by stream ID
std::map<std::string, std::string> descriptionsIn(const Rig& rig) {
    std::map<std::string, std::string> found;
    const auto json = JsonValue::parse(rig.read(Control::kDescriptionsPropertySelector));
    const JsonValue* all = json ? json->find("descriptions") : nullptr;
    CHECK(all && all->asArray(), "there should be descriptions");
    if (!all || !all->asArray()) return found;
    for (const auto& item : *all->asArray()) found[*item.find("id")->asString()] = *item.find("sdp")->asString();
    return found;
}

void testDescriptionsAfterAReload() {
    std::cout << "The descriptions are those of the new list once the result is there" << std::endl;
    const auto stays = sender("Stays", kPlaying, 0);
    const auto goes = sender("Goes", kSending, 2);
    auto changes = sender("Changes", kOther, 4);
    writeStreams({stays, goes, changes});
    Rig rig;
    startIO(rig);
    const auto before = descriptionsIn(rig);
    CHECK(before.size() == 3, "all are announced, got " << before.size());

    changes.sdp.sessionName = "Changed";
    const auto comes = sender("Comes", kExtra, 6);
    writeStreams({stays, changes, comes});
    const JsonValue result = rig.reload();
    // One read at once: a second one could get a later pass
    auto after = descriptionsIn(rig);
    CHECK(countsIn(result) == "1 2 2 0", "one stays: " << result.dump(0));
    CHECK(after.size() == 3 && after.count(goes.mapping.streamID.toString()) == 0, "the one that goes has none");
    const auto id = stays.mapping.streamID.toString();
    CHECK(before.count(id) == 1 && after[id] == before.at(id), "the one that stays is announced as before");
    CHECK(after[changes.mapping.streamID.toString()].find("s=Changed") != std::string::npos, "the new name");
    CHECK(after[comes.mapping.streamID.toString()].find("s=Comes") != std::string::npos, "the new stream");
    stopIO(rig);
}

void testNewVersionsRestartNothing() {
    std::cout << "A reload with only a new version above 64 bits stops nothing" << std::endl;
    auto artist = receiver("Artist", kPlaying, 0);
    artist.sdp.sessionIDText = kArtistID;
    artist.sdp.sessionVersionText = kArtistVersion;
    auto copy = sender("Copy", kSending, 0);  // the same o= line, copied by hand
    copy.sdp.sessionIDText = kArtistID;
    copy.sdp.sessionVersionText = kArtistVersion;
    writeStreams({artist, copy});
    Rig rig;
    startIO(rig);
    const auto before = descriptionsIn(rig);
    const auto id = copy.mapping.streamID.toString();
    CHECK(before.count(id) == 1 && before.at(id).find(kArtistID) == std::string::npos &&
              before.at(id).find(kArtistVersion) == std::string::npos,
          "the send stream is announced with its own session");

    artist.sdp.sessionVersionText = "246802468024680246802468024680246802469";
    writeStreams({artist, copy});
    const JsonValue result = rig.reload();
    CHECK(countsIn(result) == "2 0 0 0", "both play on: " << result.dump(0));
    CHECK(descriptionsIn(rig) == before, "and the send stream is announced as before");

    artist.sdp.sessionIDText = "2357913579135791357913579135791357913";
    writeStreams({artist, copy});
    CHECK(countsIn(rig.reload()) == "1 1 1 0", "another session ID is another stream");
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
    CHECK(countsIn(rig.reload()) == "1 0 0 1", "the stream plays on next to an entry that can't be read");

    // As a typo in a hand edit does it: the stream stops, and the result says that its entry is bad
    const auto second = receiver("Second", kOther, 2);
    writeStreams({stream, second});
    CHECK(countsIn(rig.reload()) == "1 0 1 0", "both run");
    std::string typo = StreamConfigManager::toJSON({stream, second}, {}, {});
    const std::string rate = "\"sampleRate\": 48000";
    typo.replace(typo.rfind(rate), rate.size(), "\"sampleRate\": \"48000\"");
    writeFile(streamsPath(), typo);
    const JsonValue bad = rig.reload();
    CHECK(countsIn(bad) == "1 1 0 1" && bad.find("streams")->find("unreadable")->asUInt64() == 1u,
          "one stops, as its entry can't be read: " << bad.dump(0));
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

// Holding the lock from the first stream to the last made StartIO wait for all
// of them (#71). What others do between two streams must not spoil the result.
void testOthersGetInBetweenStreams() {
    std::cout << "Others get the lock between two streams of a reload" << std::endl;
    constexpr size_t kStreams = 8;
    std::vector<StreamID> ids;
    for (size_t i = 0; i < kStreams; ++i) ids.push_back(StreamID::generate());
    const auto streamsAt = [&ids](uint16_t shift) {
        std::vector<PersistedStreamConfig> streams;
        for (uint16_t i = 0; i < kStreams; ++i) {
            const std::string group = "239.69.93." + std::to_string(1 + i);
            auto stream = receiver("S" + std::to_string(i), group.c_str(), static_cast<uint16_t>(2 * i + shift));
            stream.mapping.streamID = ids[i];
            streams.push_back(stream);
        }
        return streams;
    };
    writeStreams(streamsAt(0));
    Rig rig;
    StreamManager& manager = rig.manager();
    CHECK(manager.getStreamCount() == kStreams, "all run");

    std::atomic<bool> done{false};
    std::atomic<int> partly{0};
    std::atomic<int> rateChanges{0};
    std::atomic<int> wrongRates{0};
    std::atomic<int> halfFiles{0};
    std::thread others([&] {
        while (!done) {
            const size_t count = manager.getStreamCount();
            if (count < kStreams) ++partly;
            if (manager.setDeviceSampleRate(96000.0)) ++rateChanges;
            if (rig.device->GetAvailableSampleRates().size() != 1) ++wrongRates;
            manager.loadSavedStreamsAtDeviceRate();
        }
    });
    std::thread saver([&] {
        while (!done) {
            if (manager.getStreamCount() == kStreams) continue;
            manager.saveAllStreams();
            const auto json = JsonValue::parse(textOf(streamsPath()));
            const JsonValue* streams = json ? json->find("streams") : nullptr;
            if (streams && streams->asArray()->size() != kStreams) ++halfFiles;
        }
    });
    std::thread io([&] {
        while (!done) {
            startIO(rig);
            stopIO(rig);
            // As between two apps. Without it this thread takes the lock back
            // before the reload gets it, which can last longer than a result may
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    for (uint16_t i = 1; i <= 6; ++i) {
        // Straight into the file: a save meanwhile can put the running streams
        // back, and then the reload finds nothing changed
        writeStreams(streamsAt(static_cast<uint16_t>(i % 2 ? 32 : 0)));
        const JsonValue result = rig.reload();
        const std::string counts = countsIn(result);
        CHECK(counts == "0 8 8 0" || counts == "8 0 0 0", "reload " << i << ": " << counts);
        CHECK(manager.getStreamCount() == kStreams && manager.getStreamsNotLoaded().empty(), "all are there again");
    }
    done = true;
    for (std::thread* thread : {&others, &saver, &io}) thread->join();
    CHECK(partly > 0, "others should see the list while the streams change");
    CHECK(rateChanges == 0, "no rate change gets in while the streams hold the rate, got " << rateChanges);
    CHECK(wrongRates == 0, "and apps are offered no other rate, got " << wrongRates);
    CHECK(halfFiles == 0, "no save writes a part of the list, got " << halfFiles);
}

void testRateChangeDuringAReload() {
    std::cout << "A rate change while a reload loads the first streams" << std::endl;
    std::vector<PersistedStreamConfig> streams;
    for (uint16_t i = 0; i < 8; ++i) {
        const std::string group = "239.69.93." + std::to_string(1 + i);
        auto stream = receiver("S" + std::to_string(i), group.c_str(), static_cast<uint16_t>(2 * i));
        if (i < 4) {
            stream.sdp.sampleRate = 96000;
            stream.sdp.framecount = framesPerPacket(stream.sdp);
        }
        streams.push_back(stream);
    }
    int at96 = 0;
    for (int i = 0; i < 10; ++i) {
        writeStreams({});
        Rig rig;
        StreamManager& manager = rig.manager();
        writeStreams(streams);
        std::atomic<bool> done{false};
        std::thread changer([&] {
            while (!done && manager.getStreamsNotLoaded().size() < static_cast<size_t>(1 + i % 4)) {}
            if (manager.setDeviceSampleRate(96000.0)) {
                manager.loadSavedStreamsAtDeviceRate();
                ++at96;
            }
        });
        const std::string counts = countsIn(rig.reload());
        done = true;
        changer.join();
        const double rate = manager.getDeviceSampleRate();
        CHECK(counts == "0 0 4 4" && manager.getStreamCount() == 4 && manager.getStreamsNotLoaded().size() == 4,
              "the four at one rate run, the other four wait: " << counts);
        CHECK(manager.isSampleRateCompatible(rate) && !manager.isSampleRateCompatible(rate == 48000.0 ? 96000.0 : 48000.0),
              "and they run at the device's rate, " << rate);
    }
    CHECK(at96 > 0, "the change should get in at least once");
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
    const std::string ptp = R"({"enabled": false, "grandmaster": true, "servo": {"windowSeconds": 40, "holdoverLimitSeconds": 30}})";
    writeFile(root + "/ptp.json", ptp);
    Rig rig;
    CHECK(restartIn(rig.reload()) == "[]", "none changed");
    writeFile(root + "/ptp.json", R"({ "servo": {"holdoverLimitSeconds": 30, "windowSeconds": 40}, "grandmaster": true, "enabled": false })");
    CHECK(restartIn(rig.reload()) == "[]", "the same settings in another order are no change");
    writeStreams({stream}, {{"latencyMs", JsonValue::number(4.0)}, {"rtcp", JsonValue::boolean(true)},
                            {"clockSource", JsonValue::string("mac")}, {"deviceName", JsonValue::string("Desk")}});
    writeFile(root + "/ptp.json", "{ \"enabled\": false }");
    const JsonValue result = rig.reload();
    CHECK(wasApplied(result) &&
              restartIn(result) == "[\"latencyMs\", \"rtcp\", \"clockSource\", \"deviceName\", \"ptp.json\"]",
          "each of them: " << result.dump(0));
    writeFile(root + "/ptp.json", ptp);

    // At a load the device takes the rate of its streams, which a reload can't
    auto at96 = stream;
    at96.sdp.sampleRate = 96000;
    at96.sdp.framecount = framesPerPacket(at96.sdp);
    writeStreams({at96}, {{"latencyMs", JsonValue::number(8.0)}, {"rtcp", JsonValue::boolean(false)}});
    const JsonValue other = rig.reload();
    CHECK(countsIn(other) == "0 1 0 1" && restartIn(other) == "[\"sampleRate\"]", "the rate: " << other.dump(0));
    std::filesystem::remove(root + "/ptp.json");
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
    testPropertiesWhileTheStreamsAreLocked();
    testRateChangeIsOnlyAsked();
    testDeviceGoesWhileRequestsWait();
    testOnlyChangedStreamsStop();
    testDescriptionsAfterAReload();
    testNewVersionsRestartNothing();
    testAFileThatCannotBeUsed();
    testStreamsThatDoNotLoad();
    testOthersGetInBetweenStreams();
    testRateChangeDuringAReload();
    testLatency();
    testSettingsThatNeedARestart();
    testReloadsDuringIO();

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
