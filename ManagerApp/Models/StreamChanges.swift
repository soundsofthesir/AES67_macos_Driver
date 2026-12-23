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
    /// The stream that gets other channels
    @Published private(set) var movedStream: String?
    /// The form for a new send stream
    @Published var form = NewStreamForm(name: "")
    /// Whether AES67 Device is the Mac's sound output, when the form opened
    @Published private(set) var isMacSoundHere = false
    /// The streams of an earlier version, once the window offers them
    @Published private(set) var oldStreams: [OldStream] = []
    /// The stream that `use` replaces. The window shows it until the new one is there.
    @Published private(set) var replacedStream: StreamReading?
    @Published private(set) var hasNoNetwork = false
    /// Set again for each step, and nil once the window has done it
    @Published var focus: FocusPlace?

    let search: NetworkSearch
    let model: ManagerModel
    private let changer: DriverChanger
    private let settings: AppSettings
    private let macSound: MacSound?
    private static let soundQueueName = "com.aes67.manager.sound"
    // Core Audio can take a while: only on this queue
    private let soundQueue = DispatchQueue(label: StreamChanges.soundQueueName, qos: .userInitiated)
    private let macName: () -> String
    private let localAddresses: () -> [LocalAddress]
    private let readOld: () -> [OldStream]
    private var hasReadOld = false
    /// This Mac's address on the network of a new send stream
    private var ownAddress: String?
    private var subscriptions: Set<AnyCancellable> = []

    init(model: ManagerModel, changer: DriverChanger = DriverChanger(), search: NetworkSearch = NetworkSearch(),
         settings: AppSettings = AppSettings(defaults: nil), macSound: MacSound? = nil,
         macName: @escaping () -> String = { "" }, oldStreams: @escaping () -> [OldStream] = { [] },
         localAddresses: @escaping () -> [LocalAddress] = { localNetworkAddresses() }) {
        self.model = model
        self.changer = changer
        self.search = search
        self.settings = settings
        self.macSound = macSound
        self.macName = macName
        readOld = oldStreams
        self.localAddresses = localAddresses
        // objectWillChange comes before the change
        model.objectWillChange.receive(on: DispatchQueue.main)
            .sink { [weak self] in self?.update() }.store(in: &subscriptions)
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
        if model.pane == .oldStreams { settings.hasOfferedOldStreams = true }
    }

    private func openForm() {
        form = NewStreamForm(name: usableStreamName(macName()))
        let local = localAddresses()
        let interface = chosenInterface(model.data, local: local.map(\.interface))
        ownAddress = local.first { $0.interface == interface }?.address
        guard let macSound else { return }
        soundQueue.async { [weak self] in
            let isHere = macSound.isSent
            DispatchQueue.main.async { self?.isMacSoundHere = isHere }
        }
    }

    /// Shows the address as a field, with the one that the app chose
    func typeAddress() {
        form.typedAddress = newStreamPlan.address?.address ?? ""
        focus = .address
    }

    func askWhere(toMove stream: StreamReading) {
        forgetQuestions()
        movedStream = stream.id
        focus = .firstChannel
    }

    func cancelMove() {
        movedStream = nil
        refusal = nil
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
        guard let sdp = sdpText(for: entry) else { return }
        add(sdp: sdp)
    }

    func remove(_ stream: StreamReading) {
        guard let id = stream.driverID else { return }
        change(at: .stream(stream.id), { _ in .remove([id]) }, done: { [self] _ in
            askedStream = nil
            if model.selectedStream == nil { model.pane = .network }
            focus = .heading
            takeSoundBack()
        })
    }

    /// Receives the stream as it is announced now, on the same inputs if they
    /// are free. The driver replaces nothing, so the old one goes first. It
    /// comes back if the driver refuses the new one.
    func use(_ found: FoundStream, for stream: StreamReading) {
        guard let id = stream.driverID, let sdp = found.sdp, let channels = found.channels else { return }
        let first = stream.channels.flatMap { DeviceChannels(first: $0.first, count: channels) }
            .flatMap { areFree($0, .receive, among: model.data?.streams ?? [], except: stream.id) ? $0.first : nil }
        let place = ChangePlace.stream(stream.id)
        change(at: place, { _ in .remove([id]) }, done: { [self] _ in
            replacedStream = stream
            change(at: place, receive(sdp, first: first), refused: { [self] reason in
                putBack(stream, reason: reason)
            }, done: { [self] added in showAdded(added) })
        })
    }

    private func putBack(_ stream: StreamReading, reason: String) {
        guard let sdp = sdpText(for: stream.entry) else {
            replacedStream = nil
            return
        }
        change(at: .stream(stream.id), receive(sdp, first: stream.channels?.first), refused: { [self] _ in
            replacedStream = nil
        }, done: { [self] added in
            showAdded(added)
            // It has another ID now
            if let id = added.first { refusal = Refusal(place: .stream(id.uuidString), reason: reason) }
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
            if plan.usesMacSound { sendMacSound(shownAt: added.first) }
        })
    }

    /// `first` counts from 1
    func move(_ stream: StreamReading, to first: Int) {
        guard let id = stream.driverID else { return }
        change(at: .stream(stream.id), { _ in .move(id, first: first) }, done: { [self] _ in
            movedStream = nil
            focus = .change
            takeSoundBack()
        })
    }

    func add(_ stream: OldStream, _ direction: StreamDirection) {
        guard let request = request(for: stream, direction) else { return }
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

    /// Makes AES67 Device the Mac's sound output
    private func sendMacSound(shownAt stream: UUID?) {
        guard let macSound else { return }
        soundQueue.async { [weak self] in
            guard !macSound.send() else { return }
            DispatchQueue.main.async {
                guard let self, let stream else { return }
                self.refusal = Refusal(place: .stream(stream.uuidString),
                                       reason: localized("The Mac's sound output didn't change"))
            }
        }
    }

    /// The Mac's sound plays on outputs 1 and 2. Once no stream has those, the
    /// Mac would be silent, so it gets its earlier output again.
    private func takeSoundBack() {
        guard let macSound, let streams = model.data?.streams else { return }
        let isSent = streams.contains { $0.entry.direction == .send && ($0.channels?.first ?? 3) <= 2 }
        guard !isSent else { return }
        soundQueue.async { macSound.takeBack() }
    }

    private func showAdded(_ added: [UUID]) {
        replacedStream = nil
        model.select(added.first?.uuidString)
        focus = .heading
    }

    private func receive(_ sdp: String, first: Int? = nil) -> ([String]) -> StreamChange? {
        let data = model.data
        return { local in
            chosenInterface(data, local: local).map { .receive(sdp: sdp, interface: $0, firstInput: first) }
        }
    }

    private func change(at place: ChangePlace, _ change: @escaping ([String]) -> StreamChange?,
                        refused: ((String) -> Void)? = nil, done: @escaping ([UUID]) -> Void) {
        guard !isChanging, let data = model.data, data.canChange else { return }
        isChanging = true
        refusal = nil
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
                    refused?(reason)
                }
            }
        }
    }
}

// MARK: - What the views show

extension StreamChanges {
    /// The stream in the main part of the window
    var shownStream: StreamReading? { replacedStream ?? model.selectedStream }

    /// Why the driver made no change there
    func reason(at place: ChangePlace) -> String? {
        refusal.flatMap { $0.place == place ? $0.reason : nil }
    }

    /// The same for a stream that has gone meanwhile
    var reasonOfGoneStream: String? {
        guard case .stream(let id) = refusal?.place, id != shownStream?.id,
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
        guard model.canChange, stream.needsSearch else { return nil }
        return search.streams.first { $0.isSame(as: stream, .receive) }
    }

    /// The announcement to use for a stream with a wrong format. Only another
    /// number of channels is certain to be the reason.
    func correction(of stream: StreamReading) -> FoundStream? {
        guard stream.activity == .wrongFormat, let found = announcement(of: stream), found.problem == nil,
              found.sdp != nil, found.channels != nil, found.channels != stream.entry.channels else { return nil }
        return found
    }

    var newStreamPlan: NewStreamPlan {
        NewStreamPlan(form, data: model.data, found: search.streams, ownAddress: ownAddress,
                      isMacSoundHere: isMacSoundHere)
    }

    private func update() {
        if model.tab != .streams { forgetQuestions() }
        if model.canChange && model.isWindowVisible && model.tab == .streams { offerOldStreams() }
        updateSearch()
    }

    /// Searches only while the window shows something of it. A new send stream
    /// must not get the address of another device's.
    private func updateSearch() {
        let isShown = model.shownPane == .network || model.shownPane == .newStream
            || model.shownPane == .stream && model.selectedStream?.needsSearch == true
        guard model.canChange, model.isWindowVisible, model.tab == .streams, isShown else {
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
        guard entry.direction == .receive else { return false }
        return activity == .noPackets || activity == .wrongFormat
    }
}
