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
    case packetTime(String)
    case ptpDomain(String)

    var errorDescription: String? {
        switch self {
        case .empty: return localized("The SDP is empty")
        case .noAudio: return localized("The SDP has no audio (m=audio line)")
        case .audioDisabled: return localized("The audio in the SDP is turned off (port 0)")
        case .port(let text): return localized("Invalid port: %@", text)
        case .payloadType(let text): return localized("Payload type must be 96-127: %@", text)
        case .noFormat: return localized("The SDP has no audio format (a=rtpmap line)")
        case .encoding(let text): return localized("Unsupported encoding: %@", text)
        case .sampleRate(let text): return localized("Invalid sample rate: %@", text)
        case .channelCount(let text): return localized("Invalid channel count: %@", text)
        case .noAddress: return localized("The SDP has no address (c= line)")
        case .address(let text): return localized("Invalid address: %@", text)
        case .ttl(let text): return localized("Invalid TTL: %@", text)
        case .packetTime(let text): return localized("Invalid packet time: %@", text)
        case .ptpDomain(let text): return localized("Invalid PTP domain: %@", text)
        }
    }
}

/// The stream an SDP describes. Reads the first m=audio section only, and
/// refuses the formats the driver refuses (SDPParser in Driver/SDPParser.cpp).
func parseSDP(_ text: String, fallbackName: String) throws -> StreamInfo {
    let lines = SDPLines(text)
    guard !lines.session.isEmpty || !lines.media.isEmpty else { throw SDPProblem.empty }
    guard let mediaLine = lines.media.first else { throw SDPProblem.noAudio }

    let media = try parseMediaLine(mediaLine)
    let format = try parseFormat(lines.media, payloadType: media.payloadType)
    let connection = try parseConnection(lines.first("c="))
    let name = lines.first("s=") ?? ""

    return StreamInfo(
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
        packetTimeMs: try parsePacketTime(lines, sampleRate: format.sampleRate),
        ptpDomain: try parsePTPDomain(lines)
    )
}

/// The lines before the first m= line, and those of the first audio section.
private struct SDPLines {
    let session: [String]
    let media: [String]

    init(_ text: String) {
        let lines = text.components(separatedBy: .newlines)
            .map { packetTimeWithColon($0.trimmingCharacters(in: .whitespaces)) }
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

/// `a=ptime 0.125`, as Merging's guide writes it (#579), with the colon that
/// belongs there. As in the driver, a colon may follow the number. Any other
/// line, also one without a number, stays as it is.
private func packetTimeWithColon(_ line: String) -> String {
    let fields = sdpFields(line.hasSuffix(":") ? String(line.dropLast()) : line)
    guard fields.count == 2, fields[0] == "a=ptime",
          let packetTime = Double(fields[1]), packetTime.isFinite, packetTime > 0 else { return line }
    return "a=ptime:" + fields[1]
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
    guard streamAddressProblem(parts[0], direction: .receive) == nil else {
        throw SDPProblem.address(parts[0])
    }
    guard parts.count > 1 else { return (parts[0], 32) }
    guard let ttl = UInt8(parts[1]) else { throw SDPProblem.ttl(parts[1]) }
    return (parts[0], ttl)
}

/// Reads `a=ptime:<milliseconds>`. 1 ms, the AES67 default, without that line,
/// unless the sender's `a=framecount:<fewest>-<most>` has no room for it.
private func parsePacketTime(_ lines: SDPLines, sampleRate: UInt32) throws -> Double {
    guard let text = lines.first("a=ptime:") else {
        // The driver's receiver drops packets of another length, so a wrong
        // guess would leave the stream silent
        let counts = sdpValues(lines.session, "a=framecount:") + sdpValues(lines.media, "a=framecount:")
        if let count = counts.last, let range = frameRange(count), !holdsOneMillisecond(range, sampleRate: sampleRate) {
            throw SDPProblem.packetTime("a=framecount:" + count)
        }
        return 1.0
    }
    guard let packetTime = parsePacketTime("ptime:" + text, sampleRate: sampleRate) else {
        throw SDPProblem.packetTime(text)
    }
    return packetTime
}

/// "1-48" as a range, or nil when `text` isn't one.
private func frameRange(_ text: String) -> ClosedRange<Int>? {
    let ends = text.filter { !$0.isWhitespace }.components(separatedBy: "-").map { UInt32($0) }
    guard ends.count == 2, let first = ends[0], let second = ends[1] else { return nil }
    return Int(min(first, second))...Int(max(first, second))
}

/// Whether a packet of 1 ms can have a number of frames in `range`: fitsRange
/// in Driver/SDPParser.cpp. AES67's "1 ms" at 44.1 kHz is 48 frames (#522).
private func holdsOneMillisecond(_ range: ClosedRange<Int>, sampleRate: UInt32) -> Bool {
    let frames = packetFrameRange(sampleRate: sampleRate, packetTimeMs: 1)
    return (frames.fewest <= range.upperBound && frames.most >= range.lowerBound)
        || (sampleRate == 44100 && range.contains(48))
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

// MARK: - Export

/// The SDP of `stream`. parseSDP reads the same stream from it, and the
/// driver's parser accepts it (testManagerExport in Tests/TestSDPParser.cpp).
/// `address` is the one that the stream is sent from, or nil without a likely one.
func sdpText(for stream: StreamInfo, address: String? = nil,
             sessionID: Int = Int(Date().timeIntervalSince1970)) -> String {
    let name = singleLine(stream.name)
    let description = singleLine(stream.description ?? "")
    // Only a multicast address has a TTL (RFC 4566 5.7)
    let ttl = ipv4Address(stream.multicastIP).map(isMulticast) == true ? "/\(stream.ttl)" : ""
    var packetTime = "\(stream.packetTimeMs)"
    if packetTime.hasSuffix(".0") { packetTime.removeLast(2) }

    var lines = ["v=0", "o=- \(sessionID) 1 IN IP4 \(address ?? "127.0.0.1")", "s=\(name.isEmpty ? "-" : name)"]
    if !description.isEmpty { lines.append("i=\(description)") }
    lines += [
        "c=IN IP4 \(stream.multicastIP)\(ttl)",
        "t=0 0",
        // a=ts-refclk also needs the grandmaster, which the app doesn't know
        "a=clock-domain:PTPv2 \(stream.ptpDomain)",
        "m=audio \(stream.port) RTP/AVP \(stream.payloadType)",
        "a=rtpmap:\(stream.payloadType) \(stream.encoding)/\(stream.sampleRate)/\(stream.numChannels)",
        "a=ptime:\(packetTime)",
        "a=recvonly"  // what a receiver does with the stream, as the driver announces it
    ]
    return lines.map { $0 + "\r\n" }.joined()  // CRLF, as RFC 4566 asks
}

/// The address that `stream` is probably sent from: this Mac sends it and has
/// one address. The app doesn't know which interface the driver uses, so the
/// address is wrong if that one is unplugged while Wi-Fi, say, is up.
func senderAddress(of stream: StreamInfo, macAddresses: [String]) -> String? {
    guard stream.direction == .send, macAddresses.count == 1 else { return nil }
    return macAddresses[0]
}

/// A line break in a name would start a new SDP line, and the driver refuses NUL
private func singleLine(_ text: String) -> String {
    text.components(separatedBy: CharacterSet.newlines.union(CharacterSet(charactersIn: "\0")))
        .filter { !$0.isEmpty }
        .joined(separator: " ")
        .trimmingCharacters(in: .whitespaces)
}
