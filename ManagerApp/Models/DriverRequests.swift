import Foundation

/// A change that the driver makes on request, as "aesq" takes it. The fields
/// are in NetworkEngine/Control/ChangeRequests.h.
enum StreamChange: Equatable {
    /// The driver takes the first free inputs without `firstInput`, which counts from 1
    case receive(sdp: String, interface: String, firstInput: Int?)
    case send(NewSendStream, interface: String)
    case remove([UUID])
    /// Gives a stream other channels, from `first`, which counts from 1
    case move(UUID, first: Int)

    var command: String {
        switch self {
        case .receive, .send: return "add"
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
