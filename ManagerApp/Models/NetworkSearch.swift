import Foundation

/// How a search ended
enum SearchEnd: Equatable {
    /// It looked for as long as it was told to
    case complete
    case failed(String)
}

/// Starts a search on an interface. Both closures run on the main thread, the
/// second one once. The result stops it; then neither is called again.
typealias StartSearch = (_ interface: String, _ line: @escaping (Data) -> Void,
                         _ ended: @escaping (SearchEnd) -> Void) -> () -> Void

/// The streams that other devices announce. aes67ctl looks for them, so that
/// the app needs no readers of its own for SAP, RTSP, mDNS and NMOS. Used on
/// the main thread.
final class NetworkSearch: ObservableObject {
    @Published private(set) var streams: [FoundStream] = []
    /// Whether the first search is still going on. Later ones only keep the list up to date.
    @Published private(set) var isSearching = false
    @Published private(set) var isDenied = false
    /// Why there is no search, if it failed
    @Published private(set) var problem: String?

    private let start: StartSearch
    /// Between two searches, as each asks the devices again
    private let pause: TimeInterval
    /// Until the next try after a failure. The user may have allowed it meanwhile.
    private let retryPause: TimeInterval
    /// macOS refuses at once. A search that goes on for longer has access.
    private let accessWait: TimeInterval
    private var interface: String?
    private var stop: (() -> Void)?
    private var next: DispatchWorkItem?
    private var accessCheck: DispatchWorkItem?
    private var foundNow: [FoundStream] = []

    init(start: @escaping StartSearch = startBrowse, pause: TimeInterval = 30, retryPause: TimeInterval = 5,
         accessWait: TimeInterval = 3) {
        self.start = start
        self.pause = pause
        self.retryPause = retryPause
        self.accessWait = accessWait
    }

    deinit { stop?() }

    /// Searches there until it is nil. What was found stays, for the next time.
    func search(on interface: String?) {
        guard interface != self.interface else { return }
        self.interface = interface
        stop?()
        stop = nil
        next?.cancel()
        accessCheck?.cancel()
        isSearching = false
        guard interface != nil else { return }
        isSearching = true
        begin()
    }

    private func begin() {
        guard let interface else { return }
        foundNow = []
        var isDeniedNow = false
        stop = start(interface, { [weak self] line in
            guard let self else { return }
            switch SearchLine(line) {
            case .found(let stream): self.add(stream)
            case .denied: isDeniedNow = true
            case nil: break
            }
        }, { [weak self] end in self?.finish(end, isDenied: isDeniedNow) })
        guard isDenied else { return }
        let check = DispatchWorkItem { [weak self] in
            guard let self, !isDeniedNow else { return }
            self.isDenied = false
            self.isSearching = true
        }
        accessCheck = check
        DispatchQueue.main.asyncAfter(deadline: .now() + accessWait, execute: check)
    }

    /// As many as aes67ctl keeps. Any device can announce more.
    static let mostStreams = 256

    private func add(_ stream: FoundStream) {
        if isDenied { isDenied = false }
        if problem != nil { problem = nil }
        foundNow = foundNow.replacing(stream, limit: Self.mostStreams)
        let all = streams.replacing(stream, limit: Self.mostStreams)
        if all != streams { streams = all }
    }

    private func finish(_ end: SearchEnd, isDenied denied: Bool) {
        stop = nil
        accessCheck?.cancel()
        isDenied = denied
        switch end {
        case .complete:
            problem = nil
            isSearching = false
            // Those that have gone leave the list. The others keep their place.
            let left = streams.filter { old in foundNow.contains { $0.id == old.id } }
            if left != streams { streams = left }
        case .failed(let reason):
            problem = denied ? nil : reason
            if denied { isSearching = false }
        }
        let work = DispatchWorkItem { [weak self] in self?.begin() }
        next = work
        DispatchQueue.main.asyncAfter(deadline: .now() + (end == .complete ? pause : retryPause), execute: work)
    }
}

private extension [FoundStream] {
    func replacing(_ stream: FoundStream, limit: Int) -> [FoundStream] {
        if contains(where: { $0.id == stream.id }) { return map { $0.id == stream.id ? stream : $0 } }
        return count < limit ? self + [stream] : self
    }
}

/// Runs aes67ctl, which the installer puts there. Devices announce about every
/// 30 seconds.
func startBrowse(on interface: String, line: @escaping (Data) -> Void,
                 ended: @escaping (SearchEnd) -> Void) -> () -> Void {
    startCommand("/usr/local/bin/aes67ctl", ["browse", "--interface", interface, "--seconds", "40", "--json"],
                 line: line, ended: ended)
}

/// Runs a command and gives each line that it prints. The command ends by
/// itself if the app goes: it can't print any more.
func startCommand(_ path: String, _ arguments: [String], line: @escaping (Data) -> Void,
                  ended: @escaping (SearchEnd) -> Void) -> () -> Void {
    let process = Process()
    let output = Pipe()
    let errors = Pipe()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    process.standardInput = FileHandle.nullDevice
    process.standardOutput = output
    process.standardError = errors
    // Read and written on the main thread only
    var isStopped = false
    func onMain(_ work: @escaping () -> Void) {
        DispatchQueue.main.async { if !isStopped { work() } }
    }
    do {
        try process.run()
    } catch {
        let reason = error.localizedDescription
        onMain { ended(.failed(reason)) }
        return { isStopped = true }
    }
    DispatchQueue.global(qos: .userInitiated).async {
        readLines(output.fileHandleForReading) { text in onMain { line(text) } }
        // Little enough for the pipe, so the command never waits for this
        let problem = String(decoding: errors.fileHandleForReading.availableData.prefix(1024), as: UTF8.self)
        process.waitUntilExit()
        let reason = singleLine(problem.split(whereSeparator: \.isNewline).first.map(String.init) ?? "")
        let isComplete = process.terminationStatus == 0
        onMain { ended(isComplete ? .complete : .failed(reason)) }
    }
    return {
        isStopped = true
        process.terminate()
    }
}

/// An SDP has at most a few KB, so a longer line is none
private let longestLine = 256 << 10

/// Calls `line` for each line until the end
func readLines(_ file: FileHandle, line: (Data) -> Void) {
    var rest = Data()
    while true {
        let new = file.availableData
        guard !new.isEmpty else { return }
        rest.append(new)
        while let end = rest.firstIndex(of: UInt8(ascii: "\n")) {
            line(Data(rest[rest.startIndex..<end]))
            rest = Data(rest[(end + 1)...])
        }
        if rest.count > longestLine { rest = Data() }
    }
}
