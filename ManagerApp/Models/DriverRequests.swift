import Foundation

/// A change that the driver makes on request, as "aesq" takes it. The fields
/// are in NetworkEngine/Control/ChangeRequests.h.
enum StreamChange: Equatable {
    /// The driver takes the first free inputs without `firstInput`, which counts from 1
    case receive(sdp: String, interface: String, firstInput: Int?)
    /// Puts the stream of an SDP, with that number of channels, in the place of
    /// one that is received. That one keeps its ID and what the user has set.
    case replace(UUID, sdp: String, channels: Int)
    case send(NewSendStream, interface: String)
    case remove([UUID])
    /// Gives a stream other channels, from `first`, which counts from 1
    case move(UUID, first: Int)

    var command: String {
        switch self {
        case .receive, .replace, .send: return "add"
        case .remove: return "remove"
        case .move: return "remap"
        }
    }

    /// The request's JSON. `revision` is the one of the list that the user saw.
    func json(revision: UInt64) -> String {
        var fields = [("command", jsonText(command)), ("revision", "\(revision)")]
        switch self {
        case .receive(let sdp, let interface, let firstInput):
            fields += [("direction", jsonText("receive")), ("networkInterface", jsonText(interface))]
            if let firstInput { fields.append(("deviceChannelStart", "\(firstInput - 1)")) }
            fields.append(("sdp", jsonText(sdp)))
        case .replace(let id, let sdp, _):
            // Without an interface and channels: the old ones stay, if they are free
            fields += [("direction", jsonText("receive")),
                       ("replacesStreamID", jsonText(id.uuidString.lowercased())), ("sdp", jsonText(sdp))]
        case .send(let stream, let interface):
            fields += [("direction", jsonText("send")), ("networkInterface", jsonText(interface))]
            if let first = stream.firstOutput { fields.append(("deviceChannelStart", "\(first - 1)")) }
            fields += [("sessionName", jsonText(stream.name)), ("numChannels", "\(stream.channels)"),
                       ("connectionAddress", jsonText(stream.address.address)), ("port", "\(stream.address.port)")]
            if let time = stream.packetTimeMs { fields.append(("ptime", String(format: "%g", time))) }
            fields.append(("ttl", "32"))
        case .move(let id, let first):
            fields += [("streamID", jsonText(id.uuidString.lowercased())), ("deviceChannelStart", "\(first - 1)")]
        case .remove(let ids):
            let list = ids.map { jsonText($0.uuidString.lowercased()) }.joined(separator: ", ")
            fields.append(("streamIDs", "[\(list)]"))
        }
        return "{\n" + fields.map { "\"\($0.0)\": \($0.1)" }.joined(separator: ",\n") + "\n}"
    }
}

/// The driver takes the device's rate, and makes a stream for each 8 channels
struct NewSendStream: Equatable {
    let name: String
    let channels: Int
    let address: StreamAddress
    /// Counted from 1. The driver takes the first free ones without it.
    var firstOutput: Int?
    /// The driver takes the standard one for the rate without it
    var packetTimeMs: Double?
}

extension StreamChange {
    /// The streams that it added, if `streams` has the change and `earlier`
    /// hasn't. Nil if it wasn't made.
    func result(from earlier: [StreamReading], to streams: [StreamReading]) -> [UUID]? {
        switch self {
        case .receive(let sdp, _, _):
            let added = streams.filter { stream in
                stream.entry.direction == .receive && stream.entry.isIn(sdp) && !earlier.contains { $0.id == stream.id }
            }.compactMap(\.driverID)
            return added.isEmpty ? nil : added
        case .replace(let id, _, let channels):
            return streams.contains { $0.driverID == id && $0.entry.channels == channels } ? [id] : nil
        case .send(let stream, _):
            let added = streams.filter { new in
                new.entry.direction == .send && new.entry.address.map(usualForm) == usualForm(stream.address.address)
                    && new.entry.port == stream.address.port && !earlier.contains { $0.id == new.id }
            }.compactMap(\.driverID)
            return added.isEmpty ? nil : added
        case .move(let id, let first):
            return streams.contains { $0.driverID == id && $0.channels?.first == first } ? [] : nil
        case .remove(let ids):
            return streams.contains { $0.driverID.map(ids.contains) ?? false } ? nil : []
        }
    }

    /// What is true if it wasn't made
    func missingText(in streams: [StreamReading]) -> String {
        switch self {
        case .move(let id, _) where !streams.contains { $0.driverID == id },
             .replace(let id, _, _) where !streams.contains { $0.driverID == id }:
            return localized("No answer from the driver. The stream is no longer there")
        case .move: return localized("No answer from the driver. The stream hasn't moved")
        case .replace: return localized("No answer from the driver. The stream hasn't changed")
        case .receive, .send: return localized("No answer from the driver. The stream wasn't added")
        case .remove: return localized("No answer from the driver. The stream is still there")
        }
    }
}

/// The last change, if nobody said that the driver made it and the list
/// doesn't have it. Without a list nobody knows what became of it.
struct UnansweredChange {
    let change: StreamChange
    let earlier: [StreamReading]
    /// What to say if it wasn't made, instead of the usual text
    let reason: String?

    func result(in streams: [StreamReading]?) -> [UUID]? {
        streams.flatMap { change.result(from: earlier, to: $0) }
    }

    func text(with streams: [StreamReading]?) -> String {
        guard let streams else { return localized("No answer from the driver") }
        return reason ?? change.missingText(in: streams)
    }
}

private extension DriverMessage.Entry {
    func isIn(_ sdp: String) -> Bool {
        guard let address, let port else { return false }
        let words = sdp.split { $0.isWhitespace || $0 == "/" }.map(String.init)
        return words.contains { usualForm($0) == usualForm(address) } && words.contains("\(port)")
    }
}

/// 239.69.1.1 for 239.069.1.1. Any other text as it is.
private func usualForm(_ address: String) -> String {
    let numbers = address.split(separator: ".", omittingEmptySubsequences: false).map { UInt8($0) }
    guard numbers.count == 4, !numbers.contains(nil) else { return address }
    return numbers.compactMap { $0.map(String.init) }.joined(separator: ".")
}

/// `text` as JSON has it, in quotes
private func jsonText(_ text: String) -> String {
    let encoder = JSONEncoder()
    encoder.outputFormatting = .withoutEscapingSlashes
    // A String can always be encoded
    return (try? encoder.encode(text)).flatMap { String(bytes: $0, encoding: .utf8) } ?? "\"\""
}

/// What is written to "aesq"
func driverRequest(key: String, id: String, json: String) -> String { "\(key)\n\(id)\n\(json)" }

/// Whether `text` has the form of the driver's key. Nothing else that is in
/// the key file must go to Core Audio.
func isDriverKey(_ text: String) -> Bool {
    text.utf8.count == driverKeyLength && text.utf8.allSatisfy { "0123456789abcdef".utf8.contains($0) }
}

let driverKeyLength = 64

extension DriverMessage {
    /// "aesq", when it is read
    struct Results: Decodable, Equatable {
        let results: [ChangeResult]
    }

    struct ChangeResult: Decodable, Equatable {
        let id: String
        let applied: Bool
        /// Why not, in words for the user
        var reason: String?
        /// False if the change is lost at the next restart of Core Audio
        var saved: Bool?
        var saveProblem: String?
        var added: [AddedStream]?
    }

    struct AddedStream: Decodable, Equatable {
        let streamID: UUID
    }
}

extension StreamReading {
    /// The ID that a request can name. Nil for an entry without one of its own.
    var driverID: UUID? { UUID(uuidString: id) }
}
