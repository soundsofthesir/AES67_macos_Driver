import Foundation

/// A figure of the Stats view. It is bad only while something goes wrong now,
/// never for what a counter has kept from earlier.
struct Figure: Equatable {
    let text: String
    var isBad = false

    static let empty = Figure(text: "")

    /// A counter, with what was added since the last reading if that is bad
    static func counter(_ total: UInt64, added: UInt64?) -> Figure {
        guard let added, added > 0 else { return Figure(text: countText(total)) }
        return Figure(text: localized("%1$@ (+%2$@)", countText(total), countText(added)), isBad: true)
    }
}

/// A figure with its name, in the part of a row that opens
struct NamedFigure: Equatable, Identifiable {
    let name: String
    let figure: Figure
    var id: String { name }
}

/// A row of the Receive table
struct ReceiveStats: Equatable, Identifiable {
    let id: String
    let name: String
    let packets: Figure
    let margin: Figure
    let lost: Figure
    let late: Figure
    let missed: Figure
    let refused: Figure
    /// Empty while the stream has no figures
    let details: [NamedFigure]

    init(_ stream: StreamReading) {
        id = stream.id
        name = stream.name
        guard stream.activity != .waitingForApp, case .receive(let total) = stream.status?.counters else {
            packets = stream.packetsWithoutCounters
            (margin, lost, late, missed, refused) = (.empty, .empty, .empty, .empty, .empty)
            details = []
            return
        }
        var new: DriverMessage.ReceiveCounters?
        if case .receive(let counters) = stream.change?.counters { new = counters }

        packets = stream.packetRate(new?.packetsReceived)
        margin = total.smallestMarginMs.map { Figure(text: decimalText($0), isBad: $0 <= 0) } ?? .empty
        lost = .counter(total.packetsLost, added: new?.packetsLost)
        late = .counter(total.lateDrops, added: new?.lateDrops)
        missed = .counter(total.missedPlayout, added: new?.missedPlayout)
        refused = .counter(total.malformedPackets, added: new?.malformedPackets)
        details = [
            NamedFigure(name: localized("Mbit/s"), figure: stream.bitRate(new?.bytesReceived)),
            NamedFigure(name: localized("Early"), figure: .counter(total.earlyDrops, added: new?.earlyDrops)),
            // Neither of these two is a fault of the stream
            NamedFigure(name: localized("Out of order"), figure: Figure(text: countText(total.outOfOrderPackets))),
            NamedFigure(name: localized("Other sender"), figure: Figure(text: countText(total.foreignDrops))),
            NamedFigure(name: localized("Re-anchors"), figure: .counter(total.reanchors, added: new?.reanchors))
        ] + (stream.since == .empty ? [] : [NamedFigure(name: localized("Since"), figure: stream.since)])
    }
}

/// A row of the Send table
struct SendStats: Equatable, Identifiable {
    let id: String
    let name: String
    let packets: Figure
    let bitRate: Figure
    let sent: Figure
    let skipped: Figure
    let errors: Figure
    /// When the stream last started. Empty if it doesn't run or that isn't known.
    let since: Figure

    init(_ stream: StreamReading) {
        id = stream.id
        name = stream.name
        since = stream.since
        guard case .send(let total) = stream.status?.counters else {
            packets = stream.packetsWithoutCounters
            (bitRate, sent, skipped, errors) = (.empty, .empty, .empty, .empty)
            return
        }
        var new: DriverMessage.SendCounters?
        if case .send(let counters) = stream.change?.counters { new = counters }

        packets = stream.packetRate(new?.packetsSent)
        bitRate = stream.bitRate(new?.bytesSent)
        sent = Figure(text: countText(total.packetsSent))
        skipped = .counter(total.packetsSkipped, added: new?.packetsSkipped)
        errors = .counter(total.sendErrors, added: new?.sendErrors)
    }
}

private extension StreamReading {
    /// No packet comes or goes, and that is a fault. In a wrong format they
    /// come, and count as refused.
    var isSilent: Bool {
        switch fault {
        case .noPackets, .couldNotStart: return true
        case .wrongFormat, .noNetwork, nil: return false
        }
    }

    var packetsWithoutCounters: Figure { isSilent ? Figure(text: countText(0), isBad: true) : .empty }

    var since: Figure {
        guard let runningSince, let running = status?.runningForMs else { return .empty }
        return Figure(text: startText(runningSince, secondsAgo: Double(running) / 1000))
    }

    func packetRate(_ added: UInt64?) -> Figure {
        if isSilent { return Figure(text: countText(0), isBad: true) }
        guard let added, let change, change.seconds > 0 else { return .empty }
        return Figure(text: countText(UInt64((Double(added) / change.seconds).rounded())))
    }

    func bitRate(_ bytes: UInt64?) -> Figure {
        if isSilent { return Figure(text: decimalText(0)) }
        guard let bytes, let change, change.seconds > 0 else { return .empty }
        return Figure(text: decimalText(Double(bytes) * 8 / change.seconds / 1_000_000))
    }
}

/// The lines beside the graph of the clock
func clockFacts(_ data: DriverData) -> [Fact] {
    var facts: [Fact] = []
    if let state = data.clockState { facts.append(Fact(label: localized("State"), value: state.text)) }
    guard let ptp = data.status?.ptp else { return facts }
    if let clock = ptp.grandmaster { facts.append(Fact(label: localized("Clock ID"), value: clock)) }
    facts.append(Fact(label: localized("PTP domain"), value: "\(ptp.domain)"))
    if let delay = ptp.pathDelayNs {
        facts.append(Fact(label: localized("Path delay"), value: localized("%@ µs", decimalText(delay / 1000))))
    }
    if let error = ptp.largestPossibleErrorNs {
        facts.append(Fact(label: localized("Largest possible error"),
                          value: localized("%@ µs", decimalText(error / 1000))))
    }
    return facts
}

/// The Stats view as text, with tabs between the columns
func statsReport(_ data: DriverData, history: FaultHistory, appVersion: String, now: Date) -> String {
    var parts: [[String]] = [[
        now.formatted(.iso8601),
        "\(localized("AES67 Manager"))\t\(appVersion)",
        "\(localized("Driver"))\t\(data.version ?? "")"
    ]]
    if data.status != nil {
        parts.append([localized("Clock")] + clockFacts(data).map { "\($0.label)\t\($0.value)" })
    }
    let groups = StreamGroups(data.streams)
    let receive = groups.receive.map(ReceiveStats.init)
    if !receive.isEmpty {
        let details = receive.map { $0.details.map(\.name) }.max { $0.count < $1.count } ?? []
        let titles = [localized("Receive"), localized("Packets/s"), localized("Margin, ms"), localized("Lost"),
                      localized("Late"), localized("Missed"), localized("Refused")] + details
        parts.append([titles.joined(separator: "\t")] + receive.map { row in
            ([row.name] + [row.packets, row.margin, row.lost, row.late, row.missed, row.refused].map(\.text)
                + row.details.map(\.figure.text)).joined(separator: "\t")
        })
    }
    let send = groups.send.map(SendStats.init)
    if !send.isEmpty {
        let hasSince = send.contains { $0.since != .empty }
        let titles = [localized("Send"), localized("Packets/s"), localized("Mbit/s"), localized("Sent"),
                      localized("Skipped"), localized("Errors")] + (hasSince ? [localized("Since")] : [])
        parts.append([titles.joined(separator: "\t")] + send.map { row in
            ([row.name] + [row.packets, row.bitRate, row.sent, row.skipped, row.errors].map(\.text)
                + (hasSince ? [row.since.text] : [])).joined(separator: "\t")
        })
    }
    if !history.records.isEmpty {
        parts.append([localized("Faults")] + history.records.map {
            [$0.start.map(timeText) ?? "", $0.name, $0.text].joined(separator: "\t")
        })
    }
    return parts.map { $0.joined(separator: "\n") }.joined(separator: "\n\n") + "\n"
}
