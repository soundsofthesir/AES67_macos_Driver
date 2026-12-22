//
// ControlProbe.cpp
// AES67 macOS Driver - issue #27, step 0 of Docs/ControlChannel-Plan.md
//
// A throwaway AudioServerPlugIn with one hidden device that never plays or
// records. Its custom properties let AES67ControlProbeClient find out what
// Core Audio carries between a client and a driver. When Core Audio loads it,
// it also writes two test key files and calls the probe's Mach service. It
// uses no network.
//
// How to run it: Docs/Spikes/S5-Control-Channel.md
//

#include "ControlProbe.h"
#include <aspl/Device.hpp>
#include <aspl/Driver.hpp>
#include <aspl/DriverRequestHandler.hpp>
#include <aspl/Plugin.hpp>
#include <aspl/Stream.hpp>
#include <aspl/Tracer.hpp>
#include <CoreAudio/AudioServerPlugIn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

using namespace ControlProbe;

/// The size macOS shows as this process's memory, 0 if it can't be read
uint64_t memoryFootprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.phys_footprint;
}

/// Writes a new key file with exactly `mode`, and reads it back.
/// Returns "ok uid=.. gid=.. mode=..", or the step that failed.
std::string writeKeyFile(const char* path, mode_t mode) {
    const auto failed = [](const char* step) { return std::string(step) + " failed: " + strerror(errno); };
    if (unlink(path) != 0 && errno != ENOENT) return failed("removing the old file");

    const int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return failed("creating the file");
    const auto length = static_cast<ssize_t>(strlen(kKeyText));
    std::string readBack(static_cast<size_t>(length), '\0');
    struct stat info{};
    std::string result;
    if (write(fd, kKeyText, static_cast<size_t>(length)) != length) {
        result = failed("writing");
    } else if (fchmod(fd, mode) != 0) {
        result = failed("setting the mode");
    } else if (fstat(fd, &info) != 0) {
        result = failed("reading the owner");
    } else if (pread(fd, readBack.data(), readBack.size(), 0) != length || readBack != kKeyText) {
        result = "reading back failed";
    } else {
        char text[96];
        snprintf(text, sizeof(text), "ok uid=%u gid=%u mode=%o", info.st_uid, info.st_gid, info.st_mode & 07777);
        result = text;
    }
    close(fd);
    return result;
}

class ProbeDevice : public aspl::Device {
public:
    ProbeDevice(std::shared_ptr<aspl::Context> context, const aspl::DeviceParameters& params)
        : aspl::Device(std::move(context), params) {
        for (const FixedText& fixed : kFixedTexts) registerFixedText(fixed);
        registerFixedText(kRepeatText);
        RegisterCustomProperty(kText, *this, &ProbeDevice::readText, &ProbeDevice::writeText);
        RegisterCustomProperty(kRequest, *this, &ProbeDevice::readRequests, &ProbeDevice::writeRequest);
        RegisterCustomProperty(kState, [this]() -> CFStringRef { return toCFString(state()); });
        RegisterCustomProperty(kTick, []() -> CFStringRef {
            return toCFString(std::to_string(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_SEC));
        });
        RegisterCustomProperty(kSlow, []() -> CFStringRef {
            std::this_thread::sleep_for(std::chrono::seconds(kSlowSeconds));
            return toCFString("done");
        });
    }

    // Not in any app's device list, and never the default device
    bool GetIsHidden() const override { return true; }

    /// Runs once after Core Audio has loaded the probe, not on its thread
    void runLoadChecks() {
        const std::string rootKey = writeKeyFile(kRootKeyPath, 0600);
        const std::string adminKey = writeKeyFile(kAdminKeyPath, 0640);
        const std::string service = pingService();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rootKey_ = rootKey;
            adminKey_ = adminKey;
            service_ = service;
        }
        NotifyPropertyChanged(kState);
    }

    // Both overrides also keep exceptions out of Core Audio's C calls
    OSStatus GetPropertyData(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                             UInt32 qualifierDataSize, const void* qualifierData, UInt32 inDataSize,
                             UInt32* outDataSize, void* outData) const override {
        try {
            if (objectID == GetID() && address && address->mSelector == kState) readerPID_ = clientPID;
            return aspl::Device::GetPropertyData(objectID, clientPID, address, qualifierDataSize, qualifierData,
                                                 inDataSize, outDataSize, outData);
        } catch (...) {
            return kAudioHardwareUnspecifiedError;
        }
    }

    OSStatus SetPropertyData(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                             UInt32 qualifierDataSize, const void* qualifierData, UInt32 inDataSize,
                             const void* inData) override {
        try {
            if (objectID == GetID() && address && address->mSelector == kRequest) {
                writerPID_ = clientPID;
                if (inData && inDataSize == sizeof(CFStringRef) &&
                    toString(*static_cast<const CFStringRef*>(inData)) == kRefuseRequest) {
                    ++refused_;
                    return kRefusedError;
                }
            }
            return aspl::Device::SetPropertyData(objectID, clientPID, address, qualifierDataSize, qualifierData,
                                                 inDataSize, inData);
        } catch (...) {
            return kAudioHardwareUnspecifiedError;
        }
    }

protected:
    // No program can play to or record from the probe
    OSStatus StartIOImpl(UInt32, UInt32) override { return kAudioHardwareIllegalOperationError; }

private:
    void registerFixedText(const FixedText& fixed) {
        RegisterCustomProperty(fixed.selector, [text = makeText(fixed.bytes, fixed.selector)]() -> CFStringRef {
            return toCFString(text);
        });
    }

    CFStringRef readText() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return toCFString(text_);
    }

    void writeText(CFStringRef value) {
        std::string text = toString(value);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            text_ = std::move(text);
        }
        NotifyPropertyChanged(kText);
    }

    CFStringRef readRequests() const { return toCFString(kRequestsPrefix + std::to_string(requests_.load())); }

    void writeRequest(CFStringRef value) {
        const std::string text = toString(value);
        const std::string statePrefix = kStatePrefix;
        const std::string quietPrefix = kQuietPrefix;
        if (text.compare(0, statePrefix.size(), statePrefix) == 0) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                nonce_ = text.substr(statePrefix.size());
            }
            // So that Core Audio can't answer the next read from a kept value.
            // Not on kRequest: item 9 counts the notifications there.
            NotifyPropertyChanged(kState);
            return;
        }
        ++requests_;
        // A notification may make Core Audio drop a value it kept, which would
        // hide a leak. The real driver won't notify when it refuses a request.
        if (text.compare(0, quietPrefix.size(), quietPrefix) != 0) NotifyPropertyChanged(kRequest);
    }

    std::string state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string text;
        const auto add = [&text](const char* key, const std::string& value) { text += key + ("=" + value) + "\n"; };
        add("pid", std::to_string(getpid()));
        add("uid", std::to_string(geteuid()));
        add("memory", std::to_string(memoryFootprint()));
        add("madeat", std::to_string(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)));
        add("nonce", nonce_);
        add("writerpid", std::to_string(writerPID_.load()));
        add("readerpid", std::to_string(readerPID_.load()));
        add("requests", std::to_string(requests_.load()));
        add("refused", std::to_string(refused_.load()));
        add("rootkey", rootKey_);
        add("adminkey", adminKey_);
        add("service", service_);
        return text;
    }

    mutable std::mutex mutex_;  // guards the strings below
    std::string text_;
    std::string nonce_;
    std::string rootKey_;  // empty until runLoadChecks() is done, as are the next two
    std::string adminKey_;
    std::string service_;
    std::atomic<pid_t> writerPID_{-1};
    mutable std::atomic<pid_t> readerPID_{-1};
    std::atomic<uint64_t> requests_{0};
    std::atomic<uint64_t> refused_{0};
};

class ProbeHandler : public aspl::DriverRequestHandler {
public:
    explicit ProbeHandler(std::shared_ptr<ProbeDevice> device) : device_(std::move(device)) {}

    OSStatus OnInitialize() override {
        try {
            // On a thread of its own, so Core Audio doesn't wait for the service
            std::call_once(started_, [this] { std::thread([device = device_] { device->runLoadChecks(); }).detach(); });
        } catch (...) {
            return kAudioHardwareUnspecifiedError;
        }
        return kAudioHardwareNoError;
    }

private:
    std::shared_ptr<ProbeDevice> device_;
    std::once_flag started_;
};

std::shared_ptr<aspl::Driver> makeDriver() {
    // The default tracer would write several log lines for each property call
    auto context = std::make_shared<aspl::Context>(std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop));

    aspl::DeviceParameters params;
    params.Name = kDeviceName;
    params.Manufacturer = "AES67 Driver Project (spike)";
    params.DeviceUID = kDeviceUID;
    params.ModelUID = kModelUID;
    params.CanBeDefault = false;
    params.CanBeDefaultForSystemSounds = false;
    params.SampleRate = 48000;
    params.ZeroTimeStampPeriod = 16384;
    auto device = std::make_shared<ProbeDevice>(context, params);

    // One input channel, because we haven't tried whether Core Audio takes a
    // device without streams. It has no output, and StartIOImpl refuses IO.
    aspl::StreamParameters stream;
    stream.Direction = aspl::Direction::Input;
    stream.Format.mSampleRate = 48000;
    stream.Format.mFormatID = kAudioFormatLinearPCM;
    stream.Format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    stream.Format.mBitsPerChannel = 32;
    stream.Format.mChannelsPerFrame = 1;
    stream.Format.mBytesPerFrame = sizeof(Float32);
    stream.Format.mFramesPerPacket = 1;
    stream.Format.mBytesPerPacket = sizeof(Float32);
    device->AddStreamAsync(stream);

    auto plugin = std::make_shared<aspl::Plugin>(context);
    plugin->AddDevice(device);
    auto driver = std::make_shared<aspl::Driver>(context, plugin);
    driver->SetDriverHandler(std::make_shared<ProbeHandler>(device));
    return driver;
}

}  // namespace

extern "C" void* AES67ControlProbeCreate(CFAllocatorRef, CFUUIDRef typeUUID) {
    if (!typeUUID || !CFEqual(typeUUID, kAudioServerPlugInTypeUUID)) {
        return nullptr;
    }
    try {
        // Never destroyed: the thread of runLoadChecks() may still use it
        static auto* driver = new std::shared_ptr<aspl::Driver>(makeDriver());
        return (*driver)->GetReference();
    } catch (...) {
        return nullptr;
    }
}
