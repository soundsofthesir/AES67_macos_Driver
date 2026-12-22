import Foundation

/// Why an SDP can't be imported.
enum SDPProblem: LocalizedError, Equatable {
    case empty
    case noAudio
    case audioDisabled
    case port(String)
    case payloadType(String)
    case noFormat
    case encoding(String)
    case sampleRate(String)
    case channelCount(String)
    case noAddress
    case address(String)
    case ttl(String)
    case ptpDomain(String)

    var errorDescription: String? {
        switch self {
        case .empty: return "The SDP is empty"
        case .noAudio: return "The SDP has no audio (m=audio line)"
        case .audioDisabled: return "The audio in the SDP is turned off (port 0)"
        case .port(let text): return "Invalid port: \(text)"
        case .payloadType(let text): return "Payload type must be 96-127: \(text)"
        case .noFormat: return "The SDP has no audio format (a=rtpmap line)"
        case .encoding(let text): return "Unsupported encoding: \(text)"
        case .sampleRate(let text): return "Invalid sample rate: \(text)"
        case .channelCount(let text): return "Invalid channel count: \(text)"
        case .noAddress: return "The SDP has no address (c= line)"
        case .address(let text): return "Invalid address: \(text)"
        case .ttl(let text): return "Invalid TTL: \(text)"
        case .ptpDomain(let text): return "Invalid PTP domain: \(text)"
        }
    }
}

struct ImportedSDP {
    var stream: StreamInfo
    var packetTimeMs: Double
}

/// The stream an SDP describes. Reads the first m=audio section only, and
/// refuses the formats the driver refuses (SDPParser in Driver/SDPParser.cpp).
func parseSDP(_ text: String, fallbackName: String) throws -> ImportedSDP {
    let lines = SDPLines(text)
    guard !lines.session.isEmpty || !lines.media.isEmpty else { throw SDPProblem.empty }
    guard let mediaLine = lines.media.first else { throw SDPProblem.noAudio }

    let media = try parseMediaLine(mediaLine)
    let format = try parseFormat(lines.media, payloadType: media.payloadType)
    let connection = try parseConnection(lines.first("c="))
    let name = lines.first("s=") ?? ""

    let stream = StreamInfo(
        id: UUID(),
        name: name.isEmpty || name == "-" ? fallbackName : name,
        description: lines.first("i=").flatMap { $0.isEmpty ? nil : $0 },
        multicastIP: connection.address,
        port: media.port,
        ttl: connection.ttl,
        encoding: format.encoding,
        sampleRate: format.sampleRate,
        numChannels: format.channels,
        payloadType: media.payloadType,
        ptpDomain: try parsePTPDomain(lines)
    )
    let packetTime = lines.first("a=ptime:").flatMap { parsePacketTime("ptime:" + $0, sampleRate: format.sampleRate) }
    return ImportedSDP(stream: stream, packetTimeMs: packetTime ?? 1.0)
}

/// The lines before the first m= line, and those of the first audio section.
private struct SDPLines {
    let session: [String]
    let media: [String]

    init(_ text: String) {
        let lines = text.components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
        session = Array(lines.prefix { !$0.hasPrefix("m=") })
        let audio = lines.drop { sdpFields($0).first != "m=audio" }
        media = Array(audio.prefix(1) + audio.dropFirst().prefix { !$0.hasPrefix("m=") })
    }

    /// The first line that starts with `prefix`, without it. The audio
    /// section's own line comes before one for the whole session.
    func first(_ prefix: String) -> String? {
        sdpValues(media, prefix).first ?? sdpValues(session, prefix).first
    }
}

private func sdpValues(_ lines: [String], _ prefix: String) -> [String] {
    lines.filter { $0.hasPrefix(prefix) }
        .map { $0.dropFirst(prefix.count).trimmingCharacters(in: .whitespaces) }
}

private func sdpFields(_ text: String) -> [String] {
    text.split(whereSeparator: \.isWhitespace).map(String.init)
}

/// Reads `m=audio <port>[/<count>] <protocol> <payload type> ...`
private func parseMediaLine(_ line: String) throws -> (port: UInt16, payloadType: UInt8) {
    let fields = sdpFields(line)
    let portText = fields.count > 1 ? fields[1] : ""
    guard let port = UInt16(portText.components(separatedBy: "/")[0]) else { throw SDPProblem.port(portText) }
    guard port > 0 else { throw SDPProblem.audioDisabled }

    let typeText = fields.count > 3 ? fields[3] : ""
    guard let payloadType = UInt8(typeText), (96...127).contains(payloadType) else {
        throw SDPProblem.payloadType(typeText)
    }
    return (port, payloadType)
}

/// Reads `a=rtpmap:<payload type> <encoding>/<rate>[/<channels>]`. A line for
/// another payload type is not what the stream carries.
private func parseFormat(_ media: [String], payloadType: UInt8) throws
    -> (encoding: String, sampleRate: UInt32, channels: UInt16) {
    let formats = sdpValues(media, "a=rtpmap:").map(sdpFields)
    guard let fields = formats.first(where: { $0.count > 1 && UInt8($0[0]) == payloadType }) else {
        throw SDPProblem.noFormat
    }
    let parts = fields[1].components(separatedBy: "/")
    guard parts[0] == "L16" || parts[0] == "L24" else { throw SDPProblem.encoding(parts[0]) }

    let rateText = parts.count > 1 ? parts[1] : ""
    guard let sampleRate = UInt32(rateText), sampleRate > 0 else { throw SDPProblem.sampleRate(rateText) }

    // No channel count means one channel (RFC 3551)
    let channelText = parts.count > 2 ? parts[2] : "1"
    guard let channels = UInt16(channelText) else { throw SDPProblem.channelCount(channelText) }
    return (parts[0], sampleRate, channels)
}

/// Reads `IN IP4 <address>[/<ttl>]`
private func parseConnection(_ line: String?) throws -> (address: String, ttl: UInt8) {
    guard let line else { throw SDPProblem.noAddress }
    let fields = sdpFields(line)
    guard fields.count > 2, fields[1] == "IP4" else { throw SDPProblem.address(line) }

    let parts = fields[2].components(separatedBy: "/")
    var address = in_addr()
    guard inet_pton(AF_INET, parts[0], &address) == 1,
          (1...239).contains(UInt32(bigEndian: address.s_addr) >> 24) else {
        throw SDPProblem.address(parts[0])
    }
    guard parts.count > 1 else { return (parts[0], 32) }
    guard let ttl = UInt8(parts[1]) else { throw SDPProblem.ttl(parts[1]) }
    return (parts[0], ttl)
}

/// The domain in the first PTP `a=ts-refclk:` line, or else in
/// `a=clock-domain:PTPv2 <domain>`. 0 when neither gives one.
private func parsePTPDomain(_ lines: SDPLines) throws -> Int {
    let mediaClocks = sdpValues(lines.media, "a=ts-refclk:")
    let clocks = mediaClocks.isEmpty ? sdpValues(lines.session, "a=ts-refclk:") : mediaClocks
    // The grandmaster is 6 or 8 bytes, then ":<domain>" or ":domain-nmbr=<domain>"
    let grandmaster = #"^ptp=IEEE1588-20(08|19):([0-9A-F]{2}[-:]){5}(([0-9A-F]{2}[-:]){2})?[0-9A-F]{2}(?=:|$)"#
    let options: String.CompareOptions = [.regularExpression, .caseInsensitive]
    for clock in clocks {
        guard let match = clock.range(of: grandmaster, options: options) else { continue }
        let rest = clock[match.upperBound...]
        guard !rest.isEmpty else { return 0 }
        return try ptpDomain(rest.replacingOccurrences(of: "^:(domain-nmbr=)?", with: "", options: options))
    }

    let domain = (lines.first("a=clock-domain:") ?? lines.first("a=ptp-domain:")).flatMap { sdpFields($0).last }
    guard let domain, Int(domain) != nil else { return 0 }
    return try ptpDomain(domain)
}

private func ptpDomain(_ text: String) throws -> Int {
    guard let domain = UInt8(text) else { throw SDPProblem.ptpDomain(text) }
    return Int(domain)
}
