import Foundation

/// The driver's messages, as Docs/ControlChannel-Plan.md and
/// NetworkEngine/Control/ControlMessages.h describe them. Fields that this
/// version doesn't know are ignored.
enum DriverMessage {
    /// The major number that this app understands
    static let protocolMajor = 1

    /// Decodes a message. Throws if it isn't JSON, or a field that every
    /// driver with this protocol sends is missing.
    static func decode<Message: Decodable>(_ type: Message.Type, from text: String) throws -> Message {
        try JSONDecoder().decode(type, from: Data(text.utf8))
    }

    /// The part of "aesi" that every protocol has. Read it before `Info`.
    struct ProtocolNumber: Decodable, Equatable {
        let protocolMajor: Int
        let protocolMinor: Int?
    }

    /// "aesi": what the running driver can do
    struct Info: Decodable, Equatable {
        let protocolMajor: Int
        let protocolMinor: Int
        let commands: [String]
        /// Another one after each load of the driver, when counters begin again
        let loadID: String
    }

    // MARK: - "aess"

    /// "aess": live status
    struct Status: Decodable, Equatable {
        let madeAtMs: UInt64
        let clock: Clock
        /// Nil while PTP is off
        let ptp: Ptp?
        /// The streams the driver has loaded. The others are only in the list.
        let streams: [StreamStatus]
        /// The latency that the device reports for its outputs, in samples. Nil
        /// from a driver before `add`.
        var outputLatencySamples: Int?
    }

    struct Clock: Decodable, Equatable {
        enum Source: String, LenientEnum { case `internal`, stream, ptp, other }

        let source: Source
        let sampleRate: Double?
        let stable: Bool
        let domain: UInt32
    }

    struct Ptp: Decodable, Equatable {
        enum State: String, LenientEnum { case acquiring, locked, holdover, other }

        let state: State
        let domain: Int
        let receiving: Bool
        let grandmaster: String?
        let isGrandmaster: Bool
        let offsetSamples: Double?
        let pathDelayNs: Double?
        let ignoredGrandmaster: String?
        let otherDomain: String?
        let pathDelayReport: String?
        /// The domain that `otherDomain` names. Nil without one, and from a
        /// driver before protocol 1.2.
        var domainWithClock: Int?
        /// The BSD name of the interface that PTP uses now. Nil while it uses
        /// none, and from a driver before protocol 1.2.
        var networkInterface: String?
        /// Whether the settings name the interface. If not, PTP can move to
        /// another one. Nil from a driver before protocol 1.2.
        var fixedInterface: Bool?
        /// Whether the last packets confirm the time. Nil from a driver before
        /// protocol 1.3, which doesn't check it.
        var timeConfirmed: Bool?
        /// Nil while the time isn't confirmed, and if the driver can't tell
        var largestPossibleErrorNs: Double?
    }

    struct StreamStatus: Decodable, Equatable {
        enum State: String, LenientEnum { case running, waitingForIO, startFailed, other }

        let id: UUID
        let state: State
        /// Packets are arriving, or being sent
        let connected: Bool
        let counters: Counters
        // Nil too from a driver before protocol 1.2:
        /// The BSD name of the interface that the stream uses now. Nil while it
        /// doesn't run, and for a unicast receive stream.
        var networkInterface: String?
        /// How long it has run since its last start, when the status was made
        var runningForMs: UInt64?
        /// How long after the status was made the driver tries a failed start again
        var nextTryInMs: UInt64?

        private enum CodingKeys: CodingKey {
            case id, direction, state, connected, counters, networkInterface, runningForMs, nextTryInMs
        }

        init(id: UUID, state: State, connected: Bool, counters: Counters) {
            self.id = id
            self.state = state
            self.connected = connected
            self.counters = counters
        }

        init(from decoder: Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            id = try values.decode(UUID.self, forKey: .id)
            state = try values.decode(State.self, forKey: .state)
            connected = try values.decode(Bool.self, forKey: .connected)
            networkInterface = try values.decodeIfPresent(String.self, forKey: .networkInterface)
            runningForMs = try values.decodeIfPresent(UInt64.self, forKey: .runningForMs)
            nextTryInMs = try values.decodeIfPresent(UInt64.self, forKey: .nextTryInMs)
            switch try values.decode(StreamDirection.self, forKey: .direction) {
            case .receive: counters = .receive(try values.decode(ReceiveCounters.self, forKey: .counters))
            case .send: counters = .send(try values.decode(SendCounters.self, forKey: .counters))
            }
        }
    }

    /// Which one it is gives the stream's direction
    enum Counters: Equatable {
        case receive(ReceiveCounters)
        case send(SendCounters)
    }

    struct ReceiveCounters: Decodable, Equatable {
        var packetsReceived: UInt64 = 0
        var packetsLost: UInt64 = 0
        var malformedPackets: UInt64 = 0
        var outOfOrderPackets: UInt64 = 0
        var bytesReceived: UInt64 = 0
        var lateDrops: UInt64 = 0
        var earlyDrops: UInt64 = 0
        var foreignDrops: UInt64 = 0
        var missedPlayout: UInt64 = 0
        var reanchors: UInt64 = 0
        /// Nil before the first packet
        var lastPacketAgeMs: UInt64?
        /// How long before its playout time the latest packet of the last
        /// second arrived. 0 or less is too late. Nil without packets, and
        /// from a driver with protocol 1.0.
        var smallestMarginMs: Double?
        /// The last packet that `malformedPackets` counts, if its payload type or
        /// its size was wrong. Nil if that one was refused for another reason,
        /// also after others with a wrong format. It can be an old one: only a
        /// rising `malformedPackets` says that they arrive now. Nil too without
        /// one, and from a driver before protocol 1.2.
        var wrongFormat: WrongFormat?
    }

    /// All that a packet says about its format. It has no number of channels or bits.
    struct WrongFormat: Decodable, Equatable {
        let payloadType: Int
        /// Bytes of audio in the packet
        let payloadBytes: Int
    }

    struct SendCounters: Decodable, Equatable {
        var packetsSent: UInt64 = 0
        var sendErrors: UInt64 = 0
        var bytesSent: UInt64 = 0
        var packetsSkipped: UInt64 = 0
    }

    // MARK: - "aesl"

    /// "aesl": the streams, loaded and saved
    struct StreamList: Decodable, Equatable {
        let revision: UInt64
        let streams: [ListedStream]
    }

    struct ListedStream: Decodable, Equatable {
        let entry: Entry
        /// False if the driver can't use the entry
        let readable: Bool
        /// Nil if the stream runs or only waits for an app
        let notRunningReason: String?
    }

    // MARK: - "aesd"

    /// "aesd": the SDP of each send stream that is announced. A driver before
    /// protocol 1.2 doesn't have this message.
    struct Descriptions: Decodable, Equatable {
        let descriptions: [Description]
    }

    struct Description: Decodable, Equatable {
        let id: UUID
        /// Whole, as other devices get it
        let sdp: String
    }

    // MARK: - An entry of the list

    /// What the app shows of an entry in streams.json. A hand edit can leave
    /// out any field or give it another type, and then it is nil. Long texts
    /// are cut, so never save an entry from here.
    struct Entry: Decodable, Equatable {
        var id: UUID?
        var isEnabled = true
        var name: String?
        var direction: StreamDirection?
        var address: String?
        var port: Int?
        /// The only sender it takes packets from, if there is one
        var sourceAddress: String?
        /// The sender, as its SDP names it
        var originAddress: String?
        var payloadType: Int?
        var encoding: String?
        var sampleRate: Double?
        var channels: Int?
        var packetTimeMs: Double?
        var networkInterface: String?
        /// Counted from 0
        var firstDeviceChannel: Int?
        var deviceChannels: Int?
    }
}

extension DriverMessage.Entry {
    var isMulticast: Bool {
        var parsed = in_addr()
        guard let address, inet_pton(AF_INET, address, &parsed) == 1 else { return false }
        return UInt32(bigEndian: parsed.s_addr) >> 28 == 0xE
    }

    private enum CodingKeys: CodingKey { case enabled, networkInterface, sdp, mapping }
    private enum SDPKeys: CodingKey {
        case sessionName, direction, connectionAddress, port, sourceAddress, originAddress, payloadType, encoding
        case sampleRate, numChannels, ptime
    }
    private enum MappingKeys: CodingKey { case streamID, streamName, deviceChannelStart, deviceChannelCount }

    init(from decoder: Decoder) throws {
        self.init()
        guard let entry = try? decoder.container(keyedBy: CodingKeys.self) else { return }
        isEnabled = entry.valid(.enabled) ?? true
        networkInterface = entry.text(.networkInterface)
        if let sdp = try? entry.nestedContainer(keyedBy: SDPKeys.self, forKey: .sdp) {
            name = sdp.text(.sessionName)
            direction = sdp.text(.direction).map { ["sendonly", "sendrecv"].contains($0) ? .send : .receive }
            address = sdp.text(.connectionAddress)
            port = sdp.valid(.port)
            sourceAddress = sdp.text(.sourceAddress)
            originAddress = sdp.text(.originAddress)
            payloadType = sdp.valid(.payloadType)
            encoding = sdp.text(.encoding)
            sampleRate = sdp.valid(.sampleRate)
            channels = sdp.valid(.numChannels)
            packetTimeMs = sdp.valid(.ptime)
        }
        if let mapping = try? entry.nestedContainer(keyedBy: MappingKeys.self, forKey: .mapping) {
            // As a UUID: a hand edit can have it in capitals
            id = mapping.text(.streamID).flatMap { UUID(uuidString: $0) }
            name = name ?? mapping.text(.streamName)
            firstDeviceChannel = mapping.valid(.deviceChannelStart)
            deviceChannels = mapping.valid(.deviceChannelCount)
        }
    }
}

private extension KeyedDecodingContainer {
    /// Nil if the field is missing or has another type
    func valid<Value: Decodable>(_ key: Key) -> Value? {
        (try? decodeIfPresent(Value.self, forKey: key)) ?? nil
    }

    /// The driver writes a text that isn't set as an empty one
    func text(_ key: Key) -> String? {
        let text: String? = valid(key)
        return text?.isEmpty == false ? text : nil
    }
}

extension StreamDirection: Decodable {}

/// A name that a newer driver added becomes `other`, so that the rest of the
/// message can still be used
protocol LenientEnum: Decodable, Equatable, RawRepresentable where RawValue == String {
    static var other: Self { get }
}

extension LenientEnum {
    init(from decoder: Decoder) throws {
        self = Self(rawValue: try decoder.singleValueContainer().decode(String.self)) ?? .other
    }
}
