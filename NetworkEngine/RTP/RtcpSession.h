/// @file RtcpSession.h
/// @brief One stream's part in its RTCP session: what to report and when, and
/// what the other side reports.

#pragma once

#include "RtcpPacket.h"
#include "RtcpSchedule.h"
#include "RtpReception.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AES67 {

/// Bytes in and out, without sockets or a thread. Not thread-safe:
/// RtcpReporter calls it under its lock. Times are seconds on a steady clock.
///
/// Whatever arrives only changes counts and the timing of our reports. Nothing
/// here starts, stops or moves a stream.
class RtcpSession {
public:
    enum class Role { Sender, Receiver };

    /// The stream at one moment. A send stream has the first four, a receive
    /// stream the last.
    struct SenderState {
        uint64_t packets{0};  // sent so far
        uint64_t octets{0};   // payload bytes in them
        uint64_t ntpTimestamp{0};
        std::optional<uint32_t> rtpTimestamp;  // at ntpTimestamp; empty while it isn't known
        std::optional<RtpReception> reception;  // empty until something is received
    };

    struct Receiver {
        uint32_t ssrc{0};
        uint32_t address{0};  // IPv4, network byte order
        Rtcp::ReportBlock report;  // its latest about our stream
    };

    struct Sender {
        uint32_t ssrc{0};
        uint32_t address{0};  // IPv4, network byte order
        uint32_t packets{0};  // sent so far, by its latest report
    };

    struct Status {
        uint64_t reportsSent{0};
        uint64_t receiversHeard{0};  // receivers that started to report on our stream
        uint64_t receiversLeft{0};   // of those, how many said goodbye or went silent
        uint64_t lossReports{0};     // reports that said packets were lost since the one before
        size_t members{1};           // all we know of, ourselves included
        std::vector<Receiver> receivers;  // reporting now
        // Receive streams only:
        std::optional<Sender> sender;  // who sends the stream, while it reports
        /// Sender reports that said packets were sent since the one before,
        /// while the stream received none
        uint64_t unheardReports{0};
    };

    /// Members remembered. Anyone on the network can make up new ones, so
    /// there is a limit; more are ignored.
    static constexpr size_t kMaxMembers = 1024;
    /// In a larger session we leave without a BYE, and the others time us
    /// out. RFC 3550 6.3.7 allows an immediate BYE only up to here.
    static constexpr size_t kMaxMembersForBye = 50;
    /// Reporting intervals a member may be silent before it is forgotten.
    static constexpr double kTimeoutIntervals = 5.0;

    /// @param ssrc a send stream's own; for a receive stream, one made up for its reports
    /// @param rtpBytesPerSecond the stream's rate on the wire
    /// @param random gives numbers from 0 up to 1
    RtcpSession(uint32_t ssrc, std::string cname, double rtpBytesPerSecond, double now, std::function<double()> random,
                Role role = Role::Sender);

    /// When to call onTimer() next.
    double due() const { return schedule_.due(); }

    /// Call once due() is reached. @return the packet to send, if one is due.
    std::optional<std::vector<uint8_t>> onTimer(double now, const SenderState& state);

    /// The packet onTimer() just returned did not go out: the next report covers
    /// its time too.
    void notSent() { reports_ = reportsBefore_; }

    /// A datagram from the RTCP port. @param address the sender's IPv4
    /// address, network byte order. @param reception a receive stream's, now.
    /// @param port the sender's, network byte order; only answerTo() needs it.
    void onPacket(const uint8_t* data, size_t size, uint32_t address, double now,
                  const std::optional<RtpReception>& reception = std::nullopt, uint16_t port = 0);

    struct Endpoint {
        uint32_t address{0};  // both in network byte order
        uint16_t port{0};
    };

    /// Where a unicast receive stream's reports go: where its sender's reports
    /// come from. That has to be the address its RTP comes from, or one made-up
    /// packet could send ours to another host. Empty before the first such
    /// report, and once the sender said goodbye or reported nothing for as long
    /// as a member may be silent.
    std::optional<Endpoint> answerTo(double now, const std::optional<RtpReception>& reception) const;

    /// The stream ends. @return the BYE to send, if there should be one.
    std::optional<std::vector<uint8_t>> leave(const SenderState& state) const;

    Status status() const;

private:
    using Heard = std::pair<uint32_t, uint64_t>;  // RtpReception's restarts and received

    struct SenderReport {
        double arrived{0.0};
        uint32_t ntpMiddle{0};  // the middle 32 bits of its NTP time
        uint32_t packets{0};
        Heard heard;  // what we had received when it came
    };

    struct Member {
        uint32_t address{0};  // where its last report came from
        double lastHeard{0.0};
        std::optional<double> lastSent;  // RTP, or a sender report
        std::optional<SenderReport> senderReport;
        std::optional<Rtcp::ReportBlock> aboutUs;
    };

    Rtcp::Report reportFor(const SenderState& state, bool isSending) const;
    Rtcp::ReportBlock blockFor(const RtpReception& reception, double now) const;
    static Heard heard(const std::optional<RtpReception>& reception);
    Member* memberFor(uint32_t ssrc, double now);  // null past kMaxMembers
    void onReport(const Rtcp::Report& report, uint32_t address, double now,
                  const std::optional<RtpReception>& reception);
    void onSenderReport(uint32_t ssrc, Member& member, const Rtcp::SenderInfo& info, double now,
                        const std::optional<RtpReception>& reception);
    std::map<uint32_t, Member>::iterator forget(std::map<uint32_t, Member>::iterator member);
    void forgetSilentMembers(double now);
    double timeout(double now) const;
    RtcpSchedule::Group group(double now) const;

    const uint32_t ssrc_;
    const std::string cname_;
    const Role role_;
    std::map<uint32_t, Member> members_;  // by SSRC, without ourselves
    bool isSending_;

    /// What our reports so far covered
    struct Reports {
        uint64_t sent{0};
        uint64_t packets[2]{0, 0};  // the stream's count at the last two, latest first
        std::optional<RtpReception> reception;  // at the last one
    };
    Reports reports_;
    Reports reportsBefore_;  // the last onTimer(), for notSent()

    struct Answer {
        uint32_t ssrc{0};
        Endpoint to;
        double heard{0.0};
    };
    std::optional<Answer> answer_;  // see answerTo()
    uint64_t receiversHeard_{0};
    uint64_t receiversLeft_{0};
    uint64_t lossReports_{0};
    std::optional<uint32_t> sender_;        // Status::sender's SSRC
    uint64_t unheardReports_{0};
    RtcpSchedule schedule_;
};

} // namespace AES67
