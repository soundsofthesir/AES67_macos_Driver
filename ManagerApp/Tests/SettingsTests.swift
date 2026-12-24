// The driver's settings, the command that changes them and the list of
// networks (#27), run by main.swift. No test asks for a password.

import Foundation

func testSettings() {
    testSettingsFiles()
    testArguments()
    testWrongValues()
    testDrafts()
    testScript()
    testCleanEnvironment()
    testWhatRunsAsRoot()
    testSetupOutcomes()
    testNetworkChoices()
    testNetworkList()
    testNetworkWatcher()
    testFirstStartRule()
}

private func settings(_ ptp: String?, _ streams: String? = nil) -> DriverSettings {
    DriverSettings(ptpFile: ptp.map { Data($0.utf8) }, streamsFile: streams.map { Data($0.utf8) })
}

private func testSettingsFiles() {
    expectTrue(settings(nil) == DriverSettings(), "no files")
    let all = settings(#"{"enabled": true, "interface": "en7", "domain": 3, "hybrid": true, "grandmaster": true}"#,
                       #"{"latencyMs": 4.5, "streams": []}"#)
    expectTrue(all == DriverSettings(hasFiles: true, networkInterface: "en7", clock: .thisMac, domain: 3,
                                     isHybrid: true, latencyMs: 4.5), "all of them")
    expectTrue(settings(#"{"enabled": true}"#).clock == .network, "follows by itself")
    expectTrue(settings(#"{"enabled": false, "grandmaster": true}"#).clock == .off, "PTP off")
    for source in ["mac", "239.1.1.1:5004"] {
        expectTrue(settings(#"{"enabled": true}"#, "{\"clockSource\": \"\(source)\"}").clock == .off, "no PTP with \(source)")
    }
    for source in ["auto", "ptp", "foo:bar", "239.1.1.1", "239.1.1.1:0", "239.1.1.1:05004", "239.1.1.1:65536",
                   "239.1.1.1:5004:1", "239.1.1:5004", " 239.1.1.1:5004", "Mac", ":", ""] {
        expectTrue(settings(#"{"enabled": true}"#, "{\"clockSource\": \"\(source)\"}").clock == .network, "PTP with \(source)")
    }
    expectTrue(settings(#"{"enabled": true, "hybrid": true, "peerDelay": true}"#).clock == .off, "two ways to measure the delay")
    expectTrue(settings(#"{"enabled": true, "hybrid": false, "peerDelay": true}"#).clock == .network, "and one")
    expectTrue(settings("{", "[]") == DriverSettings(hasFiles: true), "damaged files are there")
    expectTrue(settings(#"{"domain": 200, "interface": ""}"#, #"{"latencyMs": 500}"#) == DriverSettings(hasFiles: true),
               "values that the driver can't use")

    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString)")
    defer { try? FileManager.default.removeItem(at: folder) }
    expectTrue(!readDriverSettings(folder.path).hasFiles, "no folder")
    do {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        try Data(#"{"domain": 5}"#.utf8).write(to: folder.appendingPathComponent("ptp.json"))
    } catch {
        expectTrue(false, "settings written: \(error)")
    }
    expectTrue(readDriverSettings(folder.path) == DriverSettings(hasFiles: true, domain: 5), "from a folder")
}

private func text(_ change: SettingsChange?) -> String { change?.arguments?.joined(separator: " ") ?? "nil" }

private func testArguments() {
    expectEqual(text(SettingsChange(networkInterface: "en7")), "setup --keep --interface en7", "network")
    expectEqual(text(SettingsChange(clock: .network)), "setup --keep --no-ptp-grandmaster", "from the network")
    expectEqual(text(SettingsChange(clock: .thisMac)), "setup --keep --ptp-grandmaster", "this Mac")
    expectEqual(text(SettingsChange(clock: .off)), "setup --keep --no-ptp", "off")
    expectEqual(text(SettingsChange(domain: 3)), "setup --keep --ptp-domain 3", "domain")
    expectEqual(text(SettingsChange(isHybrid: true)), "setup --keep --ptp-hybrid", "unicast delay requests")
    expectEqual(text(SettingsChange(isHybrid: false)), "setup --keep --no-ptp-hybrid", "and not")
    expectEqual(text(SettingsChange(latencyMs: 12)), "setup --keep --latency 12", "latency")
    expectEqual(text(SettingsChange(latencyMs: 4.5)), "setup --keep --latency 4.5", "a latency from the file")
    expectEqual(text(SettingsChange(networkInterface: "en0", clock: .thisMac, domain: 127, isHybrid: true, latencyMs: 20)),
                "setup --keep --interface en0 --ptp-grandmaster --ptp-domain 127 --ptp-hybrid --latency 20", "all")
}

private func testWrongValues() {
    for name in ["", "en0; reboot", "$(reboot)", "--no-ptp", "en 0", "en0\n", "192.168.1.20", "Bühne", "a23456789012345678"] {
        expectTrue(SettingsChange(networkInterface: name, domain: 1).arguments == nil, "not an interface: \(name)")
    }
    for domain in [-1, 128] { expectTrue(SettingsChange(domain: domain).arguments == nil, "not a domain: \(domain)") }
    for latency in [1.9, 20.1, .nan, .infinity] {
        expectTrue(SettingsChange(latencyMs: latency).arguments == nil, "not a latency: \(latency)")
    }
    expectTrue(SettingsChange().arguments == nil, "nothing to change")
}

private func testDrafts() {
    let saved = DriverSettings(hasFiles: true, networkInterface: "en0", clock: .network, domain: 3, isHybrid: true, latencyMs: 8)
    /// The arguments after one step of the user
    func after(_ settings: DriverSettings = saved, interface: String? = "en0", isAdvanced: Bool = true,
               _ step: (inout SettingsDraft) -> Void) -> String {
        var draft = SettingsDraft(settings, networkInterface: interface)
        step(&draft)
        return text(draft.change(isAdvanced: isAdvanced))
    }
    expectTrue(SettingsDraft(saved, networkInterface: "en0").change(isAdvanced: true)?.isEmpty == true, "nothing changed")
    expectEqual(after { $0.networkInterface = "en7" }, "setup --keep --interface en7", "only the network")
    expectEqual(after { $0.clock = .off }, "setup --keep --no-ptp", "only the clock")
    expectEqual(after { $0.latencyMs = 2 }, "setup --keep --latency 2", "only the latency")
    expectEqual(after { $0.typedDomain = " 0 " }, "setup --keep --ptp-domain 0", "only the domain")
    expectEqual(after { $0.isHybrid = false }, "setup --keep --no-ptp-hybrid", "only the delay requests")
    expectEqual(after {
        $0.clock = .off
        $0.clock = .network
    }, "nil", "back to what it was")
    for wrong in ["", "128", "-1", "3.0", "x", "\u{0663}", "0003"] {
        var draft = SettingsDraft(saved, networkInterface: "en0")
        draft.typedDomain = wrong
        draft.latencyMs = 2
        expectTrue(draft.change(isAdvanced: true) == nil, "domain \(wrong)")
        expectEqual(text(draft.change(isAdvanced: false)), "setup --keep --latency 2", "nobody sees domain \(wrong)")
    }

    let off = DriverSettings(hasFiles: true)
    expectEqual(after(off) { $0.clock = .network }, "setup --keep --interface en0 --no-ptp-grandmaster",
                "PTP that is turned on gets the network of the window")
    let offOnEn0 = DriverSettings(hasFiles: true, networkInterface: "192.168.1.20")
    expectEqual(after(offOnEn0) { $0.clock = .network }, "setup --keep --no-ptp-grandmaster", "or keeps its own")
    let odd = SettingsDraft(DriverSettings(latencyMs: 5), networkInterface: nil)
    expectTrue(odd.latencies(longerThan: 0) == [2, 4, 5, 8, 12, 20], "a latency that the menu lacks")
    expectTrue(odd.latencies(longerThan: 4) == [5, 8, 12, 20], "none as short as the packets")
    expectTrue(odd.latencies(longerThan: 5.3) == [5, 8, 12, 20], "but the set one stays")

    var draft = SettingsDraft(saved, networkInterface: "en0")
    draft.latencyMs = 2
    draft.typedDomain = "x"
    let newer = DriverSettings(hasFiles: true, networkInterface: "en7", clock: .off, domain: 9, latencyMs: 12)
    let moved = draft.moved(to: newer, networkInterface: "en7")
    expectTrue(moved.latencyMs == 2 && moved.typedDomain == "x" && moved.networkInterface == "en7" && moved.clock == .off
        && !moved.isHybrid && moved.saved == newer, "newer settings leave the user's changes")
}

/// osascript itself, with a harmless command and without the administrator part
private func testScript() {
    let words = ["/bin/sh", "-c", #"for word in "$@"; do printf '<%s>' "$word"; done >&2; exit 3"#, "sh"]
    let odd = [#"Max's "USB" LAN"#, "$(touch /tmp/aes67-never)", "`id`; id | id", #"back\slash \n"#, "  two  spaces ", "", "--no-ptp",
               "Bühne\u{2019}s $HOME *"]
    do {
        let result = try runCommand("/usr/bin/osascript", scriptArguments(running: words + odd, asAdministrator: false))
        expectTrue(setupOutcome(result) == .failed(singleLine(odd.map { "<\($0)>" }.joined())),
                   "each word stays one word: \(result.errorText)")
    } catch {
        expectTrue(false, "osascript ran: \(error)")
    }
    expectTrue(!FileManager.default.fileExists(atPath: "/tmp/aes67-never"), "no word is a command")

    let asRoot = scriptArguments(running: ["a", "$(b)"], asAdministrator: true)
    let other = scriptArguments(running: ["c"], asAdministrator: true)
    expectTrue(asRoot[1] == other[1] && asRoot.dropFirst(2) == ["a", "$(b)"], "the same script for all words")
    expectTrue(asRoot[1].contains("do shell script theCommand with administrator privileges"), "asks for the password")
}

/// The variables that a program of the user could set for the apps
private func testCleanEnvironment() {
    let names = ["AES67_CONFIG_PATH", "AES67_IFCONFIG_PATH", "AES67_DRIVER_PATH", "http_proxy"]
    names.forEach { setenv($0, "/tmp/aes67-other", 1) }
    defer { names.forEach { unsetenv($0) } }
    /// The names of all variables that a command sees
    func variables(_ words: [String], _ environment: [String: String]?) -> Set<String> {
        guard let result = try? runCommand("/usr/bin/osascript", scriptArguments(running: words, asAdministrator: false),
                                           environment: environment),
              case .failed(let text) = restartOutcome(result) else { return ["no answer"] }
        return Set(text.components(separatedBy: .newlines).flatMap { $0.components(separatedBy: "\r") }
            .compactMap { $0.contains("=") ? $0.components(separatedBy: "=")[0] : nil })
    }
    let tool = ["-c", "/usr/bin/env >&2; exit 3"]
    let ofShell: Set<String> = ["PATH", "PWD", "SHLVL", "_", "OLDPWD"]
    expectTrue(variables(["/bin/sh"] + tool, nil).isSuperset(of: names), "a command gets the app's variables")
    let small = variables(["/bin/sh"] + tool, smallEnvironment)
    expectTrue(small.isDisjoint(with: names) && small.contains("PATH"), "osascript gets none of them: \(small)")
    let ofTool = variables(setupWords(tool, tool: "/bin/sh"), nil)
    expectTrue(ofTool.contains("PATH") && ofTool.isSubset(of: ofShell), "nor does aes67ctl, whoever starts it: \(ofTool)")
    expectEqual(setupWords(["setup", "--keep"]).joined(separator: " "),
                "/usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin "
                    + "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl setup --keep",
                "only the driver's own aes67ctl")
}

private func testWhatRunsAsRoot() {
    let tool = "/Library/D.driver/Contents/aes67ctl"
    let folders = ["/Library/D.driver/Contents", "/Library/D.driver", "/Library", "/"]
    func reason(_ path: String, _ change: (inout FileFacts) -> Void) -> String? {
        whyNotAsRoot(tool) { item in
            var facts = FileFacts(mode: (item == tool ? S_IFREG : S_IFDIR) | 0o755)
            if item == path { change(&facts) }
            return .found(facts)
        }
    }
    expectTrue(reason("") { _ in } == nil, "all of root")
    for path in [tool] + folders {
        let changes: [(inout FileFacts) -> Void] = [{ $0.owner = 501 }, { $0.mode |= S_IWGRP }, { $0.mode |= S_IWOTH },
                                                    { $0.isOpenByList = true }]
        for change in changes { expectEqual(reason(path, change) ?? "nil", "Not only root can change \(path)", "others") }
        expectEqual(reason(path) { $0.mode = S_IFLNK | 0o755 } ?? "nil", "\(path) can't be used", "a link")
        expectTrue(whyNotAsRoot(tool) { $0 == path ? .failed : .found(FileFacts(mode: ($0 == tool ? S_IFREG : S_IFDIR) | 0o755)) }
            == "\(path) can't be used", "one that can't be looked at")
    }
    expectEqual(reason(tool) { $0.mode = S_IFREG | 0o644 } ?? "nil", "\(tool) can't be used", "no program")
    expectTrue(whyNotAsRoot(tool) { _ in .missing } == "Driver too old", "a driver without the copy")
    expectTrue(whyNotAsRoot("aes67ctl") { _ in .found(FileFacts(mode: S_IFREG | 0o755)) } != nil, "not a whole path")

    // This Mac's own files
    expectTrue(whyNotAsRoot("/usr/bin/true") == nil, "a program of macOS")
    expectTrue(whyNotAsRoot("/usr/bin/aes67-never") == "Driver too old", "none there")
    let folder = "/tmp/aes67-\(UUID().uuidString)"
    defer { try? FileManager.default.removeItem(atPath: folder) }
    let copy = folder + "/true"
    do {
        try FileManager.default.createDirectory(atPath: folder, withIntermediateDirectories: false)
        try Data("#!/bin/sh\n".utf8).write(to: URL(fileURLWithPath: copy))
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: copy)
        // As root, which CI is, the file is good and the folder above, /tmp, is a link
        expectTrue(whyNotAsRoot(copy) == (getuid() == 0 ? "/tmp can't be used" : "Not only root can change \(copy)"), "the user's own")
        func isOpen(_ list: String) throws -> Bool? {
            _ = try runCommand("/bin/chmod", ["-N", copy])
            _ = try runCommand("/bin/chmod", ["+a", list, copy])
            guard case .found(let facts) = lookAtFile(copy) else { return nil }
            return facts.isOpenByList
        }
        expectTrue(try isOpen("everyone allow write") == true, "a list that lets others write")
        expectTrue(try isOpen("everyone allow read,execute") == false, "one that lets them read")
        expectTrue(try isOpen("everyone deny delete") == false, "one that forbids")
    } catch {
        expectTrue(false, "a file of the test: \(error)")
    }
}

private func testSetupOutcomes() {
    func outcome(_ status: Int32, _ text: String) -> RestartOutcome {
        setupOutcome(CommandResult(status: status, errorText: text))
    }
    expectTrue(outcome(0, "") == .restarted, "done")
    expectTrue(outcome(1, "0:66: execution error: User canceled. (-128)\n") == .cancelled, "cancelled")
    expectTrue(outcome(1, "10:20: execution error: \"en7\" not found\rThis Mac has en0\u{202E} (1)\n")
        == .failed("\"en7\" not found This Mac has en0"), "its own reason, on one line")
    guard case .failed(let long) = outcome(1, String(repeating: "x", count: 5000)) else {
        expectTrue(false, "failed")
        return
    }
    expectTrue(long.count == 303, "not longer than the window")
}

// MARK: - Networks

private func testNetworkChoices() {
    let services = [
        NetworkService(networkInterface: "en5", name: "Desk's \"USB\" $(id)\nLAN", kind: .wired),
        NetworkService(networkInterface: "en0", name: "Ethernet", kind: .wired),
        NetworkService(networkInterface: "en0", name: "Ethernet 2", kind: .wired),
        NetworkService(networkInterface: "en8", name: "No address", kind: .wired),
        NetworkService(networkInterface: "en9", name: "Gone", kind: .wired),
        NetworkService(networkInterface: "en1", name: "Wi-Fi", kind: .wireless),
        NetworkService(networkInterface: "bridge0", name: "Thunderbolt Bridge", kind: .bridge)
    ]
    let links = ["en5": false, "en0": true, "en8": true, "en1": true, "bridge0": false]
    let choices = networkChoices(services, addressed: ["en0", "en1"]) { links[$0] }
    expectEqual(choices.map { "\($0.id) \($0.name): \($0.stateText)" }.joined(separator: "; "),
                "en5 Desk's \"USB\" $(id) LAN: No cable; en0 Ethernet: Connected; en1 Wi-Fi: Sound can drop out", "choices")
    expectTrue(networkChoices(services, addressed: []) { links[$0] }.map(\.id) == ["en5"], "Wi-Fi without a network")
    expectTrue(networkChoices(services, addressed: ["bridge0"]) { _ in true }.map(\.id) == ["bridge0"], "a bridge in use")

    expectTrue(choices.first(wanted: nil) == "en0" && choices.first(wanted: "en1") == "en1"
        && choices.first(wanted: "en7") == "en0", "the first one")
    expectTrue([NetworkChoice]().first(wanted: "en0") == nil, "none")
    expectTrue(choices.next(to: "en0", by: 1) == "en1" && choices.next(to: "en1", by: 1) == "en1"
        && choices.next(to: "en5", by: -1) == "en5" && choices.next(to: nil, by: 1) == "en5", "arrow keys")
    expectTrue([NetworkChoice]().next(to: nil, by: 1) == nil, "arrow keys without a network")
}

/// This Mac's networks as a test wants them
final class FakeNetworks {
    private let lock = NSLock()
    private var reading: NetworkReading
    private var changed: () -> Void = {}
    private(set) var watches = 0
    private weak var watcher: NSObject?
    var isWatched: Bool { watcher != nil }

    init(_ ids: [String]) { reading = Self.reading(ids) }

    static func reading(_ ids: [String]) -> NetworkReading {
        NetworkReading(choices: ids.map { NetworkChoice(id: $0, name: "Port \($0)", state: .connected) },
                       names: ["en0": "Port en0", "en5": "Port en5", "en7": "Port en7"])
    }

    func set(_ ids: [String]) {
        lock.withLock { reading = Self.reading(ids) }
        changed()
    }

    func list() -> NetworkList {
        NetworkList(read: { [self] in lock.withLock { reading } }, watch: { [self] queue, changed in
            self.changed = { queue.async(execute: changed) }
            watches += 1
            let watcher = NSObject()
            self.watcher = watcher
            return watcher
        })
    }
}

private func testNetworkList() {
    let networks = FakeNetworks(["en0"])
    let list = networks.list()
    expectTrue(list.reading == nil && networks.watches == 0, "nobody looks")
    list.follow(true)
    list.follow(true)
    waitUntil("the networks") { list.reading?.choices.map(\.id) == ["en0"] }
    networks.set(["en0", "en5"])
    waitUntil("one more") { list.reading?.choices.count == 2 }
    list.follow(false)
    expectTrue(networks.isWatched, "the other view still looks")
    list.follow(false)
    expectTrue(!networks.isWatched && networks.watches == 1, "nobody looks any more")

    // This Mac's own, which can be any
    expectTrue(readNetworks().choices.allSatisfy { isInterfaceName($0.id) && isInterfaceHere($0.id) }, "this Mac's networks")
    expectTrue(!isInterfaceHere("en99"), "not one of this Mac")
}

/// The real one, which had a context that was freed too early: opening and
/// closing the Settings some twenty times ended the app
private func testNetworkWatcher() {
    let queue = DispatchQueue(label: "test.networks")
    for _ in 0..<500 {
        autoreleasepool { withExtendedLifetime(NetworkWatcher(on: queue) {}) {} }
    }
    let list = NetworkList(read: { NetworkReading() })
    for _ in 0..<300 {
        list.follow(true)
        list.follow(false)
    }
    list.follow(true)
    waitUntil("the networks after many times") { list.reading != nil }
    list.follow(false)
    queue.sync {}
}

// MARK: - The first start

private func testFirstStartRule() {
    func data(_ streams: [StreamReading] = [], _ settings: DriverSettings? = DriverSettings(),
              commands: [String] = ["add", "remove"]) -> DriverData {
        var data = driverData(streams, protocolMinor: 2, commands: commands)
        data.settings = settings
        return data
    }
    func needed(_ data: DriverData?, old: Bool = false) -> Bool { needsFirstStart(data) { old } }
    expectTrue(needed(data()), "a driver with nothing set up")
    expectTrue(!needed(nil), "no driver")
    expectTrue(!needed(data([], DriverSettings(hasFiles: true))), "a ptp.json or a streams.json")
    expectTrue(!needed(data([], nil)), "files not known")
    expectTrue(!needed(data([Situation.mix])), "a stream")
    expectTrue(!needed(data(), old: true), "streams of an earlier version")
    expectTrue(!needed(data(commands: ["reload"])), "a driver that is too old")
    var user = data()
    user.hasKey = false
    expectTrue(!needed(user), "not an administrator")
}
