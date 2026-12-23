/// @file StreamTrim.h
/// @brief A stream's fixed level correction, "trimDb" in streams.json (#172).

#pragma once

#include <cmath>
#include <cstddef>

namespace AES67 {

/// Range of "trimDb", in dB. 20 dB is more than the difference between
/// professional (+4 dBu) and consumer (-10 dBV) line level, about 12 dB.
constexpr double kMinTrimDb = -20.0;
constexpr double kMaxTrimDb = 20.0;

/// The factor for a trim in dB: exactly 1 for 0 dB.
inline float trimGain(double decibels) { return static_cast<float>(std::pow(10.0, decibels / 20.0)); }

/// Real-time safe. Samples stay as they are, bit for bit, at a gain of 1.
/// Nothing is clipped here.
inline void applyTrim(float* samples, size_t count, float gain) noexcept {
    if (gain == 1.0f) return;
    for (size_t i = 0; i < count; ++i) samples[i] *= gain;
}

} // namespace AES67
