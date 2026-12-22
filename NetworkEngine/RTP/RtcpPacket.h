/// @file RtcpPacket.h
/// @brief Builds and parses compound RTCP packets (RFC 3550 section 6).
///
/// No sockets and no state. The parser takes packets from any device on the
/// network: it checks every length before it reads, and refuses the whole
/// packet if any part doesn't add up.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Rtcp {

/// How one receiver hears one source (RFC 3550 6.4.1).
struct ReportBlock {
    uint32_t ssrc{0};             // the source this is about
    uint8_t fractionLost{0};      // since the receiver's last report, in 256ths
    int32_t cumulativeLost{0};    // signed 24 bits: duplicates can make it negative
    uint32_t highestSequence{0};  // extended with the count of wraps
    uint32_t jitter{0};           // in RTP timestamp units
    uint32_t lastSenderReport{0};             // middle 32 bits of its NTP time; 0 for none
    uint32_t delaySinceLastSenderReport{0};   // in 1/65536 s
};

/// The part only a sender report has.
struct SenderInfo {
    uint64_t ntpTimestamp{0};   // when the report was made
    uint32_t rtpTimestamp{0};   // the same moment on the stream's RTP timeline
    uint32_t packets{0};
    uint32_t octets{0};         // payload only
};

/// A sender report, or a receiver report when `sender` is empty.
struct Report {
    uint32_t ssrc{0};  // who sent it
    std::optional<SenderInfo> sender;
    std::vector<ReportBlock> blocks;
};

struct SourceName {
    uint32_t ssrc{0};
    std::string cname;  // bytes from the network: pass through forLog() before logging
};

/// What we use of a compound packet. Other packet types in it are skipped.
struct Compound {
    std::vector<Report> reports;
    std::vector<SourceName> names;
    std::vector<uint32_t> byes;
};

constexpr size_t kMaxReportBlocks = 31;  // a 5-bit count
constexpr size_t kMaxCnameBytes = 255;   // an 8-bit length

/// @return nullopt unless `data` is a whole, valid compound packet that starts
///         with a sender or receiver report (RFC 3550 A.2).
std::optional<Compound> parse(const uint8_t* data, size_t size);

/// The report, then an SDES packet with `cname`, then a BYE if `bye`. Blocks
/// past kMaxReportBlocks and name bytes past kMaxCnameBytes are left out.
std::vector<uint8_t> build(const Report& report, const std::string& cname, bool bye = false);

/// NTP timestamp (seconds since 1900 and a 32-bit fraction) of a Unix time.
uint64_t ntpTimestamp(uint64_t unixSeconds, uint32_t nanoseconds);

} // namespace Rtcp
} // namespace AES67
