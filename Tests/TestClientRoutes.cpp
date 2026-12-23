// Tests/TestClientRoutes.cpp
//
// #142: each app's output goes to its own channels before Core Audio mixes it.
// #596: volume and mute changes ramp, for each app that reads the input.
//
// The tests make the calls the HAL makes on the device: AddClient, then
// WillDoIOOperation when IO starts, then DoIOOperation for each client and
// cycle. Opens no sockets and starts no streams.

#include "../Driver/AES67Device.h"
#include "../Driver/ClientRoutes.h"
#include <aspl/Context.hpp>
#include <CoreAudio/AudioHardwareBase.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace AES67;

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

constexpr UInt32 kChannels = 128;
constexpr UInt32 kFrames = 64;
constexpr UInt32 kPlayer = 1;
constexpr UInt32 kBrowser = 2;
constexpr UInt32 kDaw = 3;
const char* const kPlayerApp = "test.player";
const char* const kBrowserApp = "test.browser";
const char* const kDawApp = "test.daw";

using Samples = std::vector<float>;

// Counts the configuration changes asked for, each of which restarts IO
class CountingDevice : public AES67Device {
public:
    using AES67Device::AES67Device;
    void RequestConfigurationChange(std::function<void()> change) override {
        ++configurationChanges;
        AES67Device::RequestConfigurationChange(std::move(change));
    }
    int configurationChanges = 0;
};

struct Hal {
    std::shared_ptr<CountingDevice> device = std::make_shared<CountingDevice>(std::make_shared<aspl::Context>());

    Hal() {
        device->Initialize();
        device->configurationChanges = 0;
    }

    OSStatus addClient(UInt32 id, const char* bundleID) { return changeClient(id, bundleID, true); }
    OSStatus removeClient(UInt32 id, const char* bundleID) { return changeClient(id, bundleID, false); }

    bool willDo(UInt32 client, UInt32 operation) {
        Boolean will = false;
        Boolean inPlace = false;
        const OSStatus status = device->WillDoIOOperation(device->GetID(), client, operation, &will, &inPlace);
        CHECK(status == kAudioHardwareNoError, "WillDoIOOperation should succeed");
        CHECK(will == inPlace, "a step the device does is done in place");
        return will;
    }

    // One client's output through the step before the mix
    OSStatus processOutput(UInt32 client, Samples& samples) {
        AudioServerPlugInIOCycleInfo cycle{};
        return device->DoIOOperation(device->GetID(), device->GetOutputStream()->GetID(), client,
                                     kAudioServerPlugInIOOperationProcessOutput, kFrames, &cycle, samples.data(),
                                     nullptr);
    }

    // Applies a direction's volume and mute to a block of ones at the device's
    // sample time `at`. The input's is for one client, the output's for the mix.
    Samples processLevel(UInt32 client, bool output, Float64 at) {
        Samples samples(kFrames * kChannels, 1.0f);
        AudioServerPlugInIOCycleInfo cycle{};
        cycle.mInputTime.mSampleTime = at;
        cycle.mOutputTime.mSampleTime = at;
        const auto stream = output ? device->GetOutputStream() : device->GetInputStream();
        const OSStatus status = device->DoIOOperation(
            device->GetID(), stream->GetID(), client,
            output ? kAudioServerPlugInIOOperationProcessMix : kAudioServerPlugInIOOperationProcessInput, kFrames,
            &cycle, samples.data(), nullptr);
        CHECK(status == kAudioHardwareNoError, "the level should be applied");
        return samples;
    }

private:
    OSStatus changeClient(UInt32 id, const char* bundleID, bool add) {
        CFStringRef bundle = bundleID ? CFStringCreateWithCString(nullptr, bundleID, kCFStringEncodingUTF8) : nullptr;
        AudioServerPlugInClientInfo info{};
        info.mClientID = id;
        info.mProcessID = static_cast<pid_t>(1000 + id);
        info.mIsNativeEndian = true;
        info.mBundleID = bundle;
        const OSStatus status = add ? device->AddClient(device->GetID(), &info)
                                    : device->RemoveClient(device->GetID(), &info);
        if (bundle) {
            CFRelease(bundle);
        }
        return status;
    }
};

float sampleAt(float base, UInt32 frame, UInt32 channel) {
    return base + static_cast<float>(channel) + static_cast<float>(frame) / 256.0f;
}

// `channels` channels of a signal from `first` on, silence elsewhere. Every
// frame and channel differs, and so do signals with different bases.
Samples signal(float base, UInt32 channels, UInt32 first = 0) {
    Samples samples(kFrames * kChannels, 0.0f);
    for (UInt32 f = 0; f < kFrames; ++f) {
        for (UInt32 ch = 0; ch < channels; ++ch) {
            samples[f * kChannels + first + ch] = sampleAt(base, f, ch);
        }
    }
    return samples;
}

Samples sum(const Samples& a, const Samples& b) {
    Samples total(a.size());
    for (size_t i = 0; i < a.size(); ++i) {
        total[i] = a[i] + b[i];
    }
    return total;
}

void testNoRoutesChangeNothing() {
    std::cout << "Without routes the HAL's steps are the same as before" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "client should be added");

    CHECK(!hal.willDo(kPlayer, kAudioServerPlugInIOOperationProcessOutput), "no step before the mix without routes");
    CHECK(!hal.willDo(kPlayer, kAudioServerPlugInIOOperationMixOutput), "Core Audio should do the mixing");
    CHECK(hal.willDo(kPlayer, kAudioServerPlugInIOOperationProcessMix), "the mix should be processed");
    CHECK(hal.willDo(kPlayer, kAudioServerPlugInIOOperationWriteMix), "the mix should be written");
    CHECK(hal.willDo(kPlayer, kAudioServerPlugInIOOperationReadInput), "input should be read");
}

void testRoutesTurnTheStepOn() {
    std::cout << "The step before the mix is on only while an app has a route" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "client should be added");

    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {8, 2}}}), "route should be taken");
    CHECK(hal.willDo(kPlayer, kAudioServerPlugInIOOperationProcessOutput), "a route should turn the step on");
    CHECK(!hal.willDo(kPlayer, kAudioServerPlugInIOOperationMixOutput), "Core Audio should still do the mixing");
    CHECK(hal.willDo(kPlayer, kAudioServerPlugInIOOperationWriteMix), "the mix should still be written");
    CHECK(hal.device->configurationChanges == 1, "the first route should restart IO");

    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {10, 2}}}), "route should change");
    CHECK(hal.device->configurationChanges == 1, "a changed route should not restart IO");

    CHECK(hal.device->SetAppRoutes({}), "routes should be removed");
    CHECK(!hal.willDo(kPlayer, kAudioServerPlugInIOOperationProcessOutput), "the step should be off again");
    CHECK(hal.device->configurationChanges == 2, "removing the last route should restart IO");
}

void testTwoAppsDoNotMix() {
    std::cout << "Two apps land each on their own channels" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    // One route set before its app connects, one after
    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {1, 2}}, {kBrowserApp, {126, 2}}}), "routes should be taken");
    CHECK(hal.addClient(kBrowser, kBrowserApp) == kAudioHardwareNoError, "browser should be added");

    Samples player = signal(1000.0f, 2);
    Samples browser = signal(2000.0f, 2);
    CHECK(hal.processOutput(kPlayer, player) == kAudioHardwareNoError, "player's output should be processed");
    CHECK(hal.processOutput(kBrowser, browser) == kAudioHardwareNoError, "browser's output should be processed");

    CHECK(player == signal(1000.0f, 2, 1), "the player should be on channels 1-2 only");
    CHECK(browser == signal(2000.0f, 2, 126), "the browser should be on channels 126-127 only");
    const Samples mix = sum(player, browser);
    bool separate = true;
    for (UInt32 f = 0; f < kFrames; ++f) {
        const float* const frame = &mix[f * kChannels];
        separate = separate && frame[0] == 0.0f && frame[1] == sampleAt(1000.0f, f, 0) &&
                   frame[2] == sampleAt(1000.0f, f, 1) && frame[3] == 0.0f &&
                   frame[126] == sampleAt(2000.0f, f, 0) && frame[127] == sampleAt(2000.0f, f, 1);
    }
    CHECK(separate, "the mix should hold each app's signal unchanged on its own channels");

    // What an app plays beyond its route's channels must not reach another app's
    Samples wide = signal(3000.0f, kChannels);
    CHECK(hal.processOutput(kPlayer, wide) == kAudioHardwareNoError, "wide output should be processed");
    CHECK(wide == signal(3000.0f, 2, 1), "channels beyond the route should be silent");
}

void testAppsThatPickTheirOwnChannels() {
    std::cout << "Apps that pick their own channels pass through" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    CHECK(hal.addClient(kBrowser, nullptr) == kAudioHardwareNoError, "client without a bundle ID should be added");
    CHECK(hal.addClient(kDaw, kDawApp) == kAudioHardwareNoError, "DAW should be added");
    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {8, 2}}, {kDawApp, ChannelRoute{}}}), "routes should be taken");

    const Samples all = signal(1000.0f, kChannels);
    Samples daw = all;
    CHECK(hal.processOutput(kDaw, daw) == kAudioHardwareNoError, "DAW's output should be processed");
    CHECK(daw == all, "all 128 channels of the DAW should be unchanged");

    // For now; kRouteOfUnroutedApps decides it
    Samples unrouted = all;
    CHECK(hal.processOutput(kBrowser, unrouted) == kAudioHardwareNoError, "unrouted output should be processed");
    CHECK(unrouted == all, "an app without a route should be unchanged");
}

void testVolumeIsAppliedOnce() {
    std::cout << "The step before the mix leaves the volume to the mix" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {8, 2}}}), "route should be taken");
    CHECK(hal.device->GetOutputVolumeControl()->SetDecibelValue(-6.0f) == kAudioHardwareNoError, "volume should be set");

    Samples player = signal(1000.0f, 2);
    CHECK(hal.processOutput(kPlayer, player) == kAudioHardwareNoError, "player's output should be processed");
    CHECK(player == signal(1000.0f, 2, 8), "the samples should be moved, not scaled");
}

// The first of the blocks in a ramp down from full level: every frame is
// lower than the one before it, and none is a jump
bool startsARampDown(const Samples& block) {
    float last = 1.0f;
    for (UInt32 f = 0; f < kFrames; ++f) {
        const float now = block[f * kChannels];
        if (now >= last || last - now > 0.01f || block[f * kChannels + kChannels - 1] != now) {
            return false;
        }
        last = now;
    }
    return true;
}

void testMuteRampsForEachApp() {
    std::cout << "#596: a mute ramps for the apps that were reading, and not for one that starts" << std::endl;
    const Samples full(kFrames * kChannels, 1.0f);
    const Samples silence(kFrames * kChannels, 0.0f);
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    CHECK(hal.addClient(kBrowser, kBrowserApp) == kAudioHardwareNoError, "browser should be added");
    CHECK(hal.addClient(kDaw, kDawApp) == kAudioHardwareNoError, "DAW should be added");

    CHECK(hal.processLevel(kPlayer, false, 0) == full, "unmuted input should be untouched");
    CHECK(hal.processLevel(kBrowser, false, 0) == full, "for the second app too");
    CHECK(hal.device->GetInputMuteControl()->SetIsMuted(true) == kAudioHardwareNoError, "input should mute");
    const Samples player = hal.processLevel(kPlayer, false, kFrames);
    CHECK(startsARampDown(player), "the first app should ramp");
    CHECK(hal.processLevel(kBrowser, false, kFrames) == player, "the second app should get the same ramp");
    CHECK(hal.processLevel(kDaw, false, kFrames) == silence, "an app that starts now should hear nothing");

    // The app quits and its ID is used again, in time for the very next block
    CHECK(hal.removeClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should go");
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should come back");
    CHECK(hal.processLevel(kPlayer, false, 2 * kFrames) == silence, "it should not go on with the old ramp");

    // 5 ms are 240 frames at 48 kHz: the ramp ends in the fourth block
    CHECK(hal.processLevel(kBrowser, false, 2 * kFrames) != silence, "the second app's ramp should go on");
    CHECK(hal.processLevel(kBrowser, false, 3 * kFrames) != silence, "in the third block too");
    CHECK(hal.processLevel(kBrowser, false, 4 * kFrames) != silence, "and in the fourth");
    CHECK(hal.processLevel(kBrowser, false, 5 * kFrames) == silence, "after that the input should be silent");
}

void testOutputMuteRamps() {
    std::cout << "#596: an output mute ramps, but not into a new start of IO" << std::endl;
    const Samples full(kFrames * kChannels, 1.0f);
    const Samples silence(kFrames * kChannels, 0.0f);
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    const auto mute = hal.device->GetOutputMuteControl();
    const AudioObjectID id = hal.device->GetID();

    CHECK(hal.device->StartIO(id, kPlayer) == kAudioHardwareNoError, "IO should start");
    CHECK(hal.processLevel(kPlayer, true, 0) == full, "unmuted output should be untouched");
    CHECK(mute->SetIsMuted(true) == kAudioHardwareNoError, "output should mute");
    CHECK(startsARampDown(hal.processLevel(kPlayer, true, kFrames)), "the mix should ramp");
    CHECK(mute->SetIsMuted(false) == kAudioHardwareNoError, "output should unmute");
    CHECK(hal.device->StopIO(id, kPlayer) == kAudioHardwareNoError, "IO should stop");

    // Sample times start at 0 again. This one is where the last run stopped.
    CHECK(hal.device->StartIO(id, kPlayer) == kAudioHardwareNoError, "IO should start again");
    CHECK(hal.processLevel(kPlayer, true, 2 * kFrames) == full, "a new start should not go on with the old ramp");
    CHECK(hal.device->StopIO(id, kPlayer) == kAudioHardwareNoError, "IO should stop again");
}

void testInvalidRoutesAreRefused() {
    std::cout << "Routes that are not valid change nothing" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {8, 2}}}), "route should be taken");

    CHECK(!hal.device->SetAppRoutes({{kPlayerApp, {127, 2}}}), "a route past the last channel should be refused");
    CHECK(!hal.device->SetAppRoutes({{kPlayerApp, {65535, 65535}}}), "the largest values should be refused");
    CHECK(!hal.device->SetAppRoutes({{"", {0, 2}}}), "a route without a bundle ID should be refused");

    Samples player = signal(1000.0f, 2);
    CHECK(hal.processOutput(kPlayer, player) == kAudioHardwareNoError, "player's output should be processed");
    CHECK(player == signal(1000.0f, 2, 8), "the route before should still hold");

    CHECK(hal.device->SetAppRoutes({{kPlayerApp, {0, 0}}}), "a route of no channels should be taken");
    CHECK(hal.processOutput(kPlayer, player) == kAudioHardwareNoError, "player's output should be processed");
    CHECK(player == Samples(player.size(), 0.0f), "a route of no channels should be silence");
}

// ThreadSanitizer checks this one for data races. The results are checked in
// every build: each block is on the channels of one route, never of two.
void testRoutesAndClientsChangeDuringIO() {
    std::cout << "Routes and clients change while IO runs" << std::endl;
    Hal hal;
    CHECK(hal.addClient(kPlayer, kPlayerApp) == kAudioHardwareNoError, "player should be added");
    CHECK(hal.addClient(kBrowser, kBrowserApp) == kAudioHardwareNoError, "browser should be added");

    constexpr int kRounds = 300;
    std::atomic<bool> stop{false};
    std::atomic<int> cycles{0};
    std::atomic<int> wrongBlocks{0};

    std::thread io([&] {
        const Samples playerIn = signal(1000.0f, 2);
        const Samples browserIn = signal(2000.0f, 2);
        const Samples playerA = signal(1000.0f, 2, 4);
        const Samples playerB = signal(1000.0f, 2, 40);
        const Samples browserA = signal(2000.0f, 2, 6);
        const Samples browserB = signal(2000.0f, 2, 60);
        while (!stop.load()) {
            Samples player = playerIn;
            Samples browser = browserIn;
            const bool processed = hal.processOutput(kPlayer, player) == kAudioHardwareNoError &&
                                   hal.processOutput(kBrowser, browser) == kAudioHardwareNoError;
            // Unmoved is right too: there are moments without routes
            const bool right = (player == playerIn || player == playerA || player == playerB) &&
                               (browser == browserIn || browser == browserA || browser == browserB);
            if (!processed || !right) {
                wrongBlocks.fetch_add(1);
            }
            cycles.fetch_add(1);
        }
    });

    bool changed = true;
    for (int round = 0; round < kRounds || cycles.load() < kRounds; ++round) {
        changed = changed && hal.device->SetAppRoutes({{kPlayerApp, {4, 2}}, {kBrowserApp, {6, 2}}});
        changed = changed && hal.addClient(kDaw, kDawApp) == kAudioHardwareNoError;
        changed = changed && hal.device->SetAppRoutes({{kPlayerApp, {40, 2}}, {kBrowserApp, {60, 2}}});
        changed = changed && hal.removeClient(kDaw, kDawApp) == kAudioHardwareNoError;
        changed = changed && hal.device->SetAppRoutes({});
    }
    stop.store(true);
    io.join();

    CHECK(changed, "every change should be taken");
    CHECK(wrongBlocks.load() == 0, wrongBlocks.load() << " IO cycles had audio on the wrong channels");
}

} // namespace

void testAppsWithIO() {
    std::cout << "#27: the apps that have audio running" << std::endl;
    constexpr pid_t kFirstProcess = 501;
    constexpr pid_t kSecondProcess = 502;
    using Processes = std::vector<int32_t>;
    ClientRoutes routes;
    const auto add = [&](UInt32 id, pid_t process) {
        aspl::ClientInfo info;
        info.ClientID = id;
        info.ProcessID = process;
        return routes.OnAddClient(info);
    };

    // One app with two clients, as with two audio units
    const auto first = add(1, kFirstProcess);
    const auto second = add(2, kFirstProcess);
    routes.noteIO(1, true);
    routes.noteIO(2, true);
    CHECK(routes.processesWithIO() == Processes{kFirstProcess}, "an app is there once");
    routes.noteIO(1, false);
    CHECK(routes.processesWithIO() == Processes{kFirstProcess}, "it stays while its other client runs");
    routes.OnRemoveClient(second);
    CHECK(routes.processesWithIO().empty(), "an app that goes while it plays leaves the list");

    // The app goes while its start still runs, and the start ends later
    routes.OnRemoveClient(first);
    routes.noteIO(1, true);
    CHECK(routes.processesWithIO().empty(), "a client that is gone isn't noted");
    const auto later = add(1, kSecondProcess);
    CHECK(routes.processesWithIO().empty(), "nor does a later one with its ID count as running");
    routes.noteIO(1, true);
    CHECK(routes.processesWithIO() == Processes{kSecondProcess}, "until it starts");
}

int main() {
    std::cout << "=== Per-app routing tests (#142) ===" << std::endl;
    // No test may pick up this Mac's own streams.json or ptp.json
    setenv("AES67_CONFIG_PATH", "/nonexistent/aes67-streams.json", 1);
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/aes67-ptp.json", 1);

    testNoRoutesChangeNothing();
    testRoutesTurnTheStepOn();
    testTwoAppsDoNotMix();
    testAppsThatPickTheirOwnChannels();
    testVolumeIsAppliedOnce();
    testMuteRampsForEachApp();
    testOutputMuteRamps();
    testInvalidRoutesAreRefused();
    testRoutesAndClientsChangeDuringIO();
    testAppsWithIO();

    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
