//
// ControlProbeWorker.cpp
// AES67 macOS Driver - issue #27, step 0 of Docs/ControlChannel-Plan.md
//
// The parts of the probe client that call Core Audio, each in a process and
// an account of its own. Each prints "key=value" lines for the main process.
//

#include "ControlProbeWorker.h"
#include "ControlProbe.h"
#include <CoreAudio/CoreAudio.h>
#include <grp.h>
#include <mach/mach_time.h>
#include <pwd.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

namespace ControlProbe {
namespace {

constexpr uint64_t kSettleNs = 5 * NSEC_PER_SEC;       // how long a written value may take to arrive
constexpr uint64_t kRepeatLimitNs = 120 * NSEC_PER_SEC;
constexpr std::string_view kRealDeviceUID = "com.aes67.driver.device";

/// Whether `uid` is the real driver's device. One with a name of its own has
/// the UID "com.aes67.driver.device.<name>" (#430). isDriverDeviceUID() in
/// Shared/DeviceIdentity.h is the same rule once #430 is merged.
constexpr bool isRealDeviceUID(std::string_view uid) {
    return uid.substr(0, kRealDeviceUID.size()) == kRealDeviceUID &&
           (uid.size() == kRealDeviceUID.size() || uid[kRealDeviceUID.size()] == '.');
}
static_assert(!isRealDeviceUID(kDeviceUID), "the probe must not take its own device for the real one");

uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
double ms(uint64_t ns) { return static_cast<double>(ns) / 1e6; }
void sleepMs(int value) { std::this_thread::sleep_for(std::chrono::milliseconds(value)); }

void print(const std::string& key, const std::string& value) {
    printf("%s=%s\n", key.c_str(), value.c_str());
    fflush(stdout);
}
void print(const std::string& key, uint64_t value) { print(key, std::to_string(value)); }
void printMs(const std::string& key, uint64_t ns) {
    char text[32];
    snprintf(text, sizeof(text), "%.1f", ms(ns));
    print(key, text);
}

/// "ok", or the error as its four characters if it has them, else the number
std::string statusText(OSStatus status) {
    if (status == noErr) return "ok";
    const auto code = static_cast<uint32_t>(status);
    std::string text = "'";
    for (int shift = 24; shift >= 0; shift -= 8) {
        const char c = static_cast<char>((code >> shift) & 0xff);
        if (c < 0x20 || c > 0x7e) return "error " + std::to_string(status);
        text += c;
    }
    return "error " + text + "'";
}

AudioObjectPropertyAddress globalAddress(AudioObjectPropertySelector selector) {
    return {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

/// kAudioObjectUnknown if there is no such device
AudioObjectID deviceWithUID(CFStringRef uid) {
    const AudioObjectPropertyAddress address = globalAddress(kAudioHardwarePropertyTranslateUIDToDevice);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    const OSStatus status =
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(uid), &uid, &size, &device);
    return status == noErr ? device : kAudioObjectUnknown;
}

/// The hidden device can only be found by its UID. Waits up to 10 seconds, as
/// Core Audio may have just restarted.
AudioObjectID findDevice() {
    CFStringRef uid = toCFString(kDeviceUID);
    AudioObjectID device = kAudioObjectUnknown;
    for (int attempt = 0; attempt < 20; ++attempt) {
        device = deviceWithUID(uid);
        if (device != kAudioObjectUnknown) break;
        sleepMs(500);
    }
    CFRelease(uid);
    return device;
}

OSStatus readText(AudioObjectID device, AudioObjectPropertySelector selector, std::string& text) {
    const AudioObjectPropertyAddress address = globalAddress(selector);
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    const OSStatus status = AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &value);
    text.clear();
    if (status == noErr && value) {
        if (CFGetTypeID(value) == CFStringGetTypeID()) text = toString(value);
        CFRelease(value);
    }
    return status;
}

OSStatus writeText(AudioObjectID device, AudioObjectPropertySelector selector, const std::string& text) {
    const AudioObjectPropertyAddress address = globalAddress(selector);
    CFStringRef value = toCFString(text);
    if (!value) return kAudioHardwareUnspecifiedError;
    const OSStatus status = AudioObjectSetPropertyData(device, &address, 0, nullptr, sizeof(value), &value);
    CFRelease(value);
    return status;
}

/// Reads `selector` until it holds `expected`. Core Audio may apply a write
/// after AudioObjectSetPropertyData has returned.
bool waitForText(AudioObjectID device, AudioObjectPropertySelector selector, const std::string& expected) {
    const uint64_t end = nowNs() + kSettleNs;
    std::string text;
    do {
        if (readText(device, selector, text) == noErr && text == expected) return true;
        sleepMs(5);
    } while (nowNs() < end);
    return false;
}

std::string writeAndReadBack(AudioObjectID device, const std::string& text) {
    const OSStatus status = writeText(device, kText, text);
    if (status != noErr) return statusText(status);
    return waitForText(device, kText, text) ? "ok" : "the text didn't come back";
}

std::string stateValue(const std::string& state, const std::string& key) {
    std::istringstream lines(state);
    for (std::string line; std::getline(lines, line);) {
        if (line.compare(0, key.size() + 1, key + "=") == 0) return line.substr(key.size() + 1);
    }
    return {};
}

/// The driver's state, made after this call if writing works. If it doesn't,
/// whatever a plain read gives.
std::string freshState(AudioObjectID device) {
    const std::string nonce = std::to_string(getpid()) + "-" + std::to_string(nowNs());
    std::string state;
    if (writeText(device, kRequest, kStatePrefix + nonce) == noErr) {
        const uint64_t end = nowNs() + kSettleNs;
        do {
            if (readText(device, kState, state) == noErr && stateValue(state, "nonce") == nonce) return state;
            sleepMs(5);
        } while (nowNs() < end);
    }
    readText(device, kState, state);
    return state;
}

// --- Items 1 to 3, 5, 6 and 10 ---

int runState(AudioObjectID device) {
    // The driver's checks at load take up to 5 seconds
    uint64_t start = nowNs();
    std::string state = freshState(device);
    for (int i = 0; i < 16 && stateValue(state, "service").empty(); ++i) {
        sleepMs(500);
        start = nowNs();
        state = freshState(device);
    }
    // Without working writes, Core Audio could answer with a state it kept.
    // The driver reads the same clock.
    print("fresh", strtoull(stateValue(state, "madeat").c_str(), nullptr, 10) >= start ? "yes" : "no");
    fputs(state.c_str(), stdout);
    return 0;
}

int runTexts(AudioObjectID device) {
    for (const FixedText& fixed : kFixedTexts) {
        const std::string size = std::to_string(fixed.bytes);
        std::string text;
        uint64_t start = nowNs();
        const OSStatus status = readText(device, fixed.selector, text);
        printMs("readms." + size, nowNs() - start);
        const bool whole = text == makeText(fixed.bytes, fixed.selector);
        print("read." + size, status != noErr ? statusText(status) : whole ? "ok" : "the text is different");

        start = nowNs();
        print("write." + size, writeAndReadBack(device, makeText(fixed.bytes, static_cast<uint32_t>(start))));
        printMs("writems." + size, nowNs() - start);
    }
    return 0;
}

std::string pidText(const std::string& seen) {
    if (seen == std::to_string(getpid())) return "own";
    return seen == "0" ? "0" : seen.empty() || seen == "-1" ? "unknown" : "of another process";
}

int runAccount(AudioObjectID device) {
    std::string text;
    const FixedText& fixed = kFixedTexts[0];
    const OSStatus status = readText(device, fixed.selector, text);
    const bool whole = text == makeText(fixed.bytes, fixed.selector);
    print("read", status != noErr ? statusText(status) : whole ? "ok" : "the text is different");
    print("write", writeAndReadBack(device, makeText(200, static_cast<uint32_t>(nowNs()))));

    const std::string before = freshState(device);
    // If this process's request didn't arrive, the driver still has the ID of
    // an earlier writer
    const std::string ownNonce = std::to_string(getpid()) + "-";
    const bool arrived = stateValue(before, "nonce").compare(0, ownNonce.size(), ownNonce) == 0;
    print("writerpid", arrived ? pidText(stateValue(before, "writerpid")) : "unknown");
    print("readerpid", pidText(stateValue(before, "readerpid")));
    print("refuse", statusText(writeText(device, kRequest, kRefuseRequest)));
    const uint64_t end = nowNs() + kSettleNs;
    bool reached = false;
    while (!reached && nowNs() < end) {
        const std::string refused = stateValue(freshState(device), "refused");
        reached = !refused.empty() && refused != stateValue(before, "refused");
        if (!reached) sleepMs(50);
    }
    print("refusereached", reached ? "yes" : "no");
    return 0;
}

int runRepeat(AudioObjectID device, bool write, uint64_t count) {
    // 4 KB, so that a leak of every value would come to about 40 MB, which
    // stands out and does no harm
    const std::string texts[2] = {makeText(kRepeatText.bytes, 1), makeText(kRepeatText.bytes, 2)};
    // The driver has this text from the start, so reading doesn't need a write
    const std::string fixedText = makeText(kRepeatText.bytes, kRepeatText.selector);
    const uint64_t start = nowNs();
    uint64_t done = 0;
    uint64_t errors = 0;
    std::string text;
    for (; done < count && nowNs() - start < kRepeatLimitNs; ++done) {
        const bool good = write ? writeText(device, kText, texts[done % 2]) == noErr
                                : readText(device, kRepeatText.selector, text) == noErr && text == fixedText;
        if (!good) ++errors;
    }
    print("done", done);
    print("errors", errors);
    printMs("ms", nowNs() - start);
    // Writes may still be on their way
    if (write && errors == 0 && done > 0) {
        print("last", waitForText(device, kText, texts[(done - 1) % 2]) ? "ok" : "the last text didn't arrive");
    }
    return 0;
}

int runReadFile(const std::string& path) {
    errno = 0;
    std::ifstream file(path);
    if (!file) {
        print("file", errno == EACCES ? "denied" : errno == ENOENT ? "missing" : "error " + std::to_string(errno));
        return 0;
    }
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    print("file", text == kKeyText ? "read" : "wrong content");
    return 0;
}

// --- Items 4 and 9 ---

/// Listens to `selector` for `seconds`, and reads it at each notification.
/// With `poll`, it also reads it all the time. Only a read that succeeds, and
/// for kRequest gives the driver's own text, counts as a good one. For kRequest,
/// a request of freshState() is a written value too, so it counts as seen.
int runListen(AudioObjectID device, AudioObjectPropertySelector selector, double seconds, const std::string& needle,
              bool poll) {
    dispatch_queue_t queue = dispatch_queue_create("com.aes67driver.controlprobe.listen", DISPATCH_QUEUE_SERIAL);
    const std::string expected = selector == kRequest ? kRequestsPrefix : "";
    __block uint64_t notifications = 0;  // these five are used on the queue only
    __block uint64_t seenAt = 0;
    __block uint64_t goodReads = 0;
    __block uint64_t otherReads = 0;
    __block uint64_t lastGoodRead = 0;  // when it began
    void (^look)(void) = ^{
      const uint64_t start = nowNs();
      std::string text;
      const OSStatus readStatus = readText(device, selector, text);
      if (readStatus == noErr && text.compare(0, expected.size(), expected) == 0) {
          ++goodReads;
          lastGoodRead = start;
      } else {
          ++otherReads;
      }
      const bool stateRequest = selector == kRequest && text.compare(0, strlen(kStatePrefix), kStatePrefix) == 0;
      if (seenAt == 0 && (stateRequest || text.find(needle) != std::string::npos)) seenAt = nowNs();
    };
    const AudioObjectPropertyAddress address = globalAddress(selector);
    AudioObjectPropertyListenerBlock listener = ^(UInt32, const AudioObjectPropertyAddress*) {
      ++notifications;
      look();
    };
    const OSStatus status = AudioObjectAddPropertyListenerBlock(device, &address, queue, listener);
    print("listen", statusText(status));
    print("ready", "yes");

    const uint64_t end = nowNs() + static_cast<uint64_t>(seconds * 1e9);
    while (nowNs() < end) {
        if (poll) dispatch_sync(queue, look);
        sleepMs(10);
    }
    if (status == noErr) AudioObjectRemovePropertyListenerBlock(device, &address, queue, listener);
    dispatch_sync(queue, ^{
      print("notifications", notifications);
      print("goodreads", goodReads);
      print("otherreads", otherReads);
      print("lastgoodread", lastGoodRead);
      print("seenat", seenAt);
    });
    return 0;
}

int runWrite(AudioObjectID device, AudioObjectPropertySelector selector, const std::string& text) {
    const std::string before = stateValue(freshState(device), "requests");
    print("at", nowNs());
    print("write", statusText(writeText(device, selector, text)));
    // Whether this process itself gets the value back
    bool own = false;
    std::string value;
    for (int i = 0; i < 20; ++i) {
        readText(device, selector, value);
        own = own || value.find(text) != std::string::npos;
        sleepMs(10);
    }
    print("own", own ? "yes" : "no");
    // The driver doesn't count the requests of freshState()
    const std::string after = stateValue(freshState(device), "requests");
    const bool arrived = !before.empty() && !after.empty() &&
                         strtoull(after.c_str(), nullptr, 10) > strtoull(before.c_str(), nullptr, 10);
    print("arrived", arrived ? "yes" : "no");
    print("arrivedby", nowNs());
    return 0;
}

// --- Item 8 ---

int runTick(AudioObjectID device, double seconds) {
    uint64_t reads = 0;
    uint64_t old = 0;
    uint64_t errors = 0;
    uint64_t oldest = 0;
    uint64_t values = 0;
    std::string last;
    const uint64_t end = nowNs() + static_cast<uint64_t>(seconds * 1e9);
    while (nowNs() < end) {
        const uint64_t before = nowNs() / NSEC_PER_SEC;  // the driver reads the same clock
        std::string text;
        if (readText(device, kTick, text) != noErr || text.empty()) {
            ++errors;
        } else {
            const uint64_t value = strtoull(text.c_str(), nullptr, 10);
            ++reads;
            if (value < before) {
                ++old;
                oldest = std::max(oldest, before - value);
            }
            if (text != last) ++values;
            last = text;
        }
        sleepMs(200);
    }
    print("reads", reads);
    print("errors", errors);
    print("values", values);
    print("old", old);
    print("oldest", oldest);
    return 0;
}

// --- Item 7 ---

int runSlow(AudioObjectID device) {
    std::string text;
    const uint64_t start = nowNs();
    const OSStatus status = readText(device, kSlow, text);
    const uint64_t end = nowNs();
    print("status", statusText(status));
    printMs("ms", end - start);
    print("start", start);
    print("end", end);
    return 0;
}

struct Playback {
    std::atomic<uint64_t> callbacks{0};
    std::atomic<uint64_t> longestGap{0};  // host ticks
    std::atomic<uint64_t> jumps{0};
    std::atomic<uint64_t> overloads{0};
    std::atomic<uint64_t> lastCall{0};  // host ticks, 0 before the first call
    // Used by the IO thread only
    double nextSample = -1.0;
};

// Plays silence, and records whether Core Audio calls it in time
OSStatus silentIO(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*, const AudioTimeStamp*,
                  AudioBufferList* output, const AudioTimeStamp* outputTime, void* context) {
    auto* playback = static_cast<Playback*>(context);
    UInt32 frames = 0;
    for (UInt32 i = 0; output && i < output->mNumberBuffers; ++i) {
        AudioBuffer& buffer = output->mBuffers[i];
        if (buffer.mData) memset(buffer.mData, 0, buffer.mDataByteSize);
        if (i == 0 && buffer.mNumberChannels > 0) {
            frames = buffer.mDataByteSize / (buffer.mNumberChannels * static_cast<UInt32>(sizeof(Float32)));
        }
    }
    const uint64_t now = mach_absolute_time();
    const uint64_t lastCall = playback->lastCall.load(std::memory_order_relaxed);
    if (lastCall != 0) {
        const uint64_t gap = now - lastCall;
        if (gap > playback->longestGap.load(std::memory_order_relaxed)) {
            playback->longestGap.store(gap, std::memory_order_relaxed);
        }
    }
    playback->lastCall.store(now, std::memory_order_relaxed);
    if (outputTime && (outputTime->mFlags & kAudioTimeStampSampleTimeValid) != 0) {
        const double sample = outputTime->mSampleTime;
        if (playback->nextSample >= 0.0 && std::abs(sample - playback->nextSample) > 1.0) {
            playback->jumps.fetch_add(1, std::memory_order_relaxed);
        }
        playback->nextSample = sample + frames;
    }
    playback->callbacks.fetch_add(1, std::memory_order_relaxed);
    return noErr;
}

/// Why the probe must not play to `device`, empty if it may. Running the AES67
/// device would make the real driver join its multicast groups, and the probe
/// must not cause network traffic. An aggregate or multi-output device runs
/// the devices in it, so those are checked too.
std::string reasonNotToPlay(AudioObjectID device, int depth = 0) {
    std::string uid;
    if (readText(device, kAudioDevicePropertyDeviceUID, uid) != noErr || uid.empty()) {
        return "a device of the default output has no readable UID";
    }
    if (isRealDeviceUID(uid)) {
        return depth == 0 ? "the AES67 device is the default output" : "the default output contains the AES67 device";
    }

    const AudioObjectPropertyAddress address = globalAddress(kAudioAggregateDevicePropertyFullSubDeviceList);
    if (!AudioObjectHasProperty(device, &address)) return {};
    constexpr int kMaxDepth = 4;
    CFArrayRef parts = nullptr;
    UInt32 size = sizeof(parts);
    const OSStatus status = AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &parts);
    if (status != noErr || !parts || depth >= kMaxDepth) {
        if (status == noErr && parts) CFRelease(parts);
        return "the devices in the default output can't be listed";
    }
    std::string reason;
    for (CFIndex i = 0; reason.empty() && i < CFArrayGetCount(parts); ++i) {
        const void* part = CFArrayGetValueAtIndex(parts, i);
        if (!part || CFGetTypeID(part) != CFStringGetTypeID()) {
            reason = "the devices in the default output can't be listed";
            continue;
        }
        auto partUID = static_cast<CFStringRef>(part);
        const AudioObjectID partDevice = deviceWithUID(partUID);
        if (isRealDeviceUID(toString(partUID))) {
            reason = "the default output contains the AES67 device";
        } else if (partDevice != kAudioObjectUnknown) {  // else it isn't connected, so it can't run
            reason = reasonNotToPlay(partDevice, depth + 1);
        }
    }
    CFRelease(parts);
    return reason;
}

/// Turns the device's input streams off for `io`, as Tools/aes67ctl/KeepAlive.cpp
/// does: input needs microphone permission. Call it before AudioDeviceStart.
OSStatus disableInput(AudioObjectID device, AudioDeviceIOProcID io) {
    const AudioObjectPropertyAddress streams{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput,
                                             kAudioObjectPropertyElementMain};
    if (!AudioObjectHasProperty(device, &streams)) return noErr;
    UInt32 size = 0;
    const OSStatus status = AudioObjectGetPropertyDataSize(device, &streams, 0, nullptr, &size);
    if (status != noErr) return status;
    const UInt32 count = size / sizeof(AudioStreamID);
    if (count == 0) return noErr;

    // Zeroed, so every stream is off
    std::vector<UInt8> storage(offsetof(AudioHardwareIOProcStreamUsage, mStreamIsOn) + count * sizeof(UInt32));
    auto* usage = reinterpret_cast<AudioHardwareIOProcStreamUsage*>(storage.data());
    usage->mIOProc = reinterpret_cast<void*>(io);
    usage->mNumberStreams = count;
    const AudioObjectPropertyAddress address{kAudioDevicePropertyIOProcStreamUsage, kAudioObjectPropertyScopeInput,
                                             kAudioObjectPropertyElementMain};
    return AudioObjectSetPropertyData(device, &address, 0, nullptr, static_cast<UInt32>(storage.size()),
                                      storage.data());
}

/// Times other Core Audio calls, and plays silence to the default output, for
/// `seconds`
int runWatch(AudioObjectID device, double seconds) {
    AudioObjectID output = kAudioObjectUnknown;
    UInt32 size = sizeof(output);
    AudioObjectPropertyAddress address = globalAddress(kAudioHardwarePropertyDefaultOutputDevice);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, &output);

    std::string sound = output == kAudioObjectUnknown ? "there is no default output" : reasonNotToPlay(output);
    if (sound.empty()) sound = "yes";

    Playback playback;
    Playback* playbackPointer = &playback;
    AudioDeviceIOProcID io = nullptr;
    dispatch_queue_t queue = dispatch_queue_create("com.aes67driver.controlprobe.watch", DISPATCH_QUEUE_SERIAL);
    const AudioObjectPropertyAddress overload = globalAddress(kAudioDeviceProcessorOverload);
    AudioObjectPropertyListenerBlock onOverload = ^(UInt32, const AudioObjectPropertyAddress*) {
      ++playbackPointer->overloads;
    };
    if (sound == "yes") {
        OSStatus status = AudioDeviceCreateIOProcID(output, silentIO, &playback, &io);
        if (status == noErr) status = disableInput(output, io);
        if (status == noErr) status = AudioDeviceStart(output, io);
        for (int i = 0; i < 300 && status == noErr && playback.callbacks < 10; ++i) sleepMs(10);
        if (status != noErr) {
            sound = "the default output didn't start: " + statusText(status);
        } else if (playback.callbacks < 10) {
            sound = "the default output didn't run";
        }
        sleepMs(500);  // past the irregular start
        if (sound == "yes") AudioObjectAddPropertyListenerBlock(output, &overload, queue, onOverload);
    }
    const uint64_t firstCallbacks = playback.callbacks;
    const uint64_t firstJumps = playback.jumps;
    playback.longestGap = 0;
    print("ready", "yes");

    uint64_t longestOther = 0;
    uint64_t otherErrors = 0;
    uint64_t longestProbe = 0;
    uint64_t rounds = 0;
    const uint64_t watchStartTicks = mach_absolute_time();
    const uint64_t watchStart = nowNs();
    print("start", watchStart);
    const uint64_t end = watchStart + static_cast<uint64_t>(seconds * 1e9);
    while (nowNs() < end) {
        uint64_t start = nowNs();
        address = globalAddress(kAudioHardwarePropertyDevices);
        size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) != noErr) {
            ++otherErrors;
        }
        if (output != kAudioObjectUnknown) {
            std::string name;
            if (readText(output, kAudioObjectPropertyName, name) != noErr) ++otherErrors;
            UInt32 running = 0;
            size = sizeof(running);
            address = globalAddress(kAudioDevicePropertyDeviceIsRunningSomewhere);
            if (AudioObjectGetPropertyData(output, &address, 0, nullptr, &size, &running) != noErr) ++otherErrors;
        }
        longestOther = std::max(longestOther, nowNs() - start);

        start = nowNs();
        std::string text;
        readText(device, kTick, text);
        longestProbe = std::max(longestProbe, nowNs() - start);
        ++rounds;
        sleepMs(20);
    }

    const uint64_t watchEnd = nowNs();
    // If the sound stopped and didn't come back, no callback has counted that
    // gap. Without any callback, it is as long as the watch.
    const uint64_t lastCall = playback.lastCall;
    const uint64_t gapStart = lastCall != 0 ? lastCall : watchStartTicks;
    const uint64_t endTicks = mach_absolute_time();
    const uint64_t openGap = endTicks > gapStart ? endTicks - gapStart : 0;
    const uint64_t gap = std::max(playback.longestGap.load(), openGap);
    const uint64_t callbacks = playback.callbacks - firstCallbacks;
    const uint64_t jumps = playback.jumps - firstJumps;
    if (io) {
        AudioObjectRemovePropertyListenerBlock(output, &overload, queue, onOverload);
        AudioDeviceStop(output, io);
        AudioDeviceDestroyIOProcID(output, io);
        dispatch_sync(queue, ^{
                      });
    }
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    print("end", watchEnd);
    print("rounds", rounds);
    printMs("otherms", longestOther);
    print("othererrors", otherErrors);
    printMs("probems", longestProbe);
    print("sound", sound);
    print("callbacks", callbacks);
    printMs("gapms", gap * timebase.numer / timebase.denom);
    print("jumps", jumps);
    print("overloads", playback.overloads.load());
    return 0;
}

/// Gives up root for good. The groups come from the account, as at login.
bool becomeUser(uid_t uid) {
    const passwd* entry = getpwuid(uid);
    if (!entry || uid == 0) return false;
    setenv("HOME", entry->pw_dir, 1);
    setenv("USER", entry->pw_name, 1);
    setenv("LOGNAME", entry->pw_name, 1);
    if (initgroups(entry->pw_name, static_cast<int>(entry->pw_gid)) != 0) return false;
    if (setgid(entry->pw_gid) != 0 || setuid(uid) != 0) return false;
    return getuid() == uid && geteuid() == uid && setuid(0) != 0;
}

AudioObjectPropertySelector selectorNamed(const std::string& name) { return name == "text" ? kText : kRequest; }

int runTask(const std::vector<std::string>& args) {
    const std::string& task = args[0];
    const auto argument = [&args](size_t index) { return index < args.size() ? args[index] : std::string(); };
    if (task == "readfile") return runReadFile(argument(1));
    if (task == "ping") {
        print("ping", pingService());
        return 0;
    }

    const AudioObjectID device = findDevice();
    if (device == kAudioObjectUnknown) {
        print("device", "missing");
        return 0;
    }
    if (task == "state") return runState(device);
    if (task == "texts") return runTexts(device);
    if (task == "account") return runAccount(device);
    if (task == "repeat") return runRepeat(device, argument(1) == "write", strtoull(argument(2).c_str(), nullptr, 10));
    if (task == "listen") {
        return runListen(device, selectorNamed(argument(1)), strtod(argument(2).c_str(), nullptr), argument(3),
                         argument(4) == "poll");
    }
    if (task == "write") return runWrite(device, selectorNamed(argument(1)), argument(2));
    if (task == "tick") return runTick(device, strtod(argument(1).c_str(), nullptr));
    if (task == "slow") return runSlow(device);
    if (task == "watch") return runWatch(device, strtod(argument(1).c_str(), nullptr));
    return 2;
}

}  // namespace

int runWorker(const std::string& uid, unsigned limitSeconds, const std::vector<std::string>& args) {
    if (args.empty()) return 2;
    if (uid != "0" && !becomeUser(static_cast<uid_t>(strtoul(uid.c_str(), nullptr, 10)))) {
        print("account", "couldn't switch");
        return 1;
    }
    // Ends this process if Core Audio never answers. The main process waits
    // only for the end of the output.
    alarm(limitSeconds);
    return runTask(args);
}

int runService() {
    xpc_connection_t listener = xpc_connection_create_mach_service(kServiceName, dispatch_get_main_queue(),
                                                                   XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t client) {
      if (xpc_get_type(client) != XPC_TYPE_CONNECTION) exit(1);  // launchd didn't give us the name
      auto connection = static_cast<xpc_connection_t>(client);
      xpc_connection_set_event_handler(connection, ^(xpc_object_t message) {
        if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        if (!reply) return;
        xpc_dictionary_set_uint64(reply, "pong", xpc_dictionary_get_uint64(message, "ping") + 1);
        xpc_dictionary_set_uint64(reply, "uid", xpc_connection_get_euid(connection));
        xpc_connection_send_message(connection, reply);
        xpc_release(reply);
      });
      xpc_connection_resume(connection);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}

}  // namespace ControlProbe
