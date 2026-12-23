/// @file RtcpReporter.h
/// @brief Sends RTCP reports for the streams, and hears the other side's.

#pragma once

#include "GroupRejoin.h"
#include "RtcpSession.h"
#include "../Dscp.h"
#include "../TroubleLog.h"
#include "../../Shared/Types.h"
#include <netinet/in.h>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>

namespace AES67 {

/// One thread of normal priority for every stream, with sockets of its own on
/// the port after each stream's RTP port. The transmit and receive threads only
/// leave their counters in atomics for it.
///
/// A multicast stream's reports, a receiver's too, go to its group and are
/// heard there: every member counts the others to know how often it may report
/// (RFC 3550 6.2). A unicast stream's go to the other side. A unicast receiver
/// is heard only if it answers to the address and port our reports come from,
/// and our own receivers answer that way: see RtcpSession::answerTo().
class RtcpReporter : public GroupRejoin::OtherSockets {
public:
    /// A stream's counters now. rtpTimestamp is what a sample at `hostTime`
    /// is stamped with, empty while that isn't known. A receive stream has
    /// only `reception`.
    struct Counters {
        uint64_t packets{0};
        uint64_t octets{0};
        std::optional<uint32_t> rtpTimestamp;
        std::optional<RtpReception> reception;
    };

    struct Stream {
        std::string name;     // for the log
        std::string address;  // where its RTP goes: for a unicast receive stream, this Mac's
        uint16_t port{0};     // of its RTP; RTCP uses the next one
        std::string networkInterface;
        uint8_t ttl{0};
        uint32_t ssrc{0};
        double rtpBytesPerSecond{0.0};
        /// Called on the reporter's thread, and in stop(). Never after stop().
        std::function<Counters(uint64_t hostTime)> counters;
        RtcpSession::Role role{RtcpSession::Role::Sender};
        in_addr source{};  // the only host to hear, or 0.0.0.0 for any
        uint8_t dscp{kDscpRtp};  // DSCP mark on the reports, 0 to 63
    };

    RtcpReporter();
    ~RtcpReporter() override;
    RtcpReporter(const RtcpReporter&) = delete;
    RtcpReporter& operator=(const RtcpReporter&) = delete;

    /// Report on a stream. If it is reported on already, carry on, with new
    /// sockets if its interface changed.
    void start(const StreamID& id, const Stream& stream);

    /// Say goodbye for a stream and forget it.
    void stop(const StreamID& id);

    std::optional<RtcpSession::Status> status(const StreamID& id) const;

    /// For GroupRejoin: takes the sockets that hear reports out of a group and
    /// back in. Reports are sent meanwhile, but none are heard.
    bool leaveGroup(unsigned interfaceIndex, in_addr group) override;
    bool joinGroup(unsigned interfaceIndex, in_addr group) override;

private:
    /// Closes itself.
    class Socket {
    public:
        Socket() = default;
        ~Socket() { reset(-1); }
        Socket(const Socket&) = delete;
        Socket& operator=(const Socket&) = delete;
        void reset(int fd);
        int fd() const { return fd_; }

    private:
        int fd_{-1};
    };

    struct Entry {
        Stream stream;
        RtcpSession session;
        unsigned interfaceIndex{0};
        Socket sending;    // none for a unicast receive stream
        Socket receiving;  // none for a unicast send stream
        bool isInGroup{false};  // the receiving socket
        TroubleLog<3> receiverLog{};  // receivers heard, receivers left, reports of loss
    };

    void run();
    bool runOnce();  // false when stopping
    bool setInGroup(unsigned interfaceIndex, in_addr group, bool isInGroup);
    static bool openSockets(Entry& entry, unsigned interfaceIndex);
    static bool isUnicastReceiver(const Entry& entry);
    static bool readSocket(Entry& entry, int fd);  // true if more may be waiting
    static bool send(Entry& entry, const std::vector<uint8_t>& packet, const std::optional<RtpReception>& reception);
    static RtcpSession::SenderState stateOf(const Entry& entry);
    static void logReceivers(Entry& entry);

    const std::string cname_;
    mutable std::mutex mutex_;
    bool stopping_{false};                               // guarded by mutex_
    std::map<StreamID, std::unique_ptr<Entry>> entries_;  // guarded by mutex_
    std::mt19937 random_{std::random_device{}()};        // guarded by mutex_
    std::thread thread_;  // last: it uses everything above
};

} // namespace AES67
