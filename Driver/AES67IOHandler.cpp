//
// AES67IOHandler.cpp
// AES67 macOS Driver - Build #6
// Real-time safe audio I/O handler
// RT-SAFE: NO ALLOCATION, NO LOCKS, NO BLOCKING
//

#include "AES67IOHandler.h"
#include "ClientRoutes.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace AES67 {

AES67IOHandler::AES67IOHandler(
    RTSafeStreamInterface& rtInterface,
    UInt32 channelCount,
    UInt32 bytesPerSample
)
    : rtInterface_(rtInterface)
    , cachedChannelCount_(channelCount)
    , cachedBytesPerSample_(bytesPerSample)
    , cachedBytesPerFrame_(channelCount * bytesPerSample)
    , ticksPerRamp_(LevelRamp::kSeconds * HostTimebase::current().ticksPerSecond())
{
}

AES67IOHandler::~AES67IOHandler() {
}

void AES67IOHandler::SetLevelControls(LevelControls input, LevelControls output) {
    inputLevel_ = std::move(input);
    outputLevel_ = std::move(output);
}

void AES67IOHandler::OnReadClientInput(
    const std::shared_ptr<aspl::Client>& client,
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    void* bytes,
    UInt32 bytesCount
) {
    // RT-SAFE: Read receive buffers by timestamp (Network → Core Audio)
    // This provides INPUT audio to the client (DAW). Reads are non-destructive,
    // so every client reading the same cycle hears the same audio.
    //
    // libASPL calls this with raw bytes in the stream's native format.
    // Our stream format is 32-bit float, so bytesCount = frameCount * channelCount * 4.

    if (!bytes) {
        return;
    }

    // RT-SAFE: Use cached format values instead of calling stream->GetPhysicalFormat()
    // (virtual method call is not safe on the RT audio thread)
    const UInt32 channelCount = cachedChannelCount_;
    const UInt32 bytesPerFrame = cachedBytesPerFrame_;
    const UInt32 frameCount = (bytesPerFrame > 0) ? (bytesCount / bytesPerFrame) : 0;

    if (frameCount == 0 || channelCount != kNumChannels) {
        std::memset(bytes, 0, bytesCount);
        return;
    }

    processInput(static_cast<float*>(bytes), frameCount, channelCount, timestamp);

    (void)client;
    (void)stream;
    (void)zeroTimestamp;
}

void AES67IOHandler::OnProcessClientInput(
    const std::shared_ptr<aspl::Client>& client,
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    Float32* frames,
    UInt32 frameCount,
    UInt32 channelCount
) {
    LevelRamp noRamp;  // a new one never ramps
    LevelRamp& ramp = client ? static_cast<RoutedClient&>(*client).inputRamp() : noRamp;
    applyLevel(inputLevel_, ramp, frames, frameCount, channelCount, timestamp);

    (void)stream;
    (void)zeroTimestamp;
}

void AES67IOHandler::OnProcessClientOutput(
    const std::shared_ptr<aspl::Client>& client,
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    Float32* frames,
    UInt32 frameCount,
    UInt32 channelCount
) {
    // RT-SAFE: one atomic load, then the samples are moved in place
    if (!client || !frames || channelCount != kNumChannels) {
        return;
    }
    static_cast<const RoutedClient&>(*client).route().apply(frames, frameCount);

    (void)stream;
    (void)zeroTimestamp;
    (void)timestamp;
}

void AES67IOHandler::OnProcessMixedOutput(
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    Float32* frames,
    UInt32 frameCount,
    UInt32 channelCount
) {
    applyLevel(outputLevel_, outputRamp_, frames, frameCount, channelCount, timestamp);

    (void)stream;
    (void)zeroTimestamp;
}

void AES67IOHandler::OnWriteMixedOutput(
    const std::shared_ptr<aspl::Stream>& stream,
    Float64 zeroTimestamp,
    Float64 timestamp,
    const void* bytes,
    UInt32 bytesCount
) {
    // RT-SAFE: write into the TX buffers (Core Audio → Network)
    // This receives the mixed OUTPUT audio of all clients (DAWs, system audio)
    //
    // libASPL provides raw bytes in the stream's native format, which is
    // interleaved 32-bit float, so bytesCount = frameCount * channelCount * 4.

    if (!bytes) {
        return;
    }

    // RT-SAFE: Use cached format values instead of calling stream->GetPhysicalFormat()
    const UInt32 channelCount = cachedChannelCount_;
    const UInt32 bytesPerFrame = cachedBytesPerFrame_;
    const UInt32 frameCount = (bytesPerFrame > 0) ? (bytesCount / bytesPerFrame) : 0;

    if (frameCount == 0 || channelCount != kNumChannels) {
        return;
    }

    // Process in chunks (bounds the work per route visit)
    const float* input = static_cast<const float*>(bytes);
    for (UInt32 done = 0; done < frameCount;) {
        const UInt32 chunk = std::min(frameCount - done, kMaxFramesPerChunk);
        processOutput(input + static_cast<size_t>(done) * channelCount, chunk, channelCount, timestamp + done);
        done += chunk;
    }

    (void)stream;
    (void)zeroTimestamp;
}

void AES67IOHandler::processInput(float* outputData, UInt32 frameCount, UInt32 channelCount,
                                  Float64 sampleTime) noexcept {
    // RT-SAFE: no allocation, no locks. Device time T is media position
    // (timeline origin + T); playout reads link-offset frames behind it.
    std::memset(outputData, 0, static_cast<size_t>(frameCount) * channelCount * sizeof(float));

    const MediaClock::Snapshot clock = rtInterface_.mediaClock().snapshot();
    if (!clock.valid()) {
        return;
    }
    const int64_t readPosition = clock.origin + static_cast<int64_t>(std::floor(sampleTime)) -
                                 rtInterface_.linkOffsetFrames();

    bool missing = false;
    rtInterface_.rxRouting().read([&](const RxRouting::Route& route) {
        // Each stream fills its own device channels; unrouted channels stay
        // silent. Silence from before a stream's first packet is not a gap
        if (route.buffer->read(readPosition, frameCount, outputData, channelCount, route.deviceChannelStart) <
                frameCount &&
            readPosition >= route.buffer->writeStart()) {
            missing = true;
        }
    });

    if (missing && isNewUnderrun(clock.generation, readPosition, readPosition + frameCount)) {
        rtInterface_.recordInputUnderrun();
    }
}

void AES67IOHandler::applyLevel(const LevelControls& controls, LevelRamp& ramp, Float32* frames, UInt32 frameCount,
                                UInt32 channelCount, Float64 sampleTime) const {
    // By media position, not device time: device time starts at 0 again at
    // every start of IO, but a new timeline starts far beyond the last one. So
    // the first block after a start or a rate change never follows on from the
    // last one before it, although the ramp lets a block be one frame off.
    const MediaClock::Snapshot clock = rtInterface_.mediaClock().snapshot();
    const int64_t position = clock.origin + static_cast<int64_t>(std::floor(sampleTime));
    const auto rampFrames = static_cast<uint32_t>(std::lround(clock.samplesPerTick * ticksPerRamp_));
    ramp.apply(frames, frameCount, channelCount, position, controls.gain(), rampFrames);
}

bool AES67IOHandler::isNewUnderrun(uint32_t clockGeneration, int64_t start, int64_t end) noexcept {
    if (underrunGeneration_.exchange(clockGeneration, std::memory_order_relaxed) != clockGeneration) {
        underrunsCountedTo_.store(INT64_MIN, std::memory_order_relaxed);  // positions may have gone back
    }
    int64_t countedTo = underrunsCountedTo_.load(std::memory_order_relaxed);
    return start >= countedTo &&
           underrunsCountedTo_.compare_exchange_strong(countedTo, end, std::memory_order_relaxed);
}

void AES67IOHandler::processOutput(const float* inputData, UInt32 frameCount, UInt32 channelCount,
                                   Float64 sampleTime) noexcept {
    // RT-SAFE: no allocation, no locks. Output sample time T is media position
    // origin + T; each TX stream takes its device channels from the mix.
    const MediaClock::Snapshot clock = rtInterface_.mediaClock().snapshot();
    if (!clock.valid()) {
        return;
    }
    const int64_t position = clock.origin + static_cast<int64_t>(std::floor(sampleTime));

    rtInterface_.txRouting().read([&](const TxRouting::Route& route) {
        route.buffer->write(position, frameCount, inputData, channelCount, route.deviceChannelStart);
    });
}

} // namespace AES67
