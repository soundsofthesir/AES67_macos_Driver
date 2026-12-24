import Combine
import Foundation

/// A place in the window that gets the keyboard and VoiceOver after a step
enum FocusPlace: Hashable {
    case heading, otherStream, remove, keep, address, change, firstChannel, done
    case add(String)
    case old(Int, StreamDirection)
}

/// Where a refusal is shown
enum ChangePlace: Equatable {
    case found(String), other, stream(String), newStream, old(Int)
}

struct Refusal: Equatable {
    let place: ChangePlace
    let reason: String
}

/// What the window does to the streams, one change at a time. Used on the
/// main thread.
final class StreamChanges: ObservableObject {
    /// While the driver makes a change
    @Published private(set) var isChanging = false
    @Published private(set) var refusal: Refusal?
    /// Why the last change is lost at the next restart of Core Audio, if it is
    @Published private(set) var saveProblem: String?
    /// The stream that Remove asks about
    @Published private(set) var askedStream: String?
    /// The stream that gets other channels, and its new first one as typed
    @Published private(set) var movedStream: String?
    @Published var typedChannel = ""
    /// The form for a new send stream
    @Published var form = NewStreamForm(name: "")
    /// The streams of an earlier version, once the window offers them
    @Published private(set) var oldStreams: [OldStream] = []
    @Published private(set) var hasNoNetwork = false
    /// Set again for each step, and nil once the window has done it
    @Published var focus: FocusPlace?

    let search: NetworkSearch
    let model: ManagerModel
    let sound: SoundSteps
    private let changer: DriverChanger
    private let settings: AppSettings
    private let macName: () -> String
    private let localAddresses: () -> [LocalAddress]
    private let readOld: () -> [OldStream]
    private var hasReadOld = false
    /// This Mac's address on the network of a new send stream
    private var ownAddress: String?
    /// All of this Mac's addresses when the form opened
    private var ownAddresses: Set<String> = []
    private var unanswered: UnansweredChange?
    private var subscriptions: Set<AnyCancellable> = []

    init(model: ManagerModel, changer: DriverChanger = DriverChanger(), search: NetworkSearch = NetworkSearch(),
         settings: AppSettings = AppSettings(defaults: nil), macSound: MacSound? = nil,
         macName: @escaping () -> String = { "" }, oldStreams: @escaping () -> [OldStream] = { [] },
         localAddresses: @escaping () -> [LocalAddress] = { localNetworkAddresses() }) {
        self.model = model
        self.changer = changer
        self.search = search
        self.settings = settings
        sound = SoundSteps(macSound)
        self.macName = macName
        readOld = oldStreams
        self.localAddresses = localAddresses
        // objectWillChange comes before the change
        model.objectWillChange.receive(on: DispatchQueue.main)
            .sink { [weak self] in self?.update() }.store(in: &subscriptions)
        // The views that watch this show the sound too
        sound.objectWillChange.sink { [weak self] in self?.objectWillChange.send() }.store(in: &subscriptions)
    }

    // MARK: - Steps

    func show(_ pane: StreamsPane) {
        forgetQuestions()
        if pane == .newStream { openForm() }
        model.tab = .streams
        model.pane = pane
        focus = .heading
    }

    func ask(aboutRemoving stream: StreamReading) {
        forgetQuestions()
        askedStream = stream.id
        focus = .keep
    }

    func keep() {
        askedStream = nil
        focus = .remove
    }

    /// Of a stream that the user leaves
    func forgetQuestions() {
        if askedStream != nil { askedStream = nil }
        if movedStream != nil { movedStream = nil }
        if refusal != nil { refusal = nil }
        unanswered = nil
        if model.pane == .oldStreams { settings.hasOfferedOldStreams = true }
    }

    private func openForm() {
        form = NewStreamForm(name: usableStreamName(macName()))
        let local = localAddresses()
        let interface = chosenInterface(model.data, local: local.map(\.interface))
        ownAddress = local.first { $0.interface == interface }?.address
        ownAddresses = Set(local.map(\.address))
    }

    /// Shows the address as a field, with the one that the app chose
    func typeAddress() {
        form.typedAddress = newStreamPlan.address?.address ?? ""
        focus = .address
    }

    func askWhere(toMove stream: StreamReading) {
        forgetQuestions()
        movedStream = stream.id
        typedChannel = stream.channels.map { "\($0.first)" } ?? ""
        focus = .firstChannel
    }

    func cancelMove() {
        movedStream = nil
        refusal = nil
        unanswered = nil
        focus = .change
    }

    /// The user has seen them all
    func closeOldStreams() { show(.stream) }

    /// Once, if the driver doesn't have them all. They stay in their file.
    private func offerOldStreams() {
        guard !hasReadOld, !settings.hasOfferedOldStreams, let streams = model.data?.streams else { return }
        hasReadOld = true
        let old = readOld()
        guard old.contains(where: { $0.current(among: streams) == nil }) else {
            // Not later either, when the user has removed one of them
            if !old.isEmpty { settings.hasOfferedOldStreams = true }
            return
        }
        oldStreams = old
        show(.oldStreams)
    }

    // MARK: - Changes

    func add(_ stream: FoundStream) {
        // The list has no button for one without
        guard let sdp = stream.sdp else { return }
        change(at: .found(stream.id), receive(sdp), done: { [self] _ in
            // The next one that can be added, as the button has gone
            let place = search.streams.drop { $0.id != stream.id }.first { state(of: $0) == .canBeAdded }
                ?? search.streams.first { state(of: $0) == .canBeAdded }
            focus = place.map { .add($0.id) } ?? .otherStream
        })
    }

    /// Adds the stream of an SDP and shows it
    func add(sdp: String) {
        change(at: .other, receive(sdp), done: { [self] added in showAdded(added) })
    }

    func add(_ address: StreamAddress, channels: Int) {
        let entry = DriverMessage.Entry(name: address.address, address: address.address, port: address.port,
                                        sampleRate: deviceRate, channels: channels)
        // Without a rate that an SDP can have
        guard let sdp = sdpText(for: entry) else {
            refusal = Refusal(place: .other, reason: localized("This stream can't be added"))
            return
        }
        add(sdp: sdp)
    }

    /// Receives the stream as it is announced now
    func use(_ found: FoundStream, for stream: StreamReading) {
        // The window has no button without these
        guard let id = stream.driverID, let sdp = found.sdp, let channels = found.channels else { return }
        change(at: .stream(stream.id), { _ in .replace(id, sdp: sdp, channels: channels) }, done: { [self] _ in
            // The button has gone
            if model.selectedStream?.id == stream.id { focus = .heading }
        })
    }

    func remove(_ stream: StreamReading) {
        // The window has no button for one without
        guard let id = stream.driverID else { return }
        let hasEarlierSound = soundOutput(without: stream) != nil
        change(at: .stream(stream.id), { _ in .remove([id]) }, done: { [self] _ in
            askedStream = nil
            if model.selectedStream == nil { model.pane = .network }
            focus = .heading
            if hasEarlierSound, model.data?.streams.carryMacSound == false { sound.takeBack() }
        })
    }

    func startSending() {
        let plan = newStreamPlan
        guard let outputs = plan.outputs, let address = plan.address else { return }
        let name = usableStreamName(form.name)
        let stream = NewSendStream(name: name.isEmpty ? address.address : name, channels: outputs.count,
                                   address: address, firstOutput: outputs.first)
        change(at: .newStream, send(stream), done: { [self] added in
            showAdded(added)
            guard plan.usesMacSound else { return }
            sound.send { [weak self] in
                guard let self, let stream = added.first else { return }
                self.refusal = Refusal(place: .stream(stream.uuidString),
                                       reason: localized("The Mac's sound output didn't change"))
            }
        })
    }

    /// `first` counts from 1
    func move(_ stream: StreamReading, to first: Int) {
        guard let id = stream.driverID else { return }
        let channels = DeviceChannels(first: first, count: stream.channels?.count ?? 1)
        let hasEarlierSound = soundOutput(without: stream, movedTo: channels) != nil
        change(at: .stream(stream.id), { _ in .move(id, first: first) }, done: { [self] _ in
            movedStream = nil
            focus = .change
            if hasEarlierSound, model.data?.streams.carryMacSound == false { sound.takeBack() }
        })
    }

    func add(_ stream: OldStream, _ direction: StreamDirection) {
        guard let request = request(for: stream, direction) else {
            refusal = Refusal(place: .old(stream.id), reason: localized("This stream can't be added"))
            return
        }
        change(at: .old(stream.id), request, done: { [self] _ in
            let next = oldStreams.drop { $0.id != stream.id }.first { directions(toAdd: $0) != [] }
                ?? oldStreams.first { directions(toAdd: $0) != [] }
            focus = next.flatMap { old in directions(toAdd: old).first.map { .old(old.id, $0) } } ?? .done
        })
    }

    private func request(for stream: OldStream, _ direction: StreamDirection) -> (([String]) -> StreamChange?)? {
        let entry = stream.entry
        switch direction {
        case .receive: return sdpText(for: entry).map { receive($0) }
        case .send:
            guard let address = entry.address, let port = entry.port, let channels = entry.channels else { return nil }
            return send(NewSendStream(name: stream.name, channels: channels,
                                      address: StreamAddress(address: address, port: port),
                                      packetTimeMs: entry.packetTimeMs))
        }
    }

    private func send(_ stream: NewSendStream) -> ([String]) -> StreamChange? {
        let data = model.data
        return { local in chosenInterface(data, local: local).map { .send(stream, interface: $0) } }
    }

    private func showAdded(_ added: [UUID]) {
        model.select(added.first?.uuidString)
        focus = .heading
    }

    private func receive(_ sdp: String) -> ([String]) -> StreamChange? {
        let data = model.data
        return { local in
            chosenInterface(data, local: local).map { .receive(sdp: sdp, interface: $0, firstInput: nil) }
        }
    }

    /// The controls are off while a change is made, so there is only one
    private func change(at place: ChangePlace, _ change: @escaping ([String]) -> StreamChange?,
                        done: @escaping ([UUID]) -> Void) {
        guard !isChanging else { return }
        refusal = nil
        unanswered = nil
        guard let data = model.data, data.canChange else {
            refusal = Refusal(place: place, reason: whyNoChange(model.data))
            return
        }
        isChanging = true
        changer.send(revision: data.revision, change) { [self] outcome in
            // Also after a refusal, as the list can be another one by now
            model.readStreams { [self] in
                isChanging = false
                switch outcome {
                case .applied(let added, let problem):
                    saveProblem = problem
                    done(added)
                case .refused(let reason):
                    refusal = Refusal(place: place, reason: reason)
                case .noAnswer(let change):
                    tellWhatIsTrue(of: change, since: data.streams, at: place, done: done)
                case .unreadable(let change):
                    tellWhatIsTrue(of: change, since: data.streams, at: place,
                                   otherwise: localized("The driver can't read the request"), done: done)
                }
            }
        }
    }

    private func whyNoChange(_ data: DriverData?) -> String {
        guard let data else { return localized("No answer from the driver") }
        return data.takesChanges ? localized("Only administrators can change streams") : localized("Driver too old")
    }

    /// Nobody said whether the driver made the change, so the list has to
    private func tellWhatIsTrue(of change: StreamChange, since earlier: [StreamReading], at place: ChangePlace,
                                otherwise reason: String? = nil, done: ([UUID]) -> Void) {
        let last = UnansweredChange(change: change, earlier: earlier, reason: reason)
        if let added = last.result(in: model.data?.streams) {
            done(added)
        } else {
            unanswered = last
            refusal = Refusal(place: place, reason: last.text(with: model.data?.streams))
        }
    }

    /// The driver can make the change after that, or have a list only then
    private func lookAgain() {
        guard let last = unanswered, let refusal else { return }
        if last.result(in: model.data?.streams) != nil {
            unanswered = nil
            self.refusal = nil
        } else {
            let now = Refusal(place: refusal.place, reason: last.text(with: model.data?.streams))
            if refusal != now { self.refusal = now }
        }
    }
}

// MARK: - What the views show

extension StreamChanges {
    /// Why the driver made no change there
    func reason(at place: ChangePlace) -> String? {
        refusal.flatMap { $0.place == place ? $0.reason : nil }
    }

    /// The same for a stream that has gone meanwhile
    var reasonOfGoneStream: String? {
        guard case .stream(let id) = refusal?.place, id != model.selectedStream?.id,
              model.data?.streams.contains(where: { $0.id == id }) == false else { return nil }
        return refusal?.reason
    }

    var deviceRate: Double? { model.data?.status?.clock.sampleRate }

    /// Without this Mac's own streams
    var foundStreams: [FoundStream] {
        let streams = model.data?.streams ?? []
        return search.streams.filter { found in !streams.contains { found.isSame(as: $0, .send) } }
    }

    func state(of stream: FoundStream) -> FoundState {
        stream.state(among: model.data?.streams ?? [], deviceRate: deviceRate)
    }

    /// The announcement of a stream that doesn't play
    func announcement(of stream: StreamReading) -> FoundStream? {
        announcements(of: stream).first
    }

    private func announcements(of stream: StreamReading) -> [FoundStream] {
        guard model.canChange, stream.needsSearch else { return [] }
        return search.streams.filter { $0.isSame(as: stream, .receive) && $0.isFromSender(of: stream) }
    }

    /// The announcement to use for a stream with a wrong format. Only another
    /// number of channels is certain to be the reason.
    func correction(of stream: StreamReading) -> FoundStream? {
        guard stream.activity == .wrongFormat, stream.driverID != nil else { return nil }
        let announced = announcements(of: stream)
        // Of an unknown sender there can be two that differ
        guard let found = announced.first, announced.allSatisfy({ $0.channels == found.channels }),
              found.sdp != nil, found.problem == nil, found.rateProblem(deviceRate: deviceRate) == nil,
              let channels = found.channels,
              channels != stream.entry.channels else { return nil }
        return found
    }

    var newStreamPlan: NewStreamPlan {
        // One that this Mac sent stays in the search for a while after it has gone
        let others = search.streams.filter { $0.origin.map(ownAddresses.contains) != true }
        return NewStreamPlan(form, data: model.data, found: others, ownAddress: ownAddress,
                             isMacSoundHere: sound.state.isHere)
    }

    private func update() {
        lookAgain()
        sound.take(isCarried: model.data?.streams.carryMacSound)
        if model.tab != .streams { forgetQuestions() }
        if model.canChange && model.isWindowVisible && model.tab == .streams { offerOldStreams() }
        // The menu can also show a stream instead of them
        if !oldStreams.isEmpty && model.pane != .oldStreams && !settings.hasOfferedOldStreams {
            settings.hasOfferedOldStreams = true
        }
        if model.shownPane == .newStream { sound.look() }
        updateSearch()
    }

    /// Searches only while the window shows something of it. A new send stream
    /// must not get the address of another device's.
    private func updateSearch() {
        let isShown = model.shownPane == .network || model.shownPane == .newStream
            || model.shownPane == .stream && model.selectedStream?.needsSearch == true
        guard model.canChange, model.isWindowVisible, model.tab == .streams, isShown, !model.showsFirstStart else {
            search.search(on: nil)
            return
        }
        // Without a status the interfaces in use aren't known, only for a moment
        guard let data = model.data, data.status != nil else { return }
        let interface = chosenInterface(data, local: [])
            ?? chosenInterface(data, local: localAddresses().map(\.interface))
        if hasNoNetwork != (interface == nil) { hasNoNetwork = interface == nil }
        search.search(on: interface)
    }
}

private extension StreamReading {
    var needsSearch: Bool {
        entry.direction == .receive && (activity == .noPackets || activity == .wrongFormat)
    }
}
