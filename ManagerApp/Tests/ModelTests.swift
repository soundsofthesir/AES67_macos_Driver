// The model behind the window and the menu bar item (#38), run by main.swift

import CoreAudio
import Foundation

private func model(_ monitor: DriverMonitor? = nil, longestLiveAge: TimeInterval = 5,
                   names: @escaping () -> [String: String] = { ["en0": "Ethernet"] },
                   apps: @escaping ([DeviceUser]) -> AppsInUse = { _ in AppsInUse() }) -> ManagerModel {
    ManagerModel(monitor: monitor, settings: AppSettings(defaults: nil),
                 interfaceNames: names, appNames: apps, appVersion: "1.0", longestLiveAge: longestLiveAge)
}

func testModel() {
    testSelection()
    testStates()
    testInterfaceNames()
    testAddressNames()
    testApps()
    testUserReads()
    testDescriptionReads()
    testWarningStays()
    testInstalledLater()
    testWatches()
    testBusyMainThread()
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
    waitUntil("names of the networks") { model.interfaceNames == ["en0": "Ethernet"] }

    // A Core Audio call hangs: what was true once isn't shown for ever
    model.forgetStatus()
    expectTrue(model.data?.streams.count == 5 && model.faultCount == 0 && model.networkFault == nil,
               "the list stays without the status")
    expectTrue(model.faults.records.count == 4, "and so do the faults")

    model.take(.noDriver(isInstalled: false), at: situationTime)
    expectEqual(model.problem?.title ?? "nil", "Driver not installed", "no driver")
    expectTrue(model.groups.all.isEmpty && model.report.isEmpty, "nothing else to show")
}

/// What the model reads on its own queue, and whether that was the main thread
private final class NameReads {
    private let lock = NSLock()
    private var names = ["en0": "Ethernet"]
    private var count = 0
    private var onMainThread = false

    var reads: Int { lock.withLock { count } }
    var wasOnMainThread: Bool { lock.withLock { onMainThread } }
    func set(_ name: String?, for interface: String) { lock.withLock { names[interface] = name } }
    func read() -> [String: String] {
        lock.withLock {
            count += 1
            onMainThread = onMainThread || Thread.isMainThread
            return names
        }
    }
}

private func testInterfaceNames() {
    let source = NameReads()
    let model = model(names: source.read)
    let data = driverData([reading("A", first: 1, count: 1, interface: "en7")])
    func take(_ data: DriverData, after seconds: Double) {
        model.take(.connected(data), at: situationTime.addingTimeInterval(seconds))
    }
    take(data, after: 0)
    waitUntil("names are read") { model.interfaceNames["en0"] != nil }
    source.set("USB LAN", for: "en7")
    take(data, after: 1)
    run(0.05)
    expectTrue(model.interfaces == ["en7"] && source.reads == 1, "not at every reading")
    take(data, after: 6)
    waitUntil("an adapter that was plugged in later") { model.interfaces == ["USB LAN"] }
    take(data, after: 60)
    run(0.05)
    expectTrue(source.reads == 2, "all names are known")
    expectTrue(!source.wasOnMainThread, "names are never read on the main thread")

    // Unplugged: PTP can't use it, and macOS has no name for it any more
    source.set(nil, for: "en7")
    source.set("Hub LAN", for: "en8")
    take(driverData([reading("B", first: 1, count: 1, interface: "en8")], ptp: noNetwork, ptpInterface: "en7"), after: 70)
    waitUntil("the new one is looked up") { source.reads == 3 && model.interfaceNames["en8"] == "Hub LAN" }
    expectEqual(model.networkFault?.text ?? "nil", "PTP can't use USB LAN.", "an adapter that has gone keeps its name")

    // Another adapter gets the same BSD name while no stream uses it
    source.set("Dock LAN", for: "en7")
    take(driverData([reading("B", first: 1, count: 1, interface: "en0")]), after: 71)
    waitUntil("read again when other interfaces are used") { source.reads == 4 && model.interfaceNames["en7"] == "Dock LAN" }
    take(driverData([reading("A", first: 1, count: 1, interface: "en7")]), after: 72)
    waitUntil("also when each has a name") { source.reads == 5 && model.interfaces == ["Dock LAN"] }
}

/// Streams of a driver before protocol 1.2 can be known by an address only
private func testAddressNames() {
    let source = NameReads()
    source.set("Ethernet", for: "10.0.0.5")
    let model = model(names: source.read)
    let data = driverData([reading("A", first: 1, count: 1, interface: "10.0.0.5")])
    model.take(.connected(data), at: situationTime)
    waitUntil("the adapter with the address") { model.interfaces == ["Ethernet"] }
    source.set("USB LAN", for: "10.0.0.5")
    model.take(.connected(data), at: situationTime.addingTimeInterval(6))
    waitUntil("the address has moved to another one") { model.interfaces == ["USB LAN"] }
    source.set(nil, for: "10.0.0.5")
    model.take(.connected(data), at: situationTime.addingTimeInterval(12))
    waitUntil("no adapter has it") { model.interfaces == ["10.0.0.5"] }
}

private func testApps() {
    let lock = NSLock()
    var asked: [[DeviceUser]] = []
    var wasOnMainThread = false
    let model = model(apps: { users in
        lock.withLock {
            asked.append(users)
            wasOnMainThread = wasOnMainThread || Thread.isMainThread
        }
        return appsInUse(users) { appNamesInUse[$0] }
    })
    let service = DeviceUser(object: 92, processID: 99, isRecording: false, isPlaying: true)
    let onlyPlaying = DeviceUser(object: 90, processID: 501, isRecording: false, isPlaying: true)
    func expectApps(_ users: [DeviceUser]?, _ recording: [String], _ playing: [String], _ name: String) {
        model.take(.connected(driverData(Situation.running, users: users)), at: situationTime)
        waitUntil(name) { model.apps == AppsInUse(recording: recording, playing: playing) }
    }
    let safari = "Safari Graphics and Media"
    expectApps(nil, [], [], "a macOS that can't tell")
    expectApps([], [], [], "no app")
    expectApps([browser, reaper], ["REAPER"], ["REAPER", safari], "two apps")
    expectApps([browser, reaper], ["REAPER"], ["REAPER", safari], "the same two")
    expectApps([reaper], ["REAPER"], ["REAPER"], "the first has stopped")
    expectApps([onlyPlaying], [], ["REAPER"], "it no longer records")
    expectApps([service], [], [], "only the keepalive service")
    expectTrue(lock.withLock { asked } == [[browser, reaper], [reaper], [onlyPlaying], [service]], "asked only after a change")
    expectTrue(!lock.withLock { wasOnMainThread }, "app names are never read on the main thread")
    expectApps([reaper], ["REAPER"], ["REAPER"], "an app again")
    model.forgetStatus()
    expectTrue(model.apps == AppsInUse(), "not known without a status")
}

/// Core Audio is asked only while a view shows the apps
private func testUserReads() {
    let driver = CountingDriver()
    let monitor = DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 0.02, retryInterval: 0.01)
    let model = model(monitor, apps: { users in appsInUse(users) { appNamesInUse[$0] } })
    waitUntil("the menu bar symbol reads the status") { driver.statusReads > 3 }
    expectTrue(driver.userReads == 0, "but not the apps")
    let window = UUID()
    model.setVisible(window, true)
    waitUntil("apps in the window") { model.apps.playing == ["REAPER"] }
    model.setVisible(window, false)
    waitUntil("none without a window") { model.apps == AppsInUse() }
    run(0.05)
    let before = (users: driver.userReads, status: driver.statusReads)
    waitUntil("the symbol goes on") { driver.statusReads > before.status + 3 }
    expectTrue(driver.userReads == before.users, "without the apps")
}

/// The SDPs are read only while the window can offer one
private func testDescriptionReads() {
    let id = "66666666-7777-8888-9999-AAAAAAAAAAAA"
    let driver = CountingDriver(streams: """
        {"entry": {"sdp": {"direction": "sendonly"}, "mapping": {"streamID": "\(id)"}}, "readable": true}
        """, status: """
        {"id": "\(id)", "direction": "send", "state": "running", "connected": true,
         "counters": {"packetsSent": 1, "sendErrors": 0, "bytesSent": 1, "packetsSkipped": 0}}
        """)
    let model = model(DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01))
    func expectNoReads(_ name: String) {
        waitUntil("\(name): no SDP") { model.selectedSDP == nil }
        let before = driver.descriptionReads
        run(0.1)
        expectTrue(driver.descriptionReads == before && model.selectedSDP == nil, name)
    }
    let window = UUID()
    model.setVisible(window, true)
    waitUntil("the stream is there") { model.selectedStream?.status != nil }
    expectNoReads("not in the usual view")
    model.isAdvanced = true
    waitUntil("whole, with its line ends") { model.selectedSDP == "v=0\r\n" }
    let first = driver.descriptionReads
    waitUntil("read again with each status") { driver.descriptionReads > first + 1 }
    model.tab = .channels
    expectNoReads("another tab")
    model.tab = .streams
    waitUntil("back again") { model.selectedSDP != nil }
    driver.setDescriptions("[]")
    waitUntil("the stream isn't announced any more") { model.selectedSDP == nil }
    model.setVisible(window, false)
    waitUntil("the window is closed") { model.data?.users == nil }
    expectNoReads("nobody looks")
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
    waitUntil("an old status isn't shown for long") { model.faultCount == 0 }
}

private func testInstalledLater() {
    let driver = CountingDriver(hasDevice: false)
    let model = model(DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01))
    model.setVisible(UUID(), true)
    waitUntil("no driver") { model.problem?.title == "Driver not installed" }
    driver.install()
    waitUntil("installed, and Core Audio hasn't loaded it") { model.problem?.title == "Driver not loaded" }
}

/// Counts the reads of the status
private final class CountingDriver: DriverSource {
    private let lock = NSLock()
    private var reads = 0
    private var installed = false
    private var descriptions = #"[{"id": "66666666-7777-8888-9999-aaaaaaaaaaaa", "sdp": "v=0\r\n"}]"#
    private var descriptionCount = 0
    private var userCount = 0
    let hasDevice: Bool
    let streams: String
    private var status: String

    init(hasDevice: Bool = true, streams: String = "", status: String = "") {
        self.hasDevice = hasDevice
        self.streams = streams
        self.status = status
    }

    func setStatus(_ text: String) { lock.withLock { status = text } }
    func setDescriptions(_ text: String) { lock.withLock { descriptions = text } }
    var descriptionReads: Int { lock.withLock { descriptionCount } }
    var userReads: Int { lock.withLock { userCount } }

    func install() { lock.withLock { installed = true } }
    var statusReads: Int { lock.withLock { reads } }

    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void) {}
    func listenToCoreAudio() {}
    func listenToStreamList(of device: AudioObjectID) {}
    func findDevice() -> AudioObjectID? { hasDevice ? 7 : nil }
    func isInstalled() -> Bool { lock.withLock { installed } }
    func canReadKey() -> Bool { false }
    func readSettings() -> DriverSettings? { nil }
    func users(of device: AudioObjectID) -> [DeviceUser]? {
        lock.withLock {
            userCount += 1
            return [reaper]
        }
    }

    func read(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer {
        switch property {
        case .version: return .text("1")
        case .requests: return .missing
        case .info: return .text(#"{"protocolMajor": 1, "protocolMinor": 2, "commands": [], "loadID": "a"}"#)
        case .streams: return .text(#"{"revision": 1, "streams": [\#(streams)]}"#)
        case .descriptions:
            return lock.withLock {
                descriptionCount += 1
                return .text(#"{"descriptions": \#(descriptions)}"#)
            }
        case .status:
            return lock.withLock {
                reads += 1
                return .text("""
                    {"madeAtMs": \(madeAt(Date())), "streams": [\(status)],
                     "clock": {"source": "internal", "stable": true, "domain": 0}}
                    """)
            }
        }
    }
}

private func testWatches() {
    let driver = CountingDriver()
    let monitor = DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01)
    let model = model(monitor)
    let (window, menu, nextWindow) = (UUID(), UUID(), UUID())
    func expectReads(_ name: String) {
        let before = driver.statusReads
        waitUntil(name) { driver.statusReads > before + 2 && model.data?.users != nil }
    }
    func expectNoReads(_ name: String) {
        let before = driver.statusReads
        run(0.2)
        expectTrue(driver.statusReads == before, name)
    }
    /// The monitor forgets the apps just after it has changed its pace
    func waitUntilClosed() { waitUntil("nobody looks at the apps") { model.data?.users == nil } }

    waitUntil("the symbol reads at first") { model.data?.status != nil }
    expectNoReads("and seldom")
    expectTrue(driver.statusReads == 1, "only once")
    model.setVisible(window, true)
    model.setVisible(window, true)
    expectReads("a visible window reads")
    model.setVisible(menu, true)
    model.setVisible(window, false)
    expectReads("the open menu reads")
    model.setVisible(menu, false)
    waitUntilClosed()
    expectNoReads("nothing is open")
    // SwiftUI can make a view before the one that it replaces goes
    model.setVisible(window, true)
    model.setVisible(nextWindow, true)
    model.setVisible(window, false)
    expectReads("the next view of a window reads")
    model.setVisible(nextWindow, false)
    waitUntilClosed()
    expectNoReads("nothing is open again")

    let before = driver.statusReads
    model.isInMenuBar = false
    waitUntil("without the symbol the status is forgotten") { model.data != nil && model.data?.status == nil }
    expectNoReads("and nothing is read")
    model.isInMenuBar = true
    waitUntil("the symbol is back") { model.data?.status != nil }
    expectTrue(driver.statusReads == before + 1, "with one reading")
    expectNoReads("and seldom again")
}

/// While the main thread stands still, the readings must not pile up for it, and
/// a fault among them must not be lost
private func testBusyMainThread() {
    let id = "66666666-7777-8888-9999-AAAAAAAAAAAA"
    func status(_ state: String) -> String {
        """
        {"id": "\(id)", "direction": "send", "state": "\(state)", "connected": true,
         "counters": {"packetsSent": 1, "sendErrors": 0, "bytesSent": 1, "packetsSkipped": 0}}
        """
    }
    let driver = CountingDriver(streams: """
        {"entry": {"sdp": {"direction": "sendonly"}, "mapping": {"streamID": "\(id)"}}, "readable": true}
        """, status: status("running"))
    let model = model(DriverMonitor(source: driver, readInterval: 0.02, backgroundInterval: 600, retryInterval: 0.01))
    model.setVisible(UUID(), true)
    waitUntil("the stream runs") { model.selectedStream?.status != nil }
    run(0.1)

    var shown: [UInt64] = []
    let watch = model.$connection.dropFirst().sink { shown.append($0.data?.status?.madeAtMs ?? 0) }
    func standStill(for count: Int) {
        let (before, end) = (driver.statusReads, Date().addingTimeInterval(10))
        while driver.statusReads < before + count && Date() < end { usleep(1000) }
        expectTrue(driver.statusReads >= before + count, "the readings go on without the main thread")
    }
    let start = Date()
    standStill(for: 10)
    driver.setStatus(status("startFailed"))
    standStill(for: 5)
    driver.setStatus(status("running"))
    standStill(for: 10)
    let end = Date()
    run(0.2)
    watch.cancel()

    let late = shown.filter { $0 < madeAt(end) }
    // The last read can still have been under way at the end. It then comes by itself.
    expectTrue(late.count <= 2, "only the newest reading waited, not \(late.count)")
    expectTrue(shown.last.map { $0 >= madeAt(end) } == true, "the window has the newest one")
    expectTrue(shown == shown.sorted(), "no older one comes after it")
    expectTrue(model.faultCount == 0, "the fault is over")
    let fault = model.faults.earlier.first
    expectTrue(model.faults.earlier.count == 1 && fault?.kind == .couldNotStart, "and the app still tells it")
    expectTrue(fault?.start.map { $0 > start && $0 < end } == true, "with the time at which it began")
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
