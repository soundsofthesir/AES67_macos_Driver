import Foundation

/// A change that the driver makes on request, as "aesq" takes it. The fields
/// are in NetworkEngine/Control/ChangeRequests.h.
enum StreamChange: Equatable {
    /// The driver takes the first free inputs without `firstInput`, which counts from 1
    case receive(sdp: String, interface: String, firstInput: Int?)
    case remove([UUID])

    var command: String {
        switch self {
        case .receive: return "add"
        case .remove: return "remove"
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
        case .remove(let ids):
            let list = ids.map { jsonText($0.uuidString.lowercased()) }.joined(separator: ", ")
            fields.append(("streamIDs", "[\(list)]"))
        }
        return "{\n" + fields.map { "\"\($0.0)\": \($0.1)" }.joined(separator: ",\n") + "\n}"
    }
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
        case .remove(let ids):
            return streams.contains { $0.driverID.map(ids.contains) ?? false } ? nil : []
        }
    }

    /// What is true if it wasn't made
    var missingText: String {
        switch self {
        case .receive: return localized("No answer from the driver. The stream wasn't added")
        case .remove: return localized("No answer from the driver. The stream is still there")
        }
    }
}

private extension DriverMessage.Entry {
    func isIn(_ sdp: String) -> Bool {
        guard let address, let port else { return false }
        let words = sdp.split { $0.isWhitespace || $0 == "/" }
        return words.contains(Substring(address)) && words.contains(Substring("\(port)"))
    }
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
