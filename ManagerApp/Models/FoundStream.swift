import Foundation

/// What `aes67ctl browse --json` prints about a stream or a device on the
/// network: see Tools/aes67ctl/BrowseJson.h. All of it comes from other
/// devices, so it is only shown as text or given to the driver.
struct FoundStream: Identifiable, Equatable {
    let id: String
    let name: String
    var address: String?
    var port: Int?
    var channels: Int?
    var sampleRate: Double?
    var sender: String?
    /// Why it can't be added, if it can't
    var problem: String?
    /// Nil if it has none that the driver can use
    var sdp: String?
}

/// A line of `aes67ctl browse --json`
enum SearchLine: Equatable {
    case found(FoundStream)
    /// macOS doesn't let the app look at the local network
    case denied

    /// Nil for a line of a newer aes67ctl
    init?(_ line: Data) {
        guard let line = try? JSONDecoder().decode(Line.self, from: line) else { return nil }
        if line.denied == true {
            self = .denied
        } else if let stream = line.stream {
            let name = singleLine(stream.name)
            self = .found(FoundStream(
                id: "\(stream.address):\(stream.port) \(stream.sender)", name: name.isEmpty ? stream.address : name,
                address: stream.address, port: stream.port, channels: stream.channels,
                sampleRate: stream.sampleRate, sender: stream.sender, problem: stream.problem.map(sentence),
                sdp: stream.sdp))
        } else if let stream = line.unreadable {
            let name = singleLine(stream.name)
            self = .found(FoundStream(id: "unreadable \(stream.sender) \(name)",
                                      name: name.isEmpty ? stream.sender : name, sender: stream.sender,
                                      problem: sentence(stream.problem)))
        } else if let device = line.silent {
            self = .found(FoundStream(id: "silent \(device.name)", name: singleLine(device.name),
                                      problem: localized("Announces no AES67 streams")))
        } else {
            return nil
        }
    }

    private struct Line: Decodable {
        struct Stream: Decodable {
            let name: String
            let address: String
            let port: Int
            let channels: Int
            let sampleRate: Double
            let sender: String
            let problem: String?
            /// Not there if the driver could never take it
            let sdp: String?
        }
        struct Unreadable: Decodable {
            let name: String
            let sender: String
            let problem: String
        }
        struct Silent: Decodable { let name: String }

        let stream: Stream?
        let unreadable: Unreadable?
        let silent: Silent?
        let denied: Bool?
    }
}

/// aes67ctl's reasons begin with a small letter
private func sentence(_ text: String) -> String {
    let line = singleLine(text)
    return line.prefix(1).uppercased() + line.dropFirst()
}

/// What stands beside a stream in the list
enum FoundState: Equatable {
    case canBeAdded
    /// It is received already
    case received(DeviceChannels?)
    case unusable(String)
}

func wrongRateText(_ rate: Double, deviceRate: Double) -> String {
    localized("%1$@ kHz, this Mac runs at %2$@ kHz", kilohertzText(rate), kilohertzText(deviceRate))
}

extension FoundStream {
    /// `deviceRate` is nil if it isn't known
    func state(among streams: [StreamReading], deviceRate: Double?) -> FoundState {
        if let own = streams.first(where: { isSame(as: $0, .receive) }) { return .received(own.channels) }
        if let reason = rateProblem(deviceRate: deviceRate) { return .unusable(reason) }
        if let problem { return .unusable(problem) }
        guard sdp != nil, let channels else { return .unusable("") }
        return firstFreeChannel(channels, .receive, among: streams) == nil
            ? .unusable(localized("Not enough free inputs")) : .canBeAdded
    }

    /// The driver refuses a stream with another rate than the device's
    func rateProblem(deviceRate: Double?) -> String? {
        guard let sampleRate, let deviceRate, abs(sampleRate - deviceRate) >= 1 else { return nil }
        return wrongRateText(sampleRate, deviceRate: deviceRate)
    }

    func isSame(as stream: StreamReading, _ direction: StreamDirection) -> Bool {
        address != nil && stream.entry.direction == direction && stream.entry.address == address
            && stream.entry.port == port
    }
}

extension FoundStream {
    /// Whether it is announced by the device that `stream` is set to, if that
    /// is known: another one can send to the same address
    func isFromSender(of stream: StreamReading) -> Bool {
        guard let own = stream.entry.sourceAddress ?? stream.entry.originAddress, own != unknownSender else {
            return true
        }
        return sender == own || origin == own
    }

    /// The address at the end of the SDP's "o=" line
    var origin: String? {
        let line = sdp?.split(whereSeparator: \.isNewline).first { $0.hasPrefix("o=") }
        return line?.split(separator: " ").last.map(String.init)
    }
}

extension FoundStream {
    /// Address and sender, for the advanced view
    var details: String? {
        let own = address.map { address in port.map { "\(address):\($0)" } ?? address }
        // An unreadable stream without a name has its sender as the name
        let parts = [own, sender == name ? nil : sender].compactMap { $0 }
        return parts.isEmpty ? nil : parts.joined(separator: ", ")
    }
}

/// The part of the Privacy settings that has the apps with access to the local network
let localNetworkSettingsAddress =
    "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_LocalNetwork"
