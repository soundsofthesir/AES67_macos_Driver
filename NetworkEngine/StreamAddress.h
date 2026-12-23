/// @file StreamAddress.h
/// @brief Which IPv4 addresses a stream can use, for the driver and aes67ctl.

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {

/// The stream address as an IPv4 address in host order, if it is a whole
/// dotted-quad address. inet_pton refuses "239.1" and "239.1.1.300", which
/// inet_addr would turn into 239.0.0.1 and INADDR_NONE (#106).
inline std::optional<uint32_t> parseStreamAddress(const std::string& text) {
    in_addr address{};
    if (inet_pton(AF_INET, text.c_str(), &address) != 1) {
        return std::nullopt;
    }
    return ntohl(address.s_addr);
}

/// Whether it is a whole address that isn't a multicast group.
inline bool isUnicastAddress(const std::string& text) {
    const auto address = parseStreamAddress(text);
    return address && !IN_MULTICAST(*address);
}

/// A unicast address a stream can use: not 0.0.0.0/8, and not the reserved
/// 240.0.0.0/4 block, which includes the broadcast address
inline bool isUnicastHostAddress(uint32_t address) {
    return (address >> 24) != 0 && !IN_MULTICAST(address) && !IN_EXPERIMENTAL(address);
}

} // namespace AES67
