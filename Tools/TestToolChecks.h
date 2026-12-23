//
// TestToolChecks.h
// Option checks, packet sizing and pacing shared by the test tools
// (AES67TestSender, AES67TestReceiver, ClockProbeClient). Header-only so the
// tools need no extra sources; Tests/TestToolChecks.cpp covers it.
//

#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "../Driver/SDPParser.h"

namespace AES67::TestTools {

/// The most audio bytes the driver's RTPReceiver accepts in one packet. It
/// drops bigger packets as malformed.
constexpr size_t kMaxPayloadBytes = AES67::kMaxReceivePayloadBytes;

/// Packet times the sender tries, longest first: AES67's 1 ms, 250 us and
/// 125 us. 333 us is left out because 48 kHz needs exactly 16 frames there,
/// which framesInPacket() would not give.
constexpr uint32_t kPacketTimesUs[] = {1000, 250, 125};

/// Sample rates the sender accepts.
constexpr uint32_t kMinSampleRate = 8000;
constexpr uint32_t kMaxSampleRate = 192000;

/// `text` as a whole decimal number in [min, max]. Rejects an empty string,
/// a sign, trailing characters and anything out of range.
inline bool parseUnsigned(const char* text, uint32_t min, uint32_t max, uint32_t& out) {
    if (!text || *text < '0' || *text > '9') return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0' || value < min || value > max) return false;
    out = static_cast<uint32_t>(value);
    return true;
}

/// `text` as a finite decimal number in [min, max], nothing after it.
inline bool parseNumber(const char* text, double min, double max, double& out) {
    if (!text || *text == '\0') return false;
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || *end != '\0' || !(value >= min && value <= max)) return false;
    out = value;
    return true;
}

/// Frames in packet `index` of a stream at `sampleRate` with `packetTimeUs`
/// packets. Where a packet time holds a fractional number of frames (1 ms at
/// 44.1 kHz is 44.1) the count alternates between the whole numbers either
/// side, so the frames sent always total sampleRate per second (nine packets
/// of 44 then one of 45 at 44.1 kHz).
/// AES67's own packet at 44.1 kHz is 48 frames, 1.088 ms: the driver takes
/// both (acceptsPacketFrames()), and this sender keeps to the exact 1 ms.
inline uint32_t framesInPacket(uint32_t sampleRate, uint32_t packetTimeUs, uint64_t index) {
    // Frames per million packets is a whole number, so the pattern repeats
    // every million packets; reducing the index keeps the products small
    const uint64_t framesPerMillion = static_cast<uint64_t>(sampleRate) * packetTimeUs;
    const uint64_t i = index % 1000000;
    return static_cast<uint32_t>(((i + 1) * framesPerMillion) / 1000000 - (i * framesPerMillion) / 1000000);
}

/// The most frames any packet of the stream holds.
inline uint32_t maxFramesInPacket(uint32_t sampleRate, uint32_t packetTimeUs) {
    const uint64_t framesPerMillion = static_cast<uint64_t>(sampleRate) * packetTimeUs;
    return static_cast<uint32_t>((framesPerMillion + 999999) / 1000000);
}

/// The frame counts the driver's RTPReceiver accepts in a packet of a
/// stream at `sampleRate` with `packetTimeUs` packets (packetFrameRange()).
inline std::pair<size_t, size_t> acceptedFrames(uint32_t sampleRate, uint32_t packetTimeUs) {
    AES67::SDPSession session;
    session.sampleRate = sampleRate;
    session.ptime = packetTimeUs / 1000.0;
    return AES67::packetFrameRange(session);
}

/// The longest packet time in kPacketTimesUs whose packets all hold at least
/// one frame, a frame count the driver accepts for that packet time, and at
/// most kMaxPayloadBytes; 0 if none does. At 44.1 kHz, 250 us packets
/// alternate 11 and 12 frames, but the driver takes 11.025 as exactly 11 and
/// would drop the 12-frame ones.
inline uint32_t choosePacketTimeUs(uint32_t sampleRate, uint32_t channels, size_t bytesPerSample) {
    for (const uint32_t packetTimeUs : kPacketTimesUs) {
        const uint64_t framesPerMillion = static_cast<uint64_t>(sampleRate) * packetTimeUs;
        if (framesPerMillion < 1000000) continue;  // under one frame
        const uint64_t fewest = framesPerMillion / 1000000;
        const uint64_t most = maxFramesInPacket(sampleRate, packetTimeUs);
        const std::pair<size_t, size_t> accepted = acceptedFrames(sampleRate, packetTimeUs);
        if (fewest < accepted.first || most > accepted.second) continue;
        if (most * channels * bytesPerSample <= kMaxPayloadBytes) return packetTimeUs;
    }
    return 0;
}

/// What the receiver makes of one packet's payload size.
enum class PayloadCheck {
    Ok,
    Empty,           // no audio at all
    NotWholeFrames,  // not a whole number of frames of the expected channels
    TooLarge,        // more than kMaxPayloadBytes: the driver would drop it
};

inline PayloadCheck checkPayload(size_t payloadBytes, uint32_t channels, size_t bytesPerSample) {
    if (payloadBytes == 0) return PayloadCheck::Empty;
    if (payloadBytes > kMaxPayloadBytes) return PayloadCheck::TooLarge;
    const size_t bytesPerFrame = static_cast<size_t>(channels) * bytesPerSample;
    if (bytesPerFrame == 0 || payloadBytes % bytesPerFrame != 0) return PayloadCheck::NotWholeFrames;
    return PayloadCheck::Ok;
}

/// Whether a packet of `payloadBytes` holds as many frames of `channels`
/// as the RTP timestamp moved on to the next packet (`timestampStep`). A
/// stream read with the wrong --channels fails this even when its packets
/// happen to be whole frames.
inline bool framesMatchTimestampStep(size_t payloadBytes, uint32_t channels, size_t bytesPerSample,
                                     uint32_t timestampStep) {
    const size_t bytesPerFrame = static_cast<size_t>(channels) * bytesPerSample;
    return bytesPerFrame > 0 && payloadBytes == static_cast<size_t>(timestampStep) * bytesPerFrame;
}

/// The receiver's record of one RTP packet, for checkFraming().
struct PacketFraming {
    uint16_t sequence = 0;
    uint32_t timestamp = 0;
    size_t payloadBytes = 0;
    bool marker = false;
};

/// What one packet says about --channels.
enum class FramingCheck {
    NotCompared,  // first packet, lost or reordered packets, or a marked timestamp step
    Match,
    Mismatch,
};

/// Compares the frames in `previous` with the timestamp step to `current`.
/// The first packet (no `previous`) can only be size-checked. A packet with
/// the marker bit set says its timestamp moved on purpose (the driver's
/// transmitter skipping ahead), so it isn't compared.
inline FramingCheck checkFraming(const PacketFraming* previous, const PacketFraming& current,
                                 uint32_t channels, size_t bytesPerSample) {
    if (!previous || current.marker ||
        current.sequence != static_cast<uint16_t>(previous->sequence + 1)) {
        return FramingCheck::NotCompared;
    }
    return framesMatchTimestampStep(previous->payloadBytes, channels, bytesPerSample,
                                    current.timestamp - previous->timestamp)
               ? FramingCheck::Match
               : FramingCheck::Mismatch;
}

/// Whether the compared packets say --channels is wrong: a wrong channel
/// count mismatches every packet, while a sender may jump its timestamp now
/// and then without the marker, so only a majority counts.
inline bool channelsLookWrong(uint64_t compared, uint64_t mismatches) {
    return compared > 0 && mismatches * 2 > compared;
}

/// Whether --compare's channels `a` and `b` exist in a buffer of `channels`.
inline bool channelsInRange(int a, int b, uint32_t channels) {
    return a >= 0 && b >= 0 && static_cast<uint32_t>(a) < channels && static_cast<uint32_t>(b) < channels;
}

} // namespace AES67::TestTools
