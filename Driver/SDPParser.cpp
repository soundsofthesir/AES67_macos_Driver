//
// SDPParser.cpp
// AES67 macOS Driver - Build #2
// SDP parser implementation with full Riedel Artist compatibility
//

#include "SDPParser.h"
#include "../NetworkEngine/ReadFile.h"
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <regex>
#include <ctime>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <utility>
#include <optional>

namespace AES67 {

namespace {

/// `text` as a decimal number from 0 to `max`, or nullopt. Digits only (no
/// sign, space or suffix), so a value outside its field's range is refused
/// rather than wrapped into it (#73).
std::optional<uint64_t> decimal(const std::string& text, uint64_t max) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        const auto digit = static_cast<uint64_t>(c - '0');
        if (value > (max - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

bool isDigits(const std::string& text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string::npos;
}

/// Reads a number of the o= line. One that doesn't fit goes to `text` as it
/// is, and `number` is then 0. False if it isn't a number.
bool readOriginNumber(const std::string& field, uint64_t& number, std::string& text) {
    if (!isDigits(field)) return false;
    const auto value = decimal(field, UINT64_MAX);
    number = value.value_or(0);
    text = value ? std::string{} : field;
    return true;
}

/// Whether `text` can be an address field: printable ASCII with no
/// whitespace (RFC 4566 unicast-address and multicast-address are made of
/// these). Fields are trimmed before they are split at '/', so a control
/// byte or tab left at the end of an address would be written back by
/// generate() and trimmed off by the next parse (#190).
bool isAddressToken(const std::string& text) {
    if (text.empty()) return false;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x21 || byte > 0x7e) return false;
    }
    return true;
}

/// Whether the c= address is IPv4 multicast (224.0.0.0 to 239.255.255.255).
/// Only the first octet decides; the address is not otherwise checked here.
bool isIPv4Multicast(const SDPSession& session) {
    if (session.connectionNetwork != "IP4") return false;
    const auto octet = decimal(session.connectionAddress.substr(0, session.connectionAddress.find('.')), 255);
    return octet && *octet >= 224 && *octet <= 239;
}

bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

/// Whether `text` starts with `prefix`, ignoring ASCII case: RFC 5234 makes
/// the literal strings of a grammar case-insensitive.
bool startsWithIgnoringCase(const std::string& text, const std::string& prefix) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return text.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), text.begin(),
                      [&](char a, char b) { return lower(a) == lower(b); });
}

/// Takes a clock identity off the front of `text`: 8 bytes (an EUI-64) or 6
/// (a MAC), as two-digit hex with '-' or ':' between. Returned with '-', as
/// RFC 7273 writes it; empty if there is none, and `text` is then unchanged.
std::string takeClockIdentity(std::string& text) {
    constexpr size_t kPair = 3;  // two digits and a separator
    const char separator = text.size() >= kPair ? text[2] : '\0';
    if (separator != '-' && separator != ':') return {};
    size_t bytes = 0;
    while (bytes < 8) {
        const size_t at = bytes * kPair;
        if (at + 2 > text.size() || !isHexDigit(text[at]) || !isHexDigit(text[at + 1])) break;
        // Two digits of a longer field (a domain number, say) are no byte
        if (at + 2 < text.size() && text[at + 2] != '-' && text[at + 2] != ':') break;
        ++bytes;
        if (at + 2 < text.size() && text[at + 2] != separator) break;
    }
    // With ':' throughout, a MAC's two-digit domain looks like a 7th byte
    if (bytes == 7 && separator == ':') bytes = 6;
    if (bytes != 6 && bytes != 8) return {};
    const size_t length = bytes * kPair - 1;
    std::string identity = text.substr(0, length);
    std::replace(identity.begin(), identity.end(), ':', '-');
    text.erase(0, length);
    return identity;
}

/// "1-48" as its two numbers, the smaller first, or nullopt if `text` is no
/// range.
std::optional<std::pair<size_t, size_t>> frameRange(const std::string& text) {
    std::string compact = text;
    compact.erase(std::remove_if(compact.begin(), compact.end(), [](char c) { return c == ' ' || c == '\t'; }),
                  compact.end());
    const size_t dash = compact.find('-');
    if (dash == std::string::npos) return std::nullopt;
    const auto first = decimal(compact.substr(0, dash), UINT32_MAX);
    const auto second = decimal(compact.substr(dash + 1), UINT32_MAX);
    if (!first || !second) return std::nullopt;
    return std::pair<size_t, size_t>(std::min(*first, *second), std::max(*first, *second));
}

/// Whether a packet of `session` that the receiver takes can hold a number
/// of frames in `range`.
bool fitsRange(const SDPSession& session, const std::pair<size_t, size_t>& range) {
    const auto [fewest, most] = packetFrameRange(session);
    const auto named = namedPacketFrames(session);
    return (fewest <= range.second && most >= range.first) ||
           (named && *named >= range.first && *named <= range.second);
}

/// The first number of SDP's "<port>/<count>" and "<ttl>/<count>" forms.
std::string beforeSlash(const std::string& text) {
    return text.substr(0, text.find('/'));
}

} // namespace

// ============================================================================
// Validation
// ============================================================================

std::string sessionVersionDigits(const SDPSession& session) {
    const std::string& text = session.sessionVersionText;
    if (text.empty()) return std::to_string(session.sessionVersion);
    return text.substr(std::min(text.find_first_not_of('0'), text.size() - 1));
}

bool isNewerSessionVersion(const std::string& a, const std::string& b) {
    return a.size() != b.size() ? a.size() > b.size() : a > b;
}

const char* fieldWithLineBreak(const SDPSession& session) {
    const auto breaks = [](const std::string& text) {
        return text.find_first_of(std::string("\r\n\0", 3)) != std::string::npos;
    };
    const std::pair<const char*, const std::string*> fields[] = {
        {"sessionName", &session.sessionName},
        {"sessionInfo", &session.sessionInfo},
        {"sessionIDText", &session.sessionIDText},
        {"sessionVersionText", &session.sessionVersionText},
        {"originUsername", &session.originUsername},
        {"originAddress", &session.originAddress},
        {"originAddressType", &session.originAddressType},
        {"originNetworkType", &session.originNetworkType},
        {"connectionAddress", &session.connectionAddress},
        {"connectionType", &session.connectionType},
        {"connectionNetwork", &session.connectionNetwork},
        {"mediaType", &session.mediaType},
        {"transport", &session.transport},
        {"encoding", &session.encoding},
        {"sourceAddress", &session.sourceAddress},
        {"ptpMasterMAC", &session.ptpMasterMAC},
        {"ptpVersion", &session.ptpVersion},
        {"mediaClockType", &session.mediaClockType},
        {"direction", &session.direction},
    };
    for (const auto& [name, text] : fields) {
        if (breaks(*text)) return name;
    }
    for (const auto& value : session.otherRefClocks) {
        if (breaks(value)) return "otherRefClocks";
    }
    for (const auto& [key, value] : session.customAttributes) {
        if (breaks(key) || breaks(value)) return "customAttributes";
    }
    return nullptr;
}

namespace {

size_t bytesPerSample(const SDPSession& session) {
    return session.encoding == "L16" ? 2 : 3;
}

// 48000 is "48", 44100 is "44.1"
std::string kilohertz(uint32_t sampleRate) {
    std::string text = std::to_string(sampleRate / 1000);
    uint32_t rest = sampleRate % 1000;
    if (rest == 0) return text;
    std::string decimals = std::to_string(1000 + rest).substr(1);
    while (!decimals.empty() && decimals.back() == '0') decimals.pop_back();
    return text + "." + decimals;
}

// The longest of 1 ms (1.09 at 44.1 kHz), 0.25 and 0.125 that is below the send
// stream's own packet time and at which its channels fit in one packet. AES67's
// 0.333 is left out: what fits in it fits in 0.25 too. Empty if there is none,
// or if the stream has more channels than a send stream may carry at any
// packet time
std::string shorterPacketTime(const SDPSession& session) {
    if (session.numChannels > kMaxSendStreamChannels) return {};
    SDPSession shorter = session;
    for (const double ptime : {standardPacketTimeMs(session.sampleRate), 0.25, 0.125}) {
        shorter.ptime = ptime;
        if (ptime < session.ptime &&
            framesPerPacket(shorter) * bytesPerSample(session) * session.numChannels <= kMaxSendPayloadBytes) {
            std::ostringstream text;
            text << ptime;
            return text.str();
        }
    }
    return {};
}

}  // namespace

std::string packetSizeProblem(const SDPSession& session) {
    const bool send = session.direction == "sendonly" || session.direction == "sendrecv";
    const size_t limit = send ? kMaxSendPayloadBytes : kMaxReceivePayloadBytes;
    // The transmitter always sends framesPerPacket() frames; a receiver must
    // take the largest packet a sender may send
    const size_t frames = send ? framesPerPacket(session) : packetFrameRange(session).second;
    const size_t bytesPerChannel = frames * bytesPerSample(session);
    const size_t bytes = bytesPerChannel * session.numChannels;
    if (bytes <= limit) {
        return {};
    }
    const size_t most = limit / bytesPerChannel;
    std::string text = session.numChannels == 1 ? std::string("1 channel doesn't")
                                                 : std::to_string(session.numChannels) + " channels don't";
    text += " fit in one packet at " + kilohertz(session.sampleRate) + " kHz. ";
    if (!send) {
        text += "Its packets carry " + std::to_string(bytes) + " bytes of audio and the driver receives at most " +
                std::to_string(limit) + ". ";
    }
    if (most == 0) {
        return text + "Not even 1 channel fits at this packet time.";
    }
    text += "The most is " + std::to_string(most) + ".";
    if (send) {
        text += " Use two or more send streams";
        if (const std::string ptime = shorterPacketTime(session); !ptime.empty()) {
            text += ", or packets of " + ptime + " ms (\"ptime\": " + ptime + ")";
        }
        text += ".";
        if (most >= 8) {
            text += " Streams of 8 channels work with every AES67 receiver.";
        }
    }
    return text;
}

bool SDPSession::isValid() const {
    return getValidationErrors().empty();
}

std::vector<std::string> SDPSession::getValidationErrors() const {
    std::vector<std::string> errors;

    if (sessionName.empty()) {
        errors.push_back("Session name (s=) is required");
    }

    if (const char* field = fieldWithLineBreak(*this)) {
        errors.push_back(std::string("Field ") + field + " must not contain CR, LF or NUL");
    }

    // From streams.json they can be any text, and generate() writes them as they are
    for (const std::string* number : {&sessionIDText, &sessionVersionText}) {
        if (!number->empty() && !isDigits(*number)) {
            errors.push_back("Session ID and version (o=) must be numbers");
            break;
        }
    }

    if (connectionAddress.empty()) {
        errors.push_back("Connection address (c=) is required");
    }

    if (port == 0) {
        errors.push_back("Port must be non-zero");
    }

    if (encoding != "L16" && encoding != "L24") {
        errors.push_back("Unsupported encoding: " + encoding + " (must be L16 or L24)");
    }

    // The RTP header carries a 7-bit payload type; the dynamic range is 96-127
    if (payloadType < 96 || payloadType > 127) {
        errors.push_back("Payload type must be 96-127: " + std::to_string(payloadType));
    }

    if (sampleRate == 0) {
        errors.push_back("Sample rate must be non-zero");
    }

    if (numChannels == 0) {
        errors.push_back("Channel count must be non-zero");
    }

    // Checked here, not only in the a=ptime parser: sessions also come from
    // streams.json, and packet buffers are sized from these
    if (!std::isfinite(ptime) || ptime <= 0.0) {
        errors.push_back("Packet time (ptime) must be a positive number of milliseconds");
    } else if (sampleRate > 0) {
        const double frames = static_cast<double>(sampleRate) * ptime / 1000.0;
        if (frames < 1.0 || frames >= kMaxFramesPerPacket + 0.5) {
            errors.push_back("Packet time (ptime) of " + std::to_string(ptime) + " ms is " +
                             std::to_string(frames) + " frames per packet; must be 1 to " +
                             std::to_string(kMaxFramesPerPacket));
        }
    }

    if (framecount > kMaxFramesPerPacket) {
        errors.push_back("Frame count must be at most " + std::to_string(kMaxFramesPerPacket));
    }

    return errors;
}

// ============================================================================
// Parsing
// ============================================================================

std::optional<SDPSession> SDPParser::parseFile(const std::string& filepath) {
    std::string text;
    if (readFileUpTo(filepath, kMaxFileBytes, text) != 0) {
        return std::nullopt;
    }
    return parseString(text);
}

std::optional<SDPSession> SDPParser::parseString(const std::string& sdp, std::string* problem) {
    const auto refuse = [problem](const std::string& why) {
        if (problem) *problem = why;
        return std::nullopt;
    };
    const auto refuseLine = [&refuse](const std::string& line) { return refuse("its line " + line); };
    SDPSession session;
    auto lines = splitLines(sdp);

    // Only the first m=audio section is read. Later sections (an ST 2022-7
    // secondary, say) and any non-audio ones would otherwise overwrite its
    // address, port and format (#116).
    enum class Section { Session, Audio, Ignored };
    Section section = Section::Session;
    bool seenAudio = false;
    // The session defaults are not a format: the rtpmap must be given
    bool seenRtpmap = false;
    bool seenMediaRefClock = false;
    // Applied at the end: the address they are for may come after them
    std::vector<std::string> sourceFilters;
    bool seenMediaSourceFilter = false;
    // RFC 4566 requires o=. Without it the origin address stays empty, and
    // the SDP generated from the session (for SAP) would not parse back.
    bool seenOrigin = false;
    // From the last a=framecount, if that gave a range
    std::optional<std::pair<size_t, size_t>> frames;
    session.ptime = 0.0;  // until an a=ptime gives one

    for (const auto& line : lines) {
        // RFC 4566 text never holds NUL or a bare CR. Rejecting them here
        // also keeps them out of every field generate() writes back (#118).
        if (line.find_first_of(std::string("\0\r", 2)) != std::string::npos) {
            return refuse("a line holds a CR or NUL character");
        }
        if (line.empty() || line[0] == '#') {
            continue;  // Skip empty lines and comments
        }

        if (line.size() < 2 || line[1] != '=') {
            continue;  // Invalid line format
        }

        char type = line[0];
        std::string value = line.substr(2);

        switch (type) {
            case 'v':  // Version (should be 0)
                break;

            case 'o':  // Origin
                if (!parseOriginLine(value, session)) {
                    return refuseLine(line);
                }
                seenOrigin = true;
                break;

            case 's':  // Session name
                session.sessionName = trim(value);
                // RFC 4566 5.3: a session without a name has "s= "
                if (session.sessionName.empty()) session.sessionName = "-";
                break;

            case 'i':  // Session information
                session.sessionInfo = trim(value);
                break;

            case 'c':  // Connection (session-level, or the audio section's own)
                if (section == Section::Ignored) break;
                if (!parseConnectionLine(value, session)) {
                    return refuseLine(line);
                }
                break;

            case 't':  // Timing
                if (!parseTimingLine(value, session)) {
                    return refuseLine(line);
                }
                break;

            case 'm': {  // Media
                const auto media = splitString(value, ' ');
                if (seenAudio || media.empty() || media[0] != "audio") {
                    section = Section::Ignored;
                    break;
                }
                if (!parseMediaLine(value, session)) {
                    return refuseLine(line);
                }
                section = Section::Audio;
                seenAudio = true;
                break;
            }

            case 'a':  // Attribute
                if (section == Section::Ignored) break;
                if (startsWith(value, "rtpmap:")) {
                    // rtpmap is a media attribute; one before any m= has no
                    // payload type to describe
                    if (section != Section::Audio) break;
                    bool forPayloadType = false;
                    if (!parseRTPMapAttribute(value.substr(7), session, forPayloadType)) {
                        return refuseLine(line);
                    }
                    seenRtpmap = seenRtpmap || forPayloadType;
                    break;
                }
                // RFC 7273 4.8: ts-refclk in the media section overrides the
                // session's, rather than adding to it
                if (section == Section::Audio && !seenMediaRefClock &&
                    (value == "ts-refclk" || startsWith(value, "ts-refclk:"))) {
                    seenMediaRefClock = true;
                    session.ptpMasterMAC.clear();
                    session.ptpVersion = SDPSession{}.ptpVersion;
                    session.otherRefClocks.clear();
                }
                if (value == "source-filter" || startsWith(value, "source-filter:")) {
                    // RFC 4570 3: the media section's replace the session's
                    if (section == Section::Audio && !seenMediaSourceFilter) {
                        seenMediaSourceFilter = true;
                        sourceFilters.clear();
                    }
                    const auto colon = value.find(':');
                    sourceFilters.push_back(colon == std::string::npos ? std::string{} : value.substr(colon + 1));
                    break;
                }
                if (!parseAttributeLine(value, session)) {
                    return refuseLine(line);
                }
                if (startsWith(value, "framecount:")) {
                    frames = frameRange(value.substr(value.find(':') + 1));
                }
                break;

            default:
                // Unknown line type, ignore
                break;
        }
    }

    // Checked here rather than in isValid(): sessions read from streams.json
    // have no o=, m= or rtpmap line to have seen
    if (!seenOrigin) return refuse("it has no o= line");
    if (!seenAudio) return refuse("it has no m=audio line");
    if (!seenRtpmap) return refuse("it has no a=rtpmap line for its payload type");

    if (!applySourceFilters(sourceFilters, session)) {
        return refuse("its a=source-filter line is incomplete");
    }

    const bool ptimeGiven = session.ptime > 0.0;
    if (!ptimeGiven) session.ptime = SDPSession{}.ptime;

    // Validate parsed session
    if (const auto errors = session.getValidationErrors(); !errors.empty()) {
        return refuse(errors.front());
    }

    // The receiver drops packets of another length, so a wrong guess would
    // leave the stream silent
    if (!ptimeGiven && frames && !fitsRange(session, *frames)) {
        return refuse("it has no readable a=ptime line, and 1 ms is outside its a=framecount range");
    }

    // The packet time decides when a=framecount gave no number of its own
    if (session.framecount == 0) session.framecount = framesPerPacket(session);

    return session;
}

bool SDPParser::parseOriginLine(const std::string& line, SDPSession& session) {
    // Format: o=<username> <sess-id> <sess-version> <nettype> <addrtype> <unicast-address>
    auto parts = splitString(line, ' ');
    if (parts.size() < 6) {
        return false;
    }

    session.originUsername = parts[0];

    if (!readOriginNumber(parts[1], session.sessionID, session.sessionIDText) ||
        !readOriginNumber(parts[2], session.sessionVersion, session.sessionVersionText)) {
        return false;
    }

    session.originNetworkType = parts[3];
    session.originAddressType = parts[4];
    session.originAddress = parts[5];

    return true;
}

bool SDPParser::parseConnectionLine(const std::string& line, SDPSession& session) {
    // Format: c=<nettype> <addrtype> <connection-address>
    // Example: c=IN IP4 239.69.83.171/32
    auto parts = splitString(line, ' ');
    if (parts.size() < 3) {
        return false;
    }

    session.connectionType = parts[0];
    session.connectionNetwork = parts[1];

    std::string addrPart = parts[2];

    // Handle multicast with TTL: address/ttl, or address/ttl/count
    auto slashPos = addrPart.find('/');
    if (slashPos != std::string::npos) {
        session.connectionAddress = addrPart.substr(0, slashPos);
        const auto ttl = decimal(beforeSlash(addrPart.substr(slashPos + 1)), UINT8_MAX);
        if (!ttl) {
            return false;
        }
        session.ttl = static_cast<uint8_t>(*ttl);
    } else {
        session.connectionAddress = addrPart;
    }

    return isAddressToken(session.connectionAddress);
}

bool SDPParser::parseTimingLine(const std::string& line, SDPSession& session) {
    // Format: t=<start-time> <stop-time>
    // Merging's guide has "t=0". Nothing here uses the times, so a missing
    // stop time is read as 0, which means no end (#579)
    auto parts = splitString(line, ' ');
    if (parts.empty()) {
        return false;
    }

    const auto start = decimal(parts[0], UINT64_MAX);
    const auto stop = parts.size() >= 2 ? decimal(parts[1], UINT64_MAX) : std::optional<uint64_t>(0);
    if (!start || !stop) {
        return false;
    }
    session.timeStart = *start;
    session.timeStop = *stop;

    return true;
}

bool SDPParser::parseMediaLine(const std::string& line, SDPSession& session) {
    // Format: m=<media> <port> <proto> <fmt> ...
    // Example: m=audio 5004 RTP/AVP 96
    auto parts = splitString(line, ' ');
    if (parts.size() < 4) {
        return false;
    }

    session.mediaType = parts[0];

    // <port> or <port>/<count>
    const auto port = decimal(beforeSlash(parts[1]), UINT16_MAX);
    if (!port) {
        return false;
    }
    session.port = static_cast<uint16_t>(*port);

    session.transport = parts[2];

    // RTP payload types are 7 bits
    const auto payloadType = decimal(parts[3], 127);
    if (!payloadType) {
        return false;
    }
    session.payloadType = static_cast<uint8_t>(*payloadType);

    return true;
}

bool SDPParser::parseAttributeLine(const std::string& line, SDPSession& session) {
    // Format: a=<attribute> or a=<attribute>:<value>
    auto colonPos = line.find(':');
    std::string attribute, value;

    if (colonPos != std::string::npos) {
        attribute = line.substr(0, colonPos);
        value = line.substr(colonPos + 1);
    } else {
        attribute = line;
    }

    // Parse specific attributes
    // rtpmap is handled in parseString(), which knows the media section
    if (attribute == "ptime") {
        return parsePTimeAttribute(value, session);
    } else if (value.empty() && (startsWith(attribute, "ptime ") || startsWith(attribute, "ptime\t")) &&
               parsePTimeAttribute(attribute.substr(6), session)) {
        // Merging's guide has "a=ptime 1.0" (#579). Without a number it is
        // an unknown attribute, as below
        return true;
    } else if (attribute == "framecount") {
        return parseFrameCountAttribute(value, session);
    } else if (attribute == "ts-refclk") {
        return parsePTPRefClockAttribute(value, session);
    } else if (attribute == "mediaclk") {
        return parseMediaClockAttribute(value, session);
    } else if (attribute == "recvonly" || attribute == "sendonly" ||
               attribute == "sendrecv" || attribute == "inactive") {
        session.direction = attribute;
        return true;
    } else {
        // Store unknown attributes
        session.customAttributes[attribute] = value;
        return true;
    }
}

bool SDPParser::parseRTPMapAttribute(const std::string& value, SDPSession& session, bool& forPayloadType) {
    // Format: <payload type> <encoding name>/<clock rate>/<encoding params>
    // Example: 96 L24/48000/2
    auto parts = splitString(value, ' ');
    if (parts.size() < 2) {
        return false;
    }

    // An rtpmap for another of the m= line's payload types is not what the
    // stream carries, so it must not set the format (#116)
    const auto payloadType = decimal(parts[0], 127);
    if (!payloadType) {
        return false;
    }
    forPayloadType = *payloadType == session.payloadType;
    if (!forPayloadType) {
        return true;
    }

    auto formatParts = splitString(parts[1], '/');
    if (formatParts.size() < 2) {
        return false;
    }

    session.encoding = formatParts[0];

    const auto sampleRate = decimal(formatParts[1], UINT32_MAX);
    // RFC 3551: no channel count means one channel
    const auto channels = formatParts.size() >= 3 ? decimal(formatParts[2], UINT16_MAX) : std::optional<uint64_t>(1);
    if (!sampleRate || !channels) {
        return false;
    }
    session.sampleRate = static_cast<uint32_t>(*sampleRate);
    session.numChannels = static_cast<uint16_t>(*channels);

    return true;
}

bool SDPParser::parsePTimeAttribute(const std::string& value, SDPSession& session) {
    try {
        // Milliseconds, fractional allowed; anything else is an error, not 0
        char* end = nullptr;
        const double ms = std::strtod(value.c_str(), &end);
        while (end && (*end == ' ' || *end == '\t' || *end == '\r')) ++end;
        if (end == value.c_str() || (end && *end != '\0') || !std::isfinite(ms) || ms <= 0.0) {
            return false;
        }
        session.ptime = ms;
        return true;
    } catch (...) {
        return false;
    }
}

bool SDPParser::parseFrameCountAttribute(const std::string& value, SDPSession& session) {
    // RAVENNA equipment may write the range it supports, as in "1-48". That
    // doesn't say what a packet holds, so it is left out (#579). One number,
    // with or without a sign, still has to be in range
    const std::string text = trim(value);
    const size_t digits = text.find_first_of("+-") == 0 ? 1 : 0;
    if (text.empty() || text.find_first_not_of("0123456789", digits) != std::string::npos) {
        session.framecount = 0;  // parseString() works it out
        return true;
    }
    const auto framecount = decimal(text, UINT32_MAX);
    if (!framecount) {
        return false;
    }
    session.framecount = static_cast<uint32_t>(*framecount);
    return true;
}

bool SDPParser::applySourceFilters(const std::vector<std::string>& values, SDPSession& session) {
    // Format (RFC 4570): <incl|excl> IN IP4 <dst-address> <src-list>
    // Example: incl IN IP4 239.69.83.171 192.168.1.100
    std::string sender;
    bool onlyOne = true;
    for (const auto& value : values) {
        const auto parts = splitString(value, ' ');
        if (parts.size() < 5) {
            return false;
        }
        if (parts[3] != "*" && beforeSlash(parts[3]) != session.connectionAddress) {
            continue;  // for another group, such as an ST 2022-7 secondary
        }
        // The receiver can be held to one sender. It takes any if the SDP
        // allows several, or only says which to refuse
        onlyOne = onlyOne && parts[0] == "incl" && parts.size() == 5 && (sender.empty() || sender == parts[4]);
        sender = parts[4];
    }
    session.sourceAddress = onlyOne ? sender : std::string{};
    return true;
}

std::optional<SdpPtpClock> SDPParser::parsePtpReference(const std::string& value) {
    // RFC 7273 4.8 with erratum 4450: ptp=<version>:<grandmaster>[:<domain>].
    //   ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:0
    //   ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:domain-nmbr=0
    // The second is the form before the erratum, which Riedel writes. The
    // RFC is older than IEEE1588-2019: that version is taken to be written
    // like 2008, whose clock identities and domain numbers it shares.
    //
    // Not read, as neither can be compared with an IEEE 1588-2008 clock:
    // IEEE1588-2002 (domains are names, and its messages are another
    // protocol) and IEEE802.1AS (gPTP has its own domain 0 and elects its own
    // grandmaster, so neither a different nor an equal one says anything).
    std::string text = trim(value);
    SdpPtpClock reference;
    for (const char* version : {"IEEE1588-2008", "IEEE1588-2019"}) {
        const std::string prefix = std::string("ptp=") + version + ":";
        if (startsWithIgnoringCase(text, prefix)) {
            reference.version = version;
            text.erase(0, prefix.size());
            break;
        }
    }
    if (reference.version.empty()) return std::nullopt;

    reference.identity = takeClockIdentity(text);
    if (reference.identity.empty()) return std::nullopt;
    if (text.empty()) return reference;  // no domain given: taken as 0

    if (text[0] != ':') return std::nullopt;
    text.erase(0, 1);
    const std::string domainName = "domain-nmbr=";
    if (startsWithIgnoringCase(text, domainName)) text.erase(0, domainName.size());
    // A PTP domain number is one byte
    const auto domain = text.size() <= 3 ? decimal(text, UINT8_MAX) : std::nullopt;
    if (!domain) return std::nullopt;
    reference.domain = static_cast<int>(*domain);
    return reference;
}

bool SDPParser::parsePTPRefClockAttribute(const std::string& value, SDPSession& session) {
    const auto reference = parsePtpReference(value);
    if (reference && session.ptpMasterMAC.empty()) {
        session.ptpVersion = reference->version;
        session.ptpMasterMAC = reference->identity;
        session.ptpDomain = reference->domain;
        return true;
    }

    if (!reference) {
        // A 2008 domain of 256 to 999 refuses the description (#73). Nothing
        // else here does: a stream isn't lost over its clock reference
        static const std::regex domainPastRange(
            R"(ptp=IEEE1588-2008:(?:[0-9A-Fa-f]{2}-){5,7}[0-9A-Fa-f]{2}:(?:domain-nmbr=)?(\d{3})\s*$)");
        std::smatch match;
        if (std::regex_search(value, match, domainPastRange) && !decimal(match[1], UINT8_MAX)) {
            return false;
        }
    }

    // A further reference at this level (RFC 7273 allows several, all
    // equivalent), or one that can't be read
    if (session.ptpMasterMAC.empty()) {
        session.ptpDomain = -1;
    }
    const auto sameText = [](const std::string& a, const std::string& b) {
        return a.size() == b.size() && startsWithIgnoringCase(a, b);
    };
    if (reference && reference->version == session.ptpVersion && reference->domain == session.ptpDomain &&
        sameText(reference->identity, session.ptpMasterMAC)) {
        return true;  // the first grandmaster again
    }
    const std::string text = trim(value);
    auto& others = session.otherRefClocks;
    if (others.size() < kMaxOtherRefClocks && std::find(others.begin(), others.end(), text) == others.end()) {
        others.push_back(text);
    }
    return true;
}

bool SDPParser::parseMediaClockAttribute(const std::string& value, SDPSession& session) {
    session.mediaClockType = value;
    return true;
}

// ============================================================================
// Generation
// ============================================================================

std::string SDPParser::generate(const SDPSession& session) {
    // RFC 4566 5: lines end in CRLF (parsers should accept LF; not all do)
    static constexpr const char* kLineEnd = "\r\n";
    std::ostringstream sdp;

    // Version
    sdp << "v=0" << kLineEnd;

    // Origin
    sdp << generateOriginLine(session) << kLineEnd;

    // Session name and info
    sdp << "s=" << session.sessionName << kLineEnd;
    if (!session.sessionInfo.empty()) {
        sdp << "i=" << session.sessionInfo << kLineEnd;
    }

    // Connection
    sdp << generateConnectionLine(session) << kLineEnd;

    // Timing
    sdp << "t=" << session.timeStart << " " << session.timeStop << kLineEnd;

    // Media
    sdp << generateMediaLine(session) << kLineEnd;

    // Attributes
    auto attributes = generateAttributes(session);
    for (const auto& attr : attributes) {
        sdp << attr << kLineEnd;
    }

    return sdp.str();
}

std::string SDPParser::generateOriginLine(const SDPSession& session) {
    std::ostringstream line;

    std::string sessId = session.sessionIDText;
    if (sessId.empty()) {
        sessId = std::to_string(session.sessionID != 0 ? session.sessionID
                                                       : static_cast<uint64_t>(std::time(nullptr)));
    }
    const std::string version =
        session.sessionVersionText.empty() ? std::to_string(session.sessionVersion) : session.sessionVersionText;

    line << "o=" << session.originUsername
         << " " << sessId
         << " " << version
         << " " << session.originNetworkType
         << " " << session.originAddressType
         << " " << session.originAddress;

    return line.str();
}

std::string SDPParser::generateConnectionLine(const SDPSession& session) {
    std::ostringstream line;
    line << "c=" << session.connectionType
         << " " << session.connectionNetwork
         << " " << session.connectionAddress;

    // RFC 4566 5.7: an IPv4 multicast address carries its TTL, and a unicast
    // one does not. TTL 0 is written too: a reader that sees no TTL uses 32,
    // so a host-only stream would come back sending onto the network.
    if (isIPv4Multicast(session)) {
        line << "/" << static_cast<int>(session.ttl);
    }

    return line.str();
}

std::string SDPParser::generateMediaLine(const SDPSession& session) {
    std::ostringstream line;
    line << "m=" << session.mediaType
         << " " << session.port
         << " " << session.transport
         << " " << static_cast<int>(session.payloadType);
    return line.str();
}

std::vector<std::string> SDPParser::generateAttributes(const SDPSession& session) {
    std::vector<std::string> attributes;

    // rtpmap
    std::ostringstream rtpmap;
    rtpmap << "a=rtpmap:" << static_cast<int>(session.payloadType)
           << " " << session.encoding
           << "/" << session.sampleRate
           << "/" << session.numChannels;
    attributes.push_back(rtpmap.str());

    // ptime
    // Shortest exact form: 1, 0.25, 0.125, 0.333
    char ptime[32];
    std::snprintf(ptime, sizeof(ptime), "%.3f", session.ptime);
    std::string text(ptime);
    text.erase(text.find_last_not_of('0') + 1);
    if (!text.empty() && text.back() == '.') text.pop_back();
    attributes.push_back("a=ptime:" + text);

    // framecount
    attributes.push_back("a=framecount:" + std::to_string(session.framecount));

    // direction
    attributes.push_back("a=" + session.direction);

    // source-filter
    if (!session.sourceAddress.empty()) {
        std::ostringstream sourceFilter;
        sourceFilter << "a=source-filter: incl IN IP4 "
                    << session.connectionAddress << " "
                    << session.sourceAddress;
        attributes.push_back(sourceFilter.str());
    }

    // PTP reference clock
    if (session.ptpDomain >= 0 && !session.ptpMasterMAC.empty()) {
        std::ostringstream ptpRefclk;
        // AES67's form (as Dante and RAVENNA write it): the domain number
        // alone after the grandmaster, which is also RFC 7273's form since
        // erratum 4450
        ptpRefclk << "a=ts-refclk:ptp=" << session.ptpVersion << ":"
                  << session.ptpMasterMAC
                  << ":" << session.ptpDomain;
        attributes.push_back(ptpRefclk.str());
    }
    for (const auto& value : session.otherRefClocks) {
        attributes.push_back("a=ts-refclk:" + value);
    }

    // Media clock
    if (!session.mediaClockType.empty()) {
        attributes.push_back("a=mediaclk:" + session.mediaClockType);
    }

    // Custom attributes
    for (const auto& [key, value] : session.customAttributes) {
        if (value.empty()) {
            attributes.push_back("a=" + key);
        } else {
            attributes.push_back("a=" + key + ":" + value);
        }
    }

    return attributes;
}

bool SDPParser::writeFile(const SDPSession& session, const std::string& filepath) {
    std::ofstream file(filepath);
    if (!file.is_open()) {
        return false;
    }

    file << generate(session);
    return true;
}

// ============================================================================
// Validation
// ============================================================================

bool SDPParser::validate(const SDPSession& session, std::vector<std::string>* errors) {
    auto validationErrors = session.getValidationErrors();

    if (errors) {
        *errors = validationErrors;
    }

    return validationErrors.empty();
}

// ============================================================================
// Convenience Functions
// ============================================================================

SDPSession SDPParser::createDefaultTxSession(
    const std::string& name,
    const std::string& sourceIP,
    const std::string& multicastIP,
    uint16_t port,
    uint16_t numChannels,
    uint32_t sampleRate,
    const std::string& encoding
) {
    SDPSession session;

    session.sessionName = name;
    session.sessionInfo = "AES67 Stream";
    session.sessionID = static_cast<uint64_t>(std::time(nullptr));
    session.sessionVersion = 0;

    session.originUsername = "-";
    session.originAddress = sourceIP;
    session.originAddressType = "IP4";
    session.originNetworkType = "IN";

    session.connectionAddress = multicastIP;
    session.connectionType = "IN";
    session.connectionNetwork = "IP4";
    session.ttl = 32;

    session.timeStart = 0;
    session.timeStop = 0;

    session.mediaType = "audio";
    session.port = port;
    session.transport = "RTP/AVP";
    session.payloadType = 96;

    session.encoding = encoding;
    session.sampleRate = sampleRate;
    session.numChannels = numChannels;

    // Calculate ptime and framecount
    session.ptime = standardPacketTimeMs(sampleRate);
    session.framecount = framesPerPacket(session);

    session.sourceAddress = sourceIP;
    session.direction = "sendonly";

    session.ptpDomain = 0;
    session.mediaClockType = "direct=0";

    return session;
}

StreamInfo SDPParser::toStreamInfo(const SDPSession& session) {
    StreamInfo info;

    info.id = StreamID::generate();
    info.name = session.sessionName;
    info.description = session.sessionInfo;

    // Network
    info.source.ip = session.sourceAddress;
    info.source.port = 0;  // Not in SDP

    info.multicast.ip = session.connectionAddress;
    info.multicast.port = session.port;
    info.multicast.ttl = session.ttl;

    // Audio format
    if (session.encoding == "L16") {
        info.encoding = AudioEncoding::L16;
    } else if (session.encoding == "L24") {
        info.encoding = AudioEncoding::L24;
    } else {
        info.encoding = AudioEncoding::Unknown;
    }

    info.sampleRate = session.sampleRate;
    info.numChannels = session.numChannels;
    info.payloadType = session.payloadType;

    // Timing
    info.ptime = static_cast<uint32_t>(std::llround(session.ptime * 1000.0));  // microseconds
    info.framecount = session.framecount;

    // PTP
    info.ptp.domain = session.ptpDomain;
    info.ptp.masterMAC = session.ptpMasterMAC;
    info.ptp.enabled = (session.ptpDomain >= 0);

    return info;
}

SDPSession SDPParser::fromStreamInfo(const StreamInfo& info) {
    SDPSession session;

    session.sessionName = info.name;
    session.sessionInfo = info.description;
    session.sessionID = static_cast<uint64_t>(std::time(nullptr));

    session.originAddress = info.source.ip;
    session.connectionAddress = info.multicast.ip;
    session.port = info.multicast.port;
    session.ttl = info.multicast.ttl;

    switch (info.encoding) {
        case AudioEncoding::L16:
            session.encoding = "L16";
            break;
        case AudioEncoding::L24:
            session.encoding = "L24";
            break;
        default:
            session.encoding = "L24";
    }

    session.sampleRate = info.sampleRate;
    session.numChannels = info.numChannels;
    session.payloadType = info.payloadType;

    session.ptime = info.ptime / 1000.0;  // StreamInfo holds microseconds
    session.framecount = info.framecount;

    session.sourceAddress = info.source.ip;

    session.ptpDomain = info.ptp.domain;
    session.ptpMasterMAC = info.ptp.masterMAC;

    return session;
}

// ============================================================================
// Utility Functions
// ============================================================================

std::vector<std::string> SDPParser::splitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;

    while (std::getline(stream, line)) {
        // Remove \r if present (Windows line endings)
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }

    return lines;
}

std::vector<std::string> SDPParser::splitString(const std::string& str, char delimiter) {
    std::vector<std::string> parts;
    std::istringstream stream(str);
    std::string part;

    while (std::getline(stream, part, delimiter)) {
        part = trim(part);
        // A run of spaces is one separator (some senders write two). Other
        // delimiters keep empty fields, so "L24//2" is still an error. Trim
        // first: a field of only other whitespace (a tab, a form feed) is
        // empty too, or it would come back as an empty field that
        // generate() writes and a reparse then drops.
        if (delimiter == ' ' && part.empty()) {
            continue;
        }
        parts.push_back(part);
    }

    return parts;
}

std::string SDPParser::trim(const std::string& str) {
    const char* whitespace = " \t\n\r\f\v";
    size_t start = str.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return "";
    }
    size_t end = str.find_last_not_of(whitespace);
    return str.substr(start, end - start + 1);
}

bool SDPParser::startsWith(const std::string& str, const std::string& prefix) {
    return str.size() >= prefix.size() &&
           str.compare(0, prefix.size(), prefix) == 0;
}

// ============================================================================
// Clock references
// ============================================================================

namespace {

/// A PTP clock identity as 16 uppercase hex digits: a 6-byte MAC becomes
/// its EUI-64 (FF-FE in the middle). Other lengths are kept as they are.
std::string normalisedClockIdentity(const std::string& text) {
    std::string hex;
    for (const char c : text) {
        if (c != '-' && c != ':') {
            hex += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    if (hex.size() == 12) {
        hex.insert(6, "FFFE");
    }
    return hex;
}

}  // namespace

std::optional<SdpPtpClock> namedGrandmaster(const SDPSession& sdp) {
    if (!sdp.ptpMasterMAC.empty() && sdp.ptpDomain >= 0) {
        return SdpPtpClock{sdp.ptpVersion, sdp.ptpMasterMAC, sdp.ptpDomain};
    }
    // The parser puts the first one in ptpMasterMAC, but a session can be
    // made without it
    for (const auto& value : sdp.otherRefClocks) {
        if (auto reference = SDPParser::parsePtpReference(value)) return reference;
    }
    return std::nullopt;
}

RefClockCheck compareRefClock(const SDPSession& sdp, const std::string& ourGrandmaster, int ourDomain) {
    const std::string ourIdentity = normalisedClockIdentity(ourGrandmaster);
    const auto isOurs = [&](const std::string& identity, int domain) {
        return normalisedClockIdentity(identity) == ourIdentity && domain == ourDomain;
    };

    const auto named = namedGrandmaster(sdp);
    if (named && isOurs(named->identity, named->domain)) return RefClockCheck::Same;
    for (const auto& value : sdp.otherRefClocks) {
        const auto reference = SDPParser::parsePtpReference(value);
        if (reference && isOurs(reference->identity, reference->domain)) return RefClockCheck::Same;
    }
    const bool mayBeIncomplete = sdp.otherRefClocks.size() >= kMaxOtherRefClocks;
    if (named && !mayBeIncomplete) return RefClockCheck::Differs;
    return sdp.otherRefClocks.empty() ? RefClockCheck::None : RefClockCheck::Uncheckable;
}

} // namespace AES67
