import Combine
import Foundation

/// A place in the window that gets the keyboard and VoiceOver after a step
enum FocusPlace: Hashable {
    case heading, otherStream, remove, keep
    case add(String)
}

/// Where a refusal is shown
enum ChangePlace: Equatable {
    case found(String), other, stream(String)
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
    /// The stream that `use` replaces. The window shows it until the new one is there.
    @Published private(set) var replacedStream: StreamReading?
    @Published private(set) var hasNoNetwork = false
    /// Set again for each step, and nil once the window has done it
    @Published var focus: FocusPlace?

    let search: NetworkSearch
    private let model: ManagerModel
    private let changer: DriverChanger
    private var subscriptions: Set<AnyCancellable> = []

    init(model: ManagerModel, changer: DriverChanger = DriverChanger(), search: NetworkSearch = NetworkSearch(),
         localInterfaces: @escaping () -> [String] = { localNetworkInterfaces() }) {
        self.model = model
        self.changer = changer
        self.search = search
        // objectWillChange comes before the change
        model.objectWillChange.receive(on: DispatchQueue.main)
            .sink { [weak self] in self?.updateSearch(localInterfaces) }.store(in: &subscriptions)
    }

    // MARK: - Steps

    func show(_ pane: StreamsPane) {
        forgetQuestions()
        model.tab = .streams
        model.pane = pane
        focus = .heading
    }

    func ask(aboutRemoving stream: StreamReading) {
        refusal = nil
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
        if refusal != nil { refusal = nil }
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
        })
    }

    /// Receives the stream as it is announced now, on the same inputs if they
    /// are free. The driver replaces nothing, so the old one goes first. It
    /// comes back if the driver refuses the new one.
    func use(_ found: FoundStream, for stream: StreamReading) {
        guard let id = stream.driverID, let sdp = found.sdp, let channels = found.channels else { return }
        let first = stream.channels.flatMap { DeviceChannels(first: $0.first, count: channels) }
            .flatMap { areFree($0, among: model.data?.streams ?? [], except: stream.id) ? $0.first : nil }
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

    // MARK: - What the views show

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

    /// Searches only while the window shows something of it
    private func updateSearch(_ localInterfaces: @escaping () -> [String]) {
        if model.tab != .streams { forgetQuestions() }
        let isShown = model.shownPane == .network
            || model.shownPane == .stream && model.selectedStream?.needsSearch == true
        guard model.canChange, model.isWindowVisible, model.tab == .streams, isShown else {
            search.search(on: nil)
            return
        }
        // Without a status the interfaces in use aren't known, only for a moment
        guard let data = model.data, data.status != nil else { return }
        let interface = chosenInterface(data, local: []) ?? chosenInterface(data, local: localInterfaces())
        if hasNoNetwork != (interface == nil) { hasNoNetwork = interface == nil }
        search.search(on: interface)
    }
}

extension StreamReading {
    /// The ID that a request can name. Nil for an entry without one of its own.
    var driverID: UUID? { UUID(uuidString: id) }
}

private extension StreamReading {
    var needsSearch: Bool {
        guard entry.direction == .receive else { return false }
        return activity == .noPackets || activity == .wrongFormat
    }
}
