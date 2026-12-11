//
// VolumeScale.cpp
// AES67 macOS Driver
// Range of the device's volume controls and the gain they apply (#172)
//

#include "VolumeScale.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace AES67 {

namespace {

using GainTable = std::array<Float32, VolumeScale::kRawSteps + 1>;

GainTable makeGainTable() {
    GainTable table{};
    for (SInt32 raw = 0; raw <= VolumeScale::kRawSteps; ++raw) {
        const Float32 decibels = VolumeScale::kMinDecibels + (VolumeScale::kMaxDecibels - VolumeScale::kMinDecibels) *
                                                                 static_cast<Float32>(raw) / VolumeScale::kRawSteps;
        table[static_cast<size_t>(raw)] = VolumeScale::GainForDecibels(decibels);
    }
    return table;
}

// Built when the driver loads, so the IO thread never initialises it
const GainTable gainTable = makeGainTable();

} // namespace

aspl::VolumeControlParameters VolumeScale::Parameters(AudioObjectPropertyScope scope) {
    aspl::VolumeControlParameters params;
    params.Scope = scope;
    params.MinRawVolume = 0;
    params.MaxRawVolume = kRawSteps;
    params.MinDecibelVolume = kMinDecibels;
    params.MaxDecibelVolume = kMaxDecibels;
    return params;
}

Float32 VolumeScale::GainForDecibels(Float32 decibels) {
    if (decibels <= kMinDecibels) {
        return 0.0f;
    }
    if (decibels >= kMaxDecibels) {
        return 1.0f;
    }
    return std::pow(10.0f, decibels / 20.0f);
}

Float32 VolumeScale::GainForRaw(SInt32 raw) noexcept {
    return gainTable[static_cast<size_t>(std::clamp<SInt32>(raw, 0, kRawSteps))];
}

void VolumeScale::Apply(Float32* samples, size_t count, Float32 gain) noexcept {
    if (gain == 1.0f) {
        return;
    }
    if (gain == 0.0f) {
        std::memset(samples, 0, count * sizeof(Float32));
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        samples[i] *= gain;
    }
}

} // namespace AES67
