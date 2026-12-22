//
// TestPcmCodes.cpp
// AES67 macOS Driver
// L16 and L24 encoding: every code comes back unchanged after decoding, and
// samples between codes, past full scale or not numbers get the right one (#136)
//

#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "TestReport.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using namespace AES67::RTP;
using AES67::TestReport::problem;

namespace {

struct Format {
    const char* name;
    void (*encode)(const float*, size_t, uint8_t*);
    void (*decode)(const uint8_t*, size_t, float*);
    size_t bytes;     // per sample
    int32_t lowest;
    int32_t highest;
    float step;       // between two neighbouring codes
};

const Format kL16{"L16", L16Codec::encode, L16Codec::decode, 2, -32768, 32767, 1.0f / 32768.0f};
const Format kL24{"L24", L24Codec::encode, L24Codec::decode, 3, -8388608, 8388607, 1.0f / 8388608.0f};

void store(const Format& format, int32_t code, uint8_t* out) {
    const auto bits = static_cast<uint32_t>(code);
    for (size_t b = 0; b < format.bytes; ++b) {
        out[b] = static_cast<uint8_t>(bits >> (8 * (format.bytes - 1 - b)));
    }
}

int32_t load(const Format& format, const uint8_t* in) {
    int32_t value = 0;
    for (size_t b = 0; b < format.bytes; ++b) value = value * 256 + in[b];
    return value > format.highest ? value - 2 * (format.highest + 1) : value;
}

void expectCode(const Format& format, float sample, int32_t expected, const char* what) {
    uint8_t encoded[3] = {};
    format.encode(&sample, 1, encoded);
    const int32_t code = load(format, encoded);
    if (code != expected) {
        std::ostringstream description;
        description << format.name << ", " << what << ": " << sample << " became " << code << " instead of " << expected;
        problem(description.str());
    }
}

void testEveryCodeComesBack(const Format& format) {
    constexpr int32_t kBlock = 4096;  // divides the number of codes in both formats
    std::vector<uint8_t> received(kBlock * format.bytes);
    std::vector<uint8_t> sent(received.size());
    std::vector<float> samples(kBlock);
    int32_t changed = 0;
    for (int32_t first = format.lowest; first <= format.highest; first += kBlock) {
        for (int32_t i = 0; i < kBlock; ++i) {
            store(format, first + i, received.data() + static_cast<size_t>(i) * format.bytes);
        }
        format.decode(received.data(), received.size(), samples.data());
        format.encode(samples.data(), samples.size(), sent.data());
        if (sent == received) continue;
        for (int32_t i = 0; i < kBlock; ++i) {
            if (load(format, sent.data() + static_cast<size_t>(i) * format.bytes) != first + i) ++changed;
        }
    }
    if (changed != 0) {
        problem(std::string(format.name) + ": " + std::to_string(changed) + " codes changed when decoded and encoded");
    }
}

void testZeroAndTheEndsOfTheRange(const Format& format) {
    expectCode(format, 0.0f, 0, "zero");
    expectCode(format, -0.0f, 0, "negative zero");
    expectCode(format, format.step, 1, "one step up");
    expectCode(format, -format.step, -1, "one step down");
    expectCode(format, std::numeric_limits<float>::denorm_min(), 0, "the smallest float");

    expectCode(format, -1.0f, format.lowest, "-1.0");
    expectCode(format, -1.0f + format.step, format.lowest + 1, "one step above -1.0");
    expectCode(format, 1.0f - format.step, format.highest, "one step below +1.0");
    expectCode(format, std::nextafter(1.0f, 0.0f), format.highest, "the largest float below +1.0");
    expectCode(format, 1.0f, format.highest, "+1.0");
}

void testOutsideTheRange(const Format& format) {
    const float most = std::numeric_limits<float>::max();
    const float infinity = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (const float sample : {std::nextafter(1.0f, 2.0f), 2.0f, 1.0e6f, most, infinity}) {
        expectCode(format, sample, format.highest, "above the range");
        expectCode(format, -sample, format.lowest, "below the range");
    }
    expectCode(format, nan, 0, "NaN");
    expectCode(format, -nan, 0, "negative NaN");
}

// `even` + 1/2 rounds down to `even`, and `even` + 3/2 rounds up to `even` + 2.
// The float next to each half goes to the code on its own side.
void testNearestCodeAndTiesToEven(const Format& format, int32_t even) {
    const auto check = [&](float steps, int32_t expected, const char* what) {
        expectCode(format, steps * format.step, expected, what);
        expectCode(format, -steps * format.step, -expected, what);
    };
    const float afterEven = static_cast<float>(even) + 0.5f;
    check(std::nextafter(afterEven, 0.0f), even, "just under half a step after an even code");
    check(afterEven, even, "half a step after an even code");
    check(std::nextafter(afterEven, 1.0e9f), even + 1, "just over half a step after an even code");

    const float afterOdd = static_cast<float>(even) + 1.5f;
    check(std::nextafter(afterOdd, 0.0f), even + 1, "just under half a step after an odd code");
    check(afterOdd, even + 2, "half a step after an odd code");
    check(std::nextafter(afterOdd, 1.0e9f), even + 2, "just over half a step after an odd code");
}

} // namespace

int main() {
    for (const Format& format : {kL16, kL24}) {
        std::cout << format.name << std::endl;
        testEveryCodeComesBack(format);
        testZeroAndTheEndsOfTheRange(format);
        testOutsideTheRange(format);
        for (const int32_t even : {0, 2, 1000, 32000}) testNearestCodeAndTiesToEven(format, even);
    }
    testNearestCodeAndTiesToEven(kL24, 4000000);

    return AES67::TestReport::finish();
}
