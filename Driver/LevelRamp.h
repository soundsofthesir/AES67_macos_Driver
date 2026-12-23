//
// LevelRamp.h
// AES67 macOS Driver
// Moves the volume to a new value without a click (#596)
//

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace AES67 {

// RT-SAFE: no allocation, no locks. A gain of 1 leaves the samples untouched,
// bit for bit, and nothing is ever clipped.
inline void applyGain(float* samples, size_t count, float gain) noexcept {
    if (gain == 1.0f) {
        return;
    }
    if (gain == 0.0f) {
        std::memset(samples, 0, count * sizeof(float));
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        samples[i] *= gain;
    }
}

//
// Applies a gain to audio that comes in blocks. When the gain changes, it
// moves there in a straight line over a few milliseconds, across as many
// blocks as that takes. A change during a ramp starts a new ramp from the
// gain reached so far. The result doesn't depend on the size of the blocks.
//
// Each block has the position of its first frame. A block that doesn't follow
// on from the last one starts at its gain at once: there is no earlier audio
// to join up with, and the last gain can be from long ago. One frame off still
// follows on, because sample times that aren't whole can round either way.
//
// One LevelRamp is for one run of audio, and for one thread at a time.
//
class LevelRamp {
public:
    static constexpr double kSeconds = 0.005;

    // `samples` holds frameCount interleaved frames. A ramp that starts here
    // is rampFrames long.
    // RT-SAFE: no allocation, no locks
    void apply(float* samples, uint32_t frameCount, uint32_t channelCount, int64_t position, float gain,
               uint32_t rampFrames) noexcept {
        if (position + 1 < nextPosition_ || position - 1 > nextPosition_) {
            to_ = gain;
            framesLeft_ = 0;
        } else if (gain != to_) {
            from_ = current();
            to_ = gain;
            length_ = framesLeft_ = std::max(rampFrames, 1u);
        }
        nextPosition_ = position + frameCount;

        const uint32_t ramped = std::min(frameCount, framesLeft_);
        for (uint32_t frame = 0; frame < ramped; ++frame) {
            --framesLeft_;
            const float now = current();
            for (uint32_t channel = 0; channel < channelCount; ++channel) {
                *samples++ *= now;
            }
        }
        applyGain(samples, static_cast<size_t>(frameCount - ramped) * channelCount, to_);
    }

private:
    // Exactly to_ when no frames are left
    float current() const noexcept {
        if (framesLeft_ == 0) {
            return to_;
        }
        return to_ + (from_ - to_) * (static_cast<float>(framesLeft_) / static_cast<float>(length_));
    }

    int64_t nextPosition_{INT64_MIN};
    float from_{1.0f};
    float to_{1.0f};
    uint32_t length_{1};
    uint32_t framesLeft_{0};
};

} // namespace AES67
