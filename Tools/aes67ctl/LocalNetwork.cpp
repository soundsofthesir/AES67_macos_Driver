/// @file LocalNetwork.cpp
/// @brief LocalNetworkCheck: asks macOS by a send that never leaves the Mac.

#include "LocalNetwork.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>

namespace AES67 {
namespace Ctl {

namespace {

constexpr const char* kSapGroup = "239.255.255.255";
constexpr uint16_t kDiscardPort = 9;

int sendOnce(int fd, const std::string& interfaceAddress) {
    in_addr interface{};
    if (::inet_pton(AF_INET, interfaceAddress.c_str(), &interface) != 1) return EINVAL;
    const unsigned char none = 0;
    if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &interface, sizeof(interface)) < 0 ||
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &none, sizeof(none)) < 0 ||
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &none, sizeof(none)) < 0) {
        return errno;
    }
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(kDiscardPort);
    ::inet_pton(AF_INET, kSapGroup, &to.sin_addr);
    return ::sendto(fd, "", 0, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) < 0 ? errno : 0;
}

}  // namespace

int trySend(const std::string& interfaceAddress) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return errno;
    const int error = sendOnce(fd, interfaceAddress);
    ::close(fd);
    return error;
}

bool LocalNetworkCheck::isDenied(Clock::time_point now) {
    if (send_() != EHOSTUNREACH) {
        refusedSince_.reset();
        return false;
    }
    if (!refusedSince_) refusedSince_ = now;
    return now - *refusedSince_ >= kRefusedFor;
}

}  // namespace Ctl
}  // namespace AES67
