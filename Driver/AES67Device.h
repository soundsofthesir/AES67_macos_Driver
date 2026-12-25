//
// AES67Device.h
// AES67 macOS Driver - Build #1
// Core Audio device implementation using libASPL
// 128-channel input/output AudioServerPlugIn
//

#pragma once

#include "ClientRoutes.h"
#include "HalNotifier.h"
#include "RestartSettings.h"
#include "../Shared/Types.h"
#include "../NetworkEngine/StreamManager.h"
#include "../NetworkEngine/RTSafeStreamInterface.h"
#include "../NetworkEngine/Control/ChangeRequests.h"
#include "../NetworkEngine/Control/ControlChannel.h"
#include "../NetworkEngine/Clock/DeviceTimeline.h"
#include "../NetworkEngine/Clock/MediaClock.h"
#include "../NetworkEngine/Clock/RecoveredClockSource.h"
#include "../NetworkEngine/Clock/PtpClockSource.h"
#include "../NetworkEngine/Clock/NetworkTimeMapping.h"
#include "../NetworkEngine/RTP/RxRouting.h"
#include <aspl/Device.hpp>
#include <aspl/MuteControl.hpp>
#include <aspl/Stream.hpp>
#include <aspl/VolumeControl.hpp>
#include <aspl/Context.hpp>
#include <memory>
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

namespace AES67 {

class AES67IOHandler;

//
// AES67 Audio Device
//
// 128-channel bidirectional Core Audio device
// Integrates with macOS Core Audio via AudioServerPlugIn (libASPL)
//
class AES67Device : public aspl::Device {
public:
    static constexpr size_t kNumChannels = DeviceConfig::kMaxChannels;

    // kAudioDevicePropertyWantsControlsRestored, which the macOS 15 SDK doesn't have
    static constexpr AudioObjectPropertySelector kWantsControlsRestoredSelector = 'resc';

    // Nominal rate at startup (AES67 baseline). Must be passed to libASPL via
    // DeviceParameters::SampleRate, whose own default is 44.1 kHz.
    static constexpr UInt32 kDefaultSampleRate = 48000;

    // Frames between zero timestamps (HAL minimum 10923). See Docs/Spikes/S2-HAL-Clock.md.
    static constexpr UInt32 kZeroTimeStampPeriod = 16384;

    // Supported sample rates
    static constexpr std::array<Float64, 8> kSupportedSampleRates = {
        44100.0, 48000.0, 88200.0, 96000.0,
        176400.0, 192000.0, 352800.0, 384000.0
    };

    //
    // Constructor
    //
    explicit AES67Device(std::shared_ptr<aspl::Context> context);
    ~AES67Device();

    // Initialize device (must be called after construction)
    void Initialize();

    //
    // Device Configuration
    //

    // Current sample rate as seen by the driver (follows the HAL nominal rate)
    Float64 GetSampleRate() const;

    // Rates offered to the HAL: supported rates that every active stream can deliver
    std::vector<AudioValueRange> GetAvailableSampleRates() const override;

    //
    // Device Information
    //

    // Get channel count
    UInt32 GetInputChannelCount() const { return kNumChannels; }
    UInt32 GetOutputChannelCount() const { return kNumChannels; }
    std::vector<AudioChannelDescription> GetPreferredChannels() const override;

    // Channel names (#172): kAudioObjectPropertyElementName of channels 1 to
    // 128 in the input and output scopes, which libASPL doesn't have. And
    // kAudioDevicePropertyWantsControlsRestored, which is 0 (#595): without it
    // Core Audio saves volume and mute and sets them again at the next load.
    // Every other property goes to libASPL.
    Boolean HasProperty(AudioObjectID objectID, pid_t clientPID,
                        const AudioObjectPropertyAddress* address) const override;
    OSStatus IsPropertySettable(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                                Boolean* outIsSettable) const override;
    OSStatus GetPropertyDataSize(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                                 UInt32 qualifierDataSize, const void* qualifierData,
                                 UInt32* outDataSize) const override;
    OSStatus GetPropertyData(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                             UInt32 qualifierDataSize, const void* qualifierData, UInt32 inDataSize,
                             UInt32* outDataSize, void* outData) const override;

    // A write to "aesq" (#27), which libASPL's own setter can't answer with an
    // error. Everything else goes to libASPL.
    OSStatus SetPropertyData(AudioObjectID objectID, pid_t clientPID, const AudioObjectPropertyAddress* address,
                             UInt32 qualifierDataSize, const void* qualifierData, UInt32 inDataSize,
                             const void* inData) override;

    //
    // Stream Access
    //

    // Get input/output streams
    std::shared_ptr<aspl::Stream> GetInputStream() const { return inputStream_; }
    std::shared_ptr<aspl::Stream> GetOutputStream() const { return outputStream_; }

    //
    // Controls (#172)
    //

    // Main volume and mute of each direction (VolumeScale's range).
    // AES67IOHandler applies them on the IO thread to what clients read
    // (input) and to the mix before it is sent (output). Start at 0 dB and
    // unmuted, where they leave the audio untouched. Not saved, by the driver
    // or by Core Audio (see HasProperty): every load starts there.
    std::shared_ptr<aspl::VolumeControl> GetInputVolumeControl() const { return inputVolume_; }
    std::shared_ptr<aspl::VolumeControl> GetOutputVolumeControl() const { return outputVolume_; }
    std::shared_ptr<aspl::MuteControl> GetInputMuteControl() const { return inputMute_; }
    std::shared_ptr<aspl::MuteControl> GetOutputMuteControl() const { return outputMute_; }

    //
    // RT-Safe Interface Access
    //

    // Returns the RT-safe interface for use by AES67IOHandler.
    // The interface is created during Initialize() and is valid for the
    // lifetime of this device. Only pass this to RT-safe code paths.
    RTSafeStreamInterface* GetRTInterface() { return rtInterface_.get(); }
    const RTSafeStreamInterface* GetRTInterface() const { return rtInterface_.get(); }

    //
    // Stream Manager Access
    //

    StreamManager* GetStreamManager() { return streamManager_.get(); }
    const StreamManager* GetStreamManager() const { return streamManager_.get(); }

    //
    // Per-app routing (#142)
    //

    // Send each app's output to its own channels, by bundle ID, in place of
    // the routes before. Not for the IO thread, and one call at a time.
    // The first route and the removal of the last restart IO, as the HAL asks
    // only at the start of IO whether to hand over each app's audio.
    // @return false, with nothing changed, if a route is not valid
    bool SetAppRoutes(ClientRoutes::Routes routes);

    //
    // Clock
    //

    // The device's media clock: Core Audio's zero timestamps are computed from
    // it. Snapshots are real-time safe. Driven by PTP when ptp.json enables it
    // and a master is followed, otherwise by a received stream or the host,
    // unless "clockSource" in streams.json allows only one of these (#170).
    const MediaClock& GetMediaClock() const { return mediaClock_; }

    // PTP, if enabled (null otherwise)
    const PtpClockSource* GetPtpClockSource() const {
        std::lock_guard<std::mutex> lock(clockWriteMutex_);
        return ptpClock_.get();
    }

    // With PTP: stable while it is followed. Without: stable unless a
    // received stream's servo is still settling or re-learning (#153).
    // The clock domain is the grandmaster's, set on the first lock and
    // changed when another grandmaster is selected. It is kept through loss
    // of lock and holdover, and cleared (0) on stop, on an interface
    // restart, or when no master is selected outside holdover (#110).
    // Without PTP it is 0, unless "clockSource" names a receive stream: then
    // RecoveredClockSource::clockDomain() (#170).
    // Both always give the current state. Core Audio is told of a change of
    // the domain at once, and of stability only while no IO runs, starts or stops.
    bool GetClockIsStable() const override;
    UInt32 GetClockDomain() const override;

    //
    // Control
    //

    // Start/Stop IO (overrides from aspl::Device)
    OSStatus StartIOImpl(UInt32 clientID, UInt32 startCount) override;
    OSStatus StopIOImpl(UInt32 clientID, UInt32 startCount) override;

protected:
    // Invoked by libASPL (inside a HAL configuration change) when a client sets
    // kAudioDevicePropertyNominalSampleRate. Applies the rate to the driver,
    // StreamManager and both streams' formats.
    OSStatus SetNominalSampleRateImpl(Float64 rate) override;

    // Zero timestamps from the media clock (Raw algorithm: the HAL uses them as-is)
    OSStatus GetZeroTimeStampImpl(UInt32 clientID, Float64* outSampleTime, UInt64* outHostTime,
                                  UInt64* outSeed) override;

    // Adds the HAL's step for one client's output before the mix, only while
    // an app has a route (#142)
    OSStatus WillDoIOOperationImpl(UInt32 clientID, UInt32 operationID, Boolean* outWillDo,
                                   Boolean* outWillDoInPlace) override;
    OSStatus DoIOOperationImpl(AudioObjectID streamID, UInt32 clientID, UInt32 operationID, UInt32 ioFrameCount,
                               const AudioServerPlugInIOCycleInfo* ioCycleInfo, void* ioMainBuffer,
                               void* ioSecondaryBuffer) override;

private:
    friend struct AES67DeviceTestAccess;  // Tests/TestCriticalPathRegressions.cpp, Tests/TestControlChannel.cpp

    static bool IsSupportedSampleRate(Float64 sampleRate);

    // Host clock source: start a new timeline at device time 0, running at the
    // nominal rate on the host clock (new seed)
    void RestartTimeline(Float64 sampleRate, bool rateChanged);

    // Put the driver's rate, link offset, timeline and both streams' formats
    // on `rate` (the HAL and StreamManager are set by the caller)
    void ApplySampleRate(Float64 rate);

    // Lock a stream's physical and virtual formats to the given sample rate
    static void ApplyStreamSampleRate(aspl::Stream& stream, Float64 sampleRate);

    // At start, before the HAL has the device: if no stream runs at the
    // default rate, take the rate of the first saved stream at another (#101)
    void StartAtSavedStreamsRate();

    // Initialize streams and IO handler
    void InitializeStreams();
    void InitializeIOHandler();

    // Whether `address` is the name of one of this device's channels
    bool IsChannelName(AudioObjectID objectID, const AudioObjectPropertyAddress* address) const;

    // Whether `address` asks if Core Audio should save and restore this device's controls
    bool IsWantsControlsRestored(AudioObjectID objectID, const AudioObjectPropertyAddress* address) const;

    // Take the channel names from the streams and have the HAL told which changed.
    // Runs on the thread that edited the streams, never the IO thread.
    void UpdateChannelNames();

    // Add a direction's volume and mute controls to the device
    void InitializeControls(AudioObjectPropertyScope scope, std::shared_ptr<aspl::VolumeControl>& volume,
                            std::shared_ptr<aspl::MuteControl>& mute);


    // Streams
    std::shared_ptr<aspl::Stream> inputStream_;
    std::shared_ptr<aspl::Stream> outputStream_;

    // Controls
    std::shared_ptr<aspl::VolumeControl> inputVolume_;
    std::shared_ptr<aspl::VolumeControl> outputVolume_;
    std::shared_ptr<aspl::MuteControl> inputMute_;
    std::shared_ptr<aspl::MuteControl> outputMute_;

    // IO Handler
    std::shared_ptr<AES67IOHandler> ioHandler_;

    // Makes the device's clients and holds the apps' routes
    const std::shared_ptr<ClientRoutes> clientRoutes_{std::make_shared<ClientRoutes>()};

    // Stream Manager (manages all AES67 network streams)
    std::unique_ptr<StreamManager> streamManager_;

    // Channel names as the HAL reads them, so that a read never waits for the
    // stream manager
    struct ChannelNames {
        std::vector<std::string> input;
        std::vector<std::string> output;
    };
    ChannelNames channelNames_;              // guarded by channelNamesMutex_
    mutable std::mutex channelNamesMutex_;   // held only to copy or swap names
    std::mutex channelNamesUpdateMutex_;     // one update at a time, so the last has the newest names

    // RT-safe interface (compile-time boundary for IO handler)
    // Created during Initialize(), references the receive routing, media clock,
    // link offset, transmit routing and atomics
    std::unique_ptr<RTSafeStreamInterface> rtInterface_;

    // Current configuration
    std::atomic<Float64> currentSampleRate_{static_cast<Float64>(kDefaultSampleRate)};

    // Media clock. Writers (timeline restarts, PTP's rate, recovered rate) are
    // serialised by clockWriteMutex_; readers, including
    // GetZeroTimeStampImpl on the IO thread, never lock.
    MediaClock mediaClock_;
    ZeroTimeStampKeeper zeroTimeStamps_;  // only for GetZeroTimeStampImpl
    mutable std::mutex clockWriteMutex_;  // also guards ptpClock_

    // Receive path (step 2 phase 2): network time -> media position, where the
    // IO thread finds each stream's buffer, and the playout delay in frames
    NetworkTimeMapping networkTime_;
    RxRouting rxRouting_;
    std::atomic<int64_t> linkOffsetFrames_{0};

    // Transmit path: where the IO thread writes each TX stream's output
    TxRouting txRouting_;

    // Frames between one timeline's positions and the next's (about 22 s at
    // 48 kHz): beyond any buffer and any output written ahead
    static constexpr int64_t kTimelineGapFrames = int64_t{1} << 20;

    // What the HAL is told of on the notifier's thread (#529). Everything the
    // driver itself reports goes this way: receive threads report the clock,
    // PTP's thread too, and a rate change loads streams with libASPL's lock held.
    enum Notice : size_t {
        kNoticeClockIsStable,
        kNoticeClockDomain,
        kNoticeAvailableRates,
        kNoticeStreamList,  // "aesl"
        kNoticeResults,     // "aesq"
        kNoticeInputNames,  // one for each channel
        kNoticeOutputNames = kNoticeInputNames + kNumChannels,
        kNoticeCount = kNoticeOutputNames + kNumChannels
    };
    void SendNotice(size_t notice);
    // Tells Core Audio that GetClockIsStable() changed, but not while ioInUse_
    void SendClockIsStable();
    // What Core Audio last read: at the start (StartPtp() corrects it) or at a
    // notice. After Initialize() only the notifier's thread uses it
    bool clockIsStableTold_{true};
    // From before the receivers start until all of them have stopped.
    // StreamManager::isIOActive() is already false while they stop
    std::atomic<bool> ioInUse_{false};
    // Stops the network side of IO, then lets Core Audio be told of the clock
    void EndIO(const char* what);
    HalNotifier halNotifier_{kNoticeCount, [this](size_t notice) { SendNotice(notice); }};

    // Stream-recovered clock (step 2 phase 3): steers mediaClock_'s rate to
    // the reference receive stream. Takes clockWriteMutex_ inside its own lock,
    // so it must be reset without clockWriteMutex_ held.
    RecoveredClockSource clockRecovery_;
    RateWrite ApplyRecoveredRate(double from, double to);

    // PTP clock source (step 2 phase 5a), when ptp.json enables it. Takes
    // precedence over the recovered clock while active. Declared last so it
    // stops first.
    void StartPtp();
    void ApplyPtpRate(uint32_t clockGeneration, double samplesPerTick);
    void ApplyPtpOffset(uint32_t clockGeneration, int64_t offset);
    void OnPtpChanged();
#ifdef AES67_DEVICE_TEST_HOOK
    // Tests only: called on PTP's thread before OnPtpChanged() reads ptpClock_.
    // Set before Initialize(), which starts that thread
    std::function<void()> ptpChangedForTesting_;
#endif

    // Receive latency: playout reads this far behind now. "latencyMs" in
    // streams.json, read once when the device is made.
    const double latencyMs_{StreamConfigManager::loadLatencyMs()};

    // What may steer the clock: "clockSource" in streams.json, read once too
    const ClockSourceSetting clockSource_{StreamConfigManager::loadClockSource()};
    void LogClockSource() const;

    int64_t LinkOffsetFramesFor(Float64 sampleRate) const;

    // Tell the HAL how long output waits before it is sent: a sample goes out
    // when its packet is full, one packet time after the packet's first
    // sample. The longest packet counts. What the network and the receiver
    // add isn't known here. Called once the saved streams are loaded, before
    // the HAL has the device or inside a rate change, and with onlyLonger set
    // after a reload: Core Audio stops the sound for a moment for each change,
    // which only a longer packet is worth.
    void UpdateOutputLatency(bool onlyLonger = false);

    // IO cycles in which a receive stream had no audio for part of the buffer
    std::atomic<uint64_t> inputUnderruns_{0};

    // Set (StartPtp) and cleared (destructor) under clockWriteMutex_, and read
    // under it everywhere but on PTP's own thread and the control channel's,
    // which run only between the two
    std::unique_ptr<PtpClockSource> ptpClock_;

    // Requests that change the driver (#27). All but the first run on the control channel's thread
    void TakeRequests();
    Control::CommandResult RunRequest(const std::string& json, uint64_t revision);
    Control::CommandResult ReloadStreams();
    Control::CommandResult AddStreams(const Control::AddRequest& request);
    Control::CommandResult MoveStream(const Control::RemapRequest& request);
    // What "add", "remove" and "remap" have to tell
    Control::CommandResult ResultOf(const StreamManager::ChangeResult& changed) const;
    std::vector<std::string> SettingsThatNeedARestart() const;
    const RestartSettings settingsAtLoad_{RestartSettings::read()};

    // What apps read from the driver (#27, Docs/ControlChannel-Plan.md):
    // "aesi", "aess", "aesl", "aesd" and "aesq". Started last and stopped first, as its thread
    // asks everything above.
    Control::DriverStatus MakeDriverStatus() const;
    Control::ControlChannel controlChannel_{
        StreamID::generate().toString(),
        {[this] { return MakeDriverStatus(); }, [this] { return streamManager_->listStreams(); },
         [this] { halNotifier_.post(kNoticeStreamList); },
         [this] { return streamManager_->streamDescriptions(); }}};
};

} // namespace AES67
