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
    @Published private(set) var hasNoNetwork = false
    /// Set again for each step, and nil once the window has done it
    @Published var focus: FocusPlace?

    let search: NetworkSearch
    private let model: ManagerModel
    private let changer: DriverChanger
    /// The last change, if the driver gave no answer and the list doesn't have it
    private var unanswered: (change: StreamChange, earlier: [StreamReading])?
    private var subscriptions: Set<AnyCancellable> = []

    init(model: ManagerModel, changer: DriverChanger = DriverChanger(), search: NetworkSearch = NetworkSearch(),
         localInterfaces: @escaping () -> [String] = { localNetworkInterfaces() }) {
        self.model = model
        self.changer = changer
        self.search = search
        // objectWillChange comes before the change
        model.objectWillChange.receive(on: DispatchQueue.main)
            .sink { [weak self] in self?.update(localInterfaces) }.store(in: &subscriptions)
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
        unanswered = nil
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
        unanswered = nil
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
            refusal = Refusal(place: .other, reason: localized("No answer from the driver"))
            return
        }
        add(sdp: sdp)
    }

    func remove(_ stream: StreamReading) {
        // The window has no button for one without
        guard let id = stream.driverID else { return }
        change(at: .stream(stream.id), { _ in .remove([id]) }, done: { [self] _ in
            askedStream = nil
            if model.selectedStream == nil { model.pane = .network }
            focus = .heading
        })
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
                                done: ([UUID]) -> Void) {
        let streams = model.data?.streams
        if let added = streams.flatMap({ change.result(from: earlier, to: $0) }) {
            done(added)
        } else {
            unanswered = (change, earlier)
            refusal = Refusal(place: place, reason: streams == nil ? localized("No answer from the driver")
                                  : change.missingText)
        }
    }

    /// The driver can make the change after that, or have a list only then
    private func lookAgain() {
        guard let (change, earlier) = unanswered, let refusal, let streams = model.data?.streams else { return }
        if change.result(from: earlier, to: streams) != nil {
            unanswered = nil
            self.refusal = nil
        } else if refusal.reason != change.missingText {
            self.refusal = Refusal(place: refusal.place, reason: change.missingText)
        }
    }

    // MARK: - What the views show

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
        guard model.canChange, stream.needsSearch else { return nil }
        return search.streams.first { $0.isSame(as: stream, .receive) && $0.isFromSender(of: stream) }
    }

    private func update(_ localInterfaces: @escaping () -> [String]) {
        lookAgain()
        if model.tab != .streams { forgetQuestions() }
        updateSearch(localInterfaces)
    }

    /// Searches only while the window shows something of it
    private func updateSearch(_ localInterfaces: @escaping () -> [String]) {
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
        entry.direction == .receive && activity == .noPackets
    }
}
