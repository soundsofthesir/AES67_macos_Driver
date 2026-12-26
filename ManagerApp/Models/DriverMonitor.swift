import Combine
import Foundation

/// How often the status is read. The fastest one that anybody asks for counts.
enum DriverReadingPace {
    /// Once a second, for a view on the screen
    case live
    /// Every 30 seconds, for the symbol in the menu bar. The driver makes a
    /// status every second until 10 seconds after the last read, so its thread
    /// sleeps for two thirds of the time. Every 10 seconds would keep it awake.
    case background
}

/// The status is read until this is released
final class DriverWatch {
    private let end: () -> Void
    fileprivate init(end: @escaping () -> Void) { self.end = end }
    deinit { end() }
}

/// The newest reading, and what the ones before it showed
struct DriverReadings {
    private(set) var connection = DriverConnection.notReadYet
    private(set) var faults = FaultHistory()
    private(set) var clock = ClockHistory()

    mutating func add(_ new: DriverConnection, at now: Date) {
        connection = new
        guard let data = new.data, let status = data.status else { return }
        faults.add(data, at: now)
        clock.add(status)
    }
}

/// Publishes the driver's live data to the views, on the main thread. It reads
/// on a queue of its own: Core Audio calls can hang while coreaudiod restarts.
/// `readings` then stays as it was, so look at the time of its status.
///
/// The main thread can stand still too. Only the newest reading waits for it,
/// with histories that have what the others showed.
///
/// It reads the stream list at start and when the driver reports another one,
/// and the status only while there is a DriverWatch.
///
/// The app has one, for as long as it runs: its end removes Core Audio's
/// listeners on whichever thread that happens.
final class DriverMonitor: ObservableObject {
    @Published private(set) var readings = DriverReadings()
    var connection: DriverConnection { readings.connection }

    static let backgroundInterval: TimeInterval = 30

    private static let queueName = "com.aes67.manager.driver"
    private let queue = DispatchQueue(label: queueName, qos: .userInitiated)
    private let readInterval: TimeInterval
    private let backgroundInterval: TimeInterval
    private let retryInterval: TimeInterval

    // On the queue only
    private let session: DriverSession
    private var watches: [DriverReadingPace: Int] = [:]
    private var pace: DriverReadingPace?
    private var timer: DispatchSourceTimer?
    private var isRetryDue = false
    private var newest = DriverReadings()

    private let lock = NSLock()
    /// For the main thread, which hasn't taken it yet. Only with the lock.
    private var waiting: DriverReadings?

    init(source: DriverSource = CoreAudioDriverSource(), readInterval: TimeInterval = 1,
         backgroundInterval: TimeInterval = DriverMonitor.backgroundInterval, retryInterval: TimeInterval = 0.2) {
        session = DriverSession(source: source)
        self.readInterval = readInterval
        self.backgroundInterval = backgroundInterval
        self.retryInterval = retryInterval
        source.setEventHandler { [weak self] event in
            self?.perform { $0.handle(event) }
        }
        perform { $0.start() }
    }

    deinit { timer?.cancel() }

    /// Reads the status at this pace for as long as the result is kept
    func watch(_ pace: DriverReadingPace) -> DriverWatch {
        changeWatches(pace, by: 1)
        return DriverWatch { [weak self] in self?.changeWatches(pace, by: -1) }
    }

    /// Reads the SDPs of the send streams too, while the status is read
    func setWantsDescriptions(_ wanted: Bool) {
        perform { $0.setWantsDescriptions(wanted) }
    }

    /// Reads who uses the device too, while the status is read
    func setWantsUsers(_ wanted: Bool) {
        perform { $0.setWantsUsers(wanted) }
    }

    /// Reads the stream list. `done` runs on the main thread once `connection` has it.
    func readStreamList(then done: @escaping () -> Void) {
        perform { $0.handle(.streamListChanged) }
        queue.async { DispatchQueue.main.async(execute: done) }
    }

    private func changeWatches(_ changed: DriverReadingPace, by change: Int) {
        queue.async { [weak self] in
            guard let self else { return }
            watches[changed, default: 0] += change
            let next = [.live, .background].first { self.watches[$0, default: 0] > 0 }
            guard next != pace else { return }
            let wasWatched = pace != nil
            pace = next
            timer?.cancel()
            timer = next.map { self.makeTimer(every: $0 == .live ? self.readInterval : self.backgroundInterval) }
            session.setWatched(next != nil)
            // Its status can be from half a minute ago
            if wasWatched && next == .live { session.readAgain() }
            publish()
        }
    }

    private func makeTimer(every interval: TimeInterval) -> DispatchSourceTimer {
        let timer = DispatchSource.makeTimerSource(queue: queue)
        // macOS may wait a little to do several things at once
        timer.schedule(deadline: .now() + interval, repeating: interval,
                       leeway: .milliseconds(Int(interval * 50)))
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            session.readAgain()
            publish()
        }
        timer.resume()
        return timer
    }

    private func perform(_ work: @escaping (DriverSession) -> Void) {
        queue.async { [weak self] in
            guard let self else { return }
            work(session)
            publish()
        }
    }

    private func publish() {
        if session.wantsStatusSoon && !isRetryDue {
            isRetryDue = true
            queue.asyncAfter(deadline: .now() + retryInterval) { [weak self] in
                guard let self else { return }
                isRetryDue = false
                // The timer may have got a new one meanwhile
                if session.wantsStatusSoon { session.readAgain() }
                publish()
            }
        }
        // Only changes: each one redraws the views
        let connection = session.connection
        guard connection != newest.connection else { return }
        newest.add(connection, at: Date())
        let isFirst = lock.withLock {
            defer { waiting = newest }
            return waiting == nil
        }
        // One block takes whatever is the newest by then
        guard isFirst else { return }
        DispatchQueue.main.async { [weak self] in self?.takeWaiting() }
    }

    private func takeWaiting() {
        let new = lock.withLock {
            defer { waiting = nil }
            return waiting
        }
        if let new { readings = new }
    }
}
