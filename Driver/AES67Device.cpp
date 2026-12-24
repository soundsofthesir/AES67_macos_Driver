//
// AES67Device.cpp
// AES67 macOS Driver - Build #9
// Core Audio device implementation
//

#include "AES67Device.h"
#include "AES67IOHandler.h"
#include "VolumeScale.h"
#include "DebugLog.h"
#include "HalExceptionGuard.h"
#include "../NetworkEngine/Clock/DeviceTimeline.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Clock/TimelineRestart.h"
#include "../NetworkEngine/Control/ControlKey.h"
#include "../NetworkEngine/Control/PtpStatusFrom.h"
#include "../NetworkEngine/LogText.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "../NetworkEngine/NewStreams.h"
#include "../NetworkEngine/PTP/PtpLogLines.h"
#include "../NetworkEngine/PTP/PtpSettings.h"
#include "../Shared/DeviceIdentity.h"
#include "Version.h"
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardwareBase.h>
#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <utility>
#include <variant>

namespace AES67 {

namespace {

// Of a command that the driver doesn't know, in the reason. Shorter than the
// key, should an asker put that there
constexpr size_t kMaxQuotedCommand = 32;

class AES67NetworkStream : public aspl::Stream {
public:
    using aspl::Stream::Stream;

    UInt32 GetTerminalType() const override {
        return kAudioStreamTerminalTypeDigitalAudioInterface;
    }
};

// The caller releases it. Null if `text` isn't UTF-8.
CFStringRef CopyAsCFString(const std::string& text) {
    return CFStringCreateWithCString(nullptr, text.c_str(), kCFStringEncodingUTF8);
}

// A control channel text as Core Audio takes it. libASPL can't return an error
// for a custom property, so without memory apps get an empty message.
template <typename Text>
CFStringRef CopyMessage(Text&& text) {
    CFStringRef message = nullptr;
    RunHalCallback("control channel read", [&]() -> OSStatus {
        message = CopyAsCFString(text());
        return kAudioHardwareNoError;
    });
    return message ? message : CFSTR("{}");
}

// `value` as UTF-8, or nullopt if it can't be written so. Asks for its length
// first, so that a huge text isn't converted.
std::optional<std::string> RequestText(CFStringRef value) {
    const CFIndex length = CFStringGetLength(value);
    if (static_cast<size_t>(length) > Control::kMaxRequestBytes) return std::nullopt;
    std::string text(static_cast<size_t>(length) * 3, '\0');  // the most that UTF-8 needs for UTF-16
    CFIndex used = 0;
    const CFIndex converted =
        CFStringGetBytes(value, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
                         reinterpret_cast<UInt8*>(text.data()), static_cast<CFIndex>(text.size()), &used);
    if (converted != length) return std::nullopt;
    text.resize(static_cast<size_t>(used));
    return text;
}

// "deviceName" in streams.json, read once when the device is made. Empty if
// there is none the device can have.
std::string ConfiguredDeviceName() {
    std::string name = StreamConfigManager::loadDeviceName();
    CFStringRef text = CopyAsCFString(name);
    if (!text) {
        AES67_NOTICEF("WARNING: %s", "\"deviceName\" in streams.json isn't UTF-8; the device keeps its usual name");
        return "";
    }
    CFRelease(text);
    return name;
}

aspl::DeviceParameters MakeDeviceParameters(const std::string& configuredName) {
    return aspl::DeviceParameters{
        .Name = configuredName.empty() ? kDefaultDeviceName : configuredName,
        .Manufacturer = "AES67 Driver",
        .DeviceUID = deviceUIDFor(configuredName),
        .ModelUID = "com.aes67.driver.model",
        .CanBeDefault = true,
        .CanBeDefaultForSystemSounds = false,
        .SampleRate = AES67Device::kDefaultSampleRate,
        .ChannelCount = AES67Device::kNumChannels,
        .ZeroTimeStampPeriod = AES67Device::kZeroTimeStampPeriod,
        .ClockIsStable = true,
        .ClockAlgorithm = kAudioDeviceClockAlgorithmRaw
    };
}

} // namespace

AES67Device::AES67Device(std::shared_ptr<aspl::Context> context)
    : aspl::Device(context, MakeDeviceParameters(ConfiguredDeviceName()))
    , clockRecovery_(ClockServo::Config{},
                     [this](uint64_t, double from, double to) { return ApplyRecoveredRate(from, to); },
                     HostTimebase::current(), [this] { halNotifier_.post(kNoticeClockIsStable); },
                     [this] { halNotifier_.post(kNoticeClockDomain); })
{
    AES67_LOGF("AES67Device constructor: Starting initialization, version %s", kVersionString);
    linkOffsetFrames_.store(LinkOffsetFramesFor(currentSampleRate_.load()));
    AES67_LOGF("AES67Device: Initial sample rate = %.0f Hz", currentSampleRate_.load());
    AES67_NOTICEF("AES67Device: receive latency %g ms", latencyMs_);
    AES67_NOTICEF("AES67Device: name \"%s\", UID %s", GetName().c_str(), GetDeviceUID().c_str());

    // NOTE: Cannot call InitializeStreams() here because shared_from_this()
    // won't work until the shared_ptr is fully constructed
    // InitializeStreams() will be called from Initialize() method

    // coreaudiod doesn't pass kAudioObjectPropertyFirmwareVersion through to
    // clients, but custom properties do reach them
    RegisterCustomProperty(kVersionPropertySelector,
                           []() -> CFStringRef { return CFStringCreateWithCString(nullptr, kVersionString, kCFStringEncodingUTF8); });
    // They never wait for the streams or the clock: see ControlChannel
    RegisterCustomProperty(Control::kInfoPropertySelector,
                           [this] { return CopyMessage([this] { return controlChannel_.infoText(); }); });
    RegisterCustomProperty(Control::kStatusPropertySelector,
                           [this] { return CopyMessage([this] { return controlChannel_.statusText(); }); });
    RegisterCustomProperty(Control::kStreamsPropertySelector,
                           [this] { return CopyMessage([this] { return controlChannel_.streamsText(); }); });
    // With a setter, so that the HAL lets it be written. SetPropertyData() takes the writes
    RegisterCustomProperty(Control::kRequestsPropertySelector,
                           [this] { return CopyMessage([this] { return controlChannel_.resultsText(); }); },
                           [](CFStringRef) {});
    RegisterCustomProperty(Control::kDescriptionsPropertySelector,
                           [this] { return CopyMessage([this] { return controlChannel_.descriptionsText(); }); });

    AES67_LOG("AES67Device constructor: Basic initialization complete");
}

void AES67Device::Initialize() {
    AES67_LOG("AES67Device::Initialize() called");

    // Valid clock from the start; restarted again whenever IO starts
    RestartTimeline(currentSampleRate_.load(), false);

    // Initialize streams
    AES67_LOG("AES67Device: Calling InitializeStreams()");
    InitializeStreams();

    // Create RT-safe interface (compile-time boundary for IO handler)
    // Must be created before InitializeIOHandler() so it can be passed in.
    AES67_LOG("AES67Device: Creating RTSafeStreamInterface");
    rtInterface_ = std::make_unique<RTSafeStreamInterface>(
        rxRouting_,
        mediaClock_,
        linkOffsetFrames_,
        txRouting_,
        inputUnderruns_
    );
    AES67_LOG("AES67Device: RTSafeStreamInterface created successfully");

    // Initialize IO handler (uses RT-safe interface)
    AES67_LOG("AES67Device: Calling InitializeIOHandler()");
    InitializeIOHandler();

    // Initialize Stream Manager (manages all AES67 network streams)
    AES67_LOG("AES67Device: Creating StreamManager");
    streamManager_ = std::make_unique<StreamManager>(
        RxContext{mediaClock_, networkTime_, rxRouting_, linkOffsetFrames_,
                  clockSource_.usesStreams() ? &clockRecovery_ : nullptr, &inputUnderruns_, clockSource_.stream},
        TxContext{mediaClock_, txRouting_, &networkTime_});
    AES67_LOG("AES67Device: StreamManager created successfully");

    // Set device sample rate in StreamManager
    streamManager_->setDeviceSampleRate(currentSampleRate_.load());
    AES67_LOGF("AES67Device: StreamManager sample rate set to %.0f Hz", currentSampleRate_.load());

    // Load saved stream configurations from disk. Without any, the device
    // starts with no streams and nothing is saved (#104)
    AES67_LOG("AES67Device: Attempting to load saved stream configurations");
    if (!streamManager_->loadSavedStreams()) {
        AES67_LOGF("AES67Device: No saved stream loaded at %.0f Hz", currentSampleRate_.load());
    }

    StartAtSavedStreamsRate();
    UpdateOutputLatency();
    LogClockSource();

    // GetAvailableSampleRates() depends on the streams (#105)
    streamManager_->setCompatibleRatesChangedCallback([this] { halNotifier_.post(kNoticeAvailableRates); });

    UpdateChannelNames();
    streamManager_->setStreamsEditedCallback([this] {
        RunHalCallback("channel names", [this]() -> OSStatus {
            UpdateChannelNames();
            return kAudioHardwareNoError;
        });
        controlChannel_.listMayHaveChanged();
    });
    streamManager_->setStreamReasonCallback([this](const StreamInfo&) { controlChannel_.listMayHaveChanged(); });
    streamManager_->setStreamDescriptionCallback([this](const StreamInfo&) { controlChannel_.listMayHaveChanged(); });

    // PTP, only if ptp.json turns it on: it sends Delay_Req onto the network.
    // After the rest, so its thread finds the stream manager in place.
    StartPtp();

    // Makes the first texts here, before Core Audio has the device and can
    // read them. Guarded: the device plays without it
    const OSStatus started = RunHalCallback("control channel start", [this]() -> OSStatus {
        TakeRequests();
        controlChannel_.start();
        return kAudioHardwareNoError;
    });
    // Without its thread nothing would answer a request
    if (started != kAudioHardwareNoError) controlChannel_.stop();

    AES67_LOG("AES67Device::Initialize() complete");
}

AES67Device::~AES67Device() {
    // First: its thread reads the streams and PTP. Reads still get the last texts
    controlChannel_.stop();

    // Before the rest: Core Audio may read any property from inside a notice, also the
    // rates, which come from the stream manager. Waits for a call being made,
    // while everything it reads is in place. No lock is held here, and what
    // still runs may go on posting: that sends nothing any more
    halNotifier_.stop();

    // The base class keeps the IO handler until after this class's members are
    // gone, and the handler refers to rtInterface_: put libASPL's handler that
    // does nothing in its place (#123). Guarded, as that allocates.
    RunHalCallback("IO handler removal", [this]() -> OSStatus {
        SetIOHandler(nullptr);
        return kAudioHardwareNoError;
    });

    // Before the streams: its thread writes the media clock and uses them. Stopped
    // before ptpClock_ is cleared, as its listener (OnPtpChanged) reads
    // ptpClock_ (#58); cleared under clockWriteMutex_, as receive threads
    // read it in ApplyRecoveredRate.
    if (ptpClock_) {
        ptpClock_->stop();
        std::unique_ptr<PtpClockSource> stopped;
        {
            std::lock_guard<std::mutex> lock(clockWriteMutex_);
            stopped = std::move(ptpClock_);
        }
    }

    // Receivers reference mediaClock_, networkTime_ and rxRouting_, which are
    // declared after streamManager_ and so would be destroyed first
    streamManager_.reset();

    // Stream activity (kAudioStreamPropertyIsActive) belongs to the HAL, so it
    // is not touched here: setting it would notify the HAL during teardown.
}

void AES67Device::InitializeStreams() {
    AES67_LOG("InitializeStreams: Creating input stream (Network → Core Audio)");
    // Create input stream (Network → Core Audio)
    aspl::StreamParameters inputParams;
    inputParams.Direction = aspl::Direction::Input;
    inputParams.StartingChannel = 1;
    inputParams.Latency = static_cast<UInt32>(linkOffsetFrames_.load());
    inputParams.Format.mSampleRate = currentSampleRate_.load();
    inputParams.Format.mFormatID = kAudioFormatLinearPCM;
    inputParams.Format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    inputParams.Format.mBitsPerChannel = 32;
    inputParams.Format.mChannelsPerFrame = kNumChannels;
    inputParams.Format.mBytesPerFrame = kNumChannels * sizeof(float);
    inputParams.Format.mFramesPerPacket = 1;
    inputParams.Format.mBytesPerPacket = inputParams.Format.mBytesPerFrame;

    AES67_LOGF("InitializeStreams: Input stream - %u channels @ %.0f Hz",
               kNumChannels, currentSampleRate_.load());

    auto inputStream = std::make_shared<AES67NetworkStream>(
        GetContext(),
        std::static_pointer_cast<aspl::Device>(shared_from_this()),
        inputParams
    );
    InitializeControls(kAudioObjectPropertyScopeInput, inputVolume_, inputMute_);
    inputStream_ = inputStream;
    AES67_LOG("InitializeStreams: Input stream created, adding to device");
    AddStreamAsync(inputStream_);
    AES67_LOG("InitializeStreams: Input stream added successfully");

    // Create output stream (Core Audio → Network)
    AES67_LOG("InitializeStreams: Creating output stream (Core Audio → Network)");
    aspl::StreamParameters outputParams;
    outputParams.Direction = aspl::Direction::Output;
    outputParams.StartingChannel = 1;
    outputParams.Format.mSampleRate = currentSampleRate_.load();
    outputParams.Format.mFormatID = kAudioFormatLinearPCM;
    outputParams.Format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    outputParams.Format.mBitsPerChannel = 32;
    outputParams.Format.mChannelsPerFrame = kNumChannels;
    outputParams.Format.mBytesPerFrame = kNumChannels * sizeof(float);
    outputParams.Format.mFramesPerPacket = 1;
    outputParams.Format.mBytesPerPacket = outputParams.Format.mBytesPerFrame;

    AES67_LOGF("InitializeStreams: Output stream - %u channels @ %.0f Hz",
               kNumChannels, currentSampleRate_.load());

    auto outputStream = std::make_shared<AES67NetworkStream>(
        GetContext(),
        std::static_pointer_cast<aspl::Device>(shared_from_this()),
        outputParams
    );
    InitializeControls(kAudioObjectPropertyScopeOutput, outputVolume_, outputMute_);
    outputStream_ = outputStream;
    AES67_LOG("InitializeStreams: Output stream created, adding to device");
    AddStreamAsync(outputStream_);
    AES67_LOG("InitializeStreams: Output stream added successfully");

    AES67_LOG("InitializeStreams: Complete");
}

void AES67Device::InitializeControls(AudioObjectPropertyScope scope, std::shared_ptr<aspl::VolumeControl>& volume,
                                     std::shared_ptr<aspl::MuteControl>& mute) {
    // Main element only: one control for all 128 channels. Not attached to the
    // stream (AttachVolumeControl): AES67IOHandler applies them itself.
    // A new VolumeControl starts at the top of its range, 0 dB.
    volume = AddVolumeControlAsync(VolumeScale::Parameters(scope));
    mute = AddMuteControlAsync(scope);
}

void AES67Device::InitializeIOHandler() {
    AES67_LOG("InitializeIOHandler: Creating AES67IOHandler with RTSafeStreamInterface");
    ioHandler_ = std::make_shared<AES67IOHandler>(
        *rtInterface_,
        kNumChannels,           // Cache channel count for RT-safe access
        sizeof(Float32)         // Cache bytes per sample for RT-safe access
    );
    ioHandler_->SetLevelControls({inputVolume_, inputMute_}, {outputVolume_, outputMute_});
    AES67_LOG("InitializeIOHandler: IOHandler created successfully");

    // Register IO handler with device
    AES67_LOG("InitializeIOHandler: Registering IOHandler with device");
    SetIOHandler(ioHandler_);
    SetControlHandler(clientRoutes_);
    AES67_LOG("InitializeIOHandler: Complete");
}

Float64 AES67Device::GetSampleRate() const {
    return currentSampleRate_.load();
}

bool AES67Device::IsSupportedSampleRate(Float64 sampleRate) {
    for (auto validRate : kSupportedSampleRates) {
        if (std::abs(sampleRate - validRate) < 0.1) {
            return true;
        }
    }
    return false;
}

OSStatus AES67Device::SetNominalSampleRateImpl(Float64 rate) {
    const Float64 previousRate = currentSampleRate_.load();
    bool accepted = false;  // StreamManager took the new rate: undo everything on failure

    const OSStatus status = RunHalCallback("SetNominalSampleRate", [&]() -> OSStatus {
        if (!IsSupportedSampleRate(rate)) {
            return kAudioHardwareUnsupportedOperationError;
        }
        AES67_LOGF("SetNominalSampleRateImpl: Changing from %.0f Hz to %.0f Hz", previousRate, rate);

        // StreamManager refuses rates its active streams cannot deliver (no SRC yet)
        if (streamManager_ && !streamManager_->setDeviceSampleRate(rate)) {
            AES67_LOGF("SetNominalSampleRateImpl: Refused %.0f Hz - active streams run at a different rate", rate);
            return kAudioDeviceUnsupportedFormatError;
        }
        accepted = true;

        const OSStatus baseStatus = aspl::Device::SetNominalSampleRateImpl(rate);
        if (baseStatus != kAudioHardwareNoError) {
            return baseStatus;
        }
        ApplySampleRate(rate);
        AES67_LOGF("SetNominalSampleRateImpl: Now running at %.0f Hz", rate);
        return kAudioHardwareNoError;
    });

    if (status != kAudioHardwareNoError && accepted) {
        // Failed or threw part way: put the driver, StreamManager and stream
        // formats back on the old rate, so they agree with what the HAL keeps
        RunHalCallback("SetNominalSampleRate rollback", [&]() -> OSStatus {
            if (streamManager_) {
                streamManager_->setDeviceSampleRate(previousRate);
            }
            aspl::Device::SetNominalSampleRateImpl(previousRate);
            ApplySampleRate(previousRate);
            controlChannel_.listMayHaveChanged();  // the rate is why a saved stream isn't loaded
            return kAudioHardwareNoError;
        });
    } else if (status == kAudioHardwareNoError && streamManager_) {
        // Saved streams refused at the old rate can run at this one (#101).
        // After the change, which stands even if one fails to load.
        RunHalCallback("SetNominalSampleRate saved streams", [&]() -> OSStatus {
            const size_t loaded = streamManager_->loadSavedStreamsAtDeviceRate();
            if (loaded > 0) {
                AES67_LOGF("SetNominalSampleRateImpl: %zu saved stream(s) loaded at %.0f Hz", loaded, rate);
            }
            UpdateOutputLatency();
            return kAudioHardwareNoError;
        });
    }
    return status;
}

void AES67Device::StartAtSavedStreamsRate() {
    if (streamManager_->getStreamCount() > 0) return;
    const std::optional<double> rate = streamManager_->otherRateOfSavedStreams();
    if (!rate || !IsSupportedSampleRate(*rate)) return;

    // The rate change loads the saved streams at it. The HAL doesn't have
    // the device yet, so the stream formats change in place.
    AES67_LOGF("AES67Device: No stream runs at %.0f Hz; starting at %.0f Hz, the rate of the saved streams",
               currentSampleRate_.load(), *rate);
    SetNominalSampleRateImpl(*rate);
}

void AES67Device::ApplySampleRate(Float64 rate) {
    currentSampleRate_.store(rate);
    linkOffsetFrames_.store(LinkOffsetFramesFor(rate));
    if (inputStream_) {
        inputStream_->SetLatencyAsync(static_cast<UInt32>(linkOffsetFrames_.load()));
    }

    // Media positions are counted in samples, so a new rate is a new timeline
    RestartTimeline(rate, true);

    // Streams must present the same rate as the device. We are inside a HAL
    // configuration change, so these Async setters apply in place.
    if (inputStream_) {
        ApplyStreamSampleRate(*inputStream_, rate);
    }
    if (outputStream_) {
        ApplyStreamSampleRate(*outputStream_, rate);
    }
}

void AES67Device::RestartTimeline(Float64 sampleRate, bool rateChanged) {
    // First, so no rate steered against the old timeline lands on the new one
    // Also rebuilds the servo for this rate: margins are in samples (#121)
    clockRecovery_.reset(sampleRate);

    std::lock_guard<std::mutex> lock(clockWriteMutex_);
    // Media positions are never reused: the new timeline starts beyond any
    // position the old one (or Core Audio writing output ahead on it) can have
    // touched, so no buffer slot from before reads as current. Device sample
    // time still starts at 0, counted from the new origin. A mapping PTP has
    // fixed is carried over while PTP is locked and the rate is unchanged
    // (#103). Without lock the restart is where PTP lets go of the clock,
    // unless a servo reset or expired holdover already made it (#153).
    const bool keepPtpTime = !rateChanged && ptpClock_ && ptpClock_->locked();
    restartTimeline(mediaClock_, networkTime_, hostTimeNow(),
                    MediaClock::samplesPerTick(sampleRate, 1.0, HostTimebase::current()), kTimelineGapFrames,
                    keepPtpTime);
}

RateWrite AES67Device::ApplyRecoveredRate(double from, double to) {
    // From now on: rebasing at the packet's (earlier) arrival would move
    // positions the HAL has already been given
    std::lock_guard<std::mutex> lock(clockWriteMutex_);
    // Asked before the rate is read: PTP writes its last rate, then lets go
    const bool ptpHasClock = ptpClock_ && ptpClock_->active();
    return changeRate(mediaClock_, hostTimeNow(), currentSampleRate_.load(), from, to, !ptpHasClock);
}

void AES67Device::LogClockSource() const {
    switch (clockSource_.kind) {
        case ClockSourceSetting::Kind::Automatic:
            break;
        case ClockSourceSetting::Kind::Ptp:
            AES67_NOTICEF("Clock source: %s", "PTP only");
            break;
        case ClockSourceSetting::Kind::Mac:
            AES67_NOTICEF("Clock source: %s", "the Mac's own clock");
            break;
        case ClockSourceSetting::Kind::Stream:
            AES67_NOTICEF("Clock source: stream %s only%s", clockSource_.stream.c_str(),
                          streamManager_->hasReceiveStream(clockSource_.stream)
                              ? ""
                              : ", but no such receive stream is loaded: the device runs on the Mac's own clock");
            break;
    }
}

void AES67Device::StartPtp() {
    std::string path;
    std::string error;
    const Ptp::Settings settings = Ptp::Settings::load(&path, &error);
    if (clockSource_.kind == ClockSourceSetting::Kind::Ptp && !settings.enabled) {
        // Also for a file that isn't valid, which leaves PTP off
        AES67_NOTICEF("WARNING: \"clockSource\" is \"ptp\", but PTP is off (%s): the device runs on the Mac's "
                      "own clock", path.empty() ? "no ptp.json" : path.c_str());
    }
    if (!error.empty()) {
        // At notice level, as the settings below, so the log still has them later
        AES67_NOTICEF("%s: %s is not valid (%s)", Ptp::LogLines::kOff, path.c_str(), error.c_str());
        return;
    }
    if (!settings.unknownKeys.empty()) {
        // Before the check below: the misspelled one may be "enabled"
        std::string unknown;
        for (const auto& key : settings.unknownKeys) unknown += (unknown.empty() ? "\"" : ", \"") + key + "\"";
        AES67_NOTICEF("PTP: unknown settings in %s are ignored: %s", path.c_str(), forLog(unknown, 256).c_str());
    }
    if (!settings.enabled) {
        // A notice, so that it stays in the log: aes67ctl sdp reads it
        AES67_NOTICEF("%s (%s)", Ptp::LogLines::kOff, path.empty() ? "no ptp.json" : path.c_str());
        return;
    }
    if (!clockSource_.usesPtp()) {
        AES67_NOTICEF("%s: \"clockSource\" in streams.json is \"%s\"", Ptp::LogLines::kOff,
                      clockSource_.stream.empty() ? "mac" : clockSource_.stream.c_str());
        return;
    }

    PtpClockSource::Config config;
    config.receiver.networkInterface = settings.networkInterface;
    config.receiver.domain = settings.domain;
    config.receiver.unicastDelayRequests = settings.unicastDelayRequests;
    config.receiver.dscp = settings.dscp;
    config.receiver.kernelSendTimes = settings.kernelSendTime;
    config.receiver.grandmaster = settings.grandmaster;
    config.receiver.peerDelay = settings.peerDelay;
    config.receiver.bestMaster.expectedGrandmasters = settings.expectedGrandmasters;
    config.receiver.servo = settings.servo;
    // Next to ptp.json: the driver may write there (Docs/Spikes/S4-Config-Storage.md), and only it and root can
    if (settings.grandmaster) config.ownTimePath = path.substr(0, path.rfind('/') + 1) + "ptp-time";
    if (const auto eventPort = Ptp::Settings::eventPortOverride()) {
        // Tests only: a master on lo0 that stays off the real PTP ports (#132)
        config.receiver.eventPort = *eventPort;
        config.receiver.generalPort = static_cast<uint16_t>(*eventPort + 1);
        AES67_NOTICEF("PTP: AES67_PTP_EVENT_PORT moves the ports to %u and %u",
                   static_cast<unsigned>(config.receiver.eventPort), static_cast<unsigned>(config.receiver.generalPort));
    }
    auto clock = std::make_unique<PtpClockSource>(
        config, mediaClock_, currentSampleRate_,
        [this](uint32_t generation, double samplesPerTick) { ApplyPtpRate(generation, samplesPerTick); },
        [this] { OnPtpChanged(); },
        [this](uint32_t generation, int64_t offset) { ApplyPtpOffset(generation, offset); },
        [this](uint32_t generation) { return networkTime_.fixedOffsetFor(generation); });
    PtpClockSource* const started = clock.get();
    {
        // HAL property reads and receive threads read ptpClock_ under this lock (#112)
        std::lock_guard<std::mutex> lock(clockWriteMutex_);
        ptpClock_ = std::move(clock);
    }
    clockIsStableTold_ = false;  // Core Audio gets the device before PTP can lock
    // Outside the lock: its thread takes it. ptpClock_ only goes in the destructor
    started->start();
    AES67_LOGF("PTP: on (%s): interface '%s', domain %u, %s, DSCP %u, t3 from %s%s", path.c_str(),
               settings.networkInterface.empty() ? "auto" : settings.networkInterface.c_str(),
               static_cast<unsigned>(settings.domain),
               settings.peerDelay              ? "peer-to-peer delay"
               : settings.unicastDelayRequests ? "unicast Delay_Req"
                                               : "multicast Delay_Req",
               static_cast<unsigned>(settings.dscp), settings.kernelSendTime ? "kernel loopback" : "user space",
               settings.grandmaster ? ", the grandmaster if there is none" : "");
    AES67_NOTICEF("%s %g s, lock threshold %g ns, holdover limit %g s, max rate error %g ppm",
                  Ptp::LogLines::kServoWindow, settings.servo.windowSeconds, settings.servo.lockThresholdNs,
                  settings.servo.holdoverLimitSeconds, settings.servo.maxRateErrorPpm);
    if (!settings.expectedGrandmasters.empty()) {
        std::string expected;
        for (const auto& grandmaster : settings.expectedGrandmasters) expected += " " + grandmaster.toString();
        AES67_NOTICEF("PTP: following no other grandmaster than%s", expected.c_str());
    }
}

void AES67Device::ApplyPtpRate(uint32_t clockGeneration, double samplesPerTick) {
    std::lock_guard<std::mutex> lock(clockWriteMutex_);
    if (mediaClock_.snapshot().generation != clockGeneration) {
        return;  // computed for a timeline that has since restarted
    }
    mediaClock_.setRate(hostTimeNow(), samplesPerTick);
}

void AES67Device::ApplyPtpOffset(uint32_t clockGeneration, int64_t offset) {
    std::lock_guard<std::mutex> lock(clockWriteMutex_);
    if (mediaClock_.snapshot().generation != clockGeneration) {
        return;  // for a timeline that has since restarted
    }
    // Network time is now PTP time: receivers place by it, transmitters stamp by it
    networkTime_.fix(offset, clockGeneration);
}

void AES67Device::OnPtpChanged() {
    halNotifier_.post(kNoticeClockIsStable);
    halNotifier_.post(kNoticeClockDomain);
#ifdef AES67_DEVICE_TEST_HOOK
    if (ptpChangedForTesting_) ptpChangedForTesting_();
#endif

    // TX timestamps are the followed grandmaster's time: announce it, until
    // PTP lets go of the clock
    if (!streamManager_) {
        return;
    }
    std::optional<StreamManager::PtpGrandmaster> grandmaster;
    if (const auto announced = ptpClock_->status().announcedGrandmaster) {
        grandmaster = StreamManager::PtpGrandmaster{announced->toString(), ptpClock_->domain()};
    }
    streamManager_->setPtpGrandmaster(grandmaster);
}

void AES67Device::SendNotice(size_t notice) {
    // On the notifier's thread, without a lock: the HAL may read the property
    // from inside the call
    if (notice >= kNoticeInputNames) {
        const bool input = notice < kNoticeOutputNames;
        const size_t channel = notice - (input ? kNoticeInputNames : kNoticeOutputNames);
        NotifyPropertyChanged(kAudioObjectPropertyElementName,
                              input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
                              static_cast<AudioObjectPropertyElement>(channel + 1));
    } else if (notice == kNoticeStreamList) {
        NotifyPropertyChanged(Control::kStreamsPropertySelector);
    } else if (notice == kNoticeResults) {
        NotifyPropertyChanged(Control::kRequestsPropertySelector);
    } else if (notice == kNoticeAvailableRates) {
        NotifyPropertyChanged(kAudioDevicePropertyAvailableNominalSampleRates);
    } else if (notice == kNoticeClockIsStable) {
        SendClockIsStable();
    } else {
        NotifyPropertyChanged(kAudioDevicePropertyClockDomain);
    }
}

void AES67Device::SendClockIsStable() {
    // Core Audio (macOS 27.3.1) stops and starts IO at each of these notices.
    // Both change the answer when a stream steers the clock, so a notice while
    // IO runs led to the next one, many times a second. EndIO() posts it again.
    // If IO starts between this check and the call, it restarts once for a real
    // change; the next check finds nothing new to tell.
    if (ioInUse_) return;
    // Not a virtual call: a subclass may be on its way out
    const bool stable = AES67Device::GetClockIsStable();
    if (stable == clockIsStableTold_) return;
    NotifyPropertyChanged(kAudioDevicePropertyClockIsStable);
    clockIsStableTold_ = stable;  // after the call: one that throws is made again
}

// HAL threads: ptpClock_ under clockWriteMutex_, as the destructor frees it
// under that lock (#112). Never the IO thread. Both reads are atomics, so the
// lock is held only for as long as a rate write or timeline restart holds it.

bool AES67Device::GetClockIsStable() const {
    {
        std::lock_guard<std::mutex> lock(clockWriteMutex_);
        if (ptpClock_) {
            return ptpClock_->locked();
        }
    }
    // Without PTP: stable unless a received stream is pulling the rate (#153)
    return clockRecovery_.stable();
}

UInt32 AES67Device::GetClockDomain() const {
    {
        std::lock_guard<std::mutex> lock(clockWriteMutex_);
        if (ptpClock_) {
            return ptpClock_->clockDomain();
        }
    }
    // 0, no domain, unless "clockSource" names a stream and it is followed (#170)
    return clockRecovery_.clockDomain();
}

Control::DriverStatus AES67Device::MakeDriverStatus() const {
    // On the control channel's thread. Without clockWriteMutex_: receive
    // threads take it too, and must not wait for a thread of low priority.
    // ptpClock_ stays as it is while that thread runs, and the rest is lock-free
    Control::DriverStatus status;
    status.madeAtMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::system_clock::now().time_since_epoch())
                                                .count());
    const PtpClockSource* const ptp = ptpClock_.get();
    status.clock.sampleRate = currentSampleRate_.load();
    status.clock.stable = ptp ? ptp->locked() : clockRecovery_.stable();
    status.clock.domain = ptp ? ptp->clockDomain() : clockRecovery_.clockDomain();
    if (ptp && ptp->active()) {
        status.clock.source = Control::ClockSource::Ptp;
    } else if (clockRecovery_.reference()) {
        status.clock.source = Control::ClockSource::Stream;
    }
    if (ptp) {
        status.ptp = Control::ptpStatusFrom(ptp->status(), ptp->domain(), ptp->receiving(), ptp->usesPeerDelay(),
                                            ptp->hasFixedInterface(), HostTimebase::current().ticksToNanos(hostTimeNow()));
    }
    if (outputStream_) status.outputLatencySamples = outputStream_->GetLatency();
    status.streams = streamManager_->streamStatuses();
    return status;
}

int64_t AES67Device::LinkOffsetFramesFor(Float64 sampleRate) const {
    return static_cast<int64_t>(std::llround(sampleRate * latencyMs_ / 1000.0));
}

void AES67Device::UpdateOutputLatency(bool onlyLonger) {
    const UInt32 frames = streamManager_->longestSendPacketFrames();
    if (!outputStream_) return;
    const UInt32 told = outputStream_->GetLatency();
    if (onlyLonger ? frames > told : frames != told) {
        outputStream_->SetLatencyAsync(frames);
    }
}

void AES67Device::TakeRequests() {
    Control::NewKey made = Control::writeNewKey(Control::keyDirectory(), Control::kKeyAccess, geteuid());
    if (made.key.empty()) {
        AES67_NOTICEF("Control channel: read only, there is no key for changes: %s", made.problem.c_str());
        return;
    }
    controlChannel_.takeRequests({std::move(made.key),
                                  {Control::kReloadCommand, Control::kAddCommand, Control::kRemoveCommand,
                                   Control::kRemapCommand},
                                  [this](const std::string& json, uint64_t revision) { return RunRequest(json, revision); },
                                  [this] { halNotifier_.post(kNoticeResults); }});
}

Control::CommandResult AES67Device::RunRequest(const std::string& json, uint64_t revision) {
    const auto command = Control::commandOf(json);
    if (!command) return Control::CommandResult::refused("The request isn't valid JSON with a command");
    if (*command == Control::kReloadCommand) return ReloadStreams();
    const auto run = [revision](const auto& parsed, const auto& change) {
        if (const auto* refusal = std::get_if<Control::Refusal>(&parsed)) return Control::CommandResult::refused(*refusal);
        const auto& request = std::get<0>(parsed);
        if (request.revision == revision) return change(request);
        return Control::CommandResult::refused(Control::Refusal{
            Control::RefusalCode::kListChanged, "The streams have changed meanwhile. Look at them again first"});
    };
    if (*command == Control::kAddCommand) {
        return run(Control::parseAdd(json), [this](const auto& request) { return AddStreams(request); });
    }
    if (*command == Control::kRemoveCommand) {
        return run(Control::parseRemove(json),
                   [this](const auto& request) { return ResultOf(streamManager_->removeStreams(request.streams)); });
    }
    if (*command == Control::kRemapCommand) {
        return run(Control::parseRemap(json), [this](const auto& request) { return MoveStream(request); });
    }
    return Control::CommandResult::refused("This driver doesn't know the command \"" +
                                           forLog(*command, kMaxQuotedCommand) + "\"");
}

Control::CommandResult AES67Device::AddStreams(const Control::AddRequest& request) {
    const auto interfaceOf = [](const std::string& setting, const std::string& destination) {
        const auto state = NetworkInterfaceDetection::currentState(setting, destination);
        return state ? state->name : std::string();
    };
    const auto planner = [&](const std::vector<SavedStreamEntry>& existing, double rate) {
        return planStreams(request, existing, {static_cast<uint32_t>(std::lround(rate)),
                                               NetworkInterfaceDetection::resolveIPv4Address, interfaceOf});
    };
    const auto* const receive = std::get_if<Control::NewReceive>(&request.stream);
    const auto added = receive && receive->replaced ? streamManager_->replaceStream(planner)
                                                    : streamManager_->addStreams(planner);
    // No lock is held here: Core Audio may read any property from inside SetLatencyAsync()
    if (!added.refusal) UpdateOutputLatency(true);
    return ResultOf(added);
}

Control::CommandResult AES67Device::MoveStream(const Control::RemapRequest& request) {
    const auto moved = streamManager_->moveStream(request.stream, request.firstDeviceChannel);
    // As in AddStreams(). Only a stream that is loaded now can need it: moving changes no packet
    if (moved.started > 0) UpdateOutputLatency(true);
    return ResultOf(moved);
}

Control::CommandResult AES67Device::ResultOf(const StreamManager::ChangeResult& changed) const {
    if (changed.refusal) return Control::CommandResult::refused(*changed.refusal);
    Control::CommandResult result;
    result.applied = true;
    result.saved = changed.saved;
    result.saveProblem = changed.saveProblem;
    for (const auto& stream : changed.added) {
        result.added.push_back({stream.mapping.streamID, stream.sdp.sessionName, stream.sdp.connectionAddress,
                                stream.sdp.port, stream.mapping.deviceChannelStart, stream.sdp.numChannels});
    }
    result.streams = Control::CommandResult::Streams{changed.kept, changed.stopped, changed.started,
                                                     changed.notLoaded, changed.unreadable};
    result.needsRestart = SettingsThatNeedARestart();
    return result;
}

Control::CommandResult AES67Device::ReloadStreams() {
    // No lock is held here: Core Audio may read any property from inside SetLatencyAsync()
    const StreamManager::ReloadResult reloaded = streamManager_->reloadSavedStreams();
    if (reloaded.problem) return Control::CommandResult::refused(*reloaded.problem);
    UpdateOutputLatency(true);

    Control::CommandResult result;
    result.applied = true;
    result.streams =
        Control::CommandResult::Streams{reloaded.kept, reloaded.stopped, reloaded.started, reloaded.notLoaded,
                                        reloaded.unreadable};
    result.needsRestart = SettingsThatNeedARestart();
    return result;
}

std::vector<std::string> AES67Device::SettingsThatNeedARestart() const {
    std::vector<std::string> settings = settingsAtLoad_.changedIn(RestartSettings::read());
    if (streamManager_->getStreamCount() == 0) {
        // As at a load, when the device takes the rate of its streams (StartAtSavedStreamsRate())
        const std::optional<double> rate = streamManager_->otherRateOfSavedStreams();
        if (rate && IsSupportedSampleRate(*rate)) settings.push_back("sampleRate");
    }
    return settings;
}

OSStatus AES67Device::GetZeroTimeStampImpl(UInt32 clientID, Float64* outSampleTime, UInt64* outHostTime,
                                           UInt64* outSeed) {
    // RT-SAFE: lock-free snapshot, no allocation
    const ZeroTimeStamp zts = zeroTimeStampAt(mediaClock_.snapshot(), hostTimeNow(), kZeroTimeStampPeriod);
    *outSampleTime = zts.sampleTime;
    *outHostTime = zts.hostTime;
    *outSeed = zts.seed;
    (void)clientID;
    return kAudioHardwareNoError;
}

bool AES67Device::SetAppRoutes(ClientRoutes::Routes routes) {
    const bool hadRoutes = clientRoutes_->any();
    if (!clientRoutes_->set(std::move(routes))) {
        return false;
    }
    if (clientRoutes_->any() != hadRoutes) {
        // Nothing left to change: this is for the HAL to stop and start IO,
        // and so ask WillDoIOOperation again
        RequestConfigurationChange([] {});
    }
    return true;
}

// libASPL calls OnProcessClientOutput only with EnableMixing off, and then the
// driver would have to do the mixing. The HAL has a step of its own for one
// client's output before the mix, which libASPL leaves out: these two add it.

OSStatus AES67Device::WillDoIOOperationImpl(UInt32 clientID, UInt32 operationID, Boolean* outWillDo,
                                            Boolean* outWillDoInPlace) {
    if (operationID == kAudioServerPlugInIOOperationProcessOutput) {
        // Without routes the HAL leaves the step out of the IO cycle
        *outWillDo = *outWillDoInPlace = clientRoutes_->any();
        return kAudioHardwareNoError;
    }
    return aspl::Device::WillDoIOOperationImpl(clientID, operationID, outWillDo, outWillDoInPlace);
}

OSStatus AES67Device::DoIOOperationImpl(AudioObjectID streamID, UInt32 clientID, UInt32 operationID,
                                        UInt32 ioFrameCount, const AudioServerPlugInIOCycleInfo* ioCycleInfo,
                                        void* ioMainBuffer, void* ioSecondaryBuffer) {
    // RT-SAFE: libASPL's own lookups, as for every other step
    if (operationID == kAudioServerPlugInIOOperationProcessOutput) {
        const auto stream = GetStreamByID(streamID);
        if (!stream) {
            return kAudioHardwareIllegalOperationError;
        }
        const Float64 timestamp = ioCycleInfo->mOutputTime.mSampleTime;
        GetIOHandler()->OnProcessClientOutput(GetClientByID(clientID), stream, timestamp, timestamp,
                                              static_cast<Float32*>(ioMainBuffer), ioFrameCount,
                                              stream->GetChannelCount());
        return kAudioHardwareNoError;
    }
    return aspl::Device::DoIOOperationImpl(streamID, clientID, operationID, ioFrameCount, ioCycleInfo, ioMainBuffer,
                                           ioSecondaryBuffer);
}

void AES67Device::ApplyStreamSampleRate(aspl::Stream& stream, Float64 sampleRate) {
    auto format = stream.GetPhysicalFormat();
    format.mSampleRate = sampleRate;

    const AudioStreamRangedDescription ranged{format, {sampleRate, sampleRate}};
    stream.SetAvailablePhysicalFormatsAsync({ranged});
    stream.SetAvailableVirtualFormatsAsync({ranged});
    stream.SetPhysicalFormatAsync(format);
    stream.SetVirtualFormatAsync(format);
}

std::vector<AudioValueRange> AES67Device::GetAvailableSampleRates() const {
    std::vector<AudioValueRange> ranges;
    for (auto rate : kSupportedSampleRates) {
        if (!streamManager_ || streamManager_->isSampleRateCompatible(rate)) {
            ranges.push_back({rate, rate});
        }
    }
    return ranges;
}

bool AES67Device::IsChannelName(AudioObjectID objectID, const AudioObjectPropertyAddress* address) const {
    return address && objectID == GetID() && address->mSelector == kAudioObjectPropertyElementName &&
           (address->mScope == kAudioObjectPropertyScopeInput || address->mScope == kAudioObjectPropertyScopeOutput) &&
           address->mElement >= 1 && address->mElement <= kNumChannels;
}

bool AES67Device::IsWantsControlsRestored(AudioObjectID objectID, const AudioObjectPropertyAddress* address) const {
    return address && objectID == GetID() && address->mSelector == kWantsControlsRestoredSelector &&
           address->mScope == kAudioObjectPropertyScopeGlobal && address->mElement == kAudioObjectPropertyElementMain;
}

Boolean AES67Device::HasProperty(AudioObjectID objectID, pid_t clientPID,
                                 const AudioObjectPropertyAddress* address) const {
    if (IsChannelName(objectID, address) || IsWantsControlsRestored(objectID, address)) return true;
    return aspl::Device::HasProperty(objectID, clientPID, address);
}

OSStatus AES67Device::IsPropertySettable(AudioObjectID objectID, pid_t clientPID,
                                         const AudioObjectPropertyAddress* address, Boolean* outIsSettable) const {
    if (!IsChannelName(objectID, address) && !IsWantsControlsRestored(objectID, address)) {
        return aspl::Device::IsPropertySettable(objectID, clientPID, address, outIsSettable);
    }
    if (outIsSettable) *outIsSettable = false;
    return kAudioHardwareNoError;
}

OSStatus AES67Device::GetPropertyDataSize(AudioObjectID objectID, pid_t clientPID,
                                          const AudioObjectPropertyAddress* address, UInt32 qualifierDataSize,
                                          const void* qualifierData, UInt32* outDataSize) const {
    if (IsWantsControlsRestored(objectID, address)) {
        if (outDataSize) *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    }
    if (!IsChannelName(objectID, address)) {
        return aspl::Device::GetPropertyDataSize(objectID, clientPID, address, qualifierDataSize, qualifierData,
                                                 outDataSize);
    }
    if (outDataSize) *outDataSize = sizeof(CFStringRef);
    return kAudioHardwareNoError;
}

OSStatus AES67Device::GetPropertyData(AudioObjectID objectID, pid_t clientPID,
                                      const AudioObjectPropertyAddress* address, UInt32 qualifierDataSize,
                                      const void* qualifierData, UInt32 inDataSize, UInt32* outDataSize,
                                      void* outData) const {
    if (IsWantsControlsRestored(objectID, address)) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        if (!outDataSize || !outData) return kAudioHardwareIllegalOperationError;
        *static_cast<UInt32*>(outData) = 0;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    }
    if (!IsChannelName(objectID, address)) {
        return aspl::Device::GetPropertyData(objectID, clientPID, address, qualifierDataSize, qualifierData,
                                             inDataSize, outDataSize, outData);
    }
    if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
    if (!outDataSize || !outData) return kAudioHardwareIllegalOperationError;

    return RunHalCallback("channel name", [&]() -> OSStatus {
        const std::string number = std::to_string(address->mElement);
        std::string name = number;
        {
            std::lock_guard<std::mutex> lock(channelNamesMutex_);
            const auto& names =
                address->mScope == kAudioObjectPropertyScopeInput ? channelNames_.input : channelNames_.output;
            if (address->mElement <= names.size()) name = names[address->mElement - 1];
        }
        CFStringRef text = CopyAsCFString(name);
        if (!text) text = CopyAsCFString(number);  // a stream name that isn't UTF-8
        if (!text) return kAudioHardwareUnspecifiedError;
        *static_cast<CFStringRef*>(outData) = text;  // the caller releases it
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    });
}

OSStatus AES67Device::SetPropertyData(AudioObjectID objectID, pid_t clientPID,
                                      const AudioObjectPropertyAddress* address, UInt32 qualifierDataSize,
                                      const void* qualifierData, UInt32 inDataSize, const void* inData) {
    if (!address || objectID != GetID() || address->mSelector != Control::kRequestsPropertySelector) {
        return aspl::Device::SetPropertyData(objectID, clientPID, address, qualifierDataSize, qualifierData, inDataSize,
                                             inData);
    }
    if (inDataSize != sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
    const CFTypeRef value = inData ? *static_cast<const CFTypeRef*>(inData) : nullptr;
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return kAudioHardwareIllegalOperationError;

    // It only checks the key and queues the request: see RequestQueue::submit()
    return RunHalCallback("control channel write", [&]() -> OSStatus {
        const auto text = RequestText(static_cast<CFStringRef>(value));
        if (!text) return kAudioHardwareIllegalOperationError;
        switch (controlChannel_.request(*text)) {
            case Control::RequestQueue::Answer::Queued:
            case Control::RequestQueue::Answer::Answered:
            case Control::RequestQueue::Answer::Repeated: return kAudioHardwareNoError;
            case Control::RequestQueue::Answer::WrongKey: return kAudioDevicePermissionsError;
            case Control::RequestQueue::Answer::TooLong:
            case Control::RequestQueue::Answer::Malformed: break;
        }
        return kAudioHardwareIllegalOperationError;
    });
}

void AES67Device::UpdateChannelNames() {
    // Null while the manager is being destroyed: its destructor waits for a
    // callback on the network monitor's thread, which may still edit streams
    StreamManager* const manager = streamManager_.get();
    if (!manager) return;

    ChannelNames now;
    ChannelNames before;
    {
        std::lock_guard<std::mutex> update(channelNamesUpdateMutex_);
        now.input = manager->channelNames(StreamManager::Direction::Receive);
        now.output = manager->channelNames(StreamManager::Direction::Transmit);
        before = now;
        std::lock_guard<std::mutex> lock(channelNamesMutex_);
        std::swap(before, channelNames_);
    }

    // `before` is empty the first time, when the HAL hasn't read any
    const auto postChanged = [this](const std::vector<std::string>& from, const std::vector<std::string>& to,
                                    size_t firstNotice) {
        for (size_t i = 0; i < from.size() && i < to.size() && i < kNumChannels; ++i) {
            if (from[i] != to[i]) halNotifier_.post(firstNotice + i);
        }
    };
    postChanged(before.input, now.input, kNoticeInputNames);
    postChanged(before.output, now.output, kNoticeOutputNames);
}

std::vector<AudioChannelDescription> AES67Device::GetPreferredChannels() const {
    std::vector<AudioChannelDescription> channels(kNumChannels);
    for (UInt32 channel = 0; channel < kNumChannels; ++channel) {
        channels[channel].mChannelLabel = static_cast<AudioChannelLabel>(kAudioChannelLabel_Discrete_0 + channel);
        channels[channel].mChannelFlags = kAudioChannelFlags_AllOff;
    }
    return channels;
}

OSStatus AES67Device::StartIOImpl(UInt32 clientID, UInt32 startCount) {
    // startCount == 0 means first client starting IO (device transitions to running)
    const OSStatus status = RunHalCallback("StartIO", [&]() -> OSStatus {
        if (startCount == 0) {
            // Stream activity is left to the HAL, which activates the streams its
            // clients use. Setting it here would send a property-change
            // notification affecting IO, which AudioServerPlugIn.h forbids.

            // New timeline for this IO session (new seed for the HAL)
            RestartTimeline(currentSampleRate_.load(), false);

            // Start RTP network threads now that a client needs audio
            ioInUse_ = true;
            if (streamManager_) {
                streamManager_->setIOActive(true);
            }
        }
        return aspl::Device::StartIOImpl(clientID, startCount);
    });

    if (status != kAudioHardwareNoError && startCount == 0) {
        // The HAL does not call StopIO after a failed StartIO: stop the network
        // side here, or the next StartIO finds it active and starts nothing
        EndIO("StartIO rollback");
    }
    return status;
}

void AES67Device::EndIO(const char* what) {
    RunHalCallback(what, [this]() -> OSStatus {
        if (streamManager_) {
            streamManager_->setIOActive(false);
        }
        return kAudioHardwareNoError;
    });
    // Only now, also after an exception: the receivers stop one by one, and
    // while one still runs it can take over the clock from one that stopped
    ioInUse_ = false;
    halNotifier_.post(kNoticeClockIsStable);  // what changed meanwhile, if it still holds
}

OSStatus AES67Device::StopIOImpl(UInt32 clientID, UInt32 startCount) {
    // startCount == 0 means last client stopped IO (device transitions to not running)
    //
    // The base stop first: if it fails, libASPL keeps counting the device as
    // running and no later StartIO starts the receivers, so they must keep
    // running too (#123)
    const OSStatus status = RunHalCallback("StopIO", [&] { return aspl::Device::StopIOImpl(clientID, startCount); });
    if (status != kAudioHardwareNoError || startCount != 0) {
        return status;
    }

    // Stop RTP network threads, no client needs audio anymore. An error here
    // is only logged: returned, it would keep the device counted as running
    // with its receivers stopped.
    EndIO("StopIO network stop");
    return kAudioHardwareNoError;
}

} // namespace AES67
