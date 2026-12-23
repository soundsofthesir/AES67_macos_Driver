import Combine
import Foundation

/// Publishes the driver's live data to the views, on the main thread. It reads
/// on a queue of its own: Core Audio calls can hang while coreaudiod restarts.
///
/// It reads the stream list at start and when the driver reports another one,
/// and the status once a second between addWatcher() and removeWatcher().
final class DriverMonitor: ObservableObject {
    @Published private(set) var connection = DriverConnection.notReadYet

    private static let queueName = "com.aes67.manager.driver"
    private let queue = DispatchQueue(label: queueName, qos: .userInitiated)
    private let readInterval: TimeInterval
    private let retryInterval: TimeInterval

    // On the queue only
    private let session: DriverSession
    private var watchers = 0
    private var timer: DispatchSourceTimer?
    private var isRetryDue = false
    private var published = DriverConnection.notReadYet

    init(source: DriverSource = CoreAudioDriverSource(), readInterval: TimeInterval = 1,
         retryInterval: TimeInterval = 0.2) {
        session = DriverSession(source: source)
        self.readInterval = readInterval
        self.retryInterval = retryInterval
        source.setEventHandler { [weak self] event in
            self?.perform { $0.handle(event) }
        }
        perform { $0.start() }
    }

    deinit { timer?.cancel() }

    /// Call when a view that shows the status appears, and removeWatcher() when
    /// it goes
    func addWatcher() { changeWatchers(by: 1) }
    func removeWatcher() { changeWatchers(by: -1) }

    private func changeWatchers(by change: Int) {
        queue.async { [weak self] in
            guard let self else { return }
            watchers = max(0, watchers + change)
            let isWatched = watchers > 0
            guard isWatched != (timer != nil) else { return }
            timer?.cancel()
            timer = isWatched ? makeTimer() : nil
            session.setWatched(isWatched)
            publish()
        }
    }

    private func makeTimer() -> DispatchSourceTimer {
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + readInterval, repeating: readInterval)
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
        guard connection != published else { return }
        published = connection
        DispatchQueue.main.async { [weak self] in self?.connection = connection }
    }
}
