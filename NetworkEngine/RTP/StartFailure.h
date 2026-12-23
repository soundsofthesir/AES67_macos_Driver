/// @file StartFailure.h
/// @brief Why a stream didn't start, in words for the user (#27).

#pragma once

#include "../../Shared/Types.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cstddef>
#include <string>

namespace AES67 {

/// Texts for RTPReceiver::startFailure() and RTPTransmitter::startFailure().
/// The log has the same ones.
namespace StartFailure {

/// Device channels as aes67ctl shows them, counted from 1: "channels 1-2".
inline std::string channelText(std::size_t first, std::size_t count) {
    return count == 1 ? "channel " + std::to_string(first + 1)
                      : "channels " + std::to_string(first + 1) + "-" + std::to_string(first + count);
}

inline std::string noAddress() { return "The stream has no address or no port. Set both in streams.json"; }

inline std::string badChannelCount(std::size_t channels) {
    return "The stream has " + std::to_string(channels) + " channels, but can have only 1 to " +
           std::to_string(DeviceConfig::kMaxChannels);
}

/// @param setting The stream's interface setting: a name or an IPv4 address.
inline std::string noInterface(const std::string& setting) {
    in_addr address{};
    const std::string missing = inet_pton(AF_INET, setting.c_str(), &address) == 1
                                    ? "No network interface has the address " + setting
                                    : "There is no network interface \"" + setting + "\"";
    return missing + " now. Connect it, or choose another one for the stream";
}

/// @param side "input" or "output"
inline std::string noRoute(const char* side, std::size_t first, std::size_t count) {
    return std::string("The device can't connect the stream to its ") + side + " " + channelText(first, count);
}

} // namespace StartFailure
} // namespace AES67
