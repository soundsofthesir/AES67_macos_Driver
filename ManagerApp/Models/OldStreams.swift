import Foundation

/// The streams that an earlier version of this app kept for itself. The driver
/// never read them. The app offers them once and never writes the file.
struct OldStream: Identifiable, Equatable {
    /// Its place in the file
    let id: Int
    let entry: DriverMessage.Entry

    var name: String {
        StreamReading(id: "", entry: entry, isReadable: true, status: nil, activity: nil, change: nil).name
    }
    /// Nil if the file doesn't say: the first versions didn't save it
    var direction: StreamDirection? { entry.direction }

    /// The stream of the driver with the same address, if there is one
    func received(_ direction: StreamDirection, among streams: [StreamReading]) -> StreamReading? {
        streams.first {
            $0.entry.address == entry.address && $0.entry.port == entry.port && $0.entry.direction == direction
        }
    }

    /// The driver's stream that this one has become
    func current(among streams: [StreamReading]) -> StreamReading? {
        guard let direction else { return received(.receive, among: streams) ?? received(.send, among: streams) }
        return received(direction, among: streams)
    }
}

/// What stands beside a stream of an earlier version
enum OldState: Equatable {
    /// The driver has it
    case current(DeviceChannels?, StreamDirection)
    case unusable(String)
    case canBeAdded([StreamDirection])
}

extension OldStream {
    func state(among streams: [StreamReading], deviceRate: Double?) -> OldState {
        if let own = current(among: streams) { return .current(own.channels, own.entry.direction ?? .receive) }
        let wanted = direction.map { [$0] } ?? [.receive, .send]
        let problems = wanted.map { problem(adding: $0, among: streams, deviceRate: deviceRate) }
        let possible = zip(wanted, problems).filter { $0.1 == nil }.map(\.0)
        return possible.isEmpty ? .unusable(problems.first.flatMap { $0 } ?? "") : .canBeAdded(possible)
    }

    private func problem(adding direction: StreamDirection, among streams: [StreamReading],
                         deviceRate: Double?) -> String? {
        if let rate = entry.sampleRate, let deviceRate, abs(rate - deviceRate) >= 1 {
            return wrongRateText(rate, deviceRate: deviceRate)
        }
        if direction == .send && !entry.isMulticast { return localized("Not a multicast address") }
        guard let channels = entry.channels, channels > 0,
              firstFreeChannel(channels, direction, among: streams) != nil else {
            return direction == .receive ? localized("Not enough free inputs") : localized("Not enough free outputs")
        }
        return nil
    }
}

extension StreamChanges {
    func state(of stream: OldStream) -> OldState {
        stream.state(among: model.data?.streams ?? [], deviceRate: deviceRate)
    }

    func directions(toAdd stream: OldStream) -> [StreamDirection] {
        if case .canBeAdded(let directions) = state(of: stream) { return directions }
        return []
    }

    func warning(ofSending stream: OldStream) -> String? {
        directions(toAdd: stream).contains(.send) ? warning(ofSending: stream.entry) : nil
    }
}

private let largestOldFile = 1 << 20
/// As many as a driver can have channels for
private let mostOldStreams = 128

/// The old app's own file
let oldStreamsFile = FileManager.default.homeDirectoryForCurrentUser
    .appendingPathComponent("Library/Application Support/AES67Driver/config.json")

/// Empty if there is no such file, or it can't be read
func readOldStreams(_ file: URL = oldStreamsFile) -> [OldStream] {
    guard let data = readPlainFile(file.path, limit: largestOldFile),
          let saved = try? JSONDecoder().decode(OldFile.self, from: data) else { return [] }
    let streams = saved.streams.enumerated().lazy.compactMap { index, stream -> OldStream? in
        guard let stream = stream.value,
              let address = StreamAddress("\(stream.multicastIP.trimmingCharacters(in: .whitespacesAndNewlines))"
                                              + ":\(stream.port)") else { return nil }
        return OldStream(id: index, entry: DriverMessage.Entry(
            name: usableStreamName(stream.name), direction: stream.direction.flatMap(StreamDirection.init),
            address: address.address, port: address.port, payloadType: stream.payloadType,
            encoding: singleLine(stream.encoding), sampleRate: stream.sampleRate, channels: stream.numChannels,
            packetTimeMs: stream.packetTimeMs))
    }
    return Array(streams.prefix(mostOldStreams))
}

private struct OldFile: Decodable {
    let streams: [Lenient]

    /// One damaged stream doesn't hide the others
    struct Lenient: Decodable {
        let value: Stream?
        init(from decoder: Decoder) { value = try? Stream(from: decoder) }
    }

    struct Stream: Decodable {
        let name: String
        let multicastIP: String
        let port: Int
        let direction: String?
        let encoding: String
        let sampleRate: Double
        let numChannels: Int
        let payloadType: Int
        let packetTimeMs: Double?
    }
}
