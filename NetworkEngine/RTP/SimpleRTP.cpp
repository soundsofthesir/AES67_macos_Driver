//
// SimpleRTP.cpp
// AES67 macOS Driver - Build #8
// Minimal RTP implementation for AES67
//

#include "SimpleRTP.h"
#include "../Dscp.h"
#include "../../Driver/DebugLog.h"
#include "../Clock/HostTime.h"
#include <cstring>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace AES67 {
namespace RTP {

namespace {

/// Logs an option the socket works without. Uses errno: call it right after the failure.
void logOptionFailure(const char* what, const char* address, uint16_t port) {
    AES67_NOTICEF("RTP %s:%u: %s (%s)", address, port, what, strerror(errno));
}

bool setNonBlocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

} // namespace

//
// RTPSocket Implementation
//

RTPSocket::RTPSocket()
    : sockfd_(-1)
    , isReceiver_(false)
{
    memset(&multicastAddr_, 0, sizeof(multicastAddr_));
}

RTPSocket::~RTPSocket() {
    close();
}

bool RTPSocket::failOpen(const char* what, int error) {
    if (sockfd_ >= 0) {
        ::close(sockfd_);
        sockfd_ = -1;
    }
    openFailure_ = std::string(what) + " (" + strerror(error) + ")";
    return false;
}

bool RTPSocket::openReceiver(const char* multicastIP, uint16_t port, unsigned interfaceIndex, in_addr sender,
                             int receiveBufferBytes) {
    // Create UDP socket
    sockfd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd_ < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openReceiver: socket() failed for %s:%u (errno=%d: %s)\n",
                multicastIP, port, errno, strerror(errno));
        return failOpen("the system gave it no network socket", error);
    }

    // Allow multiple sockets to bind to same port (for multiple streams)
    // macOS/BSD requires both SO_REUSEADDR and SO_REUSEPORT for UDP port sharing
    int reuse = 1;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openReceiver: SO_REUSEADDR failed for %s:%u (errno=%d: %s)\n",
                multicastIP, port, errno, strerror(errno));
        return failOpen("the port can't be shared", error);
    }
    if (setsockopt(sockfd_, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openReceiver: SO_REUSEPORT failed for %s:%u (errno=%d: %s)\n",
                multicastIP, port, errno, strerror(errno));
        return failOpen("the port can't be shared", error);
    }

    // Bind to the port on every address. Bound to the group, this socket would
    // keep other users' apps from binding the port on every address, as most
    // receivers do. receive() drops what was not sent to the group (#107)
    struct sockaddr_in bindAddr;
    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    bindAddr.sin_port = htons(port);

    if (bind(sockfd_, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openReceiver: bind() failed on port %u (errno=%d: %s)\n",
                port, errno, strerror(errno));
        return failOpen(error == EADDRINUSE ? "another app uses the port and doesn't share it. Quit that app, or "
                                              "give the stream another port"
                                            : "the port can't be opened",
                        error);
    }

    // A unicast stream needs no join: the socket bound to INADDR_ANY above
    // already receives it (#106)
    multicastAddr_.sin_family = AF_INET;
    multicastAddr_.sin_addr.s_addr = inet_addr(multicastIP);
    multicastAddr_.sin_port = htons(port);
    sender_ = sender;
    joinedInterfaceIndex_ = interfaceIndex;
    inGroup_ = false;
    if (isMulticast() && !joinGroup()) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openReceiver: joining %s:%u on interface %u failed (errno=%d: %s)\n",
                multicastIP, port, interfaceIndex, errno, strerror(errno));
        return failOpen("the multicast group can't be joined", error);
    }

    // Set non-blocking mode
    if (!setNonBlocking(sockfd_)) {
        logOptionFailure("cannot make the receive socket non-blocking", multicastIP, port);
    }

    // Add receive timeout (100ms) to prevent indefinite blocking
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000; // 100ms
    if (setsockopt(sockfd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        // Timeout is a safeguard; non-blocking mode is primary mechanism
        logOptionFailure("cannot set SO_RCVTIMEO", multicastIP, port);
    }

    // Kernel arrival timestamps in host ticks: receive threads in the driver
    // host can be scheduled tens of milliseconds late (Docs/Spikes/S1-PTP-Sandbox.md)
    int timestampOn = 1;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &timestampOn, sizeof(timestampOn)) < 0) {
        logOptionFailure("no kernel receive times: using the time the thread wakes, which can be tens of "
                         "milliseconds late", multicastIP, port);
    }

    // Where each packet was sent: the group, or this host's own address
    int destinationOn = 1;
    if (setsockopt(sockfd_, IPPROTO_IP, IP_RECVDSTADDR, &destinationOn, sizeof(destinationOn)) < 0) {
        fprintf(stderr, "AES67 RTP openReceiver: IP_RECVDSTADDR failed for %s:%u (errno=%d: %s)\n",
                multicastIP, port, errno, strerror(errno));
    }

    if (setsockopt(sockfd_, SOL_SOCKET, SO_RCVBUF, &receiveBufferBytes, sizeof(receiveBufferBytes)) < 0) {
        logOptionFailure("cannot set SO_RCVBUF, using the default size", multicastIP, port);
    }

    isReceiver_ = true;

    return true;
}

bool RTPSocket::isMulticast() const {
    return IN_MULTICAST(ntohl(multicastAddr_.sin_addr.s_addr));
}

bool RTPSocket::joinGroup() {
    if (inGroup_) {
        return true;
    }
    inGroup_ = addMembership();
    // For one sender this can also mean that the socket is still in the group:
    // a leave fails with it too while the interface is gone (#562). Leave
    // then, or every later join fails as well
    if (!inGroup_ && sender_.s_addr != 0 && errno == EADDRNOTAVAIL && dropMembership()) {
        inGroup_ = addMembership();
    }
    if (!inGroup_ && errno == EADDRINUSE) {
        inGroup_ = true;  // already in the group
    }
    return inGroup_;
}

bool RTPSocket::addMembership() const {
    // Join on the interface by index, not address: a new address on the
    // interface (DHCP renewal, Wi-Fi roam) leaves the membership intact.
    // Index 0 means "let the routing table choose", which only the
    // address-based join supports (MCAST_JOIN_GROUP needs a real index)
    if (sender_.s_addr != 0 && joinedInterfaceIndex_ != 0) {
        // Only this sender's packets: IGMPv3 asks the network for no others
        struct group_source_req join {};
        join.gsr_interface = joinedInterfaceIndex_;
        auto* group = reinterpret_cast<struct sockaddr_in*>(&join.gsr_group);
        group->sin_family = AF_INET;
        group->sin_len = sizeof(struct sockaddr_in);
        group->sin_addr = multicastAddr_.sin_addr;
        auto* source = reinterpret_cast<struct sockaddr_in*>(&join.gsr_source);
        source->sin_family = AF_INET;
        source->sin_len = sizeof(struct sockaddr_in);
        source->sin_addr = sender_;
        return setsockopt(sockfd_, IPPROTO_IP, MCAST_JOIN_SOURCE_GROUP, &join, sizeof(join)) == 0;
    } else if (sender_.s_addr != 0) {
        struct ip_mreq_source mreq {};
        mreq.imr_multiaddr = multicastAddr_.sin_addr;
        mreq.imr_sourceaddr = sender_;
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        return setsockopt(sockfd_, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, &mreq, sizeof(mreq)) == 0;
    } else if (joinedInterfaceIndex_ != 0) {
        struct group_req join {};
        join.gr_interface = joinedInterfaceIndex_;
        auto* group = reinterpret_cast<struct sockaddr_in*>(&join.gr_group);
        group->sin_family = AF_INET;
        group->sin_len = sizeof(struct sockaddr_in);
        group->sin_addr = multicastAddr_.sin_addr;
        return setsockopt(sockfd_, IPPROTO_IP, MCAST_JOIN_GROUP, &join, sizeof(join)) == 0;
    } else {
        struct ip_mreq mreq {};
        mreq.imr_multiaddr = multicastAddr_.sin_addr;
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        return setsockopt(sockfd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0;
    }
}

bool RTPSocket::leaveGroup() {
    lostMembership_ = false;
    if (!inGroup_) {
        return true;
    }
    inGroup_ = !dropMembership();
    // EADDRNOTAVAIL: not in the group any more, or the interface is gone. The
    // system can drop a membership without telling the socket (#562)
    if (inGroup_ && errno == EADDRNOTAVAIL) {
        inGroup_ = false;
        lostMembership_ = true;
    }
    return !inGroup_;
}

bool RTPSocket::dropMembership() const {
    // On the interface it was joined on. This also ends a join for one sender
    if (joinedInterfaceIndex_ != 0) {
        struct group_req leave {};
        leave.gr_interface = joinedInterfaceIndex_;
        auto* group = reinterpret_cast<struct sockaddr_in*>(&leave.gr_group);
        group->sin_family = AF_INET;
        group->sin_len = sizeof(struct sockaddr_in);
        group->sin_addr = multicastAddr_.sin_addr;
        return setsockopt(sockfd_, IPPROTO_IP, MCAST_LEAVE_GROUP, &leave, sizeof(leave)) == 0;
    } else {
        struct ip_mreq mreq {};
        mreq.imr_multiaddr = multicastAddr_.sin_addr;
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        return setsockopt(sockfd_, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)) == 0;
    }
}

bool RTPSocket::openTransmitter(const char* multicastIP, uint16_t port, unsigned interfaceIndex, uint8_t ttl,
                                in_addr source) {
    // Create UDP socket
    sockfd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd_ < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openTransmitter: socket() failed for %s:%u (errno=%d: %s)\n",
                multicastIP, port, errno, strerror(errno));
        return failOpen("the system gave it no network socket", error);
    }

    // Multicast and unicast sends take their TTL and interface from
    // different options (#106)
    in_addr destination{};
    const bool isMulticast = inet_pton(AF_INET, multicastIP, &destination) == 1
        && IN_MULTICAST(ntohl(destination.s_addr));
    const int unicastTTL = ttl;
    const int ttlResult = isMulticast ? setsockopt(sockfd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl))
                                      : setsockopt(sockfd_, IPPROTO_IP, IP_TTL, &unicastTTL, sizeof(unicastTTL));
    if (ttlResult < 0) {
        const int error = errno;
        fprintf(stderr, "AES67 RTP openTransmitter: setting TTL %u failed for %s:%u (errno=%d: %s)\n",
                ttl, multicastIP, port, errno, strerror(errno));
        return failOpen("the TTL can't be set", error);
    }

    // Send on the interface by index (0 lets the routing table choose), so a
    // new address on the interface does not break sending
    if (interfaceIndex != 0) {
        const int option = isMulticast ? IP_MULTICAST_IFINDEX : IP_BOUND_IF;
        if (setsockopt(sockfd_, IPPROTO_IP, option, &interfaceIndex, sizeof(interfaceIndex)) < 0) {
            const int error = errno;
            fprintf(stderr, "AES67 RTP openTransmitter: binding to interface %u failed for %s:%u (errno=%d: %s)\n",
                    interfaceIndex, multicastIP, port, errno, strerror(errno));
            return failOpen("the network interface can't be used", error);
        }
    }

    // Only for an address that was asked for: bound to it, a socket can't send
    // once the interface has another
    if (source.s_addr != 0) {
        struct sockaddr_in from {};
        from.sin_family = AF_INET;
        from.sin_addr = source;
        if (bind(sockfd_, reinterpret_cast<const struct sockaddr*>(&from), sizeof(from)) < 0) {
            return failOpen("the address to send from can't be used", errno);
        }
    }

    // Increase send buffer size
    int sndbuf = 4 * 1024 * 1024;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0) {
        logOptionFailure("cannot set SO_SNDBUF, using the default size", multicastIP, port);
    }

    // A full send buffer must not hold up the transmit thread
    if (!setNonBlocking(sockfd_)) {
        const int error = errno;
        logOptionFailure("cannot make the send socket non-blocking", multicastIP, port);
        return failOpen("the network socket can't be set up", error);
    }

    isReceiver_ = false;

    // Store destination address
    multicastAddr_.sin_family = AF_INET;
    multicastAddr_.sin_addr.s_addr = inet_addr(multicastIP);
    multicastAddr_.sin_port = htons(port);

    return true;
}

uint8_t RTPSocket::multicastTTL() const {
    if (sockfd_ < 0) {
        return 0;
    }
    uint8_t ttl = 0;
    socklen_t length = sizeof(ttl);
    if (getsockopt(sockfd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, &length) < 0) {
        return 0;
    }
    return ttl;
}

bool RTPSocket::setDscp(uint8_t dscp) {
    return sockfd_ >= 0 && AES67::setDscp(sockfd_, dscp);
}

int RTPSocket::dscp() const {
    return sockfd_ >= 0 ? dscpOf(sockfd_) : -1;
}

ssize_t RTPSocket::send(const RTPPacket& packet) {
    if (sockfd_ < 0 || isReceiver_) {
        return -1;
    }

    // Prepare header (convert to network byte order)
    RTPHeader header = packet.header;
    header.toNetworkOrder();

    // Send header + payload
    struct iovec iov[2];
    iov[0].iov_base = (void*)&header;
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = packet.payload;
    iov[1].iov_len = packet.payloadSize;

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &multicastAddr_;
    msg.msg_namelen = sizeof(multicastAddr_);
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;

    // Tries again at once, never waits: the next packet is due soon
    for (int attempt = 1;; ++attempt) {
        const ssize_t sent = sendmsg(sockfd_, &msg, 0);
        const bool canRetry = sent < 0 && (errno == EINTR || errno == EAGAIN);
        if (!canRetry || attempt == kSendAttempts) {
            return sent;
        }
    }
}

ssize_t RTPSocket::receive(RTPPacket& packet, uint8_t* buffer, size_t bufferSize, uint64_t* kernelHostTime) {
    if (sockfd_ < 0 || !isReceiver_) {
        return -1;
    }

    // Receive into buffer, with the kernel's arrival timestamp
    struct iovec iov{buffer, bufferSize};
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(uint64_t)) + CMSG_SPACE(sizeof(in_addr)) + 64];
    struct sockaddr_in from {};
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &from;
    msg.msg_namelen = sizeof(from);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t bytesReceived = recvmsg(sockfd_, &msg, 0);

    if (kernelHostTime) {
        *kernelHostTime = 0;
    }
    in_addr destination = multicastAddr_.sin_addr;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); bytesReceived >= 0 && c; c = CMSG_NXTHDR(&msg, c)) {
        if (kernelHostTime && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP_MONOTONIC) {
            uint64_t kernelTicks = 0;
            memcpy(&kernelTicks, CMSG_DATA(c), sizeof(kernelTicks));
            *kernelHostTime = hostTimeFromKernelTimestamp(kernelTicks);
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVDSTADDR) {
            memcpy(&destination, CMSG_DATA(c), sizeof(destination));
        }
    }

    // Handle receive errors and conditions
    if (bytesReceived < 0) {
        // EAGAIN/EWOULDBLOCK means no data available (not an error in non-blocking mode)
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0; // No data available, caller should retry
        }

        // Actual error occurred (connection lost, socket closed, etc.)
        // Possible errors: EBADF, ECONNREFUSED, EFAULT, EINTR, EINVAL, ENOMEM, ENOTCONN, ENOTSOCK
        return -1;
    }

    // Sent to the port, but not to this stream
    if (sender_.s_addr != 0 && from.sin_addr.s_addr != sender_.s_addr) {
        return 0;
    }
    if ((isMulticast() || onlyItsAddress()) && destination.s_addr != multicastAddr_.sin_addr.s_addr) {
        if (!isMulticast() && !IN_MULTICAST(ntohl(destination.s_addr))) {
            sentElsewhere_.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    }

    if ((msg.msg_flags & MSG_TRUNC) != 0 || !parsePacket(buffer, static_cast<size_t>(bytesReceived), packet)) {
        return kUnreadable;
    }
    packet.source = from.sin_addr;

    return bytesReceived;
}

void RTPSocket::close() {
    if (sockfd_ >= 0) {
        if (!leaveGroup()) {
            // Log but don't fail — socket is closing anyway.
            // Repeated failures here could indicate multicast membership leak on macOS.
            fprintf(stderr, "AES67 RTP: leaving the multicast group failed (errno=%d: %s)\n",
                    errno, strerror(errno));
        }
        inGroup_ = false;

        ::close(sockfd_);
        sockfd_ = -1;
    }
}

bool RTPSocket::isValid() const {
    if (sockfd_ < 0) {
        return false;
    }

    // Use getsockopt with SO_ERROR to check if socket is in error state
    int error = 0;
    socklen_t len = sizeof(error);
    if (getsockopt(sockfd_, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
        return false; // getsockopt itself failed
    }

    // If error is non-zero, socket is in error state
    return error == 0;
}

namespace {

// What decode() divides by. Encoding multiplies by the same number, so a
// received sample goes out again unchanged (#136)
constexpr float kFullScaleL16 = 32768.0f;    // 2^15
constexpr float kFullScaleL24 = 8388608.0f;  // 2^23

/// The PCM code nearest to `sample`, exact halves to the even one. Samples
/// outside the range get the lowest or highest code, NaN is silence (#60).
int32_t nearestCode(float sample, float fullScale) {
    if (std::isnan(sample)) return 0;
    // Clamped before the conversion, which is undefined for a value that
    // doesn't fit. A float holds both limits exactly.
    const float scaled = std::clamp(sample * fullScale, -fullScale, fullScale - 1.0f);
    return static_cast<int32_t>(std::lrintf(scaled));
}

} // namespace

//
// L16Codec Implementation
//

void L16Codec::encode(const float* samples, size_t numSamples, uint8_t* output) {
    for (size_t i = 0; i < numSamples; i++) {
        const int32_t pcm = nearestCode(samples[i], kFullScaleL16);

        // Store as big-endian (network byte order)
        output[i * 2 + 0] = (pcm >> 8) & 0xFF;  // MSB
        output[i * 2 + 1] = pcm & 0xFF;         // LSB
    }
}

void L16Codec::decode(const uint8_t* input, size_t numBytes, float* samples) {
    size_t numSamples = numBytes / 2;

    for (size_t i = 0; i < numSamples; i++) {
        // Read big-endian 16-bit value (assemble as unsigned to avoid
        // implementation-defined narrowing from promoted int to int16_t)
        uint16_t raw = (static_cast<uint16_t>(input[i * 2 + 0]) << 8) | input[i * 2 + 1];
        int16_t pcm = static_cast<int16_t>(raw);

        // Convert to float [-1.0, 1.0]
        samples[i] = pcm / 32768.0f;
    }
}

//
// L24Codec Implementation
//

void L24Codec::encode(const float* samples, size_t numSamples, uint8_t* output) {
    for (size_t i = 0; i < numSamples; i++) {
        const int32_t pcm = nearestCode(samples[i], kFullScaleL24);

        // Store as big-endian 24-bit (network byte order)
        output[i * 3 + 0] = (pcm >> 16) & 0xFF;  // MSB
        output[i * 3 + 1] = (pcm >> 8) & 0xFF;   // Middle byte
        output[i * 3 + 2] = pcm & 0xFF;          // LSB
    }
}

void L24Codec::decode(const uint8_t* input, size_t numBytes, float* samples) {
    size_t numSamples = numBytes / 3;

    for (size_t i = 0; i < numSamples; i++) {
        // Read big-endian 24-bit value (cast to uint32_t before shifting
        // to avoid relying on signed int promotion of uint8_t)
        uint32_t raw = (static_cast<uint32_t>(input[i * 3 + 0]) << 16) |
                       (static_cast<uint32_t>(input[i * 3 + 1]) << 8) |
                       static_cast<uint32_t>(input[i * 3 + 2]);
        int32_t pcm = static_cast<int32_t>(raw);

        // Sign extend from 24-bit to 32-bit
        if (pcm & 0x800000) {
            pcm |= 0xFF000000;
        }

        // Convert to float [-1.0, 1.0]
        samples[i] = pcm / 8388608.0f;  // 2^23
    }
}

} // namespace RTP
} // namespace AES67
