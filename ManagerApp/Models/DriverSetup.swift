import Combine
import Foundation

/// The settings that need a password and a restart of Core Audio: in the
/// Settings window, at the first start and in the bar about a clock. One Save
/// at a time. Used on the main thread.
final class DriverSetup: ObservableObject {
    enum Place { case settings, firstStart, bar }

    struct Failure: Equatable {
        let place: Place
        let reason: String
    }

    @Published var draft = SettingsDraft(DriverSettings(), networkInterface: nil)
    /// Where the user makes the change that is under way
    @Published private(set) var applying: Place?
    @Published private var failure: Failure?
    @Published private(set) var areSettingsOpen = false
    /// The first start, as far as the user has chosen something
    @Published private var chosenNetwork: String?
    @Published var firstClock = ClockChoice.network

    let networks: NetworkList
    private let model: ManagerModel
    private let run: ([String]) -> RestartOutcome
    private let read: () -> DriverSettings
    private let localAddresses: () -> [LocalAddress]
    private let longestWait: TimeInterval
    private let later: (TimeInterval, DispatchWorkItem) -> Void
    /// Runs after the first start, with the driver back
    var firstStartEnded: () -> Void = {}
    private static let queueName = "com.aes67.manager.setup"
    private let queue = DispatchQueue(label: queueName, qos: .userInitiated)
    private var seenLoadID: String?
    private var subscriptions: Set<AnyCancellable> = []
    private var waiting: (loadID: String?, done: () -> Void, limit: DispatchWorkItem)?

    /// `run` is on a queue of its own, as it waits for the password. After it,
    /// the driver gets `longestWait` seconds to come back. `later` runs the
    /// end of that wait.
    init(model: ManagerModel, networks: NetworkList = NetworkList(),
         run: @escaping ([String]) -> RestartOutcome = runSetup,
         read: @escaping () -> DriverSettings = { readDriverSettings() },
         localAddresses: @escaping () -> [LocalAddress] = { localNetworkAddresses() }, longestWait: TimeInterval = 5,
         later: @escaping (TimeInterval, DispatchWorkItem) -> Void = laterOnMain) {
        self.model = model
        self.networks = networks
        self.run = run
        self.read = read
        self.localAddresses = localAddresses
        self.longestWait = longestWait
        self.later = later
        // Both come before the change
        model.objectWillChange.receive(on: DispatchQueue.main)
            .sink { [weak self] in self?.modelChanged() }.store(in: &subscriptions)
        networks.$reading.receive(on: DispatchQueue.main)
            .sink { [weak self] _ in self?.networksChanged() }.store(in: &subscriptions)
    }

    static func laterOnMain(_ seconds: TimeInterval, _ work: DispatchWorkItem) {
        DispatchQueue.main.asyncAfter(deadline: .now() + seconds, execute: work)
    }

    // MARK: - The Settings window

    /// Also each time that the window gets the keyboard again. The files can
    /// have changed since, as with aes67ctl.
    func openSettings() {
        guard !areSettingsOpen else {
            // After a failure the changes stay as they are, to try them again
            if applying == nil, failure?.place != .settings { readDraft(keepsChanges: true) }
            return
        }
        areSettingsOpen = true
        if failure != nil { failure = nil }
        networks.follow(true)
        readDraft()
    }

    func closeSettings() {
        guard areSettingsOpen else { return }
        areSettingsOpen = false
        if failure?.place == .settings { failure = nil }
        networks.follow(false)
    }

    private func readDraft(keepsChanges: Bool = false) {
        let settings = read()
        let local = localAddresses()
        // The file can have an address instead
        let set = settings.networkInterface.map { set in local.first { $0.address == set }?.interface ?? set }
        let interface = set.flatMap { isInterfaceName($0) ? $0 : nil }
            ?? chosenInterface(model.data, local: local.map(\.interface))
        let new = keepsChanges ? draft.moved(to: settings, networkInterface: interface)
            : SettingsDraft(settings, networkInterface: interface)
        if new != draft { draft = new }
    }

    /// Nil while a field has something that the driver can't use
    var change: SettingsChange? { draft.change(isAdvanced: model.isAdvanced) }
    var hasChanges: Bool { change.map { !$0.isEmpty } ?? true }
    var canApply: Bool { canChange && change?.arguments != nil }
    /// Not without a driver, and not during another change
    var canChange: Bool { applying == nil && model.data != nil }

    func apply(done: @escaping () -> Void) {
        guard canApply, let change else { return }
        apply(change, at: .settings, done: done)
    }

    // MARK: - The first start and the bar

    /// The one that the user chose, as long as it is there
    var firstNetwork: String? {
        get { networks.reading?.choices.first(wanted: chosenNetwork) }
        set { chosenNetwork = newValue }
    }

    var canSetUp: Bool { canChange && firstNetwork != nil }

    func setUp() {
        guard canSetUp else { return }
        apply(SettingsChange(networkInterface: firstNetwork, clock: firstClock), at: .firstStart, done: firstStartEnded)
    }

    /// The one that the bar offers
    var domainWithClock: Int? {
        guard model.networkFault?.detail != nil, let domain = model.data?.status?.ptp?.domainWithClock,
              DriverSettings.domains.contains(domain) else { return nil }
        return domain
    }

    func use(domain: Int) {
        guard canChange else { return }
        apply(SettingsChange(domain: domain), at: .bar)
    }

    // MARK: - Applying

    private func apply(_ change: SettingsChange, at place: Place, done: @escaping () -> Void = {}) {
        guard applying == nil, let arguments = change.arguments else { return }
        failure = nil
        applying = place
        model.isSettingUp = true
        let earlier = model.data?.info.loadID
        queue.async { [weak self, run] in
            let outcome = run(arguments)
            DispatchQueue.main.async { self?.ended(outcome, at: place, earlier: earlier, done: done) }
        }
    }

    private func ended(_ outcome: RestartOutcome, at place: Place, earlier: String?, done: @escaping () -> Void) {
        switch outcome {
        case .cancelled: finish()
        case .failed(let reason):
            finish()
            failure = Failure(place: place, reason: reason)
        case .restarted:
            // If the driver doesn't come, the window says so
            let limit = DispatchWorkItem { [weak self] in self?.stopWaiting() }
            waiting = (earlier, done, limit)
            later(longestWait, limit)
            modelChanged()
        }
    }

    private func stopWaiting() {
        guard let ended = waiting else { return }
        // Or it would end the wait of the next change
        ended.limit.cancel()
        waiting = nil
        // The bar can have changed what the open Settings show
        if areSettingsOpen { readDraft(keepsChanges: applying != .settings) }
        finish()
        ended.done()
    }

    private func finish() {
        applying = nil
        model.isSettingUp = false
    }

    private func modelChanged() {
        guard let loadID = model.data?.info.loadID else { return }
        if let waiting, loadID != waiting.loadID { stopWaiting() }
        // The driver has come back after all
        if loadID != seenLoadID, seenLoadID != nil, applying == nil, failure != nil { failure = nil }
        seenLoadID = loadID
    }

    /// A network that has gone can't be chosen any more
    private func networksChanged() {
        objectWillChange.send()
        guard let choices = networks.reading?.choices, draft.networkInterface != draft.savedInterface,
              !choices.contains(where: { $0.id == draft.networkInterface }) else { return }
        draft.networkInterface = draft.savedInterface
    }
}

// MARK: - What the views show

extension DriverSetup {
    /// While Core Audio is away
    var isRestarting: Bool { applying != nil && model.data == nil }

    func reason(at place: Place) -> String? { failure.flatMap { shownPlace(of: $0) == place ? $0.reason : nil } }

    /// In the bar if the place where the user began has gone
    private func shownPlace(of failure: Failure) -> Place {
        switch failure.place {
        case .settings where areSettingsOpen: return .settings
        case .firstStart where model.showsFirstStart: return .firstStart
        default: return .bar
        }
    }

    /// The saved one too when it isn't there
    var networkMenu: [(id: String, name: String)] {
        let reading = networks.reading ?? NetworkReading()
        var ids = reading.choices.map(\.id)
        if let saved = draft.savedInterface, !ids.contains(saved) { ids.insert(saved, at: 0) }
        return ids.map { ($0, name(of: $0)) }
    }

    var latencies: [Double] {
        let received = (model.data?.streams ?? []).filter { $0.entry.direction == .receive }
        return draft.latencies(longerThan: received.compactMap(\.entry.packetTimeMs).max() ?? 0)
    }

    /// The driver leaves the streams on the network that each was added on
    var stayingStreams: String? {
        guard let new = draft.networkInterface, new != draft.savedInterface else { return nil }
        let used = Set((model.data?.streams ?? []).filter(\.entry.isEnabled)
            .compactMap { $0.status?.networkInterface ?? $0.entry.networkInterface }).subtracting([new])
        guard !used.isEmpty else { return nil }
        return localized("Your streams stay on %@.", used.sorted().map(name).joined(separator: ", "))
    }

    private func name(of interface: String) -> String {
        let names = model.interfaceNames.merging(networks.reading?.names ?? [:]) { $1 }
        return interfaceText(interface, names: names, isAdvanced: model.isAdvanced)
    }
}
