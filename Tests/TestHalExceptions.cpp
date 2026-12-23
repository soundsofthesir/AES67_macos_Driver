// Tests/TestHalExceptions.cpp
//
// #147: no C++ exception may leave a HAL callback. libASPL's bridge has no
// catch, so an exception from StartIO, StopIO or a rate change unwinds through
// the AudioServerPlugIn C ABI and terminates coreaudiod.
//
// This binary replaces the global operator new so a test can make the n-th
// allocation on its own thread throw std::bad_alloc. Sweeping n over every
// allocation a callback makes (std::thread's state among them) reaches each
// throw point without a seam in production code. It also counts them: the IO
// callbacks may make none (#536). The replacement lives in its own binary so
// no other suite runs with it.
//
// The callbacks are called as AES67Device's Impl overrides, the code this
// driver owns. libASPL's own wrappers around them (tracer, property-change
// notifications) allocate outside the driver's control.
//
// Host-only: whatever is sent goes out with TTL 0 on the loopback interface.

#include "../Driver/AES67Device.h"
#include "../Driver/ClientRoutes.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "../NetworkEngine/RTSafeStreamInterface.h"
#include "../NetworkEngine/StreamManager.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "RxTestSupport.h"
#include "TestPorts.h"
#include <aspl/Context.hpp>
#include <aspl/ControlRequestHandler.hpp>
#include <aspl/Driver.hpp>
#include <aspl/IORequestHandler.hpp>
#include <aspl/Tracer.hpp>
#include <CoreAudio/AudioHardwareBase.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <syslog.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;

// The plug-in's factory (Driver/PlugInMain.cpp)
extern "C" void* Create(CFAllocatorRef allocator, CFUUIDRef requestedType);

// This binary's RTP ports are 23000-23999 (the table in Tests/CMakeLists.txt). A
// second copy running at the same time takes another lane (TestPorts.h, #254).
static uint16_t testPort(int lane0Port) {
    return AES67::TestSupport::rowPort(AES67::TestSupport::kHalExceptionsRtpRow, lane0Port);
}

// Takes the place of the system's syslog() for the code linked into this
// binary, libASPL's tracer among it: counts the lines and writes none.
static std::atomic<int> syslogLines{0};
extern "C" void syslog(int, const char*, ...) { ++syslogLines; }

// ---------------------------------------------------------------------------
// Allocation failure injection
// ---------------------------------------------------------------------------
namespace {

// 0: off. n > 0: the n-th allocation on this thread from now throws.
thread_local long failCountdown = 0;
thread_local bool failureInjected = false;
thread_local long allocations = 0;  // this thread's, since it started

void* allocate(std::size_t size) {
    ++allocations;
    if (failCountdown > 0 && --failCountdown == 0) {
        failureInjected = true;
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(size ? size : 1)) {
        return p;
    }
    throw std::bad_alloc();
}

// Fail the n-th allocation this thread makes while in scope.
class FailNthAllocation {
public:
    explicit FailNthAllocation(long n) {
        failureInjected = false;
        failCountdown = n;
    }
    ~FailNthAllocation() { failCountdown = 0; }
    FailNthAllocation(const FailNthAllocation&) = delete;
    FailNthAllocation& operator=(const FailNthAllocation&) = delete;
};

} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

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

// Every allocation in each callback is failed once; none takes this many
constexpr long kMaxAllocations = 2000;

// A config with one 8-channel RX stream on device channels 0-7, on a group
// of this binary's own so that an installed driver and this test don't hear
// each other's packets (#132).
void useOneStreamConfig(const std::string& name) {
    SDPSession sdp;
    sdp.sessionName = "HAL exceptions RX";
    sdp.connectionAddress = "239.69.97.1";
    sdp.port = testPort(23008);
    sdp.numChannels = 8;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = 97;
    sdp.ptime = 1;
    sdp.framecount = 48;
    sdp.ttl = 0;  // host-only
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = sdp.sessionName;
    mapping.streamChannelCount = 8;
    mapping.deviceChannelStart = 0;
    mapping.deviceChannelCount = 8;

    const std::string path = laneTempPath("aes67_halexceptions_", name + ".json");
    std::ofstream(path) << "{\"version\": \"1.0\", \"streams\": ["
                        << StreamConfigManager::configToJSON(StreamConfigManager::createConfig(sdp, mapping)).dump()
                        << "]}";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
}

// A device whose rate change can be called directly (it is protected)
class TestDevice : public AES67Device {
public:
    using AES67Device::AES67Device;
    using AES67Device::SetNominalSampleRateImpl;
};

std::shared_ptr<TestDevice> makeDevice() {
    // A quiet tracer: the default one logs every libASPL operation
    auto tracer = std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop);
    auto device = std::make_shared<TestDevice>(std::make_shared<aspl::Context>(tracer));
    device->Initialize();
    return device;
}

void testDeviceChannelConfiguration() {
    std::cout << "#152: the device advertises its discrete 128-channel layout" << std::endl;
    useOneStreamConfig("channel_configuration");
    auto device = makeDevice();
    CHECK(device->GetInputChannelCount() == AES67Device::kNumChannels, "input channel count should be 128");
    CHECK(device->GetOutputChannelCount() == AES67Device::kNumChannels, "output channel count should be 128");
    CHECK(device->GetPreferredChannelCount() == AES67Device::kNumChannels,
          "preferred channel count should be 128");
    const auto channels = device->GetPreferredChannels();
    CHECK(channels.size() == AES67Device::kNumChannels, "preferred channel descriptions should contain 128 channels");
    bool labelsAreDiscrete = channels.size() == AES67Device::kNumChannels;
    for (UInt32 channel = 0; labelsAreDiscrete && channel < AES67Device::kNumChannels; ++channel) {
        labelsAreDiscrete = channels[channel].mChannelLabel ==
                                static_cast<AudioChannelLabel>(kAudioChannelLabel_Discrete_0 + channel) &&
                            channels[channel].mChannelFlags == kAudioChannelFlags_AllOff;
    }
    CHECK(labelsAreDiscrete, "preferred channels should use ordered discrete labels with no flags");
    CHECK(device->GetInputStream()->GetTerminalType() == kAudioStreamTerminalTypeDigitalAudioInterface,
          "input stream should report a digital interface terminal");
    CHECK(device->GetOutputStream()->GetTerminalType() == kAudioStreamTerminalTypeDigitalAudioInterface,
          "output stream should report a digital interface terminal");
}

// Receive routes the IO thread can see: one per running receiver
size_t publishedRoutes(AES67Device& device) {
    size_t routes = 0;
    device.GetRTInterface()->rxRouting().read([&](const RxRouting::Route&) { ++routes; });
    return routes;
}

size_t publishedRoutes(const RxRouting& routing) {
    size_t routes = 0;
    routing.read([&](const RxRouting::Route&) { ++routes; });
    return routes;
}

constexpr UInt32 kClient = 1;

// ---------------------------------------------------------------------------
// StartIO with every one of its allocations failing in turn. Each time no
// exception may escape; a failed start must leave the network side stopped
// and the device not running; and the next start must work.
// ---------------------------------------------------------------------------
void testStartIOAllocationFailures() {
    std::cout << "#147: StartIO turns a throw into an error and rolls back" << std::endl;
    useOneStreamConfig("startio");
    auto device = makeDevice();
    CHECK(device->GetStreamManager()->getStreamCount() == 1, "the device should load the RX stream saved in its config");

    long n = 1;
    int escaped = 0;
    int refused = 0;
    int notRolledBack = 0;
    int noRestart = 0;
    for (; n <= kMaxAllocations; ++n) {
        OSStatus status = kAudioHardwareNoError;
        bool injected = false;
        try {
            FailNthAllocation fail(n);
            status = device->StartIOImpl(kClient, 0);
            injected = failureInjected;
        } catch (...) {
            injected = true;
            ++escaped;
        }
        if (!injected) {
            device->StopIOImpl(kClient, 0);
            break;  // StartIO made fewer than n allocations: every one was failed once
        }

        if (status != kAudioHardwareNoError) {
            ++refused;
            if (device->GetStreamManager()->isIOActive() || publishedRoutes(*device) != 0) {
                ++notRolledBack;
            }
        } else {
            device->StopIOImpl(kClient, 0);  // started anyway (the stream may be down): stop as the HAL would
        }

        // A clean start now has to bring the stream up
        const OSStatus again = device->StartIOImpl(kClient, 0);
        if (again != kAudioHardwareNoError || publishedRoutes(*device) != 1 ||
            !device->GetStreamManager()->isIOActive()) {
            ++noRestart;
        }
        device->StopIOImpl(kClient, 0);
    }

    CHECK(n > 1 && n <= kMaxAllocations, "the sweep should fail at least one allocation and then run clean (n=" << n << ")");
    CHECK(escaped == 0, "no exception may leave StartIOImpl (" << escaped << " of " << n - 1 << " failures escaped)");
    std::cout << "  " << n - 1 << " allocations failed, " << refused << " reported as an error" << std::endl;
    CHECK(notRolledBack == 0, "a failed StartIO must leave IO stopped and no receiver running (" << notRolledBack
                              << " did not)");
    CHECK(noRestart == 0, "the next StartIO should start the stream (" << noRestart << " of " << n - 1 << " did not)");
    CHECK(publishedRoutes(*device) == 0 && !device->GetStreamManager()->isIOActive(), "IO should end stopped");
}

// libASPL's control handler is the one hook into the base StartIO/StopIO.
class ThrowingControl : public aspl::ControlRequestHandler {
public:
    bool throwOnStart = false;
    bool throwOnStop = false;
    int stops = 0;

    OSStatus OnStartIO() override {
        if (throwOnStart) {
            throw std::runtime_error("start refused");
        }
        return kAudioHardwareNoError;
    }
    void OnStopIO() override {
        ++stops;
        if (throwOnStop) {
            throw std::runtime_error("stop refused");
        }
    }
};

// A throw from the base StartIO (after the network side started) is an error,
// and the receivers it started are stopped again.
void testBaseStartIOThrow() {
    std::cout << "#147: a throw in the base StartIO stops the network side" << std::endl;
    useOneStreamConfig("basestart");
    auto device = makeDevice();
    auto control = std::make_shared<ThrowingControl>();
    device->SetControlHandler(control);

    control->throwOnStart = true;
    OSStatus status = kAudioHardwareNoError;
    bool escaped = false;
    try {
        status = device->StartIOImpl(kClient, 0);
    } catch (...) {
        escaped = true;
    }
    CHECK(!escaped, "the exception should not leave StartIOImpl");
    CHECK(status != kAudioHardwareNoError, "StartIOImpl should report an error");
    CHECK(publishedRoutes(*device) == 0, "the receiver started before the throw should be stopped");
    CHECK(!device->GetStreamManager()->isIOActive(), "IO should not be marked running");

    control->throwOnStart = false;
    CHECK(device->StartIOImpl(kClient, 0) == kAudioHardwareNoError && publishedRoutes(*device) == 1,
          "the next StartIO should start the stream");
    device->StopIOImpl(kClient, 0);
}

// A throw from the base StopIO is an error, not an exception. libASPL then
// still counts the device as running, so the receivers must run on (#123).
// Through StartIO and StopIO, as the HAL calls them, for libASPL's count.
void testBaseStopIOThrow() {
    std::cout << "#147, #123: a throw in the base StopIO is an error and the receivers run on" << std::endl;
    useOneStreamConfig("basestop");
    auto device = makeDevice();
    auto control = std::make_shared<ThrowingControl>();
    device->SetControlHandler(control);
    CHECK(device->StartIO(device->GetID(), kClient) == kAudioHardwareNoError, "IO should start");

    control->throwOnStop = true;
    OSStatus status = kAudioHardwareNoError;
    bool escaped = false;
    try {
        status = device->StopIO(device->GetID(), kClient);
    } catch (...) {
        escaped = true;
    }
    CHECK(!escaped, "the exception should not leave StopIO");
    CHECK(status != kAudioHardwareNoError, "StopIO should report an error");
    CHECK(control->stops == 1, "the base StopIO should have run");
    CHECK(device->GetIsRunning(), "libASPL should still count the device as running");
    CHECK(publishedRoutes(*device) == 1 && device->GetStreamManager()->isIOActive(),
          "the receiver should still be running");

    control->throwOnStop = false;
    CHECK(device->StopIO(device->GetID(), kClient) == kAudioHardwareNoError, "the next StopIO should work");
    CHECK(!device->GetIsRunning() && publishedRoutes(*device) == 0 && !device->GetStreamManager()->isIOActive(),
          "the device and the network side should be stopped");
}

// Records whether the device still had its members when it let go of the handler
class HandlerLifetimeProbe : public aspl::IORequestHandler {
public:
    HandlerLifetimeProbe(const AES67Device& device, bool& deviceWasWhole)
        : device_(device), deviceWasWhole_(deviceWasWhole) {}
    ~HandlerLifetimeProbe() override { deviceWasWhole_ = device_.GetStreamManager() != nullptr; }

private:
    const AES67Device& device_;
    bool& deviceWasWhole_;
};

// The base class owns the IO handler, which refers to AES67Device's members:
// the device must let go of it before they are destroyed.
void testIOHandlerGoesBeforeWhatItUses() {
    std::cout << "#123: the device drops its IO handler before the members it refers to" << std::endl;
    useOneStreamConfig("handlerlifetime");
    auto device = makeDevice();
    bool deviceWasWhole = false;
    device->SetIOHandler(std::make_shared<HandlerLifetimeProbe>(*device, deviceWasWhole));
    device.reset();
    CHECK(deviceWasWhole, "the handler should be gone before the device's members are");
}

void testFactoryChecksTheRequestedType() {
    std::cout << "#123: the plug-in factory only makes an AudioServerPlugIn" << std::endl;
    useOneStreamConfig("factory");
    CHECK(Create(kCFAllocatorDefault, kAudioServerPlugInDriverInterfaceUUID) == nullptr,
          "another type should be refused");
    CHECK(Create(kCFAllocatorDefault, nullptr) == nullptr, "no type should be refused");
    void* plugIn = Create(kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    CHECK(plugIn != nullptr, "an AudioServerPlugIn should be made");
    if (plugIn) {
        // libASPL never frees it: a plug-in lives as long as coreaudiod
        delete aspl::Driver::GetDriver(static_cast<AudioServerPlugInDriverRef>(plugIn));
    }
}

// Starts and stops IO for two clients, as when a second app uses the device.
// Returns how many lines went to syslog meanwhile.
int syslogLinesOfTwoClients(aspl::Device& device) {
    const int before = syslogLines;
    const AudioObjectID id = device.GetID();
    CHECK(device.StartIO(id, kClient) == kAudioHardwareNoError, "IO should start");
    CHECK(device.StartIO(id, kClient + 1) == kAudioHardwareNoError, "IO should start for a second client");
    CHECK(device.StopIO(id, kClient + 1) == kAudioHardwareNoError, "IO should stop for the second client");
    CHECK(device.StopIO(id, kClient) == kAudioHardwareNoError, "IO should stop");
    return syslogLines - before;
}

// libASPL logs in StartIO and StopIO while it holds the lock that every audio
// call takes, so the plug-in's context must have a tracer that writes nothing.
void testPlugInWritesNothingToSyslog() {
    std::cout << "#595: the plug-in writes nothing to syslog when apps start and stop IO" << std::endl;
    useOneStreamConfig("syslog");
    {
        // With the default tracer, to show that lines are counted here
        auto device = std::make_shared<AES67Device>(std::make_shared<aspl::Context>());
        device->Initialize();
        CHECK(syslogLinesOfTwoClients(*device) > 0, "libASPL's default tracer should write to syslog");
    }

    const int before = syslogLines;
    void* plugIn = Create(kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    CHECK(plugIn != nullptr, "the plug-in should be made");
    if (!plugIn) return;
    aspl::Driver* driver = aspl::Driver::GetDriver(static_cast<AudioServerPlugInDriverRef>(plugIn));
    const auto device = driver->GetPlugin()->GetDeviceByIndex(0);
    CHECK(device != nullptr, "the plug-in should have a device");
    if (device) {
        const int lines = syslogLinesOfTwoClients(*device);
        CHECK(lines == 0, "starting and stopping IO should write nothing (got " << lines << " lines)");
    }
    CHECK(syslogLines == before, "nor should making the plug-in (got " << syslogLines - before << " lines)");
    delete driver;
}

// ---------------------------------------------------------------------------
// Rate change with every one of its allocations failing in turn. No exception
// may escape, and a failed change must leave the HAL's nominal rate, the
// driver, StreamManager and both streams' formats on the old rate.
// ---------------------------------------------------------------------------
bool allAt(TestDevice& device, Float64 rate) {
    return device.GetNominalSampleRate() == rate && device.GetSampleRate() == rate &&
           device.GetStreamManager()->getDeviceSampleRate() == rate &&
           device.GetInputStream()->GetPhysicalFormat().mSampleRate == rate &&
           device.GetInputStream()->GetVirtualFormat().mSampleRate == rate &&
           device.GetOutputStream()->GetPhysicalFormat().mSampleRate == rate &&
           device.GetOutputStream()->GetVirtualFormat().mSampleRate == rate;
}

void testSampleRateAllocationFailures() {
    std::cout << "#147: a rate change turns a throw into an error and keeps the old rate" << std::endl;
    useOneStreamConfig("rate");
    auto device = makeDevice();
    device->GetStreamManager()->removeAllStreams();  // no stream pins the rate
    CHECK(allAt(*device, 48000.0), "the device should start at 48 kHz");

    long n = 1;
    int escaped = 0;
    int refused = 0;
    int inconsistent = 0;
    int noRetry = 0;
    for (; n <= kMaxAllocations; ++n) {
        OSStatus status = kAudioHardwareNoError;
        bool injected = false;
        try {
            FailNthAllocation fail(n);
            status = device->SetNominalSampleRateImpl(96000.0);
            injected = failureInjected;
        } catch (...) {
            injected = true;
            ++escaped;
        }
        if (!injected) {
            break;
        }

        if (status != kAudioHardwareNoError) {
            ++refused;
        }
        if (!allAt(*device, status == kAudioHardwareNoError ? 96000.0 : 48000.0)) {
            ++inconsistent;
        }
        device->SetNominalSampleRateImpl(48000.0);

        // Without a failure the change goes through, and back
        if (device->SetNominalSampleRateImpl(96000.0) != kAudioHardwareNoError || !allAt(*device, 96000.0)) {
            ++noRetry;
        }
        device->SetNominalSampleRateImpl(48000.0);
    }

    CHECK(n > 1 && n <= kMaxAllocations, "the sweep should fail at least one allocation and then run clean (n=" << n << ")");
    CHECK(escaped == 0, "no exception may leave SetNominalSampleRateImpl (" << escaped << " of " << n - 1
                        << " failures escaped)");
    std::cout << "  " << n - 1 << " allocations failed, " << refused << " reported as an error" << std::endl;
    CHECK(refused > 0, "some failures should be reported as an error");
    CHECK(inconsistent == 0, "after each failure everything should be on one rate, 48 kHz if refused (" << inconsistent
                             << " of " << n - 1 << " were not)");
    CHECK(noRetry == 0, "a later rate change should work (" << noRetry << " did not)");
}

// ---------------------------------------------------------------------------
// The receiver and transmitter on their own: whatever allocation fails during
// start(), nothing is left half started, and the next start works.
// ---------------------------------------------------------------------------
SDPSession makeSdp(const char* group, uint16_t port, const char* direction) {
    SDPSession sdp;
    sdp.sessionName = "HAL exceptions";
    sdp.connectionAddress = group;
    sdp.port = port;
    sdp.numChannels = 2;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = 97;
    sdp.ptime = 1;
    sdp.framecount = 48;
    sdp.direction = direction;
    sdp.ttl = 0;  // host-only
    return sdp;
}

ChannelMapping makeMapping() {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = "HAL exceptions";
    mapping.streamChannelCount = 2;
    mapping.deviceChannelStart = 0;
    mapping.deviceChannelCount = 2;
    return mapping;
}

void testReceiverStartAllocationFailures() {
    std::cout << "#147: a receiver start that throws leaves nothing behind" << std::endl;
    RxHarness harness;
    RTPReceiver receiver(makeSdp("239.69.97.50", testPort(23090), "recvonly"), makeMapping(), harness.context());

    long n = 1;
    int leftBehind = 0;
    int noRetry = 0;
    for (; n <= kMaxAllocations; ++n) {
        bool started = false;
        bool injected = false;
        try {
            FailNthAllocation fail(n);
            started = receiver.start();
            injected = failureInjected;
        } catch (...) {
            injected = true;  // before anything was opened: StartIO's guard catches it
        }
        if (!injected) {
            receiver.stop();
            break;
        }
        if (started) {
            receiver.stop();
        } else if (receiver.isRunning() || publishedRoutes(harness.routing) != 0) {
            ++leftBehind;
        }
        if (!receiver.start() || publishedRoutes(harness.routing) != 1) {
            ++noRetry;
        }
        receiver.stop();
    }

    std::cout << "  " << n - 1 << " allocations failed" << std::endl;
    CHECK(n > 1 && n <= kMaxAllocations, "the sweep should fail at least one allocation and then run clean (n=" << n << ")");
    CHECK(leftBehind == 0, "a failed start must not leave the receiver running or routed (" << leftBehind << ")");
    CHECK(noRetry == 0, "the next start should work (" << noRetry << " of " << n - 1 << " did not)");
}

void testTransmitterStartAllocationFailures() {
    std::cout << "#147: a transmitter start that throws leaves nothing behind" << std::endl;
    MediaClock clock;
    clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()));
    TxRouting routing;
    // TTL 0 on the loopback interface: never leaves this machine
    RTPTransmitter transmitter(makeSdp("239.69.97.51", testPort(23092), "sendonly"), makeMapping(), TxContext{clock, routing},
                               "127.0.0.1");

    auto routes = [&] {
        size_t count = 0;
        routing.read([&](const TxRouting::Route&) { ++count; });
        return count;
    };

    long n = 1;
    int leftBehind = 0;
    int noRetry = 0;
    for (; n <= kMaxAllocations; ++n) {
        bool started = false;
        bool injected = false;
        try {
            FailNthAllocation fail(n);
            started = transmitter.start();
            injected = failureInjected;
        } catch (...) {
            injected = true;
        }
        if (!injected) {
            transmitter.stop();
            break;
        }
        if (started) {
            transmitter.stop();
        } else if (transmitter.isRunning() || routes() != 0) {
            ++leftBehind;
        }
        if (!transmitter.start() || routes() != 1) {
            ++noRetry;
        }
        transmitter.stop();
    }

    std::cout << "  " << n - 1 << " allocations failed" << std::endl;
    CHECK(n > 1 && n <= kMaxAllocations, "the sweep should fail at least one allocation and then run clean (n=" << n << ")");
    CHECK(leftBehind == 0, "a failed start must not leave the transmitter running or routed (" << leftBehind << ")");
    CHECK(noRetry == 0, "the next start should work (" << noRetry << " of " << n - 1 << " did not)");
}

// ---------------------------------------------------------------------------
// #536: audio through the assembled device. The IO handler and the streams
// must share one routing, clock and latency. If they didn't, each stream would
// look connected and every app would hear silence.
// ---------------------------------------------------------------------------
constexpr UInt32 kChannels = AES67Device::kNumChannels;
constexpr const char* kInputGroup = "239.69.97.60";
constexpr const char* kOutputGroup = "239.69.97.61";
constexpr UInt32 kInputChannel = 8;    // the receive stream's first device channel
constexpr UInt32 kOutputChannel = 16;  // the send stream's

// A config with a receive and a send stream of 2 channels each, on lo0
void useAudioConfig() {
    ChannelMapping input = makeMapping();
    input.deviceChannelStart = kInputChannel;
    ChannelMapping output = makeMapping();
    output.deviceChannelStart = kOutputChannel;
    auto receive = StreamConfigManager::createConfig(makeSdp(kInputGroup, testPort(23094), "recvonly"), input);
    auto send = StreamConfigManager::createConfig(makeSdp(kOutputGroup, testPort(23096), "sendonly"), output);
    receive.networkInterface = send.networkInterface = "lo0";
    const std::string path = laneTempPath("aes67_halexceptions_", "audio.json");
    std::ofstream(path) << "{\"version\": \"1.0\", \"streams\": [" << StreamConfigManager::configToJSON(receive).dump()
                        << ", " << StreamConfigManager::configToJSON(send).dump() << "]}";
    setenv("AES67_CONFIG_PATH", path.c_str(), 1);
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

struct DeviceAudio {
    size_t input{0};         // frames an app hears of the receive stream
    size_t output{0};        // frames of an app's audio in the send stream's packets
    int64_t playedAfter{0};  // frames from the first packet's send to its first sample
    int64_t latency{0};      // what the device tells apps that takes
    bool good{true};         // nothing wrong in either
};

constexpr int kTonePackets = 100;
constexpr UInt32 kToneFrames = kTonePackets * 48;

// A new device receives 100 ms of a tone and sends 100 ms of another
DeviceAudio playThroughADevice() {
    DeviceAudio result;
    const auto check = [&result](bool condition, const char* message) {
        CHECK(condition, message);
        result.good = result.good && condition;
    };
    useAudioConfig();
    auto device = makeDevice();
    RTP::RTPSocket capture;
    check(capture.openReceiver(kOutputGroup, testPort(23096), if_nametoindex("lo0")), "the capture socket should open");
    LoopbackSender sender(kInputGroup, testPort(23094), "lo0");
    check(device->StartIOImpl(kClient, 0) == kAudioHardwareNoError, "IO should start");
    check(publishedRoutes(*device) == 1, "the receive stream should run");
    aspl::IORequestHandler& io = *device->GetIOHandler();
    const auto deviceTimeNow = [&device] {
        const auto clock = device->GetMediaClock().snapshot();
        return clock.sampleAt(hostTimeNow()) - clock.origin;
    };

    // The app's output, 10 ms ahead: the stream's two channels and one it doesn't send
    std::vector<float> mix(static_cast<size_t>(kToneFrames) * kChannels, 0.0f);
    for (UInt32 f = 0; f < kToneFrames; ++f) {
        float* frame = &mix[static_cast<size_t>(f) * kChannels];
        frame[kOutputChannel] = 0.25f;
        frame[kOutputChannel + 1] = -0.75f;
        frame[kInputChannel] = 0.9f;
    }
    io.OnWriteMixedOutput(device->GetOutputStream(), 0.0, static_cast<Float64>(deviceTimeNow() + 480), mix.data(),
                          static_cast<UInt32>(mix.size() * sizeof(float)));

    const int64_t firstSend = deviceTimeNow();
    SendPacer pacer;
    for (int i = 0; i < kTonePackets; ++i) {
        sender.sendL24(static_cast<uint16_t>(i), static_cast<uint32_t>(i) * 48, 2, 0.5f);
        pacer.wait();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // The app's input, from the first send on
    constexpr UInt32 kBlock = 512;
    std::vector<float> block(kBlock * kChannels);
    bool rightInput = true;
    for (int64_t at = firstSend; at < firstSend + kToneFrames + 1536; at += kBlock) {
        io.OnReadClientInput(nullptr, device->GetInputStream(), 0.0, static_cast<Float64>(at), block.data(),
                             static_cast<UInt32>(block.size() * sizeof(float)));
        for (UInt32 f = 0; f < kBlock; ++f) {
            const float* frame = &block[static_cast<size_t>(f) * kChannels];
            const bool tone = near(frame[kInputChannel], 0.5f) && near(frame[kInputChannel + 1], 0.5f);
            for (UInt32 ch = 0; ch < kChannels; ++ch) {
                const bool streamChannel = ch == kInputChannel || ch == kInputChannel + 1;
                rightInput = rightInput && (frame[ch] == 0.0f || (tone && streamChannel));
            }
            if (tone && result.input++ == 0) result.playedAfter = at + f - firstSend;
        }
    }
    result.latency = device->GetInputStream()->GetLatency();
    device->StopIOImpl(kClient, 0);
    check(rightInput, "the app should hear the stream on its two channels, and nothing else");

    bool rightOutput = true;
    uint8_t buffer[2048];
    RTP::RTPPacket packet;
    while (capture.receive(packet, buffer, sizeof(buffer)) > 0) {
        std::vector<float> samples(packet.payloadSize / 3);
        RTP::L24Codec::decode(packet.payload, packet.payloadSize, samples.data());
        for (size_t i = 0; i + 1 < samples.size(); i += 2) {
            const bool tone = near(samples[i], 0.25f) && near(samples[i + 1], -0.75f);
            rightOutput = rightOutput && (tone || (samples[i] == 0.0f && samples[i + 1] == 0.0f));
            if (tone) ++result.output;
        }
    }
    check(rightOutput, "the stream should carry its two channels of the app's output, or silence");
    return result;
}

void testAudioThroughTheDevice() {
    std::cout << "#536: apps hear what the device receives, and the device sends what apps play" << std::endl;
    // A busy machine can silence most of one run or delay its first packet, so
    // a run that isn't good enough is tried again. A device that is wired
    // wrongly fails every time.
    constexpr int kMostTries = 5;
    DeviceAudio audio;
    const auto enough = [&audio] {
        return audio.input * 2 >= kToneFrames && audio.output * 2 >= kToneFrames &&
               audio.playedAfter < audio.latency + 48;
    };
    for (int i = 0; i < kMostTries && audio.good && !enough(); ++i) {
        audio = playThroughADevice();
        // The first packet ends at its arrival, and then waits for the latency
        CHECK(audio.input == 0 || audio.playedAfter >= audio.latency - 48 - 1,
              "no sample should play before the device's latency has passed (" << audio.playedAfter << " of "
                                                                              << audio.latency << " frames)");
    }
    std::cout << "  " << audio.input << " frames heard, " << audio.output << " sent of " << kToneFrames
              << "; the first played after " << audio.playedAfter << " frames, latency " << audio.latency << std::endl;
    CHECK(audio.input * 2 >= kToneFrames, "an app should hear the receive stream (" << audio.input << " frames)");
    CHECK(audio.output * 2 >= kToneFrames,
          "the send stream should carry an app's output (" << audio.output << " frames)");
    CHECK(audio.playedAfter < audio.latency + 48,
          "the stream should play at the device's latency (" << audio.playedAfter << " frames)");
}

// The callbacks on Core Audio's IO thread, with a stream each way. Allocating
// there can wait for another thread, and the app's audio then breaks up.
void testIOCallbacksAllocateNothing() {
    std::cout << "#536: the IO callbacks allocate nothing" << std::endl;
    useAudioConfig();
    auto device = makeDevice();
    CHECK(device->StartIOImpl(kClient, 0) == kAudioHardwareNoError && publishedRoutes(*device) == 1,
          "the streams should run");
    aspl::IORequestHandler& io = *device->GetIOHandler();
    const auto in = device->GetInputStream();
    const auto out = device->GetOutputStream();
    const std::shared_ptr<aspl::Client> client =
        std::make_shared<RoutedClient>(aspl::ClientInfo{}, ChannelRoute{kOutputChannel, 2});

    constexpr UInt32 kBlock = 512;
    std::vector<float> frames(kBlock * kChannels, 0.25f);
    const auto bytes = static_cast<UInt32>(frames.size() * sizeof(float));
    long made = 0;
    bool hasRamped = true;
    for (int cycle = 0; cycle < 1000; ++cycle) {
        // Every block has a new gain, so every block ramps. Setting it isn't
        // done on the IO thread, so it may allocate
        const Float32 decibels = cycle % 2 == 0 ? -20.0f : -6.0f;
        CHECK(device->GetInputVolumeControl()->SetDecibelValue(decibels) == kAudioHardwareNoError &&
                  device->GetOutputVolumeControl()->SetDecibelValue(decibels) == kAudioHardwareNoError,
              "the volumes should be set");
        const long before = allocations;
        const Float64 at = cycle * static_cast<Float64>(kBlock);
        io.OnReadClientInput(client, in, at, at, frames.data(), bytes);
        io.OnProcessClientInput(client, in, at, at, frames.data(), kBlock, kChannels);
        io.OnProcessClientOutput(client, out, at, at, frames.data(), kBlock, kChannels);
        std::fill(frames.begin(), frames.end(), 0.25f);
        io.OnProcessMixedOutput(out, at, at, frames.data(), kBlock, kChannels);
        // The first block starts at its gain
        hasRamped = hasRamped && (cycle == 0 || frames.front() != frames.back());
        io.OnWriteMixedOutput(out, at, at, frames.data(), bytes);
        made += allocations - before;
    }
    CHECK(hasRamped, "every change of the volume should ramp");
    CHECK(made == 0, "1000 IO cycles should allocate nothing (" << made << " allocations)");
    const long before = allocations;
    ::operator delete(::operator new(1));
    CHECK(allocations - before == 1, "the count should see an allocation");
    device->StopIOImpl(kClient, 0);
}

} // namespace

int main() {
    std::cout << "=== HAL exception tests (#147) ===" << std::endl;
    // No test may pick up a real ptp.json: an enabled one would bind UDP 319/320
    // and send Delay_Req onto its interface
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1);
    testDeviceChannelConfiguration();
    testReceiverStartAllocationFailures();
    testTransmitterStartAllocationFailures();
    testStartIOAllocationFailures();
    testBaseStartIOThrow();
    testBaseStopIOThrow();
    testIOHandlerGoesBeforeWhatItUses();
    testSampleRateAllocationFailures();
    testFactoryChecksTheRequestedType();
    testPlugInWritesNothingToSyslog();
    testAudioThroughTheDevice();
    testIOCallbacksAllocateNothing();

    std::cout << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
