// Tests for ManagerApp helpers that build without SwiftUI. Run by ctest
// (ManagerAppHelpers); exits non-zero on the first failure.

import Foundation

var failures = 0

func expectEqual(_ actual: String, _ expected: String, _ name: String) {
    if actual != expected {
        print("FAIL \(name): got \"\(actual)\", expected \"\(expected)\"")
        failures += 1
    }
}

// The texts come from the folder that ctest passes, in English on every Mac
guard CommandLine.arguments.count > 2, let resources = Bundle(path: CommandLine.arguments[1] + "/en.lproj") else {
    print("Usage: TestManagerAppHelpers <ManagerApp/Resources> <Tests/ControlMessages>")
    exit(2)
}
textBundle = resources
textLocale = Locale(identifier: "en_US")
textTimeZone = TimeZone(identifier: "UTC")

// #178: texts from Localizable.strings and .stringsdict
func testLocalizedTexts() throws {
    expectEqual(localized("Clock"), "Clock", "text without a value")
    expectEqual(localized("%lld streams", 1), "1 stream", "one stream")
    expectEqual(localized("%lld streams", 2), "2 streams", "two streams")
    expectEqual(localized("AES67 Manager, %lld faults", 1), "AES67 Manager, 1 fault", "one fault")
    expectEqual(localized("not in the file: %@", "x"), "not in the file: x", "text that isn't in the file")

    // Another language can put the values in another order
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).lproj")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    try #""%1$@ to %2$@" = "up to %2$@, from %1$@";"#
        .write(to: folder.appendingPathComponent("Localizable.strings"), atomically: true, encoding: .utf8)
    guard let translation = Bundle(path: folder.path) else {
        print("FAIL no bundle at \(folder.path)")
        failures += 1
        return
    }
    textBundle = translation
    defer { textBundle = resources }
    expectEqual(DeviceChannels(first: 9, count: 8)?.spokenText ?? "nil", "up to 16, from 9", "translated text")
}
do {
    try testLocalizedTexts()
} catch {
    print("FAIL localized texts: \(error)")
    failures += 1
}

func expectTrue(_ condition: Bool, _ name: String) {
    if !condition {
        print("FAIL \(name)")
        failures += 1
    }
}

// #166: a refused bind is a permission problem, never reported as a firewall
expectTrue(PortState(bindError: 0) == .free, "bind worked")
expectTrue(PortState(bindError: EADDRINUSE) == .inUse, "port in use")
expectEqual(PortState(bindError: EACCES).text, "No permission", "EACCES text")
expectTrue(PortState(bindError: EADDRNOTAVAIL) == .failed(EADDRNOTAVAIL), "other bind error")

func testPortInUse() {
    let holder = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
    defer { close(holder) }
    var address = sockaddr_in()
    address.sin_family = sa_family_t(AF_INET)
    var length = socklen_t(MemoryLayout<sockaddr_in>.size)
    let isBound = withUnsafeMutablePointer(to: &address) { pointer in
        pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            bind(holder, $0, length) == 0 && getsockname(holder, $0, &length) == 0
        }
    }
    expectTrue(isBound, "test socket bound")
    expectTrue(checkUDPPort(UInt16(bigEndian: address.sin_port)) == .inUse, "port held by another socket")
}
testPortInUse()

// #166: what osascript says after asking for the password
func restartResult(_ status: Int32, _ errorText: String) -> RestartOutcome {
    restartOutcome(CommandResult(status: status, errorText: errorText))
}
expectTrue(restartResult(0, "") == .restarted, "restart worked")
expectTrue(restartResult(1, "0:66: execution error: User canceled. (-128)\n") == .cancelled, "password cancelled")
expectTrue(restartResult(1, "0:66: execution error: No matching processes were found (1)\n")
    == .failed("No matching processes were found (1)"), "restart error text")
expectTrue(restartResult(1, "") == .failed("Exit code 1"), "restart error without text")
do {
    let result = try runCommand("/bin/sh", ["-c", "echo problem >&2; exit 3"])
    expectTrue(result.status == 3 && result.errorText == "problem\n", "command status and error text")
} catch {
    expectTrue(false, "command ran: \(error)")
}
expectTrue((try? runCommand("/nonexistent", [])) == nil, "missing command throws")

// #468: the system checks say OK only for what it tested
let ethernetFlags = UInt32(IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST)
expectTrue(isLocalNetwork(flags: ethernetFlags), "Ethernet")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_UP)), "interface turned off")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_RUNNING)), "not running")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_MULTICAST)), "no multicast")
expectTrue(!isLocalNetwork(flags: ethernetFlags | UInt32(IFF_LOOPBACK)), "loopback")
expectTrue(!isLocalNetwork(flags: ethernetFlags | UInt32(IFF_POINTOPOINT)), "VPN")

// #471: an unplugged port can stay UP and RUNNING
expectTrue(hasLink(["Active": true]), "link")
expectTrue(!hasLink(["Active": false]), "no link")
expectTrue(hasLink(nil) && hasLink([:]), "link state not known")
expectTrue(localNetworkInterfaces { _ in false }.isEmpty, "interfaces without a link left out")

func expectCheck(_ check: CheckResult, _ status: CheckStatus, _ text: String, _ name: String) {
    expectTrue(check.status == status, "\(name): status")
    expectEqual(check.text, text, name)
}
expectCheck(interfaceCheck(["en0"]), .ok, "Found active interface", "one interface")
expectCheck(interfaceCheck([]), .warning, "No active interface", "no interface")

let routeOutput = """
   route to: 239.69.0.1
destination: 224.0.0.0
       mask: 240.0.0.0
  interface: en0
      flags: <UP,DONE,CLONING,STATIC,MULTICAST>
"""
expectCheck(multicastRouteCheck(routeOutput, interfaces: ["en0", "en5"]), .ok, "en0", "route to a local network")
expectCheck(multicastRouteCheck(routeOutput.replacingOccurrences(of: "en0", with: "utun4"), interfaces: ["en0"]),
            .warning, "utun4, not an active local network", "route to a VPN")
expectCheck(multicastRouteCheck("", interfaces: ["en0"]), .warning, "No route", "no route")
expectCheck(multicastRouteCheck(nil, interfaces: ["en0"]), .warning, "Unknown", "route command failed")

// #620: the firewall isn't in Privacy & Security
expectEqual(URL(string: firewallSettingsAddress)?.absoluteString ?? "nil",
            "x-apple.systempreferences:com.apple.Network-Settings.extension?Firewall", "firewall settings")
expectCheck(firewallCheck("Firewall is disabled. (State = 0)\n"), .ok, "Off", "firewall off")
expectCheck(firewallCheck("Firewall is enabled. (State = 1)\n"), .warning, "On", "firewall on")
expectCheck(firewallCheck("Firewall is blocking all non-essential incoming connections. (State = 2)\n"),
            .warning, "On, blocks all incoming connections", "firewall blocks all")
expectCheck(firewallCheck("Something else"), .warning, "Unknown", "firewall text not known")
expectCheck(firewallCheck(nil), .warning, "Unknown", "firewall command failed")

expectEqual(commandOutput("/bin/sh", ["-c", "echo text; echo problem >&2"]) ?? "nil", "text\n", "command output")
expectTrue(commandOutput("/bin/sh", ["-c", "echo text; exit 3"]) == nil, "failed command has no output")
expectTrue(commandOutput("/nonexistent", []) == nil, "missing command has no output")
let commandStart = Date()
expectTrue(commandOutput("/bin/sleep", ["60"], timeLimit: 0.2) == nil, "command over its time limit has no output")
expectTrue(Date().timeIntervalSince(commandStart) < 30, "command stopped at its time limit")

// #479: a command over its time limit is stopped even when it ignores SIGTERM
func testCommandIgnoringSIGTERM() {
    let pidFile = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).pid")
    defer { try? FileManager.default.removeItem(at: pidFile) }
    // sleep keeps the shell's process ID, and ignores SIGTERM as the shell does
    let script = "trap '' TERM; echo $$ > \"$0\"; exec /bin/sleep 60"
    expectTrue(commandOutput("/bin/sh", ["-c", script, pidFile.path]) == nil, "ignored SIGTERM gives no output")

    let pidText = (try? String(contentsOf: pidFile, encoding: .utf8)) ?? ""
    guard let pid = pid_t(pidText.trimmingCharacters(in: .whitespacesAndNewlines)) else {
        expectTrue(false, "process ID of the command written")
        return
    }
    // The process ID stays in use for a moment, until Process has read the exit status
    let deadline = Date().addingTimeInterval(10)
    while kill(pid, 0) == 0 && Date() < deadline { usleep(50_000) }
    let isStopped = kill(pid, 0) != 0
    expectTrue(isStopped, "command that ignores SIGTERM stopped")
    if !isStopped { kill(pid, SIGKILL) }
}
testCommandIgnoringSIGTERM()

// The copyright line of the Settings window
func testCopyrightLine() throws {
    func line(_ text: String) -> String { copyrightLine(["NSHumanReadableCopyright": text]) ?? "nil" }
    expectEqual(line("Copyright \u{a9} 2025 Someone"), "\u{a9} 2025 Someone", "copyright line")
    expectEqual(line("\u{a9} 2025 Someone"), "\u{a9} 2025 Someone", "copyright line without the word")
    expectTrue(copyrightLine([:]) == nil && copyrightLine(nil) == nil, "no copyright line")
    expectEqual(line(""), "nil", "empty copyright line")

    let plist = try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1] + "/Info.plist"))
    let info = try PropertyListSerialization.propertyList(from: plist, format: nil) as? [String: Any]
    expectTrue(copyrightLine(info)?.hasPrefix("\u{a9} ") == true, "copyright line of the app's Info.plist")
}
do { try testCopyrightLine() } catch { expectTrue(false, "copyright line: \(error)") }

// #27: the driver's live data
testDriver(messagesFolder: CommandLine.arguments[2])
testWindow(messagesFolder: CommandLine.arguments[2])
testHistory()
testModel()
testChanges(messagesFolder: CommandLine.arguments[2])
testSearch(messagesFolder: CommandLine.arguments[2])
testSettings()
testSetup()

if failures > 0 {
    exit(1)
}
print("ManagerApp helper tests passed")
