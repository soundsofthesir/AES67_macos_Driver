/// @file RtcpSession.h
/// @brief One send stream's part in its RTCP session: what to report and when,
/// and which receivers report back.

#pragma once

#include "RtcpPacket.h"
#include "RtcpSchedule.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {

/// Bytes in and out, without sockets or a thread. Not thread-safe:
/// RtcpReporter calls it under its lock. Times are seconds on a steady clock.
class RtcpSession {
public:
    /// The stream at one moment.
    struct SenderState {
        uint64_t packets{0};  // sent so far
        uint64_t octets{0};   // payload bytes in them
        uint64_t ntpTimestamp{0};
        std::optional<uint32_t> rtpTimestamp;  // at ntpTimestamp; empty while it isn't known
    };

    struct Receiver {
        uint32_t ssrc{0};
        uint32_t address{0};  // IPv4, network byte order
        Rtcp::ReportBlock report;  // its latest about our stream
    };

    struct Status {
        uint64_t reportsSent{0};
        uint64_t receiversHeard{0};  // receivers that started to report on our stream
        uint64_t receiversLeft{0};   // of those, how many said goodbye or went silent
        uint64_t lossReports{0};     // reports that said packets were lost since the one before
        size_t members{1};           // all we know of, ourselves included
        std::vector<Receiver> receivers;  // reporting now
    };

    /// Members remembered. Anyone on the network can make up new ones, so
    /// there is a limit; more are ignored.
    static constexpr size_t kMaxMembers = 1024;
    /// In a larger session we leave without a BYE, and the others time us
    /// out. RFC 3550 6.3.7 allows an immediate BYE only up to here.
    static constexpr size_t kMaxMembersForBye = 50;
    /// Reporting intervals a member may be silent before it is forgotten.
    static constexpr double kTimeoutIntervals = 5.0;

    /// @param rtpBytesPerSecond the stream's rate on the wire
    /// @param random gives numbers from 0 up to 1
    RtcpSession(uint32_t ssrc, std::string cname, double rtpBytesPerSecond, double now, std::function<double()> random);

    /// When to call onTimer() next.
    double due() const { return schedule_.due(); }

    /// Call once due() is reached. @return the packet to send, if one is due.
    std::optional<std::vector<uint8_t>> onTimer(double now, const SenderState& state);

    /// A datagram from the RTCP port. @param address the sender's IPv4
    /// address, network byte order.
    void onPacket(const uint8_t* data, size_t size, uint32_t address, double now);

    /// The stream ends. @return the BYE to send, if there should be one.
    std::optional<std::vector<uint8_t>> leave(const SenderState& state) const;

    Status status() const;

private:
    struct Member {
        uint32_t address{0};
        double lastHeard{0.0};
        std::optional<double> lastSenderReport;
        std::optional<Rtcp::ReportBlock> aboutUs;
    };

    Rtcp::Report reportFor(const SenderState& state, bool isSending) const;
    Member* memberFor(uint32_t ssrc, uint32_t address, double now);  // null past kMaxMembers
    void onReport(const Rtcp::Report& report, uint32_t address, double now);
    std::map<uint32_t, Member>::iterator forget(std::map<uint32_t, Member>::iterator member);
    void forgetSilentMembers(double now);
    RtcpSchedule::Group group(double now) const;

    const uint32_t ssrc_;
    const std::string cname_;
    std::map<uint32_t, Member> members_;  // by SSRC, without ourselves
    bool isSending_{true};
    uint64_t packetsAtReports_[2]{0, 0};  // the stream's count at our last two reports, latest first
    uint64_t reportsSent_{0};
    uint64_t receiversHeard_{0};
    uint64_t receiversLeft_{0};
    uint64_t lossReports_{0};
    RtcpSchedule schedule_;
};

} // namespace AES67
