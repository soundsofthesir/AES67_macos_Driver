import Combine
import Foundation

enum ManagerTab: CaseIterable {
    case streams, channels, stats
}

/// What the window and the menu bar item show. It collects the driver's
/// readings, as DriverMonitor has only the last two. Used on the main thread.
final class ManagerModel: ObservableObject {
    @Published private(set) var connection = DriverConnection.notReadYet
    @Published private(set) var faults = FaultHistory()
    @Published private(set) var clock = ClockHistory()
    /// The names of the network interfaces, as System Settings has them
    @Published private(set) var interfaceNames: [String: String] = [:]

    @Published var tab = ManagerTab.streams
    @Published private var chosenStream: String?

    @Published var isAdvanced: Bool {
        didSet {
            settings.isAdvanced = isAdvanced
            if !isAdvanced && tab == .stats { tab = .streams }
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

    let appVersion: String

    private let settings: AppSettings
    private let monitor: DriverMonitor?
    private let readInterfaceNames: () -> [String: String]
    private let longestLiveAge: TimeInterval
    private var visibleViews: Set<UUID> = []
    private var liveWatch: DriverWatch?
    private var menuBarWatch: DriverWatch?
    private var subscription: AnyCancellable?
    private var expiry: DispatchWorkItem?
    private var statusTakenAt: DispatchTime?
    private var namesReadAt: Date?

    /// While someone looks, a status older than `longestLiveAge` isn't shown any more
    init(monitor: DriverMonitor?, settings: AppSettings, interfaceNames: @escaping () -> [String: String],
         appVersion: String, longestLiveAge: TimeInterval = 5) {
        self.monitor = monitor
        self.settings = settings
        readInterfaceNames = interfaceNames
        self.longestLiveAge = longestLiveAge
        self.appVersion = appVersion
        isAdvanced = settings.isAdvanced
        hasMenuBarItem = settings.isInMenuBar
        updateMenuBarWatch()
        subscription = monitor?.$connection.dropFirst().sink { [weak self] in self?.take($0, at: Date()) }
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
        limitAge()
    }

    private func updateMenuBarWatch() {
        guard isInMenuBar != (menuBarWatch != nil) else { return }
        menuBarWatch = isInMenuBar ? monitor?.watch(.background) : nil
    }

    func take(_ new: DriverConnection, at now: Date) {
        updateInterfaceNames(for: new, at: now)
        connection = new
        statusTakenAt = new.data?.status == nil ? nil : .now()
        limitAge()
        guard let data = new.data, let status = data.status else { return }
        faults.add(data, at: now)
        clock.add(status)
    }

    private static let namesPause: TimeInterval = 5

    /// Again while one has no name: its adapter can be plugged in later
    private func updateInterfaceNames(for new: DriverConnection, at now: Date) {
        let used = usedInterfaces(new.data?.streams ?? [])
        let isNew = used != usedInterfaces(data?.streams ?? [])
        let isMissing = used.contains { interfaceNames[$0] == nil }
        let isDue = namesReadAt.map { abs(now.timeIntervalSince($0)) >= Self.namesPause } ?? true
        guard isNew || (isMissing && isDue) else { return }
        namesReadAt = now
        let names = readInterfaceNames()
        if names != interfaceNames { interfaceNames = names }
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
        connection = .connected(data)
    }

    // MARK: - What the views show

    var data: DriverData? { connection.data }
    var groups: StreamGroups { StreamGroups(data?.streams ?? []) }
    var networkFault: NetworkFault? { NetworkFault(data) }
    /// The networks that the streams use
    var interfaces: [String] {
        interfaceTexts(data?.streams ?? [], names: interfaceNames, isAdvanced: isAdvanced)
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

    /// A view can write the same choice again while it is updated. That is no
    /// change, as with isInMenuBar.
    func select(_ streamID: String?) {
        guard let streamID, streamID != chosenStream || tab != .streams else { return }
        chosenStream = streamID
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
