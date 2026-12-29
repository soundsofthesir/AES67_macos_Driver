import Foundation

/// What had a fault: the clock, or a stream by its ID
enum FaultSubject: Hashable {
    case clock
    case stream(String)
}

enum FaultKind: Equatable {
    case noClock, noNetwork, noPackets, wrongFormat, couldNotStart
}

/// A fault that the app saw
struct FaultRecord: Identifiable, Equatable {
    let id: Int
    let subject: FaultSubject
    let name: String
    let kind: FaultKind
    /// Nil if it was there before the app looked
    let start: Date?
    /// How long it has lasted, or did. Nil if the app can't tell.
    fileprivate(set) var seconds: Int?
    fileprivate(set) var isOver = false

    var text: String {
        switch (kind, seconds) {
        case (.noClock, let seconds?): return localized("Lost for %@", durationText(seconds))
        case (.noNetwork, let seconds?): return localized("No network for %@", durationText(seconds))
        case (.noNetwork, nil): return localized("No network")
        case (.noClock, nil): return start == nil ? localized("Unlocked") : localized("Lost")
        case (.noPackets, let seconds): return StreamFault.noPackets(seconds: seconds).text
        case (.wrongFormat, _): return StreamFault.wrongFormat.text
        case (.couldNotStart, _): return StreamFault.couldNotStart(reason: nil).text
        }
    }

    /// "19:41, no packets for 8 s"
    var lastFaultText: String {
        let what: String
        switch (kind, seconds) {
        case (.noPackets, let seconds?): what = localized("no packets for %@", durationText(seconds))
        case (.noPackets, nil): what = localized("no packets")
        case (.wrongFormat, _): what = localized("wrong format")
        case (.couldNotStart, _): what = localized("could not start")
        case (.noNetwork, let seconds?): what = localized("no network for %@", durationText(seconds))
        case (.noNetwork, nil): what = localized("no network")
        case (.noClock, _): what = text
        }
        return start.map { localized("%1$@, %2$@", timeText($0), what) } ?? what
    }
}

/// "19:41"
func timeText(_ date: Date) -> String {
    date.formatted(Date.FormatStyle(date: .omitted, time: .shortened, locale: textLocale ?? .current,
                                    timeZone: textTimeZone ?? .current))
}

/// "17:02", or "Dec 22, 17:02" once that could mean two days
func startText(_ date: Date, secondsAgo: Double) -> String {
    guard secondsAgo >= 24 * 60 * 60 else { return timeText(date) }
    var style = Date.FormatStyle(locale: textLocale ?? .current, timeZone: textTimeZone ?? .current)
    style = style.month(.abbreviated).day().hour().minute()
    return date.formatted(style)
}

/// The faults that the app saw while it read the status
struct FaultHistory: Equatable {
    static let mostRecords = 200
    /// Readings this close follow each other. Between others the app didn't look.
    static let longestGap: TimeInterval = DriverMonitor.backgroundInterval * 1.5
    /// With more time between two readings, the end of a fault isn't known to the second
    static let exactGap: TimeInterval = 3

    /// The newest first
    private(set) var records: [FaultRecord] = []
    private var lastReading: Date?
    /// What the last reading knew to be without a fault
    private var sound: Set<FaultSubject> = []
    private var nextID = 0

    /// The faults that are over, the newest first
    var earlier: [FaultRecord] { records.filter(\.isOver) }

    /// The last fault of a stream that is over
    func last(of streamID: String) -> FaultRecord? {
        records.first { $0.isOver && $0.subject == .stream(streamID) }
    }

    mutating func add(_ data: DriverData, at now: Date) {
        guard data.status != nil else { return }
        let gap = lastReading.map { now.timeIntervalSince($0) } ?? .infinity
        let isNext = gap >= 0 && gap <= Self.longestGap
        let wasSound = isNext ? sound : []
        sound = []

        look(at: .clock, name: localized("Clock"), fault: data.clockState.map(\.fault),
             wasSound: wasSound, gap: gap, now: now)
        for stream in data.streams {
            look(at: .stream(stream.id), name: stream.name, fault: stream.knownFault, silence: stream.silence,
                 wasSound: wasSound, gap: gap, now: now)
        }

        let streamIDs = Set(data.streams.map { FaultSubject.stream($0.id) })
        for index in records.indices where !records[index].isOver && records[index].subject != .clock
            && !streamIDs.contains(records[index].subject) {
            end(index, gap: gap, now: now)
        }
        lastReading = now
        if records.count > Self.mostRecords { records.removeLast(records.count - Self.mostRecords) }
    }

    /// `fault` is nil if this reading doesn't tell, and .some(nil) without one
    private mutating func look(at subject: FaultSubject, name: String, fault: FaultKind??, silence: Int? = nil,
                               wasSound: Set<FaultSubject>, gap: TimeInterval, now: Date) {
        guard let fault else {
            if wasSound.contains(subject) { sound.insert(subject) }
            return
        }
        if fault == nil { sound.insert(subject) }
        let open = records.firstIndex { !$0.isOver && $0.subject == subject }
        // After a time without readings it can be another one of the same kind
        let hasLasted = gap <= Self.longestGap || Double(silence ?? 0) >= gap
        if let open, records[open].kind == fault, hasLasted {
            records[open].seconds = seconds(of: records[open], silence: silence, now: now)
            return
        }
        if let open { end(open, gap: gap, now: now) }
        guard let fault else { return }

        // Seen to begin: there was no fault, or another one, at the last reading
        var start: Date?
        if wasSound.contains(subject) || (open != nil && gap <= Self.longestGap) {
            start = now.addingTimeInterval(-min(Double(silence ?? 0), max(0, gap)))
        }
        var record = FaultRecord(id: nextID, subject: subject, name: name, kind: fault, start: start)
        record.seconds = seconds(of: record, silence: silence, now: now)
        nextID += 1
        records.insert(record, at: 0)
    }

    private func seconds(of record: FaultRecord, silence: Int?, now: Date) -> Int? {
        switch record.kind {
        case .noPackets: return silence
        case .noClock, .noNetwork: return record.start.map { max(0, Int(now.timeIntervalSince($0))) }
        case .wrongFormat, .couldNotStart: return nil
        }
    }

    private mutating func end(_ index: Int, gap: TimeInterval, now: Date) {
        records[index].isOver = true
        guard let seconds = records[index].seconds else { return }
        let isExact = gap <= Self.exactGap || (gap <= Self.longestGap && gap * 4 <= Double(seconds))
        if !isExact { records[index].seconds = nil }
    }
}

private extension ClockState {
    var fault: FaultKind? {
        switch self {
        case .none: return .noClock
        case .noNetwork: return .noNetwork
        default: return nil
        }
    }
}

private extension StreamReading {
    var knownFault: FaultKind?? {
        switch activity {
        case .noPackets: return .some(.noPackets)
        case .wrongFormat: return .some(.wrongFormat)
        case .failedToStart: return .some(.couldNotStart)
        case .noNetwork: return .some(.noNetwork)
        case .playing, .waitingForApp, .turnedOff: return .some(nil)
        case nil: return nil
        }
    }

    var silence: Int? {
        if case .noPackets(let seconds) = fault { return seconds }
        return nil
    }
}
