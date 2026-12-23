//
// SDPParser.h
// AES67 macOS Driver - Build #1
// SDP (Session Description Protocol) parser with Riedel Artist compatibility
//

#pragma once

#include "../Shared/Types.h"
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>
#include <optional>
#include <map>
#include <utility>

namespace AES67 {

//
// SDP Session
//
// Represents a complete SDP session description for an AES67 audio stream
// Compatible with Riedel Artist SDP format
//
struct SDPSession {
    // Session-level information
    std::string sessionName;        // s=
    std::string sessionInfo;        // i=
    uint64_t sessionID{0};          // o= (session ID)
    uint64_t sessionVersion{0};     // o= (version)
    // RFC 8866 sets no limit on either number, and a Riedel Artist writes up
    // to 128 bits. One above 64 bits is here, digit for digit, and the number
    // above is then 0. Compare versions with isNewerSessionVersion().
    std::string sessionIDText;
    std::string sessionVersionText;

    // Origin
    std::string originUsername{"-"};       // o= (username, usually "-")
    std::string originAddress;             // o= (unicast address)
    std::string originAddressType{"IP4"};  // o= addrtype (RFC 4566: "IP4")
    std::string originNetworkType{"IN"};   // o= nettype (RFC 4566: "IN")

    // Connection (c=)
    std::string connectionAddress;   // Usually multicast IP
    std::string connectionType{"IN"};
    std::string connectionNetwork{"IP4"};
    uint8_t ttl{32};                // TTL for multicast

    // Timing (t=)
    uint64_t timeStart{0};          // Usually 0 (permanent session)
    uint64_t timeStop{0};           // Usually 0 (permanent session)

    // Media (m=)
    std::string mediaType{"audio"};
    uint16_t port{5004};
    std::string transport{"RTP/AVP"};
    uint8_t payloadType{96};        // Dynamic payload type

    // Audio format (a=rtpmap)
    std::string encoding{"L24"};    // L16, L24, or AM824
    uint32_t sampleRate{48000};
    uint16_t numChannels{2};

    // Packet timing (a=ptime, a=framecount)
    double ptime{1.0};              // Packet time in ms (AES67: 0.125, 0.25, 0.333, 1, 4)
    uint32_t framecount{48};        // Samples per packet

    // Source filter (a=source-filter): the only host a receiver accepts
    // packets from. Empty accepts any.
    std::string sourceAddress;      // Unicast source IP

    // PTP timing (a=ts-refclk, a=mediaclk)
    int ptpDomain{0};               // -1 = no PTP
    std::string ptpMasterMAC;       // PTP grandmaster MAC address
    std::string ptpVersion{"IEEE1588-2008"};  // which IEEE 1588 edition names it ("IEEE1588-2019" too)
    // The other a=ts-refclk values of the same level, as written: further
    // grandmasters, and references SDPParser::parsePtpReference() can't
    // read. At most kMaxOtherRefClocks; the parser drops the rest.
    // streams.json has both this and ptpVersion only when they are set.
    std::vector<std::string> otherRefClocks;
    std::string mediaClockType{"direct=0"};  // Media clock reference

    // Additional attributes
    std::string direction{"recvonly"};  // sendonly, recvonly, sendrecv, inactive
    std::map<std::string, std::string> customAttributes;

    // Validation
    bool isValid() const;
    std::vector<std::string> getValidationErrors() const;
};

/// The most a=ts-refclk values kept besides the first grandmaster. A full
/// list may be missing some.
constexpr size_t kMaxOtherRefClocks = 16;

/// A grandmaster named by a=ts-refclk:ptp=.
struct SdpPtpClock {
    std::string version;   // "IEEE1588-2008" or "IEEE1588-2019"
    std::string identity;  // dash-separated EUI-64, or the 6-byte MAC some senders write
    int domain{0};
};

/// The version of `session`'s o= line in digits, without leading zeros.
std::string sessionVersionDigits(const SDPSession& session);

/// Whether version `a` is above `b`, both from sessionVersionDigits().
bool isNewerSessionVersion(const std::string& a, const std::string& b);

/// The first SDP field of `session` holding CR, LF or NUL, or nullptr if
/// none does. generate() writes fields as they are, so a line break in one
/// (from streams.json, say) would add lines of its own to the SDP (#118).
const char* fieldWithLineBreak(const SDPSession& session);

/// The most frames a packet may carry: what the receiver decodes (4 ms at
/// 96 kHz, 2 ms at 192 kHz). Sessions asking for more are invalid.
constexpr uint32_t kMaxFramesPerPacket = 512;

/// Frames in one packet: sample rate x packet time, rounded (333 us at 48 kHz
/// is 16 frames). Falls back to a=framecount if the packet time is unusable.
inline uint32_t framesPerPacket(const SDPSession& session) {
    const double frames = static_cast<double>(session.sampleRate) * session.ptime / 1000.0;
    if (frames >= 1.0) {
        return static_cast<uint32_t>(frames + 0.5);
    }
    return session.framecount > 0 ? session.framecount : 1;
}

/// The most audio bytes a send stream puts in one packet: under the 1460
/// that fit a 1500-byte MTU after the IP, UDP and RTP headers, with room to
/// spare. A bigger packet is fragmented, and AES67 receivers drop those (#100).
constexpr size_t kMaxSendPayloadBytes = 1440;

/// The most channels a send stream carries: AES67 and ST 2110-30 receivers
/// take at most 8 per stream (#171). A wider output goes out as several
/// streams (aes67ctl setup writes them). Receive streams may be wider.
constexpr uint16_t kMaxSendStreamChannels = 8;

/// The most audio bytes RTPReceiver accepts in one packet. It drops bigger
/// ones, so a receive stream whose packets are bigger is refused when added.
constexpr size_t kMaxReceivePayloadBytes = 1500;

/// The fewest and most frames a received packet of `session` may hold: one
/// packet time's worth. Where that isn't whole (1 ms at 44.1 kHz is 44.1)
/// senders alternate the two counts either side; 333 us at 48 kHz (15.98)
/// is always 16. Inline so the test tools pace to the same rule.
inline std::pair<size_t, size_t> packetFrameRange(const SDPSession& session) {
    const double exact = static_cast<double>(session.sampleRate) * session.ptime / 1000.0;
    const double nearest = std::round(exact);
    if (exact < 1.0 || std::fabs(exact - nearest) < 0.05) {
        const size_t frames = framesPerPacket(session);
        return {frames, frames};
    }
    return {static_cast<size_t>(std::floor(exact)), static_cast<size_t>(std::ceil(exact))};
}

constexpr uint32_t kCdRate = 44100;

/// The packet time, in ms, that a new send stream has at `sampleRate`:
/// AES67's "1 millisecond", written as its table 4 writes it. At 44.1 kHz
/// 1.09 rounds to 48 frames, where 1 would mean 44.
inline double standardPacketTimeMs(uint32_t sampleRate) { return sampleRate == kCdRate ? 1.09 : 1.0; }

/// The frames in a 44.1 kHz packet whose a=ptime gives the name of an AES67
/// packet time and not its length, or nullopt if it isn't such a name (#509,
/// #522). AES67 has the same counts at 44.1 as at 48 kHz, so the packets last
/// longer than their names say: "1 ms" is 48 frames, 1.088 ms.
/// All five counts are in table 2 of A. Hildebrand's paper on AES67 for NAB
/// 2014. The 48 is also in AES67 itself (7.2.1 and table 2).
inline std::optional<size_t> namedPacketFrames(const SDPSession& session) {
    if (session.sampleRate != kCdRate) return std::nullopt;
    if (session.ptime == 0.125) return 6;
    if (session.ptime == 0.25) return 12;
    if (session.ptime >= 0.33 && session.ptime < 0.334) return 16;  // 1/3, to two or more decimals
    if (session.ptime == 1.0) return 48;
    if (session.ptime == 4.0) return 192;
    return std::nullopt;
}

/// Whether a received packet of `session` may hold `frames` frames: a count
/// in packetFrameRange(), or the one in namedPacketFrames().
inline bool acceptsPacketFrames(const SDPSession& session, size_t frames) {
    const auto [fewest, most] = packetFrameRange(session);
    return (frames >= fewest && frames <= most) || namedPacketFrames(session) == frames;
}

/// The frames in a received packet of `session` with `bytes` bytes of audio,
/// or 0 if the driver refuses that size: it takes whole frames of all the
/// channels, as many as acceptsPacketFrames() allows. aes67ctl judges the
/// packets it hears by it too (#575).
inline size_t acceptedPayloadFrames(const SDPSession& session, size_t bytes) {
    const size_t bytesPerFrame = static_cast<size_t>(session.encoding == "L16" ? 2 : 3) * session.numChannels;
    if (bytesPerFrame == 0 || bytes % bytesPerFrame != 0 || bytes > kMaxReceivePayloadBytes) return 0;
    const size_t frames = bytes / bytesPerFrame;
    return frames <= kMaxFramesPerPacket && acceptsPacketFrames(session, frames) ? frames : 0;
}

/// Why packets of `session` don't fit in one network packet, or empty if
/// they do. A send stream (direction sendonly or sendrecv) sends
/// framesPerPacket() frames and is held to kMaxSendPayloadBytes. A receive
/// stream's largest packet (packetFrameRange()) is held to
/// kMaxReceivePayloadBytes.
std::string packetSizeProblem(const SDPSession& session);

//
// SDP Parser
//
// Parses and generates SDP files according to RFC 4566 with AES67 extensions
// Fully compatible with Riedel Artist SDP format
//
class SDPParser {
public:
    //
    // Parse SDP from file. nullopt too if the file is larger than kMaxFileBytes
    //
    static constexpr size_t kMaxFileBytes = 64u << 10;  // as for a description over RTSP
    static std::optional<SDPSession> parseFile(const std::string& filepath);

    //
    // Parse SDP from string. When it can't be read, `problem` says why. That
    // may quote the SDP, so make it fit for printing with forLog()
    //
    static std::optional<SDPSession> parseString(const std::string& sdp, std::string* problem = nullptr);

    //
    // Generate SDP string from session
    //
    static std::string generate(const SDPSession& session);

    //
    // Write SDP session to file
    //
    static bool writeFile(const SDPSession& session, const std::string& filepath);

    //
    // Validate SDP session
    //
    static bool validate(const SDPSession& session, std::vector<std::string>* errors = nullptr);

    //
    // The grandmaster an a=ts-refclk value names, if it can be compared with
    // the one an IEEE 1588-2008 or 2019 clock follows. nullopt for every
    // other form: IEEE1588-2002, IEEE802.1AS, traceable, localmac=, ntp= and
    // anything malformed
    //
    static std::optional<SdpPtpClock> parsePtpReference(const std::string& value);

    //
    // Create default SDP session for transmit
    //
    static SDPSession createDefaultTxSession(
        const std::string& name,
        const std::string& sourceIP,
        const std::string& multicastIP,
        uint16_t port,
        uint16_t numChannels,
        uint32_t sampleRate,
        const std::string& encoding = "L24"
    );

    //
    // Extract stream info from SDP session
    //
    static StreamInfo toStreamInfo(const SDPSession& session);

    //
    // Create SDP session from stream info
    //
    static SDPSession fromStreamInfo(const StreamInfo& info);

private:
    // Parsing helper functions
    static bool parseSessionLine(const std::string& line, SDPSession& session);
    static bool parseOriginLine(const std::string& line, SDPSession& session);
    static bool parseConnectionLine(const std::string& line, SDPSession& session);
    static bool parseTimingLine(const std::string& line, SDPSession& session);
    static bool parseMediaLine(const std::string& line, SDPSession& session);
    static bool parseAttributeLine(const std::string& line, SDPSession& session);

    // Attribute parsers (a=)
    // forPayloadType: whether the rtpmap is for the m= line's payload type
    static bool parseRTPMapAttribute(const std::string& value, SDPSession& session, bool& forPayloadType);
    static bool parsePTimeAttribute(const std::string& value, SDPSession& session);
    static bool parseFrameCountAttribute(const std::string& value, SDPSession& session);
    // Sets sourceAddress from the a=source-filter values that apply
    static bool applySourceFilters(const std::vector<std::string>& values, SDPSession& session);
    static bool parsePTPRefClockAttribute(const std::string& value, SDPSession& session);
    static bool parseMediaClockAttribute(const std::string& value, SDPSession& session);
    static bool parseDirectionAttribute(const std::string& value, SDPSession& session);

    // Generation helper functions
    static std::string generateOriginLine(const SDPSession& session);
    static std::string generateConnectionLine(const SDPSession& session);
    static std::string generateMediaLine(const SDPSession& session);
    static std::vector<std::string> generateAttributes(const SDPSession& session);

    // Utility functions
    static std::vector<std::string> splitLines(const std::string& text);
    static std::vector<std::string> splitString(const std::string& str, char delimiter);
    static std::string trim(const std::string& str);
    static bool startsWith(const std::string& str, const std::string& prefix);
};

/// A stream's clock references (ts-refclk) against the grandmaster followed.
enum class RefClockCheck {
    None,         ///< the SDP gives no reference
    Same,         ///< one of the grandmasters it names is ours
    Differs,      ///< it names grandmasters, and none is ours
    Uncheckable,  ///< its form can't be compared (SDPParser::parsePtpReference())
};

/// Compare an SDP's clock references with our grandmaster and domain. A
/// 6-byte MAC matches the EUI-64 made from it, and case is ignored.
/// References listed together are equivalent (RFC 7273 4.8), so one match is
/// enough. Where the parser may have dropped some, no match is Uncheckable
/// rather than Differs.
RefClockCheck compareRefClock(const SDPSession& sdp, const std::string& ourGrandmaster, int ourDomain);

/// The first grandmaster the SDP names, or nullopt if it names none that can
/// be compared.
std::optional<SdpPtpClock> namedGrandmaster(const SDPSession& sdp);

} // namespace AES67
