/// @file PtpLogLines.h
/// @brief The first words of the PTP log lines that aes67ctl looks for (#641).

#pragma once

#include <string>

namespace AES67 {
namespace Ptp {

/// The driver writes these and aes67ctl finds the state of PTP by them, so
/// both use the same constants. aes67ctl also reads the log of the driver
/// that is installed, which can be another version: new words here leave it
/// without the lock of an older driver.
namespace LogLines {

inline constexpr const char* kPrefix = "PTP: ";

// When the driver starts: one of the two
inline constexpr const char* kOff = "PTP: off";
inline constexpr const char* kServoWindow = "PTP: servo window";

inline constexpr const char* kCannotStart = "PTP: cannot start on";

inline constexpr const char* kLockedTo = "PTP: locked to grandmaster";
/// In a kLockedTo line, after the grandmaster, if that is this Mac
inline constexpr const char* kViaThisMac = " via this Mac";

inline constexpr const char* kNoMaster = "PTP: not locked (no master)";
inline constexpr const char* kAcquiring = "PTP: not locked (acquiring)";
inline constexpr const char* kInterfaceNotUsable = "PTP: not locked (interface not usable)";
inline constexpr const char* kNotLockedSince = "PTP: not locked since";

// For searches: how each line about a lock starts, and each about none
inline constexpr const char* kLocked = "PTP: locked";
inline constexpr const char* kNotLocked = "PTP: not locked";

/// Whether `message`, a log line without its kPrefix, starts with `words`, one of the above.
inline bool startsWith(const std::string& message, const char* words) {
    return (kPrefix + message).rfind(words, 0) == 0;
}

} // namespace LogLines
} // namespace Ptp
} // namespace AES67
