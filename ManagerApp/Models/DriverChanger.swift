import CoreAudio
import Foundation

enum RequestAnswer {
    case taken, wrongKey, failed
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
            let outcome = change(target.localInterfaces()).map { ask($0.json(revision: revision)) }
                ?? .refused(localized("No network"))
            DispatchQueue.main.async { done(outcome) }
        }
    }

    private func ask(_ json: String) -> ChangeOutcome {
        let id = UUID().uuidString.lowercased()
        if let problem = write(json, id: id) { return .refused(problem) }
        for read in 0..<Self.reads {
            if read > 0 { Thread.sleep(forTimeInterval: pause) }
            guard let text = target.readResults(),
                  let results = try? DriverMessage.decode(DriverMessage.Results.self, from: text),
                  let result = results.results.first(where: { $0.id == id }) else { continue }
            return outcome(result)
        }
        return .refused(localized("No answer from the driver"))
    }

    /// Nil if the driver took it. The key is a new one after each load of the
    /// driver, which can come between the read and the write.
    private func write(_ json: String, id: String) -> String? {
        for _ in 0..<2 {
            guard let key = target.readKey(), isDriverKey(key) else {
                return localized("Only administrators can change streams")
            }
            switch target.write(driverRequest(key: key, id: id, json: json)) {
            case .taken: return nil
            case .failed: return localized("No answer from the driver")
            case .wrongKey: continue
            }
        }
        return localized("Only administrators can change streams")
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
    let file = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard file >= 0 else { return nil }
    defer { close(file) }
    var facts = stat()
    guard fstat(file, &facts) == 0, facts.st_mode & S_IFMT == S_IFREG,
          facts.st_size == driverKeyLength else { return nil }
    var bytes = [UInt8](repeating: 0, count: driverKeyLength)
    guard read(file, &bytes, bytes.count) == bytes.count else { return nil }
    return String(decoding: bytes, as: UTF8.self)
}
