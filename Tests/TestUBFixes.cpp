/// @file TestUBFixes.cpp
/// @brief Regression tests for issue #124 (undefined-behaviour and portability fixes).

#include "../Shared/PortableUtil.h"
#include "../Shared/Types.h"
#include <array>
#include <cstdint>
#include <iostream>
#include <random>
#include <set>
#include <string>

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

void testRandomByteCoversRange() {
    std::cout << "randomByte: covers 0-255 roughly uniformly" << std::endl;
    std::mt19937 eng(12345);
    std::array<int, 256> histogram{};
    for (int i = 0; i < 256 * 400; ++i) ++histogram[aes67::util::randomByte(eng)];
    for (size_t v = 0; v < histogram.size(); ++v) {
        CHECK(histogram[v] > 250 && histogram[v] < 550,
              "value " << v << " drawn " << histogram[v] << " times (expected about 400)");
    }
}

void testStreamIdGenerateIsValidV4() {
    std::cout << "StreamID::generate: valid, unique UUID v4s" << std::endl;
    std::set<std::string> seen;
    for (int i = 0; i < 4096; ++i) {
        const StreamID id = StreamID::generate();
        const std::string text = id.toString();
        CHECK(!id.isNull(), "a generated ID is never null");
        CHECK(text.size() == 36, "canonical 8-4-4-4-12 form: " << text);
        CHECK(text.size() == 36 && text[14] == '4', "version nibble is 4: " << text);
        CHECK(text.size() == 36 && std::string("89ab").find(text[19]) != std::string::npos,
              "variant nibble is 8, 9, a or b: " << text);
        CHECK(StreamID(text) == id, "toString then parse round-trips: " << text);
        seen.insert(text);
        if (checksFailed) break;
    }
    CHECK(StreamID::null().isNull() && StreamID::null() == StreamID(), "the null ID is null");
    CHECK(StreamID::null().toString() == "00000000-0000-0000-0000-000000000000", "and prints as zeros");
    CHECK(seen.size() == 4096, "4096 generated IDs should all differ, got " << seen.size());
}

} // namespace

int main() {
    testRandomByteCoversRange();
    testStreamIdGenerateIsValidV4();

    std::cout << "\nUB fixes: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}