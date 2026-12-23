//
// VolumeScale.h
// AES67 macOS Driver
// Range of the device's volume controls and the gain they apply (#172)
//

#pragma once

#include <aspl/MuteControl.hpp>
#include <aspl/VolumeControl.hpp>
#include <memory>

namespace AES67 {

//
// The device's volume controls are libASPL VolumeControls with this range.
// AES67IOHandler applies their gain (LevelRamp) rather than
// VolumeControl::ApplyProcessing, which multiplies by the slider (scalar)
// value and clamps every sample to [-1, 1], even at full volume. Here:
//   - at 0 dB (the default) samples pass through untouched, bit for bit;
//   - otherwise they are scaled by the linear gain of the dB value, never
//     clipped (the encoders saturate on their own);
//   - the bottom of the range is silence.
//
struct VolumeScale {
    // -96 dB to 0 dB in 0.5 dB steps: raw value r is kMinDecibels + r / 2 dB
    static constexpr Float32 kMinDecibels = -96.0f;
    static constexpr Float32 kMaxDecibels = 0.0f;
    static constexpr SInt32 kRawSteps = 192;

    static aspl::VolumeControlParameters Parameters(AudioObjectPropertyScope scope);

    // Linear gain of a dB value: 0 at the bottom of the range, 1 at the top
    static Float32 GainForDecibels(Float32 decibels);

    // RT-SAFE: a table lookup (raw values outside the range are clamped)
    static Float32 GainForRaw(SInt32 raw) noexcept;
};

// One direction's volume and mute controls. Without them the gain is 1.
struct LevelControls {
    std::shared_ptr<aspl::VolumeControl> volume;
    std::shared_ptr<aspl::MuteControl> mute;

    // RT-SAFE: two atomic loads and a table lookup
    Float32 gain() const;
};

} // namespace AES67
