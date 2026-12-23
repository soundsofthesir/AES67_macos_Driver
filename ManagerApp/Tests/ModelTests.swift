// The model behind the window and the menu bar item (#38), run by main.swift

import CoreAudio
import Foundation

private func model(_ monitor: DriverMonitor? = nil, longestLiveAge: TimeInterval = 5,
                   names: @escaping () -> [String: String] = { ["en0": "Ethernet"] }) -> ManagerModel {
    ManagerModel(monitor: monitor, settings: AppSettings(defaults: nil),
                 interfaceNames: names, appVersion: "1.0", longestLiveAge: longestLiveAge)
}

func testModel() {
    testSelection()
    testStates()
    testInterfaceNames()
    testWarningStays()
    testInstalledLater()
    testWatches()
    testMenuBarWrites()
    testSelectionWrites()
}

private func testSelection() {
    let model = model()
    expectTrue(!model.isAdvanced && model.isInMenuBar && model.tabs == [.streams, .channels], "defaults")
    expectTrue(model.selectedStream == nil, "nothing to select yet")
    model.take(.connected(driverData(Situation.running)), at: situationTime)
    expectEqual(model.selectedStream?.name ?? "nil", "Stage Box 1-8", "the first stream")

    model.isAdvanced = true
    model.tab = .stats
    model.select("Playback")
    expectTrue(model.selectedStream?.name == "Playback" && model.tab == .streams, "a link shows its stream")
    model.tab = .stats
    model.isAdvanced = false
    expectTrue(model.tab == .streams, "Stats goes with the advanced view")

    model.take(.connected(driverData([Situation.mix])), at: situationTime)
    expectEqual(model.selectedStream?.name ?? "nil", "FOH Mix", "the chosen stream was removed")
}

private func testStates() {
    let model = model()
    model.take(.connected(driverData(Situation.faulty, ptp: noClock)), at: situationTime)
    expectTrue(model.faultCount == 4 && model.faults.records.count == 4, "three streams and the clock")
    expectEqual(model.faultyStreams.map(\.name).joined(separator: ", "), "FOH Mix, Comms Program, Reaper stems",
        "order")
    expectTrue(model.interfaceNames == ["en0": "Ethernet"], "names of the networks")

    // A Core Audio call hangs: what was true once isn't shown for ever
    model.forgetStatus()
    expectTrue(model.data?.streams.count == 5 && model.faultCount == 0 && model.networkFault == nil,
               "the list stays without the status")
    expectTrue(model.faults.records.count == 4, "and so do the faults")

    model.take(.noDriver(isInstalled: false), at: situationTime)
    expectEqual(model.problem?.title ?? "nil", "Driver not installed", "no driver")
    expectTrue(model.groups.all.isEmpty && model.report.isEmpty, "nothing else to show")
}

private func testInterfaceNames() {
    var names = ["en0": "Ethernet"]
    var reads = 0
    let model = model(names: { reads += 1; return names })
    let data = driverData([reading("A", first: 1, count: 1, interface: "en7")])
    model.take(.connected(data), at: situationTime)
    names["en7"] = "USB LAN"
    model.take(.connected(data), at: situationTime.addingTimeInterval(1))
    expectTrue(model.interfaces == ["en7"] && reads == 1, "not at every reading")
    model.take(.connected(data), at: situationTime.addingTimeInterval(6))
    expectTrue(model.interfaces == ["USB LAN"], "an adapter that was plugged in later")
    model.take(.connected(data), at: situationTime.addingTimeInterval(60))
    expectTrue(reads == 2, "all names are known")
}

private func run(_ seconds: Double) { RunLoop.main.run(until: Date().addingTimeInterval(seconds)) }

/// The last view closes: the next reading comes only half a minute later
private func testWarningStays() {
    let model = model(longestLiveAge: 0.1)
    let (window, menu) = (UUID(), UUID())
    model.setVisible(window, true)
    model.setVisible(menu, true)
    model.take(.connected(driverData(Situation.faulty)), at: situationTime)
    model.setVisible(menu, false)
    model.setVisible(window, false)
    run(0.4)
    expectTrue(model.faultCount == 3, "the warning stays without a view")

    // Live again, and Core Audio gives nothing
    model.setVisible(window, true)
    run(0.4)
    expectTrue(model.faultCount == 0, "an old status isn't shown for long")
}

private func testInstalledLater() {
    let driver = CountingDriver(hasDevice: false)
    let model = model(DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01))
    model.setVisible(UUID(), true)
    run(0.1)
    expectEqual(model.problem?.title ?? "nil", "Driver not installed", "no driver")
    driver.install()
    run(0.1)
    expectEqual(model.problem?.title ?? "nil", "Driver not loaded", "installed, and Core Audio hasn't loaded it")
}

/// Counts the reads of the status
private final class CountingDriver: DriverSource {
    private let lock = NSLock()
    private var reads = 0
    private var installed = false
    let hasDevice: Bool

    init(hasDevice: Bool = true) { self.hasDevice = hasDevice }

    func install() { lock.withLock { installed = true } }
    var statusReads: Int { lock.withLock { reads } }

    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void) {}
    func listenToCoreAudio() {}
    func listenToStreamList(of device: AudioObjectID) {}
    func findDevice() -> AudioObjectID? { hasDevice ? 7 : nil }
    func isInstalled() -> Bool { lock.withLock { installed } }

    func read(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer {
        switch property {
        case .version: return .text("1")
        case .info: return .text(#"{"protocolMajor": 1, "protocolMinor": 1, "commands": [], "loadID": "a"}"#)
        case .streams: return .text(#"{"revision": 1, "streams": []}"#)
        case .status:
            lock.withLock { reads += 1 }
            return .text("""
                {"madeAtMs": \(madeAt(Date())), "streams": [],
                 "clock": {"source": "internal", "stable": true, "domain": 0}}
                """)
        }
    }
}

private func testWatches() {
    let driver = CountingDriver()
    let monitor = DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01)
    let model = model(monitor)
    let (window, menu, nextWindow) = (UUID(), UUID(), UUID())
    /// Reads within a fifth of a second
    func reads() -> Int {
        run(0.1)
        let before = driver.statusReads
        run(0.2)
        return driver.statusReads - before
    }
    expectTrue(reads() == 0 && driver.statusReads == 1 && model.data?.status != nil,
        "the symbol reads at first, and seldom")
    model.setVisible(window, true)
    model.setVisible(window, true)
    expectTrue(reads() > 1, "a visible window reads")
    model.setVisible(menu, true)
    model.setVisible(window, false)
    expectTrue(reads() > 1, "the open menu reads")
    model.setVisible(menu, false)
    expectTrue(reads() == 0, "nothing is open")
    // SwiftUI can make a view before the one that it replaces goes
    model.setVisible(window, true)
    model.setVisible(nextWindow, true)
    model.setVisible(window, false)
    expectTrue(reads() > 1, "the next view of a window reads")
    model.setVisible(nextWindow, false)
    expectTrue(reads() == 0, "nothing is open again")

    let before = driver.statusReads
    model.isInMenuBar = false
    run(0.1)
    expectTrue(model.data != nil && model.data?.status == nil, "without the symbol the status is forgotten")
    expectTrue(reads() == 0 && driver.statusReads == before, "and nothing is read")
    model.isInMenuBar = true
    run(0.1)
    expectTrue(driver.statusReads == before + 1, "the symbol is back")
}

/// MenuBarExtra writes back what it has. An update for that never ends.
private func testMenuBarWrites() {
    let model = model()
    var updates = 0
    let watch = model.objectWillChange.sink { updates += 1 }
    model.isInMenuBar = true
    expectTrue(updates == 0, "the same value again is no change")
    model.isInMenuBar = false
    model.isInMenuBar = false
    expectTrue(updates == 1 && !model.isInMenuBar, "another value is one change")
    watch.cancel()
}

/// A view that writes its choice back doesn't start another update
private func testSelectionWrites() {
    let model = model()
    model.take(.connected(driverData(Situation.running)), at: situationTime)
    model.select("Playback")
    var updates = 0
    let watch = model.objectWillChange.sink { updates += 1 }
    model.select("Playback")
    expectTrue(updates == 0, "the same stream again is no change")
    model.tab = .channels
    updates = 0
    model.select("Playback")
    expectTrue(updates > 0 && model.tab == .streams, "from another tab it shows the stream")
    watch.cancel()
}
