import Foundation

/// The form for a new send stream
struct NewStreamForm: Equatable {
    enum Sound { case mac, apps }

    static let channelChoices = [1, 2, 4, 8, 16, 32]

    var name: String
    var channels = 2
    var sound = Sound.mac
    /// Nil until the user changes the one that the app chose
    var typedAddress: String?
}

/// More channels are sent as one stream for each 8
let channelsPerSendStream = 8

func sendStreamCount(_ channels: Int) -> Int { (channels + channelsPerSendStream - 1) / channelsPerSendStream }

/// A name that the driver takes has at most 64 bytes, and it adds the
/// channels to the name of each part, as " 121-128"
func usableStreamName(_ name: String) -> String {
    var short = singleLine(name)
    while short.utf8.count > 56 { short.removeLast() }
    return short
}

/// The samples in a packet of a new send stream: standardPacketTimeMs() in
/// Driver/SDPParser.h
func newPacketSamples(sampleRate: Double) -> Double { sampleRate == 44100 ? 48 : (sampleRate / 1000).rounded() }

/// The first of `count` addresses in a row that neither this driver nor
/// another device uses, as far as the app has seen. They are in 239.69.0.0/16,
/// the only range that Dante devices take. Macs on one network start in
/// different places, by the last number of their own address. As
/// freeSendGroup() in NetworkEngine/NewStreams.h, which knows only this driver's.
func freeSendAddress(count: Int, ownAddress: String?, taken: Set<String>) -> String? {
    let start = ownAddress?.split(separator: ".").last.flatMap { Int($0) } ?? 0
    for step in 0...255 {
        let third = (start + step) % 256
        var run = 0
        for last in 1...254 {
            run = taken.contains("239.69.\(third).\(last)") ? 0 : run + 1
            if run == count { return "239.69.\(third).\(last - count + 1)" }
        }
    }
    return nil
}

/// What the form does, with the driver and the network as they are now
struct NewStreamPlan: Equatable {
    /// Nil if there are too few in a row
    let outputs: DeviceChannels?
    /// Whether the Mac's own sound can go there: it plays on outputs 1 and 2
    let offersMacSound: Bool
    let usesMacSound: Bool
    /// Nil if none is free, or the typed one can't be used
    let address: StreamAddress?
    /// Why the typed one can't be used
    let addressProblem: String?
    /// Before the change: each as a sentence
    let warnings: [String]

    var canStart: Bool { outputs != nil && address != nil }

    /// `isMacSoundHere`: AES67 Device is the Mac's sound output already
    init(_ form: NewStreamForm, data: DriverData?, found: [FoundStream], ownAddress: String?, isMacSoundHere: Bool) {
        let streams = data?.streams ?? []
        outputs = firstFreeChannel(form.channels, .send, among: streams)
            .flatMap { DeviceChannels(first: $0, count: form.channels) }
        offersMacSound = outputs?.first == 1 && form.channels >= 2
        usesMacSound = offersMacSound && form.sound == .mac
        if let typed = form.typedAddress {
            let first = StreamAddress(typed).flatMap { $0.isMulticast ? $0 : nil }
            let parts = first?.inARow(sendStreamCount(form.channels)) ?? []
            if let first, parts.isEmpty {
                addressProblem = localized("Too few addresses up to %@", first.lastInRange)
            } else {
                addressProblem = first == nil ? localized("Not a multicast address")
                    : userOfAddress(parts, among: streams, found: found)
            }
            address = addressProblem == nil ? parts.first : nil
        } else {
            addressProblem = nil
            let taken = Set(streams.compactMap(\.entry.address) + found.compactMap(\.address))
            address = freeSendAddress(count: sendStreamCount(form.channels), ownAddress: ownAddress, taken: taken)
                .map { StreamAddress(address: $0, port: StreamAddress.usualPort) }
        }
        let getsMacSound = isMacSoundHere && !usesMacSound && (outputs?.first ?? 3) <= 2
        warnings = [stopsSound(data, samples: newPacketSamples(sampleRate: data?.status?.clock.sampleRate ?? 48000))
                        ? localized("Sound stops for a moment.") : nil,
                    usesMacSound && !isMacSoundHere ? localized("The Mac's speakers go quiet.") : nil,
                    getsMacSound ? localized("The Mac's sound goes to this stream too.") : nil].compactMap { $0 }
    }
}

private extension StreamAddress {
    private var bytes: [Int] { address.split(separator: ".").compactMap { Int($0) } }

    var lastInRange: String { (bytes.dropLast() + [255]).map(String.init).joined(separator: ".") }

    /// The addresses of `count` streams, as sendParts() in
    /// NetworkEngine/StreamSetup.cpp gives them to the parts of one. Empty if
    /// they go past the last number, which the driver refuses.
    func inARow(_ count: Int) -> [StreamAddress] {
        guard let last = bytes.last, last + count - 1 <= 255 else { return [] }
        let start = bytes.dropLast().map(String.init).joined(separator: ".")
        return (0..<count).map { StreamAddress(address: "\(start).\(last + $0)", port: port) }
    }
}

/// "239.69.20.2 used by FOH Mix", for the first of `addresses` that is in use
private func userOfAddress(_ addresses: [StreamAddress], among streams: [StreamReading],
                           found: [FoundStream]) -> String? {
    for address in addresses.map(\.address) {
        let name = streams.first { $0.entry.address == address }?.name ?? found.first { $0.address == address }?.name
        if let name { return localized("%1$@ used by %2$@", address, name) }
    }
    return nil
}

/// Longer packets than the device's output latency make the driver raise that,
/// and Core Audio then stops the sound of all apps on the device for a moment
func stopsSound(_ data: DriverData?, samples: Double) -> Bool {
    samples > Double(data?.status?.outputLatencySamples ?? 0)
}

// MARK: - Other channels for a stream

/// What the window says about the first channel that the user typed
enum MoveState: Equatable {
    case notThere(last: Int)
    case taken(DeviceChannels, by: String)
    case unchanged(DeviceChannels)
    case free(DeviceChannels)

    init(first: Int?, stream: StreamReading, among streams: [StreamReading]) {
        let count = stream.channels?.count ?? 1
        guard let first, let new = DeviceChannels(first: first, count: count) else {
            self = .notThere(last: DeviceChannels.limit - count + 1)
            return
        }
        let other = streams.first { other in
            guard other.id != stream.id, other.entry.direction == stream.entry.direction,
                  let used = other.channels else { return false }
            return used.first <= new.last && new.first <= used.last
        }
        if let other, let used = other.channels {
            self = .taken(used, by: other.name)
        } else {
            self = new == stream.channels ? .unchanged(new) : .free(new)
        }
    }

    func text(_ direction: StreamDirection) -> String {
        switch self {
        case .notThere(let last): return localized("%1$@ to %2$@", "1", "\(last)")
        case .taken(let channels, let name): return localized("%1$@ used by %2$@", channels.text, name)
        case .unchanged(let channels), .free(let channels): return channels.text(direction)
        }
    }

    var canMove: Bool {
        if case .free = self { return true }
        return false
    }

    var isProblem: Bool {
        switch self {
        case .notThere, .taken: return true
        case .unchanged, .free: return false
        }
    }
}

extension StreamChanges {
    func moveState(of stream: StreamReading) -> MoveState {
        MoveState(first: Int(typedChannel.trimmingCharacters(in: .whitespaces)), stream: stream,
                  among: model.data?.streams ?? [])
    }

    /// A send stream that isn't loaded can start on its new channels, as its
    /// old ones can be why it isn't. That counts as adding one.
    func warningOfMove(_ stream: StreamReading) -> String? {
        guard model.data?.status != nil, stream.entry.direction == .send, stream.status == nil,
              stream.entry.isEnabled else { return nil }
        return warning(ofSending: stream.entry)
    }

    /// Nil if the sound goes on when the stream starts
    func warning(ofSending entry: DriverMessage.Entry) -> String? {
        let rate = deviceRate ?? 48000
        let samples = entry.packetTimeMs.map { ($0 * rate / 1000).rounded() } ?? newPacketSamples(sampleRate: rate)
        return stopsSound(model.data, samples: samples) ? localized("Sound stops for a moment.") : nil
    }
}
