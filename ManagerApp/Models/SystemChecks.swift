import Foundation
import SystemConfiguration

// MARK: - Restarting Core Audio

struct CommandResult {
    let status: Int32
    let errorText: String
}

/// All that a command as root gets of the app's variables. Any program of the
/// user can set variables for the apps, and root must not follow them.
let smallEnvironment = ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin"]

/// Runs a command and waits for it, so call it off the main thread. Without an
/// environment it gets the app's.
func runCommand(_ path: String, _ arguments: [String], environment: [String: String]? = nil) throws -> CommandResult {
    let errorPipe = Pipe()
    let process = Process()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    if let environment { process.environment = environment }
    process.standardOutput = FileHandle.nullDevice
    process.standardError = errorPipe
    try process.run()
    // Read to the end first: a full pipe would keep the command from exiting
    let errorData = errorPipe.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    return CommandResult(status: process.terminationStatus, errorText: String(decoding: errorData, as: UTF8.self))
}

/// What a command prints, or nil if it can't run, fails or takes longer than
/// `timeLimit` seconds, when it is stopped. Reads only after the command ends,
/// so one that prints more than a pipe holds (64 KB) also gives nil. Call it
/// off the main thread.
func commandOutput(_ path: String, _ arguments: [String], timeLimit: TimeInterval = 5) -> String? {
    let outputPipe = Pipe()
    let process = Process()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    process.standardOutput = outputPipe
    process.standardError = FileHandle.nullDevice
    let ended = DispatchSemaphore(value: 0)
    process.terminationHandler = { _ in ended.signal() }
    guard (try? process.run()) != nil else { return nil }
    guard ended.wait(timeout: .now() + timeLimit) == .success else {
        process.terminate()
        // A command can ignore SIGTERM, but not SIGKILL
        if ended.wait(timeout: .now() + 1) == .timedOut {
            kill(process.processIdentifier, SIGKILL)
        }
        return nil
    }
    guard process.terminationStatus == 0 else { return nil }
    return String(decoding: outputPipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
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
    return .failed(message.isEmpty ? localized("Exit code %@", "\(result.status)") : message)
}

/// Asks for an administrator password and stops coreaudiod; launchd starts it
/// again. With SIP on, launchctl kickstart can't restart it. Waits for the
/// password, so call it off the main thread.
func restartCoreAudioDaemon() -> RestartOutcome {
    let script = "do shell script \"/usr/bin/killall coreaudiod\" with administrator privileges"
    do {
        return restartOutcome(try runCommand("/usr/bin/osascript", ["-e", script], environment: smallEnvironment))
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
        case .free: return localized("Free")
        case .inUse: return localized("In use")
        case .noPermission: return localized("No permission")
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

// MARK: - Network checks

enum CheckStatus {
    case checking, ok, warning, error
}

struct CheckResult: Equatable {
    let status: CheckStatus
    let text: String

    static let checking = CheckResult(status: .checking, text: localized("Checking..."))
}

/// Whether an interface with these flags is up and can carry multicast on a
/// local network. VPNs are point-to-point.
func isLocalNetwork(flags: UInt32) -> Bool {
    let needed = UInt32(IFF_UP | IFF_RUNNING | IFF_MULTICAST)
    let excluded = UInt32(IFF_LOOPBACK | IFF_POINTOPOINT)
    return flags & needed == needed && flags & excluded == 0
}

/// Reads the link state that macOS keeps for an interface. Without one, the
/// interface's flags have to do.
func hasLink(_ linkState: [String: Any]?) -> Bool {
    linkState?[kSCPropNetLinkActive as String] as? Bool ?? true
}

/// Whether macOS says that the interface has a link. An unplugged port can
/// stay UP and RUNNING.
func interfaceHasLink(_ name: String) -> Bool {
    hasLink(SCDynamicStoreCopyValue(nil, "State:/Network/Interface/\(name)/Link" as CFString) as? [String: Any])
}

/// The names that System Settings has for the network interfaces, as "Ethernet"
/// for "en0". An interface's IPv4 addresses have its name too, because
/// streams.json takes either.
func networkInterfaceNames() -> [String: String] {
    var names: [String: String] = [:]
    for interface in SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] ?? [] {
        guard let device = SCNetworkInterfaceGetBSDName(interface),
              let name = SCNetworkInterfaceGetLocalizedDisplayName(interface) else { continue }
        names[device as String] = name as String
    }
    // The user can have given a service another name
    for service in networkServices().reversed() { names[service.networkInterface] = singleLine(service.name) }
    for (interface, address) in localNetworkAddresses() { names[address] = names[interface] }
    return names
}

/// The names of the local network interfaces that have a link and an IPv4 address.
func localNetworkInterfaces(hasLink: (String) -> Bool = interfaceHasLink) -> [String] {
    Set(localNetworkAddresses(hasLink: hasLink).map { $0.interface }).sorted()
}

typealias LocalAddress = (interface: String, address: String)

/// The IPv4 addresses of the local network interfaces that have a link.
func localNetworkAddresses(hasLink: (String) -> Bool = interfaceHasLink) -> [LocalAddress] {
    var first: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&first) == 0 else { return [] }
    defer { freeifaddrs(first) }

    var found: [LocalAddress] = []
    var next = first
    while let entry = next?.pointee {
        next = entry.ifa_next
        guard let address = entry.ifa_addr, address.pointee.sa_family == sa_family_t(AF_INET),
              isLocalNetwork(flags: entry.ifa_flags) else { continue }
        let ipv4 = address.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { $0.pointee.sin_addr.s_addr }
        found.append((String(cString: entry.ifa_name), ipv4Text(UInt32(bigEndian: ipv4))))
    }
    return found.filter { hasLink($0.interface) }
}

/// An IPv4 address in host byte order as text, "192.168.1.20".
func ipv4Text(_ address: UInt32) -> String {
    let bytes: [UInt32] = [address >> 24, (address >> 16) & 255, (address >> 8) & 255, address & 255]
    return bytes.map { String($0) }.joined(separator: ".")
}

func interfaceCheck(_ interfaces: [String]) -> CheckResult {
    interfaces.isEmpty
        ? CheckResult(status: .warning, text: localized("No active interface"))
        : CheckResult(status: .ok, text: localized("Found active interface"))
}

/// Reads the output of `route -n get` for a multicast group. This is where
/// macOS sends the group, not proof that the network carries it. Without a
/// route, the command succeeds and prints nothing to standard output.
func multicastRouteCheck(_ routeOutput: String?, interfaces: [String]) -> CheckResult {
    guard let routeOutput else { return CheckResult(status: .warning, text: localized("Unknown")) }
    let prefix = "interface:"
    let line = routeOutput.components(separatedBy: .newlines)
        .map { $0.trimmingCharacters(in: .whitespaces) }
        .first { $0.hasPrefix(prefix) }
    guard let line else { return CheckResult(status: .warning, text: localized("No route")) }
    let name = line.dropFirst(prefix.count).trimmingCharacters(in: .whitespaces)
    return interfaces.contains(name)
        ? CheckResult(status: .ok, text: name)
        : CheckResult(status: .warning, text: localized("%@, not an active local network", name))
}

/// The Network settings, which have the firewall since macOS 13. The part after
/// the "?" asks for the firewall in them.
let firewallSettingsAddress = "x-apple.systempreferences:com.apple.Network-Settings.extension?Firewall"

/// Reads the output of `socketfilterfw --getglobalstate`, which ends in
/// "(State = 0)". With the firewall on, the app can't tell whether it lets the
/// driver's packets in, so only "off" is OK.
func firewallCheck(_ stateOutput: String?) -> CheckResult {
    let text = (stateOutput ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    if text.hasSuffix("(State = 0)") { return CheckResult(status: .ok, text: localized("Off")) }
    if text.hasSuffix("(State = 1)") { return CheckResult(status: .warning, text: localized("On")) }
    if text.hasSuffix("(State = 2)") {
        return CheckResult(status: .warning, text: localized("On, blocks all incoming connections"))
    }
    return CheckResult(status: .warning, text: localized("Unknown"))
}

struct NetworkChecks {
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
    return NetworkChecks(interface: interfaceCheck(interfaces),
                         multicastRoute: multicastRouteCheck(route, interfaces: interfaces),
                         firewall: firewallCheck(firewall))
}
