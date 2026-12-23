//
// AES67IOHandler.h
// AES67 macOS Driver - Build #1
// Real-time safe audio I/O handler for Core Audio
// NO ALLOCATION, NO LOCKS, NO BLOCKING
//

#pragma once

#include "../Shared/Types.h"
#include "../NetworkEngine/RTSafeStreamInterface.h"
#include "LevelRamp.h"
#include "VolumeScale.h"
#include <aspl/IORequestHandler.hpp>
#include <aspl/Client.hpp>
#include <aspl/Stream.hpp>
#include <memory>
#include <array>
#include <atomic>

class IOHandlerBenchmark;

namespace AES67 {

//
// AES67 IO Handler
//
// Handles real-time audio I/O between Core Audio and ring buffers
// Called from Core Audio's real-time thread - MUST be RT-safe!
//
// RT-SAFE REQUIREMENTS:
// - NO memory allocation (malloc/new/delete)
// - NO locks (mutexes, semaphores)
// - NO blocking operations
// - NO system calls that can block
// - NO Objective-C message sends
// - Bounded execution time
//
class AES67IOHandler : public aspl::IORequestHandler {
public:
    //
    // Constructor
    //
    // Takes an RTSafeStreamInterface which provides the RT-safe boundary:
    // only lock-free ring buffers and atomic counters, no StreamManager access.
    //
    AES67IOHandler(
        RTSafeStreamInterface& rtInterface,
        UInt32 channelCount = DeviceConfig::kMaxChannels,
        UInt32 bytesPerSample = sizeof(Float32)
    );

    ~AES67IOHandler() override;

    // Before the handler is given to the device, so before any IO; never changed after
    void SetLevelControls(LevelControls input, LevelControls output);

    //
    // aspl::IORequestHandler overrides (RT-SAFE!)
    //

    // Called when Core Audio needs input data from device
    // Reads the routed receive buffers by timestamp and provides raw bytes to Core Audio
    void OnReadClientInput(
        const std::shared_ptr<aspl::Client>& client,
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        void* bytes,
        UInt32 bytesCount
    ) override;

    // Called with what OnReadClientInput gave one client. Applies the input's
    // volume and mute, with the client's own ramp, as every client reads the
    // input by itself. Without a client a change takes effect at once.
    // `client` must come from ClientRoutes, as every client of the device does
    void OnProcessClientInput(
        const std::shared_ptr<aspl::Client>& client,
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        Float32* frames,
        UInt32 frameCount,
        UInt32 channelCount
    ) override;

    // Called with one client's output before Core Audio mixes it, and only
    // while an app has a route (AES67Device::WillDoIOOperationImpl). Moves the
    // client's channels to those of its route. Replaces libASPL's default,
    // which would apply the volume here and again to the mix.
    // `client` must come from ClientRoutes, as every client of the device does
    void OnProcessClientOutput(
        const std::shared_ptr<aspl::Client>& client,
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        Float32* frames,
        UInt32 frameCount,
        UInt32 channelCount
    ) override;

    // Called with the mix of all clients before OnWriteMixedOutput. Applies
    // the output's volume and mute.
    void OnProcessMixedOutput(
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        Float32* frames,
        UInt32 frameCount,
        UInt32 channelCount
    ) override;

    // Called when Core Audio has output data for device
    // Receives the mix of all clients (DeviceParameters::EnableMixing is true,
    // so libASPL never calls OnWriteClientOutput) and writes it into each TX
    // stream's buffer at the samples' media positions
    void OnWriteMixedOutput(
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        const void* bytes,
        UInt32 bytesCount
    ) override;

private:
    // Process input stream (Network → Core Audio)
    // RT-SAFE: Reads every routed receive buffer at the media position for
    // device time `sampleTime` minus the link offset; silence where none exists
    void processInput(float* outputData, UInt32 frameCount, UInt32 channelCount, Float64 sampleTime) noexcept;

    // Process output stream (Core Audio → Network)
    // RT-SAFE: Writes to ring buffers, discards on overrun
    // Uses batch processing for optimal performance
    void processOutput(const float* inputData, UInt32 frameCount, UInt32 channelCount, Float64 sampleTime) noexcept;

    // Apply the controls' gain to a block at device time `sampleTime`
    // RT-SAFE: no allocation, no locks
    void applyLevel(const LevelControls& controls, LevelRamp& ramp, Float32* frames, UInt32 frameCount,
                    UInt32 channelCount, Float64 sampleTime) const;

    // Whether a read of [start, end) that found audio missing is a new
    // underrun. Every client reads the same positions, so only the first one
    // to find them missing counts. RT-SAFE.
    bool isNewUnderrun(uint32_t clockGeneration, int64_t start, int64_t end) noexcept;

    // RT-safe interface (compile-time boundary)
    // Provides lock-free access to ring buffers and atomic counters.
    // This is the ONLY path through which the IO handler accesses audio data.
    // It does NOT provide access to StreamManager or any locked resources.
    RTSafeStreamInterface& rtInterface_;

    // Cached audio format (set at construction, avoids virtual calls in RT path)
    const UInt32 cachedChannelCount_;
    const UInt32 cachedBytesPerSample_;
    const UInt32 cachedBytesPerFrame_;   // cachedChannelCount_ * cachedBytesPerSample_

    LevelControls inputLevel_;
    LevelControls outputLevel_;
    // Only the IO calls use it. libASPL's lock keeps those apart. Each
    // client's input ramp is in its RoutedClient.
    LevelRamp outputRamp_;
    const double ticksPerRamp_;  // host ticks

    // How far underruns have been counted, on which timeline of the clock
    std::atomic<uint32_t> underrunGeneration_{0};
    std::atomic<int64_t> underrunsCountedTo_{INT64_MIN};

    // Constants
    static constexpr size_t kNumChannels = DeviceConfig::kMaxChannels;

    // Largest block processOutput handles at once
    static constexpr UInt32 kMaxFramesPerChunk = 4096;

    // Allow benchmark direct access to processInput/processOutput
    friend class ::IOHandlerBenchmark;
};

} // namespace AES67
