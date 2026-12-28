// The steps of a Save, from the Settings, the first start and the bar about a
// clock (#27), run by main.swift. A stand-in takes the command.

import Foundation

func testSetup() {
    testSave()
    testCancelAndFailure()
    testDriverThatStaysAway()
    testFirstStart()
    testUseDomain()
    testNetworkThatGoes()
    testStayingStreams()
    testInterfaceOfSettings()
    testWindowInFront()
    testTwoWaits()
    testLatenciesOfStreams()
}

/// The window and the Settings with a driver, whose restart is played by the test
private final class SetupWindow {
    let model: ManagerModel
    let networks: FakeNetworks
    let setup: DriverSetup
    let changes: StreamChanges
    var file: DriverSettings
    var searched: [String] = []
    private let lock = NSLock()
    private var taken: [[String]] = []
    private var outcome = RestartOutcome.restarted
    private let answer = DispatchSemaphore(value: 0)
    private var load = 1

    var commands: [String] { lock.withLock { taken }.map { $0.joined(separator: " ") } }

    init(_ file: DriverSettings, networks ids: [String] = ["en0", "en7"], longestWait: TimeInterval = 60,
         later: @escaping (TimeInterval, DispatchWorkItem) -> Void = DriverSetup.laterOnMain) {
        self.file = file
        model = ManagerModel(monitor: nil, settings: AppSettings(defaults: nil), interfaceNames: { [:] },
                             appNames: { _ in AppsInUse() }, appVersion: "1.0")
        networks = FakeNetworks(ids)
        var run: ([String]) -> RestartOutcome = { _ in .cancelled }
        var read: () -> DriverSettings = { DriverSettings() }
        var started: (String) -> Void = { _ in }
        setup = DriverSetup(model: model, networks: networks.list(), run: { run($0) }, read: { read() },
                            localAddresses: { [("en0", "192.168.1.20")] }, longestWait: longestWait,
                            later: later)
        changes = StreamChanges(model: model, search: NetworkSearch(start: { interface, _, _ in
            started(interface)
            return {}
        }), localAddresses: { [("en0", "192.168.1.20")] })
        setup.firstStartEnded = { [changes] in changes.show(.network) }
        run = { [unowned self] arguments in
            lock.withLock { taken.append(arguments) }
            answer.wait()
            return lock.withLock { outcome }
        }
        read = { [unowned self] in self.file }
        started = { [unowned self] in searched.append($0) }
        model.setVisible(UUID(), true)
    }

    func connect(_ streams: [StreamReading] = [], ptp clock: DriverMessage.Ptp? = ptp()) {
        var data = driverData(streams, ptp: clock, protocolMinor: 2, commands: ["add", "remove", "remap"])
        data = DriverData(version: data.version, info: .init(protocolMajor: 1, protocolMinor: 2, commands: data.info.commands,
                                                             loadID: "\(load)"),
                          status: data.status, streams: streams, revision: 7, hasKey: true, settings: file)
        model.take(.connected(data), at: situationTime)
        settle()
    }

    func disconnect() {
        load += 1
        model.take(.noDriver(isInstalled: true), at: situationTime)
        settle()
    }

    func end(_ outcome: RestartOutcome) {
        lock.withLock { self.outcome = outcome }
        answer.signal()
    }

    func settle() { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }

    func openSettings() {
        setup.openSettings()
        waitUntil("the list of networks") { setup.networks.reading != nil }
        settle()
    }
}

private let saved = DriverSettings(hasFiles: true, networkInterface: "en0", clock: .network, domain: 3, latencyMs: 8)

private func testSave() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    window.openSettings()
    expectTrue(!setup.hasChanges && !setup.canApply && setup.draft.savedInterface == "en0", "nothing to apply")
    setup.draft.latencyMs = 12
    setup.draft.typedDomain = "9"
    expectTrue(setup.hasChanges && setup.canApply, "something to apply")
    var ends = 0
    setup.apply { ends += 1 }
    setup.apply { ends += 1 }
    waitUntil("the command") { !window.commands.isEmpty }
    expectTrue(!setup.canChange && !setup.isRestarting, "during the password")
    window.disconnect()
    expectTrue(setup.isRestarting && !setup.canApply, "Core Audio restarts")
    window.end(.restarted)
    window.settle()
    expectTrue(ends == 0 && setup.applying != nil, "waits for the driver")
    window.file.latencyMs = 12
    window.connect(Situation.runningNow)
    waitUntil("the end") { ends == 1 }
    expectTrue(setup.applying == nil && !setup.isRestarting && setup.reason(at: .bar) == nil, "all is well")
    expectEqual(window.commands.joined(separator: "; "), "setup --keep --latency 12",
                "one password, and no domain that nobody sees")

    setup.closeSettings()
    expectTrue(!window.networks.isWatched, "the list stops")
    window.openSettings()
    expectTrue(!setup.hasChanges && setup.draft.latencyMs == 12, "the new settings")
    setup.draft.latencyMs = 2
    setup.openSettings()
    expectTrue(setup.draft.latencyMs == 2, "a window that gets the keyboard again")
    setup.closeSettings()
    window.openSettings()
    expectTrue(!setup.hasChanges, "Cancel drops the changes")
}

private func testCancelAndFailure() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    window.openSettings()
    setup.draft.clock = .off
    var ends = 0
    setup.apply { ends += 1 }
    window.end(.cancelled)
    waitUntil("cancelled") { setup.applying == nil }
    expectTrue(setup.draft.clock == .off && setup.canApply && setup.reason(at: .settings) == nil
        && setup.reason(at: .bar) == nil && ends == 0, "as before, without an error")

    setup.apply { ends += 1 }
    window.end(.failed("PTP stays off"))
    waitUntil("failed") { setup.reason(at: .settings) == "PTP stays off" }
    expectTrue(setup.reason(at: .bar) == nil && setup.canApply && ends == 0, "said once, and the choice stays")
    setup.closeSettings()
    expectTrue(setup.reason(at: .bar) == nil, "read already")

    window.openSettings()
    setup.draft.clock = .off
    setup.apply { ends += 1 }
    setup.closeSettings()
    window.end(.failed("No driver"))
    waitUntil("the window says it") { setup.reason(at: .bar) == "No driver" }
    window.disconnect()
    window.connect(Situation.runningNow)
    waitUntil("until the driver comes back") { setup.reason(at: .bar) == nil }
}

private func testDriverThatStaysAway() {
    let window = SetupWindow(saved, longestWait: 0.05)
    window.connect(Situation.runningNow)
    window.openSettings()
    window.setup.draft.latencyMs = 2
    var ends = 0
    window.setup.apply { ends += 1 }
    window.disconnect()
    window.end(.restarted)
    waitUntil("no longer") { ends == 1 }
    expectTrue(!window.setup.isRestarting && window.model.problem?.title == "Driver not loaded", "the window says so")
    expectTrue(!window.setup.canChange, "nothing to change without a driver")
    window.model.take(.tooOld(version: nil), at: situationTime)
    expectTrue(!window.setup.canChange && !window.model.showsFirstStart, "a driver that is too old")
    window.setup.use(domain: 3)
    expectTrue(window.setup.applying == nil && window.commands.count == 1, "no command without a driver")
}

private func testFirstStart() {
    let window = SetupWindow(DriverSettings(), networks: [])
    let (setup, model) = (window.setup, window.model)
    window.connect(ptp: nil)
    expectTrue(model.showsFirstStart && window.searched.isEmpty, "the first start, without a search")
    setup.networks.follow(true)
    waitUntil("the list of networks") { setup.networks.reading != nil }
    expectTrue(setup.firstNetwork == nil && !setup.canSetUp, "no network")
    setup.setUp()
    expectTrue(setup.applying == nil, "nothing to set up")
    window.networks.set(["en0", "en7"])
    waitUntil("a network") { setup.firstNetwork == "en0" }
    setup.firstNetwork = "en7"
    window.networks.set(["en0"])
    waitUntil("it goes") { setup.firstNetwork == "en0" }

    setup.setUp()
    window.end(.cancelled)
    waitUntil("cancelled") { setup.applying == nil }
    expectTrue(model.showsFirstStart && setup.reason(at: .firstStart) == nil && setup.canSetUp, "as it was")
    setup.setUp()
    window.end(.failed("Full"))
    waitUntil("failed") { setup.reason(at: .firstStart) == "Full" }
    expectTrue(model.showsFirstStart && setup.reason(at: .bar) == nil, "said on the screen")

    setup.firstClock = .off
    setup.setUp()
    window.disconnect()
    expectTrue(model.showsFirstStart && setup.isRestarting, "stays during the restart")
    window.end(.restarted)
    window.file = DriverSettings(hasFiles: true, networkInterface: "en0")
    window.connect(ptp: nil)
    waitUntil("the search") { window.searched == ["en0"] }
    expectTrue(!model.showsFirstStart && model.shownPane == .network && window.changes.focus == .heading, "on the network")
    expectEqual(window.commands.last ?? "nil", "setup --keep --interface en0 --no-ptp", "network and clock")
    expectTrue(window.commands.first == "setup --keep --interface en0 --no-ptp-grandmaster", "the clock at first")
}

private func testUseDomain() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    expectTrue(setup.domainWithClock == nil, "a clock")
    window.connect(Situation.runningNow, ptp: noNetwork)
    expectTrue(setup.domainWithClock == nil, "no network")
    var odd = noClock
    odd.domainWithClock = 200
    window.connect(Situation.runningNow, ptp: odd)
    expectTrue(setup.domainWithClock == nil, "a domain that can't be set")
    window.connect(Situation.runningNow, ptp: noClock)
    expectTrue(setup.domainWithClock == 3, "domain 3")
    setup.use(domain: 3)
    window.end(.failed("Core Audio didn't load the driver"))
    waitUntil("failed") { setup.reason(at: .bar) == "Core Audio didn't load the driver" }
    setup.use(domain: 3)
    expectTrue(setup.reason(at: .bar) == nil, "tried again")
    window.end(.cancelled)
    waitUntil("cancelled") { setup.applying == nil }
    expectTrue(setup.reason(at: .bar) == nil && setup.domainWithClock == 3, "as it was")
    expectEqual(window.commands.joined(separator: "; "), "setup --keep --ptp-domain 3; setup --keep --ptp-domain 3",
                "only the domain")

    window.file.domain = 0
    window.openSettings()
    setup.use(domain: 3)
    window.disconnect()
    window.end(.restarted)
    window.file.domain = 3
    window.connect(Situation.runningNow)
    waitUntil("the end") { setup.applying == nil }
    expectTrue(setup.draft.domain == 3 && !setup.hasChanges, "open Settings show it")
}

private func testNetworkThatGoes() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    window.openSettings()
    setup.draft.networkInterface = "en7"
    setup.draft.latencyMs = 2
    window.networks.set(["en0"])
    waitUntil("back to the saved one") { setup.draft.networkInterface == "en0" }
    expectTrue(setup.draft.latencyMs == 2, "the other changes stay")
    window.networks.set([])
    waitUntil("no network") { setup.networks.reading?.choices.isEmpty == true }
    expectTrue(setup.networkMenu.map(\.name) == ["Port en0"] && setup.draft.networkInterface == "en0", "the saved one stays")
}

private func testStayingStreams() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    window.openSettings()
    expectTrue(setup.stayingStreams == nil, "nothing to say")
    setup.draft.networkInterface = "en7"
    expectEqual(setup.stayingStreams ?? "nil", "Your streams stay on Port en0.", "streams on the other network")
    window.connect([])
    expectTrue(setup.stayingStreams == nil, "no streams")
}

private func testInterfaceOfSettings() {
    var data = driverData([], ptp: nil, protocolMinor: 2)
    data.settings = DriverSettings(hasFiles: true, networkInterface: "en7")
    expectEqual(chosenInterface(data, local: ["en0"], isHere: { _ in true }) ?? "nil", "en7", "the set one with the clock off")
    expectEqual(chosenInterface(data, local: ["en0"], isHere: { _ in false }) ?? "nil", "en0", "not one that has gone")

    let window = SetupWindow(DriverSettings(hasFiles: true, networkInterface: "192.168.1.20", clock: .network))
    window.connect()
    window.openSettings()
    expectTrue(window.setup.draft.networkInterface == "en0" && !window.setup.hasChanges, "an address in the file")
}

/// Somebody changes a file with aes67ctl while the Settings are open
private func testWindowInFront() {
    let window = SetupWindow(saved)
    let setup = window.setup
    window.connect(Situation.runningNow)
    window.openSettings()
    setup.draft.latencyMs = 12
    window.file.domain = 9
    window.file.latencyMs = 4
    setup.openSettings()
    expectTrue(setup.draft.latencyMs == 12 && setup.draft.domain == 9 && setup.draft.saved.latencyMs == 4,
               "the new domain, and the user's latency")
    window.file.latencyMs = 12
    setup.openSettings()
    expectTrue(!setup.hasChanges, "the same change made elsewhere")

    setup.draft.latencyMs = 20
    setup.apply {}
    window.file.latencyMs = 20
    setup.openSettings()
    expectTrue(setup.hasChanges, "not during a change")
    window.end(.failed("Core Audio didn't load the driver"))
    waitUntil("failed") { setup.reason(at: .settings) != nil }
    setup.openSettings()
    expectTrue(setup.canApply && setup.reason(at: .settings) != nil, "it can be tried again")
}

/// The driver comes back at once from the first change, and slowly from the second.
/// The test says when the time of each wait is up, so a slow machine changes nothing
private func testTwoWaits() {
    var limits: [DispatchWorkItem] = []
    let window = SetupWindow(saved, later: { limits.append($1) })
    let setup = window.setup
    window.connect(Situation.runningNow)
    func change(_ domain: Int) {
        let waits = limits.count
        setup.use(domain: domain)
        window.disconnect()
        window.end(.restarted)
        waitUntil("the wait for the driver") { limits.count == waits + 1 }
        expectTrue(setup.isRestarting, "the restart")
    }
    change(3)
    window.connect(Situation.runningNow)
    waitUntil("the first end") { setup.applying == nil }
    change(4)
    guard limits.count == 2 else { return }
    limits[0].perform()
    expectTrue(setup.isRestarting, "the first wait doesn't end the second")
    limits[1].perform()
    expectTrue(setup.applying == nil, "the second ends by itself")
}

private func testLatenciesOfStreams() {
    let window = SetupWindow(saved)
    let setup = window.setup
    func stream(_ direction: StreamDirection, _ packetTime: Double?) -> StreamReading {
        var entry = Situation.mix.entry
        entry.direction = direction
        entry.packetTimeMs = packetTime
        return StreamReading(id: "\(direction) \(packetTime ?? 0)", entry: entry, isReadable: true, status: nil,
                             activity: nil, change: nil)
    }
    window.connect([stream(.receive, 1), stream(.send, 4)])
    window.openSettings()
    expectTrue(setup.latencies == [2, 4, 8, 12, 20], "usual packets")
    window.connect([stream(.receive, 4), stream(.receive, nil)])
    expectTrue(setup.latencies == [8, 12, 20], "longer than packets of 4 ms")
    window.file.latencyMs = 2
    setup.openSettings()
    expectTrue(setup.latencies == [2, 8, 12, 20] && !setup.hasChanges, "one that is set already stays")
}
