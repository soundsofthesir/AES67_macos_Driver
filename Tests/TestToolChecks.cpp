/// @file TestToolChecks.cpp
/// @brief The test tools' option checks, packet sizing and pacing (#134, #168).

#include "../Tools/TestToolChecks.h"
#include "../Driver/SDPParser.h"
#include <algorithm>
#include <iostream>
#include <numeric>
#include <string>

using namespace AES67::TestTools;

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

uint64_t framesOver(uint32_t sampleRate, uint32_t packetTimeUs, uint64_t first, uint64_t packets) {
    uint64_t total = 0;
    for (uint64_t i = first; i < first + packets; ++i) total += framesInPacket(sampleRate, packetTimeUs, i);
    return total;
}

void testPacing() {
    // 44.1 kHz at 1 ms: 44 or 45 frames a packet, 44100 a second (#134)
    uint32_t smallest = 1000;
    uint32_t largest = 0;
    for (uint64_t i = 0; i < 1000; ++i) {
        const uint32_t frames = framesInPacket(44100, 1000, i);
        smallest = std::min(smallest, frames);
        largest = std::max(largest, frames);
    }
    CHECK(smallest == 44 && largest == 45, "44.1 kHz packets hold 44 or 45 frames");
    CHECK(framesOver(44100, 1000, 0, 1000) == 44100, "44.1 kHz sends 44100 frames a second");
    CHECK(framesOver(44100, 1000, 7, 10) == 441, "any 10 packets at 44.1 kHz hold 441 frames");
    CHECK(framesOver(44100, 250, 0, 4000) == 44100, "44.1 kHz at 250 us sends 44100 frames a second");

    // Whole rates stay constant
    CHECK(framesOver(48000, 1000, 0, 1000) == 48000, "48 kHz sends 48000 frames a second");
    CHECK(framesInPacket(48000, 1000, 12345) == 48, "48 kHz packets hold 48 frames");
    CHECK(framesInPacket(96000, 250, 3) == 24, "96 kHz at 250 us holds 24 frames");

    // The pattern carries on past the index reduction
    CHECK(framesOver(44100, 1000, 999995, 10) == 441, "pacing is continuous across a million packets");
    CHECK(framesOver(44100, 1000, 5000000000ULL, 1000) == 44100, "pacing holds after billions of packets");

    CHECK(maxFramesInPacket(44100, 1000) == 45, "the largest 44.1 kHz packet is 45 frames");
    CHECK(maxFramesInPacket(48000, 1000) == 48, "the largest 48 kHz packet is 48 frames");
}

void testPacketTime() {
    // 8 ch L24 at 48 kHz fits 1 ms: 1152 bytes
    CHECK(choosePacketTimeUs(48000, 8, 3) == 1000, "8 ch L24 48 kHz keeps 1 ms");
    // 96 kHz 8 ch L24 at 1 ms is 2304 bytes, which the driver drops (#134)
    CHECK(choosePacketTimeUs(96000, 8, 3) == 250, "8 ch L24 96 kHz drops to 250 us");
    // 44.1 kHz: the 45-frame packets count, 45 x 11 x 3 = 1485 fits, 12 ch is 1620
    CHECK(choosePacketTimeUs(44100, 11, 3) == 1000, "11 ch L24 44.1 kHz fits 1 ms");
    // 250 us at 44.1 kHz alternates 11 and 12 frames, but the driver takes
    // 11.025 as exactly 11 and drops the 12-frame packets, so 125 us it is
    CHECK(choosePacketTimeUs(44100, 12, 3) == 125, "12 ch L24 44.1 kHz drops to 125 us");
    CHECK(choosePacketTimeUs(44100, 41, 3) == 125, "41 ch L24 44.1 kHz uses 125 us");
    CHECK(choosePacketTimeUs(88200, 8, 3) == 250, "8 ch L24 88.2 kHz uses 250 us");
    CHECK(choosePacketTimeUs(48000, 64, 3) == 125, "64 ch L24 48 kHz needs 125 us");
    CHECK(choosePacketTimeUs(48000, 128, 3) == 0, "128 ch L24 48 kHz fits no packet time");
    CHECK(choosePacketTimeUs(8000, 1, 2) == 1000, "8 kHz mono fits 1 ms");

    // Every standard rate, channel count and encoding: the sender refuses the
    // stream, or every packet over a full pacing period fits in 1500 bytes and
    // holds a frame count the driver's packetFrameRange() accepts (#134)
    const uint32_t rates[] = {8000, 44100, 48000, 88200, 96000, 176400, 192000};
    for (uint32_t rate : rates) {
        for (uint32_t channels = 1; channels <= 128; ++channels) {
            for (size_t bytes : {size_t{2}, size_t{3}}) {
                const uint32_t ptime = choosePacketTimeUs(rate, channels, bytes);
                if (ptime == 0) continue;
                AES67::SDPSession session;
                session.sampleRate = rate;
                session.ptime = ptime / 1000.0;
                const auto accepted = AES67::packetFrameRange(session);
                const uint64_t framesPerMillion = static_cast<uint64_t>(rate) * ptime;
                const uint64_t period = 1000000 / std::gcd(framesPerMillion, uint64_t{1000000});
                bool fits = true;
                for (uint64_t i = 0; i < period && fits; ++i) {
                    const uint32_t frames = framesInPacket(rate, ptime, i);
                    fits = frames >= accepted.first && frames <= accepted.second &&
                           frames > 0 && static_cast<size_t>(frames) * channels * bytes <= kMaxPayloadBytes;
                }
                CHECK(fits, "packets fit: " << rate << " Hz " << channels << " ch " << bytes << " B at " << ptime
                                            << " us");
            }
        }
    }
    CHECK(choosePacketTimeUs(48000, 1, 3) == 1000, "the sweep covers a stream that is sent");
}

void testTimestampStep() {
    // 8 ch L24, 48 frames: 1152 bytes, timestamp step 48
    CHECK(framesMatchTimestampStep(1152, 8, 3, 48), "8 ch read as 8 ch matches");
    CHECK(!framesMatchTimestampStep(1152, 2, 3, 48), "8 ch read as 2 ch doesn't match (#168)");
    CHECK(!framesMatchTimestampStep(1152, 16, 3, 48), "8 ch read as 16 ch doesn't match");
    CHECK(framesMatchTimestampStep(270, 2, 3, 45), "a 45-frame 44.1 kHz packet matches its step");
    CHECK(!framesMatchTimestampStep(0, 2, 3, 45), "an empty packet doesn't match");
}

void testFraming() {
    // 8 ch L24, 48 frames a packet: 1152 bytes, timestamp step 48
    const PacketFraming previous{10, 1000, 1152, false};
    const PacketFraming next{11, 1048, 1152, false};
    CHECK(checkFraming(nullptr, next, 8, 3) == FramingCheck::NotCompared, "the first packet isn't compared");
    CHECK(checkFraming(&previous, next, 8, 3) == FramingCheck::Match, "a healthy packet matches");
    CHECK(checkFraming(&previous, next, 2, 3) == FramingCheck::Mismatch, "8 ch read as 2 ch mismatches (#168)");

    const PacketFraming beforeWrap{65535, 0xFFFFFFF0u, 1152, false};
    const PacketFraming afterWrap{0, 0x20u, 1152, false};
    CHECK(checkFraming(&beforeWrap, afterWrap, 8, 3) == FramingCheck::Match,
          "sequence and timestamp wraparound match");

    const PacketFraming afterLoss{12, 1096, 1152, false};
    CHECK(checkFraming(&previous, afterLoss, 8, 3) == FramingCheck::NotCompared, "a lost packet isn't compared");
    const PacketFraming reordered{9, 952, 1152, false};
    CHECK(checkFraming(&previous, reordered, 8, 3) == FramingCheck::NotCompared,
          "a reordered packet isn't compared");

    // The driver's transmitter skipping ahead: sequence continuous, timestamp
    // on by whole packets, marker set
    const PacketFraming markedStep{11, 1000 + 10 * 48, 1152, true};
    CHECK(checkFraming(&previous, markedStep, 8, 3) == FramingCheck::NotCompared, "a marked step isn't compared");
    const PacketFraming unmarkedJump{11, 1000 + 10 * 48, 1152, false};
    CHECK(checkFraming(&previous, unmarkedJump, 8, 3) == FramingCheck::Mismatch, "an unmarked jump mismatches");

    // A single jump among healthy packets doesn't fail the run; a wrong
    // --channels mismatches every packet and does
    CHECK(!channelsLookWrong(1000, 1), "one unmarked jump doesn't make --channels wrong");
    CHECK(!channelsLookWrong(0, 0), "nothing compared says nothing");
    CHECK(channelsLookWrong(1000, 1000), "every packet mismatching makes --channels wrong");
    CHECK(!channelsLookWrong(1000, 500), "half isn't most");
}

void testOptions() {
    uint32_t value = 7;
    CHECK(parseUnsigned("5004", 1, 65535, value) && value == 5004, "a port parses");
    CHECK(!parseUnsigned("0", 1, 65535, value), "port 0 is rejected");
    CHECK(!parseUnsigned("65536", 1, 65535, value), "port 65536 is rejected, not wrapped");
    CHECK(!parseUnsigned("70000", 1, 65535, value), "port 70000 is rejected, not wrapped");
    CHECK(!parseUnsigned("-1", 0, 65535, value), "a negative number is rejected");
    CHECK(!parseUnsigned("+5", 0, 65535, value), "a sign is rejected");
    CHECK(!parseUnsigned("", 0, 65535, value), "an empty value is rejected");
    CHECK(!parseUnsigned("12abc", 0, 65535, value), "trailing characters are rejected");
    CHECK(!parseUnsigned("99999999999999999999999", 0, 65535, value), "overflow is rejected");
    CHECK(!parseUnsigned("0", kMinSampleRate, kMaxSampleRate, value), "rate 0 is rejected");
    CHECK(parseUnsigned("44100", kMinSampleRate, kMaxSampleRate, value) && value == 44100, "44100 parses");
    CHECK(!parseUnsigned("x", 0, 65535, value) && value == 44100, "a rejected value leaves the output alone");

    double number = 0.0;
    CHECK(parseNumber("1000.5", 0.0, 96000.0, number) && number == 1000.5, "a frequency parses");
    CHECK(!parseNumber("abc", 0.0, 96000.0, number), "a word is not a frequency");
    CHECK(!parseNumber("-1", 0.0, 96000.0, number), "a negative frequency is rejected");
    CHECK(!parseNumber("nan", 0.0, 96000.0, number), "NaN is rejected");
    CHECK(!parseNumber("1e9", 0.0, 96000.0, number), "an out-of-range frequency is rejected");
}

void testPayloadCheck() {
    CHECK(checkPayload(1152, 8, 3) == PayloadCheck::Ok, "48 frames of 8 ch L24 is fine");
    CHECK(checkPayload(0, 8, 3) == PayloadCheck::Empty, "an empty payload is flagged");
    CHECK(checkPayload(1152, 7, 3) == PayloadCheck::NotWholeFrames, "8 ch packets don't fit --channels 7");
    CHECK(checkPayload(2304, 8, 3) == PayloadCheck::TooLarge, "96 kHz 8 ch L24 at 1 ms is too large (#134)");
    CHECK(checkPayload(1500, 7, 2) == PayloadCheck::NotWholeFrames, "1500 bytes isn't whole 7 ch L16 frames");
    CHECK(checkPayload(1500, 1, 3) == PayloadCheck::Ok, "1500 bytes is the most accepted");
    CHECK(checkPayload(1503, 1, 3) == PayloadCheck::TooLarge, "1503 bytes is too large");
}

void testCompareChannels() {
    CHECK(channelsInRange(0, 1, 2), "channels 0 and 1 exist in a 2-channel buffer");
    CHECK(!channelsInRange(0, 2, 2), "channel 2 is past a 2-channel buffer");
    CHECK(!channelsInRange(200, 0, 128), "channel 200 is past 128 channels");
    CHECK(!channelsInRange(-1, 0, 128), "a negative channel is out of range");
    CHECK(!channelsInRange(0, 0, 0), "no channel exists in an empty buffer");
}

} // namespace

int main() {
    std::cout << "Test tool checks (#134, #168)" << std::endl;
    testPacing();
    testPacketTime();
    testOptions();
    testPayloadCheck();
    testTimestampStep();
    testFraming();
    testCompareChannels();
    std::cout << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
