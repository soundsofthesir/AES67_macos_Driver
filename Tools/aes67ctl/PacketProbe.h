/// @file PacketProbe.h
/// @brief Listens to a stream's group for a few seconds (receive only).

#pragma once

#include "../../Driver/SDPParser.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

struct ProbeResult {
    bool joined{false};   ///< false: the socket or join failed (Local Network permission?)
    size_t packets{0};    ///< RTP packets seen, only those the filter lets through
    std::optional<double> peakDbfs;  ///< loudest L24 sample in them; nullopt when all silent
    std::string otherSender;         ///< the last one heard that isn't one of the filter's
    std::string refused;             ///< why the driver can't play the last one that doesn't fit the filter's session
};

/// Which packets of a group count.
struct PacketFilter {
    std::vector<std::string> senders;   ///< IPv4 addresses; empty: any sender
    std::optional<SDPSession> session;  ///< the driver must be able to play them as this; without it, any RTP counts
};

/// Count RTP packets on `group:port`, joined on `interfaceAddress`, for
/// `duration`. Only those that `filter` lets through count.
ProbeResult probe(const std::string& group, uint16_t port, const std::string& interfaceAddress,
                  std::chrono::milliseconds duration, const PacketFilter& filter = {});

/// Adds one RTP packet from `sender`, with `payloadSize` bytes of audio, to
/// `result`. False if `filter` doesn't let it through, or it is RTCP, which
/// leaves `result` as it was. Exposed for tests.
bool countPacket(ProbeResult& result, const std::string& sender, uint8_t payloadType, size_t payloadSize,
                 const PacketFilter& filter);

/// Why the driver drops a packet of `session` with this payload type and this
/// many bytes of audio, or "" if it takes it. It can't tell formats apart
/// whose packets are the same size, such as L16 and L24 with other channel
/// counts, and neither can the driver.
std::string refusedText(const SDPSession& session, uint8_t payloadType, size_t payloadSize);

/// The RTP payload of `packet` (after the header, CSRCs and any extension),
/// or an empty range if it isn't RTP version 2 or can't be read. Exposed for tests.
std::pair<size_t, size_t> rtpPayload(const std::vector<uint8_t>& packet);

/// The largest absolute L24 sample in `payload` (big-endian 24-bit), 0..8388608.
uint32_t peakL24(const uint8_t* payload, size_t size);

}  // namespace Ctl
}  // namespace AES67
