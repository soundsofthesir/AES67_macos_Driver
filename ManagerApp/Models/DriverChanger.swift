import CoreAudio
import Foundation

enum RequestAnswer {
    case taken, wrongKey, failed
    /// The driver can't read the request. Core Audio can say the same when it
    /// ends during the call.
    case unreadable
}

/// Where changes go. The tests have one without a device. All calls are made
/// on the changer's queue.
protocol ChangeTarget: AnyObject {
    /// The driver's key, read anew for each change. Nil without access to it.
    func readKey() -> String?
    func write(_ request: String) -> RequestAnswer
    func readResults() -> String?
    func localInterfaces() -> [String]
}

enum ChangeOutcome: Equatable {
    /// `saveProblem` is why the change isn't in the driver's settings, if it isn't
    case applied(added: [UUID], saveProblem: String?)
    /// In words for the user
    case refused(String)
    /// Nobody knows whether the driver made it
    case noAnswer(StreamChange)
    /// The same, but the driver seems to have refused to read it
    case unreadable(StreamChange)
}

/// Has the driver change its streams. It sends each change once: without an
/// answer nobody knows whether the driver made it.
final class DriverChanger {
    private static let queueName = "com.aes67.manager.changes"
    private let queue = DispatchQueue(label: queueName, qos: .userInitiated)
    private let target: ChangeTarget
    private let pause: TimeInterval
    /// 10 seconds in all, as Docs/ControlChannel-Plan.md has it
    private static let reads = 100

    init(target: ChangeTarget = CoreAudioChangeTarget(), pause: TimeInterval = 0.1) {
        self.target = target
        self.pause = pause
    }

    /// `change` gets the Mac's local interfaces, and returns nil if none of
    /// them can be used. `done` runs on the main thread.
    func send(revision: UInt64, _ change: @escaping ([String]) -> StreamChange?,
              done: @escaping (ChangeOutcome) -> Void) {
        queue.async { [self] in
            let outcome = change(target.localInterfaces()).map { ask(for: $0, revision: revision) }
                ?? .refused(localized("No network"))
            DispatchQueue.main.async { done(outcome) }
        }
    }

    private func ask(for change: StreamChange, revision: UInt64) -> ChangeOutcome {
        let id = UUID().uuidString.lowercased()
        switch write(change.json(revision: revision), id: id) {
        case .taken: break
        case .failed: return .noAnswer(change)
        case .unreadable: return .unreadable(change)
        case .wrongKey: return .refused(localized("Only administrators can change streams"))
        }
        for read in 0..<Self.reads {
            if read > 0 { Thread.sleep(forTimeInterval: pause) }
            guard let text = target.readResults(),
                  let results = try? DriverMessage.decode(DriverMessage.Results.self, from: text),
                  let result = results.results.first(where: { $0.id == id }) else { continue }
            return outcome(result)
        }
        return .noAnswer(change)
    }

    /// The key is a new one after each load of the driver, which can come
    /// between the read and the write
    private func write(_ json: String, id: String) -> RequestAnswer {
        for _ in 0..<2 {
            guard let key = target.readKey(), isDriverKey(key) else { return .wrongKey }
            let answer = target.write(driverRequest(key: key, id: id, json: json))
            guard answer == .wrongKey else { return answer }
        }
        return .wrongKey
    }

    private func outcome(_ result: DriverMessage.ChangeResult) -> ChangeOutcome {
        guard result.applied else {
            let reason = singleLine(result.reason ?? "")
            return .refused(reason.isEmpty ? localized("The driver gave no reason") : reason)
        }
        return .applied(added: (result.added ?? []).map(\.streamID),
                        saveProblem: result.saved == false ? singleLine(result.saveProblem ?? "") : nil)
    }
}

private let keyPath = "/Library/Application Support/AES67Driver/control/key"

/// Whether this user may change streams. It doesn't read the key.
func canReadDriverKey() -> Bool { access(keyPath, R_OK) == 0 }

/// Asks the driver through Core Audio
final class CoreAudioChangeTarget: ChangeTarget {
    func readKey() -> String? { readKeyFile(keyPath) }

    func write(_ request: String) -> RequestAnswer {
        guard let device = findDriverDevice() else { return .failed }
        var address = globalAddress(DriverProperty.requests.rawValue)
        var text = request as CFString
        let status = withUnsafePointer(to: &text) {
            AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<CFString>.size), $0)
        }
        switch status {
        case noErr: return .taken
        case kAudioDevicePermissionsError: return .wrongKey
        case kAudioHardwareIllegalOperationError, kAudioHardwareBadPropertySizeError: return .unreadable
        default: return .failed
        }
    }

    func readResults() -> String? {
        findDriverDevice().flatMap { driverText(.requests, of: $0).text }
    }

    func localInterfaces() -> [String] { localNetworkInterfaces() }
}

/// Nil if the file isn't a plain one of a key's length. Never through a link.
func readKeyFile(_ path: String) -> String? {
    guard let data = readPlainFile(path, limit: driverKeyLength, flags: O_NOFOLLOW),
          data.count == driverKeyLength else { return nil }
    return String(bytes: data, encoding: .utf8)
}

/// Nil if the file is longer, or none that ends: a pipe or a device
func readPlainFile(_ path: String, limit: Int, flags: Int32 = 0) -> Data? {
    let descriptor = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | flags)
    guard descriptor >= 0 else { return nil }
    let file = FileHandle(fileDescriptor: descriptor, closeOnDealloc: true)
    var facts = stat()
    guard fstat(descriptor, &facts) == 0, facts.st_mode & S_IFMT == S_IFREG,
          let data = try? file.read(upToCount: limit + 1) ?? Data(), data.count <= limit else { return nil }
    return data
}
