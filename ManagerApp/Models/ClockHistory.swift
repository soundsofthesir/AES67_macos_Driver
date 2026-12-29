import Foundation

/// The device's distance from PTP over the last 10 minutes, as far as the app
/// has read it
struct ClockHistory: Equatable {
    static let length: TimeInterval = 600

    struct Point: Equatable, Identifiable {
        let time: Date
        let microseconds: Double
        /// Points with the same number are joined by a line
        let line: Int
        var id: Date { time }
    }

    private(set) var points: [Point] = []
    private var line = 0
    private var lastReading: UInt64?

    mutating func add(_ status: DriverMessage.Status) {
        guard status.madeAtMs != lastReading else { return }
        let time = Date(timeIntervalSince1970: Double(status.madeAtMs) / 1000)
        // The clock of the Mac was set back
        if let last = points.last, last.time >= time {
            points = []
            line += 1
        }
        if let last = points.last, time.timeIntervalSince(last.time) > FaultHistory.longestGap { line += 1 }
        lastReading = status.madeAtMs
        points.removeAll { time.timeIntervalSince($0.time) > Self.length }

        guard let ptp = status.ptp, ptp.timeConfirmed != false, let samples = ptp.offsetSamples,
              let rate = status.clock.sampleRate, rate > 0, (samples / rate).isFinite else {
            line += 1  // no line across a time without a clock, or without a confirmed one
            return
        }
        points.append(Point(time: time, microseconds: samples / rate * 1_000_000, line: line))
    }

    /// The end of the scale on both sides of 0: 1, 2, 4, 8 and so on
    var scale: Double {
        let largest = points.map { abs($0.microseconds) }.max() ?? 0
        var scale = 1.0
        while scale < largest { scale *= 2 }
        return scale
    }

    func point(nearest time: Date) -> Point? {
        points.min { abs($0.time.timeIntervalSince(time)) < abs($1.time.timeIntervalSince(time)) }
    }

    /// "1.2 µs, 3:05 ago"
    func text(of point: Point, now: Date) -> String {
        let seconds = max(0, Int(now.timeIntervalSince(point.time)))
        return localized("%1$@ µs, %2$@ ago", decimalText(point.microseconds),
                         String(format: "%d:%02d", seconds / 60, seconds % 60))
    }
}
