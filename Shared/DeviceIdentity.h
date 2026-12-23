//
// DeviceIdentity.h
// AES67 macOS Driver
// The Core Audio device's name and UID, and how to recognise the UID.
//

#pragma once

#include <string>

namespace AES67 {

inline constexpr const char* kDefaultDeviceName = "AES67 Device";

/// Apps remember a device by its UID: this one must never change.
/// ManagerApp/Models/CoreAudioDriverSource.swift has a copy.
inline constexpr const char* kDefaultDeviceUID = "com.aes67.driver.device";

/// The UID of a device with this name in streams.json (empty: none set).
inline std::string deviceUIDFor(const std::string& configuredName) {
    return configuredName.empty() ? kDefaultDeviceUID : std::string(kDefaultDeviceUID) + "." + configuredName;
}

/// Whether `uid` is this driver's device, whatever its name.
inline bool isDriverDeviceUID(const std::string& uid) {
    return uid == kDefaultDeviceUID || uid.rfind(std::string(kDefaultDeviceUID) + ".", 0) == 0;
}

} // namespace AES67
