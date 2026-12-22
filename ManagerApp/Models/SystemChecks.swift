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

/// What a command prints, or nil if it can't run or fails. Waits for it, so
/// call it off the main thread.
func commandOutput(_ path: String, _ arguments: [String]) -> String? {
    let outputPipe = Pipe()
    let process = Process()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    process.standardOutput = outputPipe
    process.standardError = FileHandle.nullDevice
    guard (try? process.run()) != nil else { return nil }
    let data = outputPipe.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    return process.terminationStatus == 0 ? String(decoding: data, as: UTF8.self) : nil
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

// MARK: - Quick Start network checks

enum CheckStatus {
    case checking, ok, warning, error
}

struct CheckResult: Equatable {
    let status: CheckStatus
    let text: String

    static let checking = CheckResult(status: .checking, text: "Checking...")
}

/// Whether an interface with these flags is up, has a link and can carry
/// multicast on a local network. VPNs are point-to-point.
func isLocalNetwork(flags: UInt32) -> Bool {
    let needed = UInt32(IFF_UP | IFF_RUNNING | IFF_MULTICAST)
    let excluded = UInt32(IFF_LOOPBACK | IFF_POINTOPOINT)
    return flags & needed == needed && flags & excluded == 0
}

/// The names of the local network interfaces that have an IPv4 address.
func localNetworkInterfaces() -> [String] {
    var first: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&first) == 0 else { return [] }
    defer { freeifaddrs(first) }

    var names = Set<String>()
    var next = first
    while let entry = next?.pointee {
        next = entry.ifa_next
        guard let address = entry.ifa_addr, address.pointee.sa_family == sa_family_t(AF_INET),
              isLocalNetwork(flags: entry.ifa_flags) else { continue }
        names.insert(String(cString: entry.ifa_name))
    }
    return names.sorted()
}

func interfaceCheck(_ interfaces: [String]) -> CheckResult {
    interfaces.isEmpty
        ? CheckResult(status: .warning, text: "No active interface")
        : CheckResult(status: .ok, text: "Found active interface")
}

/// Reads the output of `route -n get` for a multicast group. This is where
/// macOS sends the group, not proof that the network carries it.
func multicastRouteCheck(_ routeOutput: String?, interfaces: [String]) -> CheckResult {
    let prefix = "interface:"
    let line = (routeOutput ?? "").components(separatedBy: .newlines)
        .map { $0.trimmingCharacters(in: .whitespaces) }
        .first { $0.hasPrefix(prefix) }
    guard let line else { return CheckResult(status: .warning, text: "No route") }
    let name = line.dropFirst(prefix.count).trimmingCharacters(in: .whitespaces)
    return interfaces.contains(name)
        ? CheckResult(status: .ok, text: name)
        : CheckResult(status: .warning, text: "\(name), not an active local network")
}

/// Reads the output of `socketfilterfw --getglobalstate`, which ends in
/// "(State = 0)". With the firewall on, the app can't tell whether it lets the
/// driver's packets in, so only "off" is OK.
func firewallCheck(_ stateOutput: String?) -> CheckResult {
    let text = (stateOutput ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    if text.hasSuffix("(State = 0)") { return CheckResult(status: .ok, text: "Off") }
    if text.hasSuffix("(State = 1)") { return CheckResult(status: .warning, text: "On") }
    if text.hasSuffix("(State = 2)") {
        return CheckResult(status: .warning, text: "On, blocks all incoming connections")
    }
    return CheckResult(status: .warning, text: "Unknown")
}

struct NetworkChecks {
    let interfaces: [String]
    let interface: CheckResult
    let multicastRoute: CheckResult
    let firewall: CheckResult
}

/// Runs the checks. Sends nothing to the network. Waits for two commands, so
/// call it off the main thread.
func runNetworkChecks() -> NetworkChecks {
    let interfaces = localNetworkInterfaces()
    let route = commandOutput("/sbin/route", ["-n", "get", "239.69.0.1"])
    let firewall = commandOutput("/usr/libexec/ApplicationFirewall/socketfilterfw", ["--getglobalstate"])
    return NetworkChecks(interfaces: interfaces,
                         interface: interfaceCheck(interfaces),
                         multicastRoute: multicastRouteCheck(route, interfaces: interfaces),
                         firewall: firewallCheck(firewall))
}
