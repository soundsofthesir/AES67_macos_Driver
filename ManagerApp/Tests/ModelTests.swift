// The model behind the window and the menu bar item (#38), run by main.swift

import CoreAudio
import Foundation

private func model(_ monitor: DriverMonitor? = nil, isInstalled: Bool = true) -> ManagerModel {
    ManagerModel(monitor: monitor, settings: AppSettings(defaults: nil),
                 system: .init(isDriverInstalled: { isInstalled }, interfaceNames: { ["en0": "Ethernet"] }),
                 appVersion: "1.0")
}

func testModel() {
    testSelection()
    testStates()
    testWatches()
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
    let model = model(isInstalled: false)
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

    model.take(.noDriver, at: situationTime)
    expectEqual(model.problem?.title ?? "nil", "Driver not installed", "no driver")
    expectTrue(model.groups.all.isEmpty && model.report.isEmpty, "nothing else to show")
}

/// Counts the reads of the status
private final class CountingDriver: DriverSource {
    private let lock = NSLock()
    private var reads = 0
    var statusReads: Int { lock.withLock { reads } }

    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void) {}
    func listenToCoreAudio() {}
    func listenToStreamList(of device: AudioObjectID) {}
    func findDevice() -> AudioObjectID? { 7 }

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
    func run(_ seconds: Double) { RunLoop.main.run(until: Date().addingTimeInterval(seconds)) }
    /// Reads within a fifth of a second
    func reads() -> Int {
        run(0.1)
        let before = driver.statusReads
        run(0.2)
        return driver.statusReads - before
    }
    expectTrue(reads() == 0 && driver.statusReads == 1 && model.data?.status != nil,
        "the symbol reads at first, and seldom")
    model.setVisible(.window, true)
    model.setVisible(.window, true)
    expectTrue(reads() > 1, "a visible window reads")
    model.setVisible(.menu, true)
    model.setVisible(.window, false)
    expectTrue(reads() > 1, "the open menu reads")
    model.setVisible(.menu, false)
    expectTrue(reads() == 0, "nothing is open")

    let before = driver.statusReads
    model.isInMenuBar = false
    run(0.1)
    expectTrue(model.data != nil && model.data?.status == nil, "without the symbol the status is forgotten")
    expectTrue(reads() == 0 && driver.statusReads == before, "and nothing is read")
    model.isInMenuBar = true
    run(0.1)
    expectTrue(driver.statusReads == before + 1, "the symbol is back")
}
