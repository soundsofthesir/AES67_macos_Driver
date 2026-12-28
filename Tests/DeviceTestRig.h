//
// DeviceTestRig.h
// AES67 macOS Driver
// A whole device in the test's process, for the tests that change it with
// requests (#27). They make the calls the HAL makes.
//
// Packets stay on this host: TTL 0, on the loopback interface. The files are in
// a directory of the test's own below /private/tmp.
//

#pragma once

#include "../Driver/AES67Device.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Control/ControlKey.h"
#include "../NetworkEngine/Json.h"
#include "../NetworkEngine/RTP/CriticalWait.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/StreamConfig.h"
#include "RxTestSupport.h"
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
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace AES67::TestRig {

using namespace AES67::TestSupport;
using TestWait::waitUntil;

inline std::atomic<int> checksPassed{0};  // checks run on several threads
inline std::atomic<int> checksFailed{0};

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

inline std::string root;       // for streams.json, ptp.json and the control directory
inline uint16_t rigPort{0};    // of every stream. Each test program has its own

// Gives the control directory the group and the mode that the installer does.
// Only root and members of admin can give it that group
inline bool makeControlDirectory() {
    const std::string path = root + "/control";
    return mkdir(path.c_str(), 0700) == 0 && chown(path.c_str(), static_cast<uid_t>(-1), Control::kKeyAccess.group) == 0 &&
           chmod(path.c_str(), Control::kKeyAccess.directoryMode) == 0;
}

// Makes the directory for a test's files and has the driver use it
inline bool setUpRig(const std::string& name, uint16_t port) {
    std::string path = "/private/tmp/aes67_" + name + "_XXXXXX";
    if (!mkdtemp(path.data())) {
        std::cerr << "can't make a directory in /private/tmp" << std::endl;
        return false;
    }
    root = path;
    rigPort = port;
    if (!makeControlDirectory()) {
        std::cerr << "can't make the control directory. The user who runs this must be root or an administrator" << std::endl;
        return false;
    }
    setenv("AES67_CONFIG_PATH", (root + "/streams.json").c_str(), 1);
    setenv("AES67_PTP_CONFIG_PATH", (root + "/ptp.json").c_str(), 1);
    return true;
}

// Removes the files. The test's exit code
inline int finishRig() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

inline PersistedStreamConfig makeStream(const std::string& name, const char* group, uint16_t deviceStart,
                                 const char* direction) {
    SDPSession sdp;
    sdp.sessionName = name;
    sdp.connectionAddress = group;
    sdp.port = rigPort;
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

inline PersistedStreamConfig receiver(const std::string& name, const char* group, uint16_t deviceStart) {
    return makeStream(name, group, deviceStart, "recvonly");
}

inline PersistedStreamConfig sender(const std::string& name, const char* group, uint16_t deviceStart) {
    return makeStream(name, group, deviceStart, "sendonly");
}

inline PersistedStreamConfig withPacketTime(PersistedStreamConfig config, double ms) {
    config.sdp.ptime = ms;
    config.sdp.framecount = framesPerPacket(config.sdp);
    return config;
}

inline std::string streamsPath() { return root + "/streams.json"; }

inline void writeFile(const std::string& path, const std::string& text) { std::ofstream(path) << text; }

inline std::string textOf(const std::string& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

inline void writeStreams(const std::vector<PersistedStreamConfig>& streams, JsonValue::Object settings = {}) {
    writeFile(streamsPath(), StreamConfigManager::toJSON(streams, {}, settings));
}

// ---------------------------------------------------------------------------
// The device
// ---------------------------------------------------------------------------

inline AudioObjectPropertyAddress addressOf(AudioObjectPropertySelector selector) {
    return {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

inline std::atomic<int> resultNotices{0};

inline OSStatus propertiesChanged(AudioServerPlugInHostRef, AudioObjectID, UInt32 count,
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

    // Sends a request and gives its result
    JsonValue ask(const JsonValue& command) {
        const std::string id = StreamID::generate().toString();
        CHECK(write(Control::makeRequest(key, id, command)) == kAudioHardwareNoError, "the request should be taken");
        const auto result = resultOf(id);
        CHECK(result, "the request should have a result: " << results());
        return result.value_or(JsonValue::object());
    }
    JsonValue reload() {
        return ask(JsonValue::object().add("command", JsonValue::string(Control::kReloadCommand)));
    }

    uint32_t latency() const { return device->GetOutputStream()->GetLatency(); }
};

inline std::atomic<int> changesAsked{0};

// From now on the host is asked for each change of the device, as in Core
// Audio. It only counts them. Without an owner libASPL makes them at once
inline std::shared_ptr<aspl::Plugin> publish(Rig& rig) {
    changesAsked = 0;
    rig.host.RequestDeviceConfigurationChange = [](AudioServerPlugInHostRef, AudioObjectID, UInt64, void*) -> OSStatus {
        ++changesAsked;
        return kAudioHardwareNoError;
    };
    auto plugin = std::make_shared<aspl::Plugin>(rig.context);
    plugin->AddDevice(rig.device);
    return plugin;
}

inline bool wasApplied(const JsonValue& result) {
    const JsonValue* applied = result.find("applied");
    return applied && applied->asBool().value_or(false);
}

inline std::string reasonIn(const JsonValue& result) {
    const JsonValue* reason = result.find("reason");
    return reason && reason->asString() ? *reason->asString() : "";
}

// "kept stopped started notLoaded"
inline std::string countsIn(const JsonValue& result) {
    const JsonValue* streams = result.find("streams");
    if (!streams) return "none";
    std::string text;
    for (const char* key : {"kept", "stopped", "started", "notLoaded"}) {
        text += (text.empty() ? "" : " ") + std::to_string(streams->find(key)->asUInt64().value_or(999));
    }
    return text;
}

inline std::string restartIn(const JsonValue& result) {
    const JsonValue* settings = result.find("needsRestart");
    return settings ? settings->dump(0) : "none";
}

inline Control::ReceiveCounters received(StreamManager& manager, const StreamID& id) {
    for (const auto& stream : manager.streamStatuses()) {
        if (stream.id == id) return std::get<Control::ReceiveCounters>(stream.counters);
    }
    return {};
}

inline Control::SendCounters sent(StreamManager& manager, const StreamID& id) {
    for (const auto& stream : manager.streamStatuses()) {
        if (stream.id == id) return std::get<Control::SendCounters>(stream.counters);
    }
    return {};
}

// A device on the network that sends `group` a packet each millisecond, until
// stop(). Its thread has the priority and the timer of the driver's send
// threads, and counts its packets that are as late as those the driver skips.
class StageBox {
public:
    explicit StageBox(const char* group, uint16_t channels = 2)
        : thread_([this, group, channels] { run(group, channels); }) {}
    ~StageBox() { stop(); }
    StageBox(const StageBox&) = delete;
    StageBox& operator=(const StageBox&) = delete;

    // How many packets it sent
    uint32_t stop() {
        done_ = true;
        if (thread_.joinable()) thread_.join();
        return packets_;
    }
    uint32_t packets() const { return packets_; }
    uint32_t latePackets() const { return latePackets_; }

private:
    void run(const char* group, uint16_t channels) {
        AudioThreadPriority::configureForRealTime();
        LoopbackSender out(group, rigPort, "lo0");
        CriticalWait wait;
        const auto period = static_cast<uint64_t>(HostTimebase::current().ticksPerSecond() * 0.001);
        const uint64_t tooLate = static_cast<uint64_t>(RTPTransmitter::kMaxLatePackets) * period;
        for (uint64_t due = hostTimeNow(); !done_; due += period) {
            if (hostTimeNow() < due) wait.until(due);
            if (hostTimeNow() >= due + tooLate) ++latePackets_;
            const uint32_t n = packets_++;
            out.sendL24(static_cast<uint16_t>(n), 1000 + n * kFramesPerPacket, channels, 0.25f);
        }
    }

    std::atomic<bool> done_{false};
    std::atomic<uint32_t> packets_{0};
    std::atomic<uint32_t> latePackets_{0};
    std::thread thread_;  // last: it uses the others
};

// Whether the send stream skipped packets and whether the stage box was late
struct Late {
    bool stream{false};
    bool box{false};
};
template <typename Body>
Late lateDuring(Rig& rig, const StreamID& id, const StageBox& box, Body body) {
    const uint64_t skippedBefore = sent(rig.manager(), id).packetsSkipped;
    const uint32_t lateBefore = box.latePackets();
    body();
    // Each thread counts how late it was before it sends the next packet
    const uint64_t streamPackets = sent(rig.manager(), id).packetsSent;
    const uint32_t boxPackets = box.packets();
    CHECK(waitUntil([&] {
              return sent(rig.manager(), id).packetsSent > streamPackets && box.packets() > boxPackets;
          }),
          "the stream and the stage box still send");
    return {sent(rig.manager(), id).packetsSkipped != skippedBefore, box.latePackets() != lateBefore};
}

// Repeats `change`, which must not hold up the thread of the send stream `id`.
// The stream skips packets when its thread is 4 ms late, but a busy machine makes
// it late too. So a round counts only if the stage box was on time in it. These
// rounds are compared with those in which only the stage box was late, and with
// equally long stretches without a change in which only the stream was.
//
// It finds a fault that skips packets in at least a quarter of the changes, and
// mostly one in a tenth. It can miss a rarer one, one that shows later than
// kSettles after the change, one on a machine that is held up in most rounds, and
// a change that loads the machine so much that the stage box is late as well.
template <typename Body>
void checkNotHeldUp(Rig& rig, const StreamID& id, const StageBox& box, Body change) {
    constexpr int kRounds = 20;  // and as many again for each one that counts
    constexpr int kMostRounds = 120;
    // A change can hold up the thread just after it returned. Without this wait
    // the skipped packets would count for the stretch without a change.
    constexpr auto kSettles = std::chrono::milliseconds(20);
    // By simulation, under 1 in 1000 runs fail on a machine that makes both late
    // alone equally often, and under 1 in 100 if one is late three times as often
    constexpr int kMargin = 6;
    int rounds = 0;
    int boxOnTime = 0;
    int onlyStream = 0;
    int onlyBox = 0;
    int withoutChange = 0;
    while (rounds < kMostRounds && boxOnTime < kRounds * (onlyStream + 1)) {
        const auto start = std::chrono::steady_clock::now();
        const Late changing = lateDuring(rig, id, box, [&] {
            change(rounds);
            std::this_thread::sleep_for(kSettles);
        });
        const auto took = std::chrono::steady_clock::now() - start;
        const Late still = lateDuring(rig, id, box, [&] { std::this_thread::sleep_for(took); });
        ++rounds;
        if (!changing.box) ++boxOnTime;
        if (changing.stream && !changing.box) ++onlyStream;
        if (changing.box && !changing.stream) ++onlyBox;
        if (still.stream && !still.box) ++withoutChange;
    }
    std::ostringstream counts;
    counts << "late in " << rounds << " rounds: only the stream " << onlyStream << ", only the stage box " << onlyBox
           << ", only the stream without a change " << withoutChange << ", the stage box on time in " << boxOnTime;
    std::cout << "  " << counts.str() << std::endl;
    CHECK(onlyStream < 2 * std::max(onlyBox, withoutChange) + kMargin,
          "a change doesn't make the stream skip packets: " << counts.str());
}

inline void startIO(Rig& rig) {
    CHECK(rig.device->StartIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should start");
}
inline void stopIO(Rig& rig) {
    CHECK(rig.device->StopIO(rig.device->GetID(), 0) == kAudioHardwareNoError, "IO should stop");
}

// Runs `body` while audio runs, packets arrive for `playing`, and an app reads
// the messages and writes requests without the key
template <typename Body>
void duringIO(Rig& rig, const PersistedStreamConfig& playing, Body body) {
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
            const auto run = [&](const std::shared_ptr<aspl::Stream>& stream, UInt32 operation) {
                rig.device->DoIOOperation(rig.device->GetID(), stream->GetID(), 0, operation, kFrames, &cycle,
                                          samples.data(), nullptr);
            };
            run(rig.device->GetInputStream(), kAudioServerPlugInIOOperationReadInput);
            run(rig.device->GetInputStream(), kAudioServerPlugInIOOperationProcessInput);
            run(rig.device->GetOutputStream(), kAudioServerPlugInIOOperationProcessMix);
            run(rig.device->GetOutputStream(), kAudioServerPlugInIOOperationWriteMix);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::thread packets([&] {
        LoopbackSender out(playing.sdp.connectionAddress.c_str(), playing.sdp.port, "lo0");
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
    body();
    done = true;
    for (std::thread* thread : {&io, &packets, &reader}) thread->join();
}

} // namespace AES67::TestRig
