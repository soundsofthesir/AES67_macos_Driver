import Combine
import Foundation

enum ManagerTab: CaseIterable {
    case streams, channels, stats
}

/// What the main part of the Streams tab shows
enum StreamsPane {
    case stream
    /// The streams on the network, to add
    case network
    /// An SDP or an address, to add a stream that isn't announced
    case other
    /// The form for a new send stream
    case newStream
    /// The streams of an earlier version
    case oldStreams
}

/// What the window and the menu bar item show. Used on the main thread.
final class ManagerModel: ObservableObject {
    @Published private(set) var connection = DriverConnection.notReadYet
    @Published private(set) var faults = FaultHistory()
    @Published private(set) var clock = ClockHistory()
    /// The names of the network interfaces, as System Settings has them. One
    /// that has gone keeps its name.
    @Published private(set) var interfaceNames: [String: String] = [:]
    /// The apps that use the device now
    @Published private(set) var apps = AppsInUse()

    @Published var tab = ManagerTab.streams {
        didSet { updateDescriptionReads() }
    }
    @Published var pane = StreamsPane.stream {
        didSet { updateDescriptionReads() }
    }
    @Published private var chosenStream: String? {
        didSet { updateDescriptionReads() }
    }

    @Published var isAdvanced: Bool {
        didSet {
            settings.isAdvanced = isAdvanced
            if !isAdvanced && tab == .stats { tab = .streams }
            updateDescriptionReads()
        }
    }
    /// MenuBarExtra writes the value it has back each time the app's scenes are
    /// updated. Published again, that starts the next update, without end.
    var isInMenuBar: Bool {
        get { hasMenuBarItem }
        set {
            guard newValue != hasMenuBarItem else { return }
            hasMenuBarItem = newValue
            settings.isInMenuBar = newValue
            updateMenuBarWatch()
        }
    }
    @Published private var hasMenuBarItem: Bool

    /// Whether the window has the screen of the first start
    @Published private(set) var showsFirstStart = false
    /// While the driver's settings change. The first start stays meanwhile, as
    /// the driver goes away and comes back.
    var isSettingUp = false {
        didSet { updateFirstStart() }
    }

    let appVersion: String

    private let settings: AppSettings
    private let monitor: DriverMonitor?
    private static let namesQueueName = "com.aes67.manager.names"
    // Both ask macOS, which can take a while: only on this queue
    private let namesQueue = DispatchQueue(label: ManagerModel.namesQueueName, qos: .userInitiated)
    private let readInterfaceNames: () -> [String: String]
    private let readAppNames: ([DeviceUser]) -> AppsInUse
    private let longestLiveAge: TimeInterval
    private let readHasOldStreams: () -> Bool
    private lazy var hasOldStreams = readHasOldStreams()
    private var visibleViews: Set<UUID> = []
    private var liveWatch: DriverWatch?
    private var menuBarWatch: DriverWatch?
    private var subscription: AnyCancellable?
    private var expiry: DispatchWorkItem?
    private var statusTakenAt: DispatchTime?
    private var namesReadAt: Date?
    private var isReadingNames = false
    private var namedInterfaces: Set<String> = []
    private var namedUsers: [DeviceUser] = []
    private var readsDescriptions = false
    private var ownReadings = DriverReadings()

    /// While someone looks, a status older than `longestLiveAge` isn't shown any more
    init(monitor: DriverMonitor?, settings: AppSettings, interfaceNames: @escaping () -> [String: String],
         appNames: @escaping ([DeviceUser]) -> AppsInUse, appVersion: String, longestLiveAge: TimeInterval = 5,
         hasOldStreams: @escaping () -> Bool = { false }) {
        self.monitor = monitor
        self.settings = settings
        readInterfaceNames = interfaceNames
        readAppNames = appNames
        self.longestLiveAge = longestLiveAge
        readHasOldStreams = hasOldStreams
        self.appVersion = appVersion
        isAdvanced = settings.isAdvanced
        hasMenuBarItem = settings.isInMenuBar
        updateMenuBarWatch()
        subscription = monitor?.$readings.dropFirst().sink { [weak self] in self?.show($0, at: Date()) }
    }

    // MARK: - Reading

    /// Reads the status once a second while one of them is visible
    func setVisible(_ view: UUID, _ isVisible: Bool) {
        guard isVisible != visibleViews.contains(view) else { return }
        if isVisible { visibleViews.insert(view) } else { visibleViews.remove(view) }
        if visibleViews.isEmpty {
            liveWatch = nil
        } else if liveWatch == nil {
            liveWatch = monitor?.watch(.live)
        }
        monitor?.setWantsUsers(!visibleViews.isEmpty)
        updateDescriptionReads()
        limitAge()
    }

    private func updateMenuBarWatch() {
        guard isInMenuBar != (menuBarWatch != nil) else { return }
        menuBarWatch = isInMenuBar ? monitor?.watch(.background) : nil
    }

    /// One reading without a monitor, as the tests and the pictures have it
    func take(_ new: DriverConnection, at now: Date) {
        ownReadings.add(new, at: now)
        show(ownReadings, at: now)
    }

    private func show(_ new: DriverReadings, at now: Date) {
        connection = new.connection
        updateFirstStart()
        updateInterfaceNames(at: now)
        updateApps()
        updateDescriptionReads()
        statusTakenAt = data?.status == nil ? nil : .now()
        limitAge()
        if faults != new.faults { faults = new.faults }
        if clock != new.clock { clock = new.clock }
    }

    private func updateFirstStart() {
        guard !isSettingUp else { return }
        let isNeeded = needsFirstStart(data) { hasOldStreams }
        if isNeeded != showsFirstStart { showsFirstStart = isNeeded }
    }

    private static let namesPause: TimeInterval = 5

    /// When other interfaces are used. Also every few seconds while one has no
    /// name, as its adapter can be plugged in later, or is an address, which can
    /// move to another adapter.
    private func updateInterfaceNames(at now: Date) {
        let used = Set((data?.usedInterfaces ?? []) + [data?.ptpInterface].compactMap { $0 })
        let isDue = namesReadAt.map { abs(now.timeIntervalSince($0)) >= Self.namesPause } ?? true
        let canChange = used.contains { interfaceNames[$0] == nil || Self.isAddress($0) }
        guard !isReadingNames, used != namedInterfaces || isDue && canChange else { return }
        namedInterfaces = used
        guard !used.isEmpty else { return }
        isReadingNames = true
        namesReadAt = now
        namesQueue.async { [weak self, readInterfaceNames] in
            let names = readInterfaceNames()
            DispatchQueue.main.async {
                guard let self else { return }
                self.isReadingNames = false
                // An adapter that has gone keeps its name, but an address
                // that has gone is no longer that adapter's
                let all = self.interfaceNames.filter { !Self.isAddress($0.key) }.merging(names) { _, new in new }
                if all != self.interfaceNames { self.interfaceNames = all }
            }
        }
    }

    /// Streams can be set to an address instead of an interface such as "en0"
    private static func isAddress(_ interface: String) -> Bool { interface.contains(".") }

    /// Asks for the names when other processes use the device
    private func updateApps() {
        let users = data?.users ?? []
        guard users != namedUsers else { return }
        namedUsers = users
        guard !users.isEmpty else {
            if apps != AppsInUse() { apps = AppsInUse() }
            return
        }
        namesQueue.async { [weak self, readAppNames] in
            let names = readAppNames(users)
            DispatchQueue.main.async {
                guard let self, self.namedUsers == users, self.apps != names else { return }
                self.apps = names
            }
        }
    }

    /// Reads the SDPs only while the window can offer one to copy
    private func updateDescriptionReads() {
        let isWanted = isAdvanced && tab == .streams && pane == .stream && !visibleViews.isEmpty
            && selectedStream?.entry.direction == .send
        guard isWanted != readsDescriptions else { return }
        readsDescriptions = isWanted
        monitor?.setWantsDescriptions(isWanted)
    }

    /// A Core Audio call can hang. The last reading then stays, and is no
    /// longer true. Counted from that reading, also when a view opens or closes.
    private func limitAge() {
        expiry?.cancel()
        guard let statusTakenAt else { return }
        let work = DispatchWorkItem { [weak self] in self?.forgetStatus() }
        expiry = work
        let longest = visibleViews.isEmpty ? FaultHistory.longestGap : longestLiveAge
        // A view that opens gets a moment for its first reading
        let soonest = DispatchTime.now() + min(longest, Self.firstReadingTime)
        DispatchQueue.main.asyncAfter(deadline: max(statusTakenAt + longest, soonest), execute: work)
    }

    private static let firstReadingTime: TimeInterval = 2

    func forgetStatus() {
        guard case .connected(var data) = connection else { return }
        statusTakenAt = nil
        data.status = nil
        data.streams = data.streams.map(\.withoutStatus)
        data.descriptions = [:]
        data.users = nil
        connection = .connected(data)
        updateApps()
    }

    // MARK: - What the views show

    var data: DriverData? { connection.data }
    var groups: StreamGroups { StreamGroups(data?.streams ?? []) }
    var networkFault: NetworkFault? { NetworkFault(data, names: interfaceNames, isAdvanced: isAdvanced) }
    /// The networks that the streams and PTP use
    var interfaces: [String] {
        (data?.usedInterfaces ?? []).map { interfaceText($0, names: interfaceNames, isAdvanced: isAdvanced) }
    }
    /// The SDP of the stream in the window, to copy. Only in the advanced view.
    var selectedSDP: String? {
        guard isAdvanced, let id = selectedStream?.status?.id else { return nil }
        return data?.descriptions[id]
    }
    var hasDevice: Bool {
        if case .noDriver = connection { return false }
        return true
    }
    var problem: DriverProblem? {
        DriverProblem(connection, appVersion: appVersion)
    }

    /// The streams with a fault now, in the sidebar's order
    var faultyStreams: [StreamReading] { groups.all.filter { $0.fault != nil } }
    var faultCount: Int { faultyStreams.count + (networkFault == nil ? 0 : 1) }

    /// Stats only in the advanced view
    var tabs: [ManagerTab] { ManagerTab.allCases.filter { $0 != .stats || isAdvanced } }

    /// The stream in the main part of the window: the one chosen, or the first
    var selectedStream: StreamReading? {
        let streams = groups.all
        return streams.first { $0.id == chosenStream } ?? streams.first
    }

    /// Without a stream to show, the window has the ones to add
    var shownPane: StreamsPane { pane == .stream && selectedStream == nil ? .network : pane }
    /// Whether the window can add and remove streams
    var canChange: Bool { data?.canChange ?? false }
    var canMove: Bool { data?.canMove ?? false }
    /// Whether another user could
    var needsAdministrator: Bool { data.map { $0.takesChanges && !$0.hasKey } ?? false }
    var isWindowVisible: Bool { !visibleViews.isEmpty }

    /// Reads the streams after a change. `done` runs once `data` has it.
    func readStreams(then done: @escaping () -> Void) {
        guard let monitor else {
            done()
            return
        }
        monitor.readStreamList(then: done)
    }

    /// A view can write the same choice again while it is updated. That is no
    /// change, as with isInMenuBar.
    func select(_ streamID: String?) {
        guard let streamID, streamID != chosenStream || tab != .streams || pane != .stream else { return }
        chosenStream = streamID
        pane = .stream
        tab = .streams
    }

    var report: String {
        data.map { statsReport($0, history: faults, appVersion: appVersion, now: Date()) } ?? ""
    }
}

extension DriverConnection {
    var data: DriverData? {
        if case .connected(let data) = self { return data }
        return nil
    }
}

private extension StreamReading {
    /// What the list alone says
    var withoutStatus: StreamReading {
        guard status != nil else { return self }
        return StreamReading(id: id, entry: entry, isReadable: isReadable, status: nil, activity: nil, change: nil)
    }
}
