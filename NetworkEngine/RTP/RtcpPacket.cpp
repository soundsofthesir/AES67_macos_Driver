/// @file RtcpPacket.cpp

#include "RtcpPacket.h"
#include <algorithm>

namespace AES67 {
namespace Rtcp {

namespace {

constexpr uint8_t kVersionBits = 0x80;  // version 2 in the top two bits
constexpr uint8_t kPaddingBit = 0x20;
constexpr uint8_t kCountMask = 0x1F;

constexpr uint8_t kSenderReport = 200;
constexpr uint8_t kReceiverReport = 201;
constexpr uint8_t kSourceDescription = 202;
constexpr uint8_t kBye = 203;

constexpr uint8_t kCnameItem = 1;

constexpr size_t kHeaderBytes = 4;
constexpr size_t kSsrcBytes = 4;
constexpr size_t kSenderInfoBytes = 20;
constexpr size_t kReportBlockBytes = 24;

uint32_t read32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

void write32(std::vector<uint8_t>& out, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(value >> shift));
}

ReportBlock readBlock(const uint8_t* p) {
    ReportBlock block;
    block.ssrc = read32(p);
    block.fractionLost = p[4];
    const uint32_t lost = read32(p + 4) & 0xFFFFFFu;
    block.cumulativeLost = static_cast<int32_t>(lost) - ((lost & 0x800000u) != 0 ? 0x1000000 : 0);
    block.highestSequence = read32(p + 8);
    block.jitter = read32(p + 12);
    block.lastSenderReport = read32(p + 16);
    block.delaySinceLastSenderReport = read32(p + 20);
    return block;
}

/// `body` is what follows the 4-byte header. It may end with a
/// profile-specific extension, which is skipped.
bool parseReport(const uint8_t* body, size_t size, size_t count, bool isSender, Compound& out) {
    const size_t fixed = kSsrcBytes + (isSender ? kSenderInfoBytes : 0);
    if (size < fixed + count * kReportBlockBytes) return false;
    Report report;
    report.ssrc = read32(body);
    if (isSender) {
        SenderInfo info;
        info.ntpTimestamp = (static_cast<uint64_t>(read32(body + 4)) << 32) | read32(body + 8);
        info.rtpTimestamp = read32(body + 12);
        info.packets = read32(body + 16);
        info.octets = read32(body + 20);
        report.sender = info;
    }
    for (size_t i = 0; i < count; ++i) {
        report.blocks.push_back(readBlock(body + fixed + i * kReportBlockBytes));
    }
    out.reports.push_back(std::move(report));
    return true;
}

bool parseNames(const uint8_t* body, size_t size, size_t count, Compound& out) {
    size_t at = 0;
    for (size_t chunk = 0; chunk < count; ++chunk) {
        if (size - at < kSsrcBytes) return false;
        const uint32_t ssrc = read32(body + at);
        at += kSsrcBytes;
        // Items (type, length, text) up to a zero byte, then zeros up to the
        // next 32-bit boundary
        for (;;) {
            if (at >= size) return false;
            const uint8_t type = body[at];
            if (type == 0) break;
            if (size - at < 2) return false;
            const size_t length = body[at + 1];
            if (size - at - 2 < length) return false;
            if (type == kCnameItem) {
                out.names.push_back({ssrc, std::string(body + at + 2, body + at + 2 + length)});
            }
            at += 2 + length;
        }
        at = (at / 4 + 1) * 4;  // `size` is a multiple of 4, so this stays within it
    }
    return true;
}

bool parseBye(const uint8_t* body, size_t size, size_t count, Compound& out) {
    if (size < count * kSsrcBytes) return false;
    for (size_t i = 0; i < count; ++i) out.byes.push_back(read32(body + i * kSsrcBytes));
    return true;
}

/// Starts a packet in `out`; finish() writes its length once its body is there.
size_t begin(std::vector<uint8_t>& out, uint8_t type, size_t count) {
    const size_t start = out.size();
    out.push_back(static_cast<uint8_t>(kVersionBits | count));
    out.push_back(type);
    out.insert(out.end(), 2, 0);
    return start;
}

void finish(std::vector<uint8_t>& out, size_t start) {
    const size_t words = (out.size() - start) / 4 - 1;  // the header isn't counted
    out[start + 2] = static_cast<uint8_t>(words >> 8);
    out[start + 3] = static_cast<uint8_t>(words);
}

} // namespace

std::optional<Compound> parse(const uint8_t* data, size_t size) {
    if (data == nullptr || size < kHeaderBytes + kSsrcBytes || size % 4 != 0) return std::nullopt;
    if (data[1] != kSenderReport && data[1] != kReceiverReport) return std::nullopt;

    Compound out;
    for (size_t at = 0; at < size;) {
        // `size` and every length are multiples of 4, so a header always fits
        const uint8_t* packet = data + at;
        const size_t length = 4 * (((static_cast<size_t>(packet[2]) << 8) | packet[3]) + 1);
        if ((packet[0] & 0xC0) != kVersionBits || length > size - at) return std::nullopt;

        size_t bodySize = length - kHeaderBytes;
        if ((packet[0] & kPaddingBit) != 0) {
            // Only the last packet may be padded, and never the first. The
            // last byte counts the padding, itself included
            const size_t padding = packet[length - 1];
            if (at == 0 || at + length != size || padding == 0 || padding % 4 != 0 || padding > bodySize) {
                return std::nullopt;
            }
            bodySize -= padding;
        }

        const uint8_t* body = packet + kHeaderBytes;
        const size_t count = packet[0] & kCountMask;
        bool valid = true;
        switch (packet[1]) {
            case kSenderReport: valid = parseReport(body, bodySize, count, true, out); break;
            case kReceiverReport: valid = parseReport(body, bodySize, count, false, out); break;
            case kSourceDescription: valid = parseNames(body, bodySize, count, out); break;
            case kBye: valid = parseBye(body, bodySize, count, out); break;
            default: break;  // application-defined and later types
        }
        if (!valid) return std::nullopt;
        at += length;
    }
    return out;
}

std::vector<uint8_t> build(const Report& report, const std::string& cname, bool bye) {
    std::vector<uint8_t> out;

    const size_t blocks = std::min(report.blocks.size(), kMaxReportBlocks);
    size_t start = begin(out, report.sender ? kSenderReport : kReceiverReport, blocks);
    write32(out, report.ssrc);
    if (report.sender) {
        write32(out, static_cast<uint32_t>(report.sender->ntpTimestamp >> 32));
        write32(out, static_cast<uint32_t>(report.sender->ntpTimestamp));
        write32(out, report.sender->rtpTimestamp);
        write32(out, report.sender->packets);
        write32(out, report.sender->octets);
    }
    for (size_t i = 0; i < blocks; ++i) {
        const ReportBlock& block = report.blocks[i];
        const int32_t lost = std::clamp(block.cumulativeLost, -0x800000, 0x7FFFFF);
        write32(out, block.ssrc);
        write32(out, (static_cast<uint32_t>(block.fractionLost) << 24) | (static_cast<uint32_t>(lost) & 0xFFFFFFu));
        write32(out, block.highestSequence);
        write32(out, block.jitter);
        write32(out, block.lastSenderReport);
        write32(out, block.delaySinceLastSenderReport);
    }
    finish(out, start);

    const size_t nameBytes = std::min(cname.size(), kMaxCnameBytes);
    start = begin(out, kSourceDescription, 1);
    write32(out, report.ssrc);
    out.push_back(kCnameItem);
    out.push_back(static_cast<uint8_t>(nameBytes));
    out.insert(out.end(), cname.begin(), cname.begin() + static_cast<std::ptrdiff_t>(nameBytes));
    out.insert(out.end(), 4 - out.size() % 4, 0);  // one to four zeros end the list
    finish(out, start);

    if (bye) {
        start = begin(out, kBye, 1);
        write32(out, report.ssrc);
        finish(out, start);
    }
    return out;
}

uint64_t ntpTimestamp(uint64_t unixSeconds, uint32_t nanoseconds) {
    constexpr uint64_t kNtpEpochToUnix = 2208988800u;
    const uint64_t fraction = (static_cast<uint64_t>(nanoseconds) << 32) / 1000000000u;
    return ((unixSeconds + kNtpEpochToUnix) << 32) | fraction;
}

} // namespace Rtcp
} // namespace AES67
