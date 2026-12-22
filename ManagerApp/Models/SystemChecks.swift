import Foundation

// MARK: - Restarting Core Audio

struct CommandResult {
    let status: Int32
    let errorText: String
}

/// Runs a command and waits for it, so call it off the main thread.
func runCommand(_ path: String, _ arguments: [String]) throws -> CommandResult {
    let errorPipe = Pipe()
    let process = Process()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    process.standardOutput = FileHandle.nullDevice
    process.standardError = errorPipe
    try process.run()
    // Read to the end first: a full pipe would keep the command from exiting
    let errorData = errorPipe.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    return CommandResult(status: process.terminationStatus, errorText: String(decoding: errorData, as: UTF8.self))
}

enum RestartOutcome: Equatable {
    case restarted
    case cancelled
    case failed(String)
}

/// Reads the result of osascript, which reports errors as
/// "0:66: execution error: User canceled. (-128)".
func restartOutcome(_ result: CommandResult) -> RestartOutcome {
    guard result.status != 0 else { return .restarted }
    let text = result.errorText.trimmingCharacters(in: .whitespacesAndNewlines)
    if text.hasSuffix("(-128)") { return .cancelled }
    let message = text.components(separatedBy: "execution error: ").last ?? ""
    return .failed(message.isEmpty ? "Exit code \(result.status)" : message)
}

/// Asks for an administrator password and stops coreaudiod; launchd starts it
/// again. With SIP on, launchctl kickstart can't restart it. Waits for the
/// password, so call it off the main thread.
func restartCoreAudioDaemon() -> RestartOutcome {
    let script = "do shell script \"/usr/bin/killall coreaudiod\" with administrator privileges"
    do {
        return restartOutcome(try runCommand("/usr/bin/osascript", ["-e", script]))
    } catch {
        return .failed(error.localizedDescription)
    }
}

// MARK: - UDP ports

enum PortState: Equatable {
    case free
    case inUse
    case noPermission
    case failed(Int32)

    /// `bindError` is the errno of bind(), or 0 when it worked. The macOS
    /// firewall drops incoming packets and never makes bind() fail, so no
    /// error here means that a firewall blocks the port.
    init(bindError: Int32) {
        switch bindError {
        case 0: self = .free
        case EADDRINUSE: self = .inUse
        case EACCES, EPERM: self = .noPermission
        default: self = .failed(bindError)
        }
    }

    var text: String {
        switch self {
        case .free: return "Free"
        case .inUse: return "In use"
        case .noPermission: return "No permission"
        case .failed(let code): return String(cString: strerror(code))
        }
    }
}

/// Binds a UDP socket to `port` and closes it again.
func checkUDPPort(_ port: UInt16) -> PortState {
    let descriptor = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
    guard descriptor >= 0 else { return .failed(errno) }
    defer { close(descriptor) }

    var address = sockaddr_in()
    address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    address.sin_family = sa_family_t(AF_INET)
    address.sin_port = port.bigEndian
    address.sin_addr.s_addr = INADDR_ANY

    let bindError: Int32 = withUnsafePointer(to: &address) { pointer in
        pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            bind(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0 ? 0 : errno
        }
    }
    return PortState(bindError: bindError)
}
