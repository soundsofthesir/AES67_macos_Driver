/// @file Dscp.h
/// @brief DSCP marks on sent packets: EF for PTP and AF41 for RTP, as AES67 recommends.

#pragma once

#include <netinet/in.h>
#include <sys/socket.h>
#include <cstdint>

namespace AES67 {

constexpr uint8_t kDscpPtp = 46;  // EF
constexpr uint8_t kDscpRtp = 34;  // AF41
constexpr uint8_t kDscpMax = 63;  // 6 bits

/// Marks the socket's IPv4 packets with `dscp`. It goes in the top 6 bits
/// of the TOS byte. @return false if `dscp` is over 63 or the kernel refuses
/// (errno says why).
inline bool setDscp(int fd, uint8_t dscp) {
    if (dscp > kDscpMax) {
        return false;
    }
    const int tos = dscp << 2;
    return ::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) == 0;
}

/// The DSCP the kernel puts on the socket's packets, or -1 if it can't be read.
inline int dscpOf(int fd) {
    int tos = 0;
    socklen_t length = sizeof(tos);
    if (::getsockopt(fd, IPPROTO_IP, IP_TOS, &tos, &length) < 0) {
        return -1;
    }
    return (tos & 0xFF) >> 2;
}

} // namespace AES67
