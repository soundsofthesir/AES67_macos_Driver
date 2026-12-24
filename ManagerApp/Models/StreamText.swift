import Foundation

enum StreamDirection: String {
    case send, receive
}

/// What is wrong with a stream now
enum StreamFault: Equatable {
    /// `seconds` is the driver's figure, and nil if no packet has ever come
    case noPackets(seconds: Int?)
    case wrongFormat
    case couldNotStart(reason: String?)
    case noNetwork

    /// The reason has a line of its own
    var text: String {
        switch self {
        case .noPackets(let seconds?): return localized("No packets for %@", durationText(seconds))
        case .noPackets(nil): return localized("No packets")
        case .wrongFormat: return localized("Wrong format")
        case .couldNotStart: return localized("Could not start")
        case .noNetwork: return localized("No network")
        }
    }
}

/// "12 s", "3 min" or "2 h"
func durationText(_ seconds: Int) -> String {
    switch seconds {
    case ..<60: return localized("%lld s", max(0, seconds))
    case ..<3600: return localized("%lld min", seconds / 60)
    default: return localized("%lld h", seconds / 3600)
    }
}

/// A line of facts, as "Format" and "L24, 48 kHz, 1 ms"
struct Fact: Equatable, Identifiable {
    let label: String
    let value: String
    var id: String { label }
}

/// Names and reasons can hold line breaks and other control characters. Marks
/// for the text direction could turn the text around a name.
func singleLine(_ text: String) -> String {
    var line = String.UnicodeScalarView()
    for scalar in text.unicodeScalars {
        switch scalar.properties.generalCategory {
        case .control, .lineSeparator, .paragraphSeparator: line.append(" ")
        case .format where directionMarks.contains { $0 ~= scalar.value }: break
        default: line.append(scalar)
        }
    }
    return String(line).split(separator: " ").joined(separator: " ")
}

/// Those that the driver refuses in a send stream's name
private let directionMarks: [ClosedRange<UInt32>] = [0x202A...0x202E, 0x2066...0x2069]

/// "44.1" for 44100 Hz
func kilohertzText(_ sampleRate: Double) -> String {
    (sampleRate / 1000).formatted(.number.precision(.fractionLength(0...3)).locale(textLocale ?? .current))
}

extension StreamReading {
    var name: String {
        let name = entry.name.map(singleLine) ?? ""
        return name.isEmpty ? entry.address ?? localized("Unnamed stream") : name
    }

    /// Nil if the entry has none that the device has
    var channels: DeviceChannels? {
        guard let start = entry.firstDeviceChannel, (0..<DeviceChannels.limit).contains(start),
              let count = entry.deviceChannels ?? entry.channels else { return nil }
        return DeviceChannels(first: start + 1, count: count)
    }

    var fault: StreamFault? {
        switch activity {
        case .noPackets:
            guard case .receive(let counters) = status?.counters else { return .noPackets(seconds: nil) }
            return .noPackets(seconds: counters.lastPacketAgeMs.map { Int(min($0, UInt64(Int32.max)) / 1000) })
        case .wrongFormat: return .wrongFormat
        case .failedToStart(let reason): return .couldNotStart(reason: reason.map(singleLine))
        case .noNetwork: return .noNetwork
        case .playing, .waitingForApp, .turnedOff, nil: return nil
        }
    }

    /// The second line in the sidebar while there is no fault
    var rowText: String {
        if activity == .turnedOff { return localized("Off") }
        guard let channels, let direction = entry.direction else { return "" }
        return channels.text(direction)
    }

    /// `rowText`, or the fault, for VoiceOver
    var spokenRowText: String {
        if let fault { return fault.text }
        guard activity != .turnedOff, let channels, let direction = entry.direction else { return rowText }
        return channels.spokenText(direction)
    }

    /// What is known about the fault, under its name
    func faultFacts(among streams: [StreamReading]) -> [Fact] {
        switch fault {
        case .noPackets:
            let others = streams.filter { $0.id != id && $0.entry.direction == .receive }.compactMap(\.activity)
            if others.contains(.playing) {
                return [Fact(label: localized("Other streams"), value: localized("Arriving"))]
            }
            return others.contains(.noPackets)
                ? [Fact(label: localized("Other streams"), value: localized("Not arriving"))] : []
        case .wrongFormat:
            return formatFacts
        case .couldNotStart(let reason):
            return [reason.map { Fact(label: localized("Reason"), value: $0) },
                    nextTryText.map { Fact(label: localized("Next try"), value: $0) }].compactMap { $0 }
        case .noNetwork, nil: return []
        }
    }

    /// The time counts down to 0 and stays there until the driver has tried
    private var nextTryText: String? {
        guard let wait = status?.nextTryInMs else { return nil }
        let seconds = Int(min(wait, UInt64(Int32.max)) + 999) / 1000
        return seconds == 0 ? localized("Now") : localized("In %@", durationText(seconds))
    }

    /// What the stream expects and what arrives, only where they are known to
    /// differ. The size of a packet doesn't say how many channels it has:
    /// 2 channels for 1 ms are as many bytes as 1 channel for 2 ms. So the
    /// channels are there with the size.
    private var formatFacts: [Fact] {
        guard case .receive(let counters) = status?.counters, let wrong = counters.wrongFormat else { return [] }
        var expected: [String] = []
        var sent: [String] = []
        let bytes = entry.bytesPerPacket
        let isOtherType = wrong.payloadType != entry.payloadType
        if isOtherType {
            let type = wrong.payloadType
            sent.append(localized("payload type %@", "\(type)"))
            if let own = entry.payloadType { expected.append(localized("payload type %@", "\(own)")) }
        }
        // Without a size to compare with, it is wrong if nothing else is
        if bytes.map({ $0 != wrong.payloadBytes }) ?? !(isOtherType && entry.payloadType != nil) {
            sent.append(localized("%@ bytes per packet", countText(UInt64(clamping: wrong.payloadBytes))))
            if let channels = entry.channels { expected.append(localized("%lld ch", channels)) }
            if let bytes { expected.append(localized("%@ bytes per packet", countText(UInt64(clamping: bytes)))) }
        }
        return [Fact(label: localized("Set up as"), value: expected.joined(separator: ", ")),
                Fact(label: localized("Sent as"), value: sent.joined(separator: ", "))].filter { !$0.value.isEmpty }
    }

    /// Address, sender and format, for the advanced view
    var networkFacts: [Fact] {
        var facts: [Fact] = []
        if let address = entry.address {
            // A port has no thousands separator
            facts.append(Fact(label: localized("Address"), value: entry.port.map { "\(address):\($0)" } ?? address))
        }
        if entry.direction == .receive, let sender = entry.sourceAddress ?? entry.originAddress,
           sender != unknownSender {
            facts.append(Fact(label: localized("Sender"), value: sender))
        }
        let format = [entry.encoding, entry.sampleRate.map { localized("%@ kHz", kilohertzText($0)) },
                      entry.packetTimeMs.map { localized("%@ ms", String(format: "%g", $0)) }].compactMap { $0 }
        if !format.isEmpty { facts.append(Fact(label: localized("Format"), value: format.joined(separator: ", "))) }
        return facts
    }
}

private extension DriverMessage.Entry {
    /// Bytes of audio in each packet. Nil if the driver takes more than one
    /// size: at 44.1 kHz, or if the packet time isn't a whole number of
    /// samples. See packetFrameRange() in Driver/SDPParser.h.
    var bytesPerPacket: Int? {
        guard let sampleRate, sampleRate != 44100, let packetTimeMs, let channels, channels > 0,
              let bytesPerSample = ["L16": 2, "L24": 3][encoding ?? ""] else { return nil }
        let samples = sampleRate * packetTimeMs / 1000
        guard samples >= 1, abs(samples - samples.rounded()) < 0.05 else { return nil }
        return Int(exactly: samples.rounded() * Double(channels) * Double(bytesPerSample))
    }
}

/// The streams as the sidebar has them
struct StreamGroups: Equatable {
    let receive: [StreamReading]
    let send: [StreamReading]
    /// Entries edited by hand, without a direction that can be read
    let other: [StreamReading]

    init(_ streams: [StreamReading]) {
        func group(_ direction: StreamDirection?) -> [StreamReading] {
            inChannelOrder(streams.filter { $0.entry.direction == direction }, channels: \.channels)
        }
        receive = group(.receive)
        send = group(.send)
        other = group(nil)
    }

    var all: [StreamReading] { receive + send + other }
    var isWaitingForApp: Bool { receive.contains { $0.activity == .waitingForApp } }
}
