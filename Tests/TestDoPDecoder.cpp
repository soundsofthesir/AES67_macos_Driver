//
// TestDoPDecoder.cpp
// AES67 macOS Driver
// DSD over PCM: packing, markers and rates, for one channel. Several channels
// and a stream joined half-way are #156.
//

#include "../NetworkEngine/DoPDecoder.h"
#include <cstdint>
#include <iostream>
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

const std::vector<uint8_t> kDsd = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
// 24-bit big-endian samples: a marker, then two DSD bytes, the older first
const std::vector<uint8_t> kDop = {0x05, 0x01, 0x02, 0xFA, 0x03, 0x04, 0x05, 0x05, 0x06};
constexpr size_t kFrames = 3;

void testPacking() {
    std::cout << "DSD bytes are packed behind alternating markers, and unpacked" << std::endl;
    std::vector<uint8_t> dop(kDop.size());
    DoPDecoder::encode(kDsd.data(), kFrames, dop.data());
    CHECK(dop == kDop, "encode writes marker, first byte, second byte");
    std::vector<uint8_t> dsd(kDsd.size());
    DoPDecoder::decode(kDop.data(), kFrames, dsd.data());
    CHECK(dsd == kDsd, "decode drops the markers and keeps the order");
}

void testMarkers() {
    std::cout << "Only alternating markers are DoP" << std::endl;
    CHECK(DoPDecoder::isDoPStream(kDop.data(), kDop.size()), "0x05 then 0xFA is DoP");
    CHECK(DoPDecoder::isDoPStream(kDop.data() + 3, kDop.size() - 3), "0xFA then 0x05 is too");
    CHECK(!DoPDecoder::isDoPStream(kDop.data(), 5), "one sample and a bit is too short to tell");
    CHECK(!DoPDecoder::isDoPStream(nullptr, 6), "no data is not DoP");
    CHECK(DoPDecoder::validateDoPMarkers(kDop.data(), kFrames), "every marker is in turn");
    CHECK(!DoPDecoder::validateDoPMarkers(kDop.data(), 0), "no frames are not valid");

    std::vector<uint8_t> repeated = kDop;
    repeated[3] = 0x05;
    CHECK(!DoPDecoder::isDoPStream(repeated.data(), repeated.size()), "the same marker twice is not DoP");
    std::vector<uint8_t> lastWrong = kDop;
    lastWrong[6] = 0xFA;
    CHECK(!DoPDecoder::validateDoPMarkers(lastWrong.data(), kFrames), "a wrong marker in the last frame is found");
    const std::vector<uint8_t> pcm(9, 0x00);
    CHECK(!DoPDecoder::isDoPStream(pcm.data(), pcm.size()), "silent PCM is not DoP");
}

void testRates() {
    std::cout << "Each DSD rate has a PCM rate of a sixteenth" << std::endl;
    for (const auto& [dsd, pcm] : {std::pair<uint32_t, uint32_t>{2822400, 176400}, {5644800, 352800}, {11289600, 705600}}) {
        CHECK(DoPDecoder::getDoPSampleRate(dsd) == pcm, "DSD " << dsd << " is carried at " << pcm);
        CHECK(DoPDecoder::getDSDRate(pcm) == dsd, "and " << pcm << " carries DSD " << dsd);
    }
    CHECK(DoPDecoder::getDoPSampleRate(48000) == 0 && DoPDecoder::getDSDRate(48000) == 0, "other rates have none");
}

} // namespace

int main() {
    testPacking();
    testMarkers();
    testRates();

    std::cout << "\nDoP decoder: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
