import Foundation

/// What a stream does now, as far as the driver's messages tell
enum StreamActivity: Equatable {
    /// Receive: the stream's packets arrive. They can still come too late to be
    /// heard, which only the counters say. Send: the stream runs.
    case playing
    /// A receive stream while no app uses the device
    case waitingForApp
    case noPackets
    /// Packets arrive, but not in the format that the stream is set up for
    case wrongFormat
    /// The driver tries a loaded stream again by itself. The reason is the
    /// driver's text, and nil until the list has it.
    case failedToStart(reason: String?)
    /// A multicast send stream of which every packet fails, as while its network
    /// is off. The driver says that it runs, and starts it again now and then.
    case noNetwork
    /// Turned off in streams.json
    case turnedOff
}

/// How the counters changed between two readings
struct CounterChange: Equatable {
    let seconds: Double
    /// lastPacketAgeMs and smallestMarginMs are the newer reading's
    let counters: DriverMessage.Counters
}

/// A stream of the driver's list, with its live status
struct StreamReading: Identifiable, Equatable {
    /// The stream's ID, or its place in the list if it has none of its own
    let id: String
    let entry: DriverMessage.Entry
    let isReadable: Bool
    /// Nil if the driver hasn't loaded the stream, or its status isn't known
    let status: DriverMessage.StreamStatus?
    /// Nil while it can't be told, as in the first second
    let activity: StreamActivity?
    /// Nil until there are two readings
    let change: CounterChange?
    /// When it last started. Nil while it doesn't run or has no network, or the
    /// driver doesn't say.
    var runningSince: Date?
}

/// Fewer unusable or failed packets than this between two readings can be
/// strays. The longest packets of a stream come 50 times a second.
private let fewestBadPackets: UInt64 = 10

/// Joins the list with the live status. `earlier` is the reading before
/// `status`, from the same load of the driver.
func streamReadings(list: DriverMessage.StreamList, status: DriverMessage.Status?,
                    earlier: DriverMessage.Status?) -> [StreamReading] {
    let now = statusByID(status)
    let before = statusByID(earlier)
    // Of two entries with one ID the driver loads only the first, and lists
    // the loaded streams before the others
    var seen: Set<UUID> = []
    return list.streams.enumerated().map { index, stream in
        let ownID = stream.entry.id.flatMap { seen.insert($0).inserted ? $0 : nil }
        let live = ownID.flatMap { now[$0] }
        let last = ownID.flatMap { before[$0] }
        let change = counterChange(from: last, at: earlier?.madeAtMs, to: live, at: status?.madeAtMs)
        let activity = streamActivity(stream, status: live, earlier: last, change: change)
        return StreamReading(id: ownID?.uuidString ?? "entry \(index)", entry: stream.entry,
                             isReadable: stream.readable, status: live,
                             activity: activity, change: change,
                             runningSince: activity == .noNetwork ? nil : startTime(live, at: status?.madeAtMs))
    }
}

private func startTime(_ status: DriverMessage.StreamStatus?, at madeAtMs: UInt64?) -> Date? {
    guard let running = status?.runningForMs, let madeAtMs, madeAtMs >= running else { return nil }
    return Date(timeIntervalSince1970: Double(madeAtMs - running) / 1000)
}

private func statusByID(_ status: DriverMessage.Status?) -> [UUID: DriverMessage.StreamStatus] {
    Dictionary((status?.streams ?? []).map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
}

func streamActivity(_ stream: DriverMessage.ListedStream, status: DriverMessage.StreamStatus?,
                    earlier: DriverMessage.StreamStatus?, change: CounterChange?) -> StreamActivity? {
    guard let status else {
        if !stream.entry.isEnabled { return .turnedOff }
        // Without a reason it is loaded, and the status is missing or older than the list
        return stream.notRunningReason.map { .failedToStart(reason: $0) }
    }
    switch status.state {
    case .waitingForIO: return .waitingForApp
    case .startFailed: return .failedToStart(reason: stream.notRunningReason)
    case .other: return nil
    case .running: break
    }
    if case .send(let counters) = status.counters {
        return sendActivity(stream.entry, counters: counters, change: change)
    }
    guard !status.connected, case .receive(let counters) = status.counters else { return .playing }

    if case .receive(let new) = change?.counters {
        if new.packetsReceived == 0 && new.malformedPackets >= fewestBadPackets { return .wrongFormat }
        // Ran at both readings without a packet between them, so it didn't just start
        if earlier?.state == .running && !hasRestarted(from: earlier, to: status) && new.packetsReceived == 0 {
            return .noPackets
        }
    }
    // One reading alone: any unusable packets could be old or new
    return counters.lastPacketAgeMs != nil && counters.malformedPackets == 0 ? .noPackets : nil
}

private func sendActivity(_ entry: DriverMessage.Entry, counters: DriverMessage.SendCounters,
                          change: CounterChange?) -> StreamActivity? {
    // Packets to a single receiver also fail while only that receiver is off
    guard entry.isMulticast else { return .playing }
    // One reading alone: any failed packets could be old or new
    guard case .send(let new) = change?.counters else { return counters.sendErrors == 0 ? .playing : nil }
    return new.packetsSent == 0 && new.sendErrors >= fewestBadPackets ? .noNetwork : .playing
}

/// Nil unless `status` is the later reading of the same stream
func counterChange(from earlier: DriverMessage.StreamStatus?, at earlierMs: UInt64?,
                   to status: DriverMessage.StreamStatus?, at statusMs: UInt64?) -> CounterChange? {
    guard let earlier, let earlierMs, let status, let statusMs, statusMs > earlierMs else { return nil }
    let seconds = Double(statusMs - earlierMs) / 1000
    let restarted = hasRestarted(from: earlier, to: status)
    switch (earlier.counters, status.counters) {
    case (.receive(let old), .receive(let new)):
        return CounterChange(seconds: seconds, counters: .receive(new.since(restarted ? .init() : old)))
    case (.send(let old), .send(let new)):
        return CounterChange(seconds: seconds, counters: .send(new.since(restarted ? .init() : old)))
    default:
        return nil
    }
}

/// Whether the stream started again in between, which sets its counters to 0.
/// Not by packetsLost: it goes down when a packet counted as lost still comes.
private func hasRestarted(from earlier: DriverMessage.StreamStatus?, to status: DriverMessage.StreamStatus) -> Bool {
    switch (earlier?.counters, status.counters) {
    case (.receive(let old), .receive(let new)):
        return new.packetsReceived < old.packetsReceived || new.malformedPackets < old.malformedPackets
    case (.send(let old), .send(let new)):
        return new.packetsSent < old.packetsSent || new.sendErrors < old.sendErrors
    default:
        return false
    }
}

private func increase(_ new: UInt64, _ old: UInt64) -> UInt64 { new > old ? new - old : 0 }

extension DriverMessage.ReceiveCounters {
    /// What was added since `old`, never below 0
    func since(_ old: Self) -> Self {
        Self(packetsReceived: increase(packetsReceived, old.packetsReceived),
             packetsLost: increase(packetsLost, old.packetsLost),
             malformedPackets: increase(malformedPackets, old.malformedPackets),
             outOfOrderPackets: increase(outOfOrderPackets, old.outOfOrderPackets),
             bytesReceived: increase(bytesReceived, old.bytesReceived),
             lateDrops: increase(lateDrops, old.lateDrops),
             earlyDrops: increase(earlyDrops, old.earlyDrops),
             foreignDrops: increase(foreignDrops, old.foreignDrops),
             missedPlayout: increase(missedPlayout, old.missedPlayout),
             reanchors: increase(reanchors, old.reanchors),
             lastPacketAgeMs: lastPacketAgeMs,
             smallestMarginMs: smallestMarginMs)
    }
}

extension DriverMessage.SendCounters {
    /// What was added since `old`, never below 0
    func since(_ old: Self) -> Self {
        Self(packetsSent: increase(packetsSent, old.packetsSent),
             sendErrors: increase(sendErrors, old.sendErrors),
             bytesSent: increase(bytesSent, old.bytesSent),
             packetsSkipped: increase(packetsSkipped, old.packetsSkipped))
    }
}
