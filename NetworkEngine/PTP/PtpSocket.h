/// @file PtpSocket.h
/// @brief A UDP socket for PTP messages, with kernel receive timestamps.

#pragma once

#include "../Dscp.h"
#include <cstddef>
#include <cstdint>
#include <string>

namespace AES67 {
namespace Ptp {

/// One PTP port's socket: the event port (319: Sync, Delay_Req) or the
/// general port (320: Follow_Up, Delay_Resp, Announce). Receive times come
/// from the kernel in host ticks (SO_TIMESTAMP_MONOTONIC): threads in the
/// Core Audio driver host can run tens of milliseconds late, so a userspace
/// time would be useless (Docs/Spikes/S1-PTP-Sandbox.md).
class Socket {
public:
    struct Options {
        uint16_t port{0};             // 0: send only (unbound)
        std::string bindAddress;      // "" = any address
        std::string group;            // multicast group to join, "" for none
        unsigned interfaceIndex{0};   // 0 lets the routing table choose
        uint8_t ttl{1};
        uint8_t dscp{kDscpPtp};
        // Send and receive on interfaceIndex only (IP_BOUND_IF), so unicast
        // to a master or a slave cannot leave by another route on a
        // multi-homed Mac. macOS only: ignored where IP_BOUND_IF does not exist
        bool boundToInterface{false};
        // Join the group on this interface, 0 for interfaceIndex. Sending
        // still goes by interfaceIndex
        unsigned groupInterfaceIndex{0};
        // Ask the kernel which address each packet was sent to (destination())
        bool receiveDestination{false};
    };

    Socket() = default;
    ~Socket();
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    /// @param failure If not null, set on failure to the step that failed and its
    /// strerror, e.g. "bind port 319: Address already in use".
    bool open(const Options& options, std::string* failure = nullptr);
    void close();
    bool isOpen() const { return fd_ >= 0; }

    /// Leave Options::group on the open socket, or join it again. Does nothing
    /// and succeeds if that is already so, or if there is no group.
    ///
    /// The kernel reports a group to the network when the first socket on this
    /// Mac joins it on an interface and when the last one leaves it. Wait about
    /// a second between the two: with IGMPv3 the kernel sends the leave from
    /// another thread, and a join that gets in first cancels it, so that
    /// nothing is sent at all.
    /// @param failure As for open().
    /// @return false if the socket is still in the group (leave) or still out of it (join).
    bool leaveGroup(std::string* failure = nullptr);
    bool joinGroup(std::string* failure = nullptr);
    /// Whether the last open(), leaveGroup() or joinGroup() left it in the group
    bool inGroup() const { return inGroup_; }
    int fd() const { return fd_; }

    /// Why the last open() could not set the DSCP mark (strerror), or empty.
    /// The socket still opens: it sends unmarked.
    const std::string& markFailure() const { return markFailure_; }

    /// Why the last open() got no kernel receive times (strerror), or empty.
    /// The socket still opens: receive() then gives hostTicks 0.
    const std::string& timestampFailure() const { return timestampFailure_; }

    /// The other options the last open() could not set but went on without,
    /// e.g. "IP_MULTICAST_TTL: Invalid argument", or empty.
    const std::string& optionFailures() const { return optionFailures_; }

    /// Non-blocking receive. @return bytes received, 0 if none waiting, -1 on error.
    /// @param hostTicks Kernel arrival time (mach ticks), 0 if unavailable.
    /// @param sourceAddress Sender's IPv4 address in network byte order.
    long receive(uint8_t* buffer, size_t size, uint64_t& hostTicks, uint32_t& sourceAddress);

    /// Where the packet last received was sent to, in network byte order: a
    /// group, or our own address. 0 if unknown, as without Options::receiveDestination
    uint32_t destination() const { return destination_; }

    /// @param address IPv4 address in network byte order.
    /// @return false, with errno set, if it could not be sent.
    bool sendTo(uint32_t address, uint16_t port, const uint8_t* data, size_t size);
    bool sendTo(const std::string& address, uint16_t port, const uint8_t* data, size_t size);

private:
    friend struct SocketTestAccess;  // Tests/TestPtpTimeReceiver.cpp

    /// One setsockopt() call. @return false, with errno set, if it failed.
    bool changeGroup(bool join);

    int fd_{-1};
    Options options_;  // of the last open()
    bool inGroup_{false};
    uint32_t destination_{0};
    std::string markFailure_;
    std::string timestampFailure_;
    std::string optionFailures_;
};

} // namespace Ptp
} // namespace AES67
