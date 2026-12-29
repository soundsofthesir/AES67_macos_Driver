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

/// The clock follows PTP and the last packets confirm its time
inline constexpr const char* kLockedTo = "PTP: locked to grandmaster";
/// The clock follows PTP, but its time isn't confirmed (TimeCheck). Drivers
/// before this line logged kLockedTo then
inline constexpr const char* kUnconfirmed = "PTP: unlocked (time not confirmed)";
/// The same in holdover: the clock goes on at its last rate
inline constexpr const char* kNoSync = "PTP: unlocked (no Sync now)";
/// In a kUnconfirmed or kNoSync line, before the grandmaster
inline constexpr const char* kFollowing = ", following grandmaster ";
/// In a kLockedTo line, after the grandmaster, if that is this Mac
inline constexpr const char* kViaThisMac = " via this Mac";

/// How the report of a path delay starts while the answers count (PathDelayMonitor)
inline constexpr const char* kBeingMeasured = "being measured";

inline constexpr const char* kNoMaster = "PTP: unlocked (no master)";
inline constexpr const char* kAcquiring = "PTP: unlocked (acquiring)";
inline constexpr const char* kInterfaceNotUsable = "PTP: unlocked (interface not usable)";
inline constexpr const char* kUnlockedSince = "PTP: unlocked since";

// For searches: how each line about a lock starts, and each about none
inline constexpr const char* kLocked = "PTP: locked";
inline constexpr const char* kUnlocked = "PTP: unlocked";
/// What drivers before kUnconfirmed wrote for kUnlocked
inline constexpr const char* kNotLocked = "PTP: not locked";

/// Whether `message`, a log line without its kPrefix, starts with `words`, one of the above.
inline bool startsWith(const std::string& message, const char* words) {
    return (kPrefix + message).rfind(words, 0) == 0;
}

/// Whether `message` says that the clock follows PTP, locked or not.
inline bool saysFollowing(const std::string& message) {
    return startsWith(message, kLocked) || startsWith(message, kUnconfirmed) || startsWith(message, kNoSync);
}

/// `message` with kUnlocked for kNotLocked, so that an older driver's lines read like the new ones.
inline std::string inTodaysWords(const std::string& message) {
    if (!startsWith(message, kNotLocked)) return message;
    return (kUnlocked + (kPrefix + message).substr(std::string(kNotLocked).size())).substr(std::string(kPrefix).size());
}

} // namespace LogLines
} // namespace Ptp
} // namespace AES67
