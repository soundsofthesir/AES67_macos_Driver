import Combine
import Foundation

enum ManagerTab: CaseIterable {
    case streams, channels, stats
}

/// Something on the screen that shows the status
enum StatusViewer: Hashable {
    case window, menu
}

/// What the window and the menu bar item show. It collects the driver's
/// readings, as DriverMonitor has only the last two. Used on the main thread.
final class ManagerModel: ObservableObject {
    @Published private(set) var connection = DriverConnection.notReadYet
    @Published private(set) var isDriverInstalled = false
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
    @Published var isInMenuBar: Bool {
        didSet {
            settings.isInMenuBar = isInMenuBar
            updateMenuBarWatch()
        }
    }

    let appVersion: String

    private let settings: AppSettings
    private let monitor: DriverMonitor?
    private let system: System
    private var watches: [StatusViewer: DriverWatch] = [:]
    private var menuBarWatch: DriverWatch?
    private var subscription: AnyCancellable?
    private var expiry: DispatchWorkItem?

    /// What the model asks the Mac for, apart from the driver
    struct System {
        var isDriverInstalled: () -> Bool
        var interfaceNames: () -> [String: String]
    }

    init(monitor: DriverMonitor?, settings: AppSettings, system: System, appVersion: String) {
        self.monitor = monitor
        self.settings = settings
        self.system = system
        self.appVersion = appVersion
        isAdvanced = settings.isAdvanced
        isInMenuBar = settings.isInMenuBar
        updateMenuBarWatch()
        subscription = monitor?.$connection.dropFirst().sink { [weak self] in self?.take($0, at: Date()) }
    }

    // MARK: - Reading

    /// Reads the status once a second while one of them is visible
    func setVisible(_ viewer: StatusViewer, _ isVisible: Bool) {
        guard isVisible != (watches[viewer] != nil) else { return }
        watches[viewer] = isVisible ? monitor?.watch(.live) : nil
        if isVisible && data?.status != nil { limitAge() }
    }

    private func updateMenuBarWatch() {
        guard isInMenuBar != (menuBarWatch != nil) else { return }
        menuBarWatch = isInMenuBar ? monitor?.watch(.background) : nil
    }

    func take(_ new: DriverConnection, at now: Date) {
        if new.data?.streams.map(\.entry.networkInterface) != connection.data?.streams.map(\.entry.networkInterface) {
            interfaceNames = system.interfaceNames()
        }
        if new == .noDriver { isDriverInstalled = system.isDriverInstalled() }
        connection = new

        expiry?.cancel()
        guard let data = new.data, let status = data.status else { return }
        faults.add(data, at: now)
        clock.add(status)
        limitAge()
    }

    /// A Core Audio call can hang. The last reading then stays, and is no
    /// longer true.
    private func limitAge() {
        expiry?.cancel()
        let work = DispatchWorkItem { [weak self] in self?.forgetStatus() }
        expiry = work
        let longest = watches.isEmpty ? FaultHistory.longestGap : Self.longestLiveAge
        DispatchQueue.main.asyncAfter(deadline: .now() + longest, execute: work)
    }

    /// While someone looks, an older status isn't shown any more
    private static let longestLiveAge: TimeInterval = 5

    func forgetStatus() {
        guard case .connected(var data) = connection else { return }
        data.status = nil
        data.streams = data.streams.map(\.withoutStatus)
        connection = .connected(data)
    }

    // MARK: - What the views show

    var data: DriverData? { connection.data }
    var groups: StreamGroups { StreamGroups(data?.streams ?? []) }
    var networkFault: NetworkFault? { NetworkFault(data?.status) }
    var problem: DriverProblem? {
        DriverProblem(connection, isInstalled: isDriverInstalled, appVersion: appVersion)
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

    func select(_ streamID: String?) {
        guard let streamID else { return }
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
