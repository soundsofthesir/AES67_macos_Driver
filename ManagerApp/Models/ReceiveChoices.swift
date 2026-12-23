import Foundation

/// The first of `count` free channels in a row, counted from 1. Those of
/// `except` count as free.
func firstFreeChannel(_ count: Int, _ direction: StreamDirection, among streams: [StreamReading],
                      except: String? = nil) -> Int? {
    channelBlocks(streams.filter { $0.id != except }, direction: direction)
        .first { $0.streamID == nil && $0.channels.count >= count }?.channels.first
}

func areFree(_ channels: DeviceChannels, _ direction: StreamDirection, among streams: [StreamReading],
             except: String?) -> Bool {
    channelBlocks(streams.filter { $0.id != except }, direction: direction).contains {
        $0.streamID == nil && $0.channels.first <= channels.first && $0.channels.last >= channels.last
    }
}

/// The interface for a new stream and for the search, as the driver takes it:
/// a name such as "en0". The one of PTP comes first, as the audio is on the
/// network of its clock, then those of the other streams.
func chosenInterface(_ data: DriverData?, local: [String]) -> String? {
    let clock = [data?.status?.ptp?.networkInterface, data?.ptpInterface].compactMap { $0 }
    let used = clock + (data?.usedInterfaces ?? [])
    let ethernetFirst = local.filter { $0.hasPrefix("en") } + local.filter { !$0.hasPrefix("en") }
    return (used + ethernetFirst).first(where: isInterfaceName)
}

/// Streams can be set to an address instead
private func isInterfaceName(_ text: String) -> Bool {
    (1...15).contains(text.utf8.count) && text.utf8.allSatisfy { isLetterOrDigit($0) }
}

private func isLetterOrDigit(_ byte: UInt8) -> Bool {
    switch UnicodeScalar(byte) {
    case "a"..."z", "A"..."Z", "0"..."9": return true
    default: return false
    }
}

// MARK: - SDP

/// The driver refuses a longer one
let longestSDP = 8 << 10

/// What the app shows of an SDP before it is added. Only the driver's
/// SDPParser decides whether the stream can be received.
struct SDPPreview: Equatable {
    let name: String
    let channels: Int?

    var text: String {
        [name.isEmpty ? nil : name, channels.map { localized("%lld ch", $0) }].compactMap { $0 }.joined(separator: ", ")
    }

    /// Nil if the text has no audio stream, or is one that no request can have
    init?(_ sdp: String) {
        guard sdp.utf8.count <= longestSDP,
              !sdp.utf8.contains(where: { $0 < 32 && ![9, 10, 13].contains($0) || $0 == 127 }) else { return nil }
        let lines = sdp.split(whereSeparator: \.isNewline).map { $0.trimmingCharacters(in: .whitespaces) }
        guard let start = lines.firstIndex(where: { $0.hasPrefix("m=audio ") }) else { return nil }
        let audio = lines[(start + 1)...].prefix { !$0.hasPrefix("m=") }
        name = singleLine(lines.first { $0.hasPrefix("s=") }.map { String($0.dropFirst(2)) } ?? "")
        // "m=audio 5004 RTP/AVP 98" and "a=rtpmap:98 L24/48000/8"
        let type = lines[start].split(separator: " ").dropFirst(3).first ?? ""
        let format = audio.first { $0.hasPrefix("a=rtpmap:\(type) ") }?.split(separator: " ").dropFirst().first
        let parts = format?.split(separator: "/") ?? []
        channels = parts.count == 2 ? 1 : parts.count > 2 ? Int(parts[2]) : nil
    }
}

/// The text of an SDP file, or nil if it is too long or isn't text
func readSDPFile(_ url: URL) -> String? {
    guard let file = try? FileHandle(forReadingFrom: url),
          let data = try? file.read(upToCount: longestSDP + 1), data.count <= longestSDP else { return nil }
    return String(data: data, encoding: .utf8)
}

/// An IPv4 address, with a port or without: "239.69.20.1:5004"
struct StreamAddress: Equatable {
    static let usualPort = 5004
    let address: String
    let port: Int

    init(address: String, port: Int) {
        self.address = address
        self.port = port
    }

    init?(_ text: String) {
        let parts = text.trimmingCharacters(in: .whitespaces).split(separator: ":", omittingEmptySubsequences: false)
        var parsed = in_addr()
        guard let first = parts.first, parts.count <= 2, inet_pton(AF_INET, String(first), &parsed) == 1,
              parsed.s_addr != 0 else { return nil }
        guard let port = parts.count == 1 ? Self.usualPort : Int(parts[1]),
              (1...65535).contains(port) else { return nil }
        self.init(address: String(first), port: port)
    }
}

extension StreamAddress {
    var isMulticast: Bool { DriverMessage.Entry(address: address).isMulticast }
}

/// An SDP for a stream without one. `entry` has at least an address and channels.
func sdpText(for entry: DriverMessage.Entry) -> String? {
    guard let address = entry.address, let channels = entry.channels else { return nil }
    guard let rate = Int(exactly: entry.sampleRate ?? 48000) else { return nil }
    let type = entry.payloadType ?? 97
    // Only a multicast address has a TTL
    let group = entry.isMulticast ? "\(address)/32" : address
    var lines = ["v=0", "o=- 1 1 IN IP4 \(entry.originAddress ?? unknownSender)",
                 "s=\(singleLine(entry.name ?? address))", "c=IN IP4 \(group)", "t=0 0",
                 "m=audio \(entry.port ?? StreamAddress.usualPort) RTP/AVP \(type)",
                 "a=rtpmap:\(type) \(entry.encoding ?? "L24")/\(rate)/\(channels)",
                 "a=ptime:\(String(format: "%g", entry.packetTimeMs ?? 1))", "a=recvonly"]
    if let source = entry.sourceAddress { lines.append("a=source-filter: incl IN IP4 \(address) \(source)") }
    return lines.map { $0 + "\r\n" }.joined()
}

/// The sender of a stream that was added by its address
let unknownSender = "0.0.0.0"
