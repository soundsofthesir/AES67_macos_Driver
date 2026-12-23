//
// TestLevelRamp.cpp
// AES67 macOS Driver
// A new volume is reached in a ramp, whatever the blocks are (#596)
//

#include "../Driver/LevelRamp.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

using AES67::LevelRamp;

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

constexpr uint32_t kChannels = 2;
constexpr uint32_t kRamp = 240;  // 5 ms at 48 kHz

using Samples = std::vector<float>;
using Gains = std::map<int64_t, float>;  // the gain set from each position on

// Some of it is beyond full scale, and none of it is 0
Samples signal(uint32_t frames) {
    Samples samples(static_cast<size_t>(frames) * kChannels);
    for (size_t i = 0; i < samples.size(); ++i) {
        samples[i] = (i % 2 == 0 ? 1.5f : -0.7f) + static_cast<float>(i % 97) / 1000.0f;
    }
    return samples;
}

Samples ones(uint32_t frames) {
    return Samples(static_cast<size_t>(frames) * kChannels, 1.0f);
}

// Plays the samples from `start` in blocks of the given sizes, in turn. A new
// gain takes effect at the first block that starts at its position or later.
Samples play(LevelRamp& ramp, Samples samples, const Gains& gains, const std::vector<uint32_t>& blocks,
             int64_t start = 0, uint32_t rampFrames = kRamp) {
    const auto frames = static_cast<uint32_t>(samples.size() / kChannels);
    size_t next = 0;
    for (uint32_t done = 0; done < frames;) {
        const uint32_t block = std::min(blocks[next++ % blocks.size()], frames - done);
        const int64_t position = start + done;
        const float gain = std::prev(gains.upper_bound(position))->second;
        ramp.apply(&samples[static_cast<size_t>(done) * kChannels], block, kChannels, position, gain, rampFrames);
        done += block;
    }
    return samples;
}

float largestStep(const Samples& samples) {
    float largest = 0.0f;
    for (size_t i = kChannels; i < samples.size(); ++i) {
        largest = std::max(largest, std::abs(samples[i] - samples[i - kChannels]));
    }
    return largest;
}

void testSteadyGain() {
    std::cout << "A steady gain changes nothing but the level" << std::endl;
    const Samples in = signal(5000);
    LevelRamp full;
    CHECK(play(full, in, {{0, 1.0f}}, {512, 16, 4096}) == in, "0 dB should leave every bit as it is");

    LevelRamp half;
    Samples scaled = in;
    for (float& sample : scaled) {
        sample *= 0.3f;
    }
    CHECK(play(half, in, {{0, 0.3f}}, {512, 16, 4096}) == scaled, "each sample should be multiplied by the gain");

    LevelRamp muted;
    CHECK(play(muted, in, {{0, 0.0f}}, {512}) == Samples(in.size(), 0.0f), "a gain of 0 should be silence");
}

void testChangeRamps() {
    std::cout << "A change is a straight line of the ramp's length" << std::endl;
    constexpr uint32_t kChange = 4096;
    const std::vector<std::pair<float, float>> changes{{1.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 0.7f}, {0.2f, 0.9f}};
    for (const auto& [from, to] : changes) {
        // 44.1, 48, 88.2, 96, 176.4 and 192 kHz
        for (const uint32_t length : {221u, 240u, 441u, 480u, 882u, 960u}) {
            LevelRamp ramp;
            const Samples out = play(ramp, ones(3 * kChange), {{0, from}, {kChange, to}}, {kChange}, 0, length);
            bool right = true;
            for (uint32_t frame = 0; frame < 3 * kChange; ++frame) {
                float expected = frame < kChange ? from : to;
                float tolerance = 0.0f;
                if (frame >= kChange && frame < kChange + length - 1) {
                    const auto done = static_cast<float>(frame - kChange + 1);
                    expected = from + (to - from) * done / static_cast<float>(length);
                    tolerance = 1e-6f;
                }
                for (uint32_t channel = 0; channel < kChannels; ++channel) {
                    right = right && std::abs(out[frame * kChannels + channel] - expected) <= tolerance;
                }
            }
            CHECK(right, "from " << from << " to " << to << " in " << length << " frames");
        }
    }
}

void testBlockSizes() {
    std::cout << "The blocks make no difference" << std::endl;
    // The second change comes 64 frames into the first ramp
    const Gains gains{{0, 1.0f}, {8192, 0.0f}, {8256, 0.5f}, {12288, 1.0f}};
    const Samples in = signal(20480);
    LevelRamp reference;
    const Samples expected = play(reference, in, gains, {16});
    LevelRamp overOnes;
    CHECK(largestStep(play(overOnes, ones(20480), gains, {16})) <= 1.0f / kRamp + 1e-6f,
          "no step should be larger than a ramp from 0 to 1 makes");
    for (const auto& blocks : std::vector<std::vector<uint32_t>>{{32}, {64}, {64, 16, 48}}) {
        LevelRamp ramp;
        CHECK(play(ramp, in, gains, blocks) == expected, "blocks of " << blocks[0] << " should give the same samples");
    }

    const Gains one{{0, 1.0f}, {8192, 0.25f}};
    LevelRamp small;
    const Samples expectedOne = play(small, in, one, {16});
    for (const uint32_t block : {32u, 128u, 256u, 512u, 1024u, 2048u, 4096u}) {
        LevelRamp ramp;
        CHECK(play(ramp, in, one, {block}) == expectedOne, "blocks of " << block << " should give the same samples");
    }
}

void testChangeDuringRamp() {
    std::cout << "A change during a ramp goes on from the gain reached" << std::endl;
    LevelRamp ramp;
    // Muted at 256, unmuted again 64 frames later
    const Samples out = play(ramp, ones(1024), {{0, 1.0f}, {256, 0.0f}, {320, 1.0f}}, {64});
    const float reached = out[319 * kChannels];
    CHECK(std::abs(reached - (1.0f - 64.0f / kRamp)) < 1e-6f, "64 frames of the first ramp (got " << reached << ")");
    CHECK(largestStep(out) <= 1.0f / kRamp + 1e-6f, "there should be no jump");
    CHECK(*std::min_element(out.begin(), out.end()) == reached, "the level should turn back at once");
    CHECK(out[(320 + kRamp - 2) * kChannels] < 1.0f && out[(320 + kRamp - 1) * kChannels] == 1.0f,
          "the second ramp should have its full length");
}

void testNewAudioStartsAtItsGain() {
    std::cout << "Audio that doesn't follow on starts at its gain" << std::endl;
    const Samples in = ones(256);
    const Samples silence(in.size(), 0.0f);
    LevelRamp ramp;
    CHECK(play(ramp, in, {{0, 0.0f}}, {64}) == silence, "the first block should not ramp from full level");
    CHECK(play(ramp, in, {{0, 1.0f}}, {64}, 1 << 20) == in, "a start further on should not ramp");
    CHECK(play(ramp, in, {{0, 0.0f}}, {64}, 0) == silence, "nor one further back");

    // Stopped in the middle of a ramp
    LevelRamp stopped;
    play(stopped, in, {{0, 1.0f}, {192, 0.0f}}, {64});
    CHECK(play(stopped, in, {{0, 0.0f}}, {64}, 1 << 20) == silence, "a ramp should not go on after a stop");
}

void testOneFrameOffFollowsOn() {
    std::cout << "A block that is one frame off still follows on" << std::endl;
    for (const int64_t off : {-1, 1}) {
        LevelRamp ramp;
        play(ramp, ones(256), {{0, 1.0f}}, {64});
        const Samples first = play(ramp, ones(64), {{0, 0.0f}}, {64}, 256 + off);
        CHECK(first[0] > 0.9f && first[0] < 1.0f, "a change should ramp, " << off << " off (got " << first[0] << ")");
        // Off by one again, in the middle of the ramp
        const Samples second = play(ramp, ones(64), {{0, 0.0f}}, {64}, 320);
        CHECK(std::abs(first.back() - second[0] - 1.0f / kRamp) < 1e-6f, "the ramp should go on, " << off << " off");
    }
    for (const int64_t off : {-2, 2}) {
        LevelRamp ramp;
        play(ramp, ones(256), {{0, 1.0f}}, {64});
        CHECK(play(ramp, ones(64), {{0, 0.0f}}, {64}, 256 + off) == Samples(64 * kChannels, 0.0f),
              "a jump of " << off << " should take the new gain at once");
    }
}

void testRampsAreSeparate() {
    std::cout << "Two apps each have their own ramp" << std::endl;
    LevelRamp first;
    LevelRamp second;
    play(first, ones(256), {{0, 1.0f}}, {64});
    // Muted from 256 on. The second app starts there.
    const Samples out = play(first, ones(256), {{0, 0.0f}}, {64}, 256);
    CHECK(out[0] > 0.9f && out.back() == 0.0f, "the app that was running should ramp");
    CHECK(play(second, ones(256), {{0, 0.0f}}, {64}, 256) == Samples(out.size(), 0.0f),
          "the app that starts should not");
}

} // namespace

int main() {
    std::cout << "=== Level ramp tests (#596) ===" << std::endl;
    testSteadyGain();
    testChangeRamps();
    testBlockSizes();
    testChangeDuringRamp();
    testNewAudioStartsAtItsGain();
    testOneFrameOffFollowsOn();
    testRampsAreSeparate();

    std::cout << checksPassed << " checks passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
