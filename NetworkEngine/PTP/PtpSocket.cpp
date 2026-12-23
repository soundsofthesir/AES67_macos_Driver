/// @file PtpSocket.cpp

#include "PtpSocket.h"
#include "../Clock/HostTime.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <string>

namespace AES67 {
namespace Ptp {

Socket::~Socket() { close(); }

void Socket::close() {
    if (fd_ >= 0) {
        ::close(fd_);  // also leaves any multicast group
        fd_ = -1;
    }
    inGroup_ = false;
}

bool Socket::changeGroup(bool join) {
    // By interface index when one is given, so a new address on the
    // interface leaves the membership intact; index 0 needs the
    // address-based calls (MCAST_JOIN_GROUP requires a real index)
    const unsigned index = options_.groupInterfaceIndex != 0 ? options_.groupInterfaceIndex : options_.interfaceIndex;
    if (index != 0) {
        group_req request{};
        request.gr_interface = index;
        auto* group = reinterpret_cast<sockaddr_in*>(&request.gr_group);
        group->sin_family = AF_INET;
        group->sin_len = sizeof(sockaddr_in);
        group->sin_addr.s_addr = ::inet_addr(options_.group.c_str());
        return ::setsockopt(fd_, IPPROTO_IP, join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &request,
                            sizeof(request)) == 0;
    }
    ip_mreq membership{};
    membership.imr_multiaddr.s_addr = ::inet_addr(options_.group.c_str());
    membership.imr_interface.s_addr = htonl(INADDR_ANY);
    return ::setsockopt(fd_, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &membership,
                        sizeof(membership)) == 0;
}

bool Socket::leaveGroup(std::string* failure) {
    // EADDRNOTAVAIL: not in the group on that interface, or the interface is gone
    if (!inGroup_ || changeGroup(false) || errno == EADDRNOTAVAIL) {
        inGroup_ = false;
        return true;
    }
    const int error = errno;
    if (failure) *failure = "leave multicast group " + options_.group + ": " + std::strerror(error);
    return false;
}

bool Socket::joinGroup(std::string* failure) {
    if (inGroup_ || options_.group.empty()) {
        return true;
    }
    // EADDRINUSE: already in the group
    if (changeGroup(true) || errno == EADDRINUSE) {
        inGroup_ = true;
        return true;
    }
    const int error = errno;
    if (failure) *failure = "join multicast group " + options_.group + ": " + std::strerror(error);
    return false;
}

bool Socket::open(const Options& options, std::string* failure) {
    close();
    options_ = options;
    markFailure_.clear();
    timestampFailure_.clear();
    optionFailures_.clear();
    // Names the step that failed and its errno; captured before close() can change errno
    const auto fail = [&](const std::string& step) {
        if (failure) *failure = step + ": " + std::strerror(errno);
        close();
        return false;
    };
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        return fail("socket");
    }
    if (!setDscp(fd_, options.dscp)) {
        markFailure_ = options.dscp > kDscpMax ? "over 63" : std::strerror(errno);
    }
    // The socket is still usable without these: note the failure and go on
    const auto trySet = [&](int level, int option, const char* name, const auto& value) {
        if (::setsockopt(fd_, level, option, &value, sizeof(value)) == 0) return;
        const int error = errno;
        if (!optionFailures_.empty()) optionFailures_ += ", ";
        optionFailures_ += std::string(name) + ": " + std::strerror(error);
    };
    const int on = 1;
    const unsigned char loop = 1;
    trySet(SOL_SOCKET, SO_REUSEADDR, "SO_REUSEADDR", on);
    trySet(SOL_SOCKET, SO_REUSEPORT, "SO_REUSEPORT", on);
    trySet(IPPROTO_IP, IP_MULTICAST_TTL, "IP_MULTICAST_TTL", options.ttl);
    trySet(IPPROTO_IP, IP_MULTICAST_LOOP, "IP_MULTICAST_LOOP", loop);
    if (options.receiveDestination) trySet(IPPROTO_IP, IP_RECVDSTADDR, "IP_RECVDSTADDR", on);
    if (::setsockopt(fd_, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &on, sizeof(on)) < 0) {
        timestampFailure_ = std::strerror(errno);
    }
    if (options.interfaceIndex != 0 &&
        ::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IFINDEX, &options.interfaceIndex, sizeof(options.interfaceIndex)) < 0) {
        return fail("set multicast interface");
    }
#ifdef IP_BOUND_IF
    if (options.boundToInterface && options.interfaceIndex != 0 &&
        ::setsockopt(fd_, IPPROTO_IP, IP_BOUND_IF, &options.interfaceIndex, sizeof(options.interfaceIndex)) < 0) {
        return fail("bind to interface");
    }
#endif

    if (options.port != 0) {
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(options.port);
        local.sin_addr.s_addr = options.bindAddress.empty() ? htonl(INADDR_ANY) : ::inet_addr(options.bindAddress.c_str());
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0) {
            return fail("bind port " + std::to_string(options.port));
        }
    }

    if (!joinGroup(failure)) {
        close();
        return false;
    }

    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
        return fail("set non-blocking");
    }
    return true;
}

long Socket::receive(uint8_t* buffer, size_t size, uint64_t& hostTicks, uint32_t& sourceAddress) {
    hostTicks = 0;
    sourceAddress = 0;
    destination_ = 0;
    if (fd_ < 0) {
        return -1;
    }
    sockaddr_in source{};
    iovec iov{buffer, size};
    char control[CMSG_SPACE(sizeof(uint64_t)) + 64];
    msghdr message{};
    message.msg_name = &source;
    message.msg_namelen = sizeof(source);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    const ssize_t received = ::recvmsg(fd_, &message, 0);
    if (received < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
    for (cmsghdr* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP_MONOTONIC) {
            uint64_t kernelTicks = 0;
            std::memcpy(&kernelTicks, CMSG_DATA(c), sizeof(kernelTicks));
            hostTicks = hostTimeFromKernelTimestamp(kernelTicks);
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVDSTADDR) {
            std::memcpy(&destination_, CMSG_DATA(c), sizeof(destination_));
        }
    }
    sourceAddress = source.sin_addr.s_addr;
    return static_cast<long>(received);
}

bool Socket::sendTo(uint32_t address, uint16_t port, const uint8_t* data, size_t size) {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(port);
    destination.sin_addr.s_addr = address;
    return ::sendto(fd_, data, size, 0, reinterpret_cast<sockaddr*>(&destination), sizeof(destination)) ==
           static_cast<ssize_t>(size);
}

bool Socket::sendTo(const std::string& address, uint16_t port, const uint8_t* data, size_t size) {
    return sendTo(::inet_addr(address.c_str()), port, data, size);
}

} // namespace Ptp
} // namespace AES67
