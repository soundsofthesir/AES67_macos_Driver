// The faults and the clock over time (#38), run by main.swift

import Foundation

func testHistory() {
    testFaultTimes()
    testFaultsUnseen()
    testFaultChanges()
    testClockHistory()
}

private let playing = reading("A", first: 1, count: 1)
private func silence(_ seconds: UInt64) -> StreamReading { silent("A", seconds: seconds, first: 1, count: 1) }

/// Feeds readings, each with its time in seconds, and gives the records as text
private func records(_ readings: [(Double, StreamReading?, DriverMessage.Ptp)]) -> String {
    var history = FaultHistory()
    for (seconds, stream, ptp) in readings {
        let now = situationTime.addingTimeInterval(seconds)
        history.add(driverData(stream.map { [$0] } ?? [], ptp: ptp, at: now), at: now)
    }
    return history.records.map { record in
        [record.start.map { "\(Int($0.timeIntervalSince(situationTime)))" } ?? "?", record.name, record.text,
         record.isOver ? "over" : "now"].joined(separator: " ")
    }.joined(separator: "; ")
}

private func testFaultTimes() {
    let locked = ptp()
    expectEqual(records([(0, playing, locked), (1, playing, locked)]), "", "no fault")
    expectEqual(records([(0, playing, locked), (1, playing, locked), (2, silence(1), locked), (3, silence(2), locked)]),
                "1 A No packets for 2 s now", "the driver's figure gives the start")
    expectEqual(records([(0, playing, locked), (1, silence(1), locked), (8, silence(8), locked), (9, playing, locked)]),
                "0 A No packets for 8 s over", "a fault that is over")
    expectEqual(records([(0, playing, locked), (1, playing, noClock), (4, playing, noClock), (5, playing, locked)]),
                "1 Clock Lost for 3 s over", "the clock was lost")
    expectEqual(records([(0, playing, locked), (1, playing, ptp(.holdover)), (4, playing, ptp(.holdover)),
                         (5, playing, unconfirmedClock), (6, playing, locked)]),
                "1 Clock Lost for 3 s over", "the clock went, and a time that isn't confirmed yet is no fault")
    let failed = reading("A", first: 1, count: 1, .failedToStart(reason: "x"))
    expectEqual(records([(0, playing, locked), (1, failed, locked), (2, playing, locked)]), "1 A Could not start over",
                "failed start")
    let offline = reading("A", .send, first: 1, count: 1, .noNetwork)
    expectEqual(records([(0, playing, locked), (1, offline, locked), (4, offline, locked), (5, playing, locked)]),
                "1 A No network for 3 s over", "a send stream without its network")
    // A stream starts: one reading doesn't tell yet
    let unknown = reading("A", first: 1, count: 1, nil)
    expectEqual(records([(0, playing, locked), (1, unknown, locked), (2, silence(1), locked)]),
                "1 A No packets for 1 s now", "not known in between")
    let unknownSend = reading("A", .send, first: 1, count: 1, nil)
    expectEqual(records([(0, playing, locked), (1, offline, locked), (2, unknownSend, locked), (3, offline, locked)]),
                "1 A No network for 2 s now", "a fault goes on while it isn't known")

    var history = FaultHistory()
    for (seconds, stream) in [(0.0, playing), (1, silence(1)), (8, silence(8)), (9, playing)] {
        let now = situationTime.addingTimeInterval(seconds)
        history.add(driverData([stream], at: now), at: now)
    }
    expectEqual(history.last(of: "A")?.lastFaultText.replacingOccurrences(of: "\u{202f}", with: " ") ?? "nil",
                "7:58 PM, no packets for 8 s", "last fault")
    expectTrue(history.last(of: "B") == nil && history.earlier.count == 1, "another stream had none")
}

private func testFaultsUnseen() {
    let locked = ptp()
    expectEqual(records([(0, silence(600), locked)]), "? A No packets for 10 min now", "there before the app looked")
    expectEqual(records([(0, playing, noClock), (5, playing, locked)]), "? Clock Unlocked over",
        "clock missing from the start")
    // Read every 30 s
    expectEqual(records([(0, playing, locked), (30, silence(12), locked), (60, playing, locked)]),
                "18 A No packets over", "a slow reading doesn't know the end")
    expectEqual(records([(0, playing, locked), (30, silence(12), locked), (60, silence(42), locked),
                         (180, silence(162), locked), (210, playing, locked)]),
                "18 A No packets for 2 min over", "but a long fault can be told")
    expectEqual(records([(0, playing, locked), (1, playing, noNetwork), (4, playing, noNetwork), (5, playing, noClock)]),
                "5 Clock Lost for 0 s now; 1 Clock No network for 3 s over", "PTP can't listen, then has no clock")
    // Nobody looked for an hour
    expectEqual(records([(0, playing, locked), (3600, silence(20), locked)]), "? A No packets for 20 s now",
                "the start isn't known after a pause")
    expectEqual(records([(0, playing, locked), (1, playing, noClock), (3600, playing, noClock)]),
                "? Clock Unlocked now; 1 Clock Lost over", "it may be another fault after a pause")
    expectEqual(records([(0, playing, locked), (1, silence(1), locked), (3600, silence(3600), locked)]),
                "0 A No packets for 1 h now", "unless the driver says that it lasted")
    expectEqual(records([(0, playing, locked), (1, silence(1), locked), (-3600, playing, locked)]),
                "0 A No packets for 1 s over", "the Mac's clock is set back")
}

private func testFaultChanges() {
    let locked = ptp()
    let wrong = reading("A", first: 1, count: 1, .wrongFormat)
    expectEqual(records([(0, playing, locked), (1, silence(1), locked), (2, wrong, locked)]),
                "2 A Wrong format now; 0 A No packets for 1 s over", "another fault of the same stream")
    expectEqual(records([(0, playing, locked), (1, wrong, locked), (2, nil, locked)]), "1 A Wrong format over",
                "the stream was removed")

    // A status that isn't known changes nothing
    var history = FaultHistory()
    var data = driverData([silence(5)])
    history.add(data, at: situationTime)
    let before = history
    data.status = nil
    history.add(data, at: situationTime.addingTimeInterval(1))
    expectTrue(history == before, "no status")

    for second in 0..<600 {
        let now = situationTime.addingTimeInterval(Double(second))
        history.add(driverData([second % 2 == 0 ? wrong : playing], at: now), at: now)
    }
    expectTrue(history.records.count == FaultHistory.mostRecords, "the list has an end")
    expectTrue(Set(history.records.map(\.id)).count == FaultHistory.mostRecords, "each record has an ID of its own")
}

private func testClockHistory() {
    func status(_ seconds: Double, _ offset: Double?, isConfirmed: Bool? = nil) -> DriverMessage.Status {
        var ptp = offset == nil ? noClock : ptp(offset: offset)
        ptp.timeConfirmed = isConfirmed
        guard let status = driverData([], ptp: ptp, at: situationTime.addingTimeInterval(seconds)).status else {
            fatalError("situations have a status")
        }
        return status
    }
    var history = ClockHistory()
    expectTrue(history.points.isEmpty && history.scale == 1, "nothing yet")
    history.add(status(0, 0.048))
    history.add(status(0, 0.048))
    history.add(status(1, -0.24))
    expectTrue(history.points.count == 2, "the same reading counts once")
    expectTrue(abs(history.points[1].microseconds + 5) < 0.0001 && history.scale == 8, "samples in microseconds")
    expectEqual(history.text(of: history.points[1], now: situationTime.addingTimeInterval(186)),
                "-5.0 \u{b5}s, 3:05 ago", "text of a point")
    expectTrue(history.point(nearest: situationTime.addingTimeInterval(0.4)) == history.points[0], "nearest point")

    history.add(status(2, nil))
    history.add(status(3, 0.01))
    history.add(status(33, 0.01))
    history.add(status(133, 0.01))
    let lines = history.points.map(\.line)
    expectTrue(lines[0] == lines[1] && lines[1] < lines[2] && lines[2] == lines[3] && lines[3] < lines[4],
               "no line across a gap: \(lines)")
    history.add(status(700, 0.01))
    expectTrue(history.points.count == 2, "ten minutes")
    history.add(status(100, 0.01))
    expectTrue(history.points.count == 1, "the Mac's clock is set back")

    var checked = ClockHistory()
    checked.add(status(0, 0.01, isConfirmed: true))
    checked.add(status(1, 0.01, isConfirmed: false))
    checked.add(status(2, 0.01, isConfirmed: true))
    expectTrue(checked.points.count == 2 && checked.points[0].line < checked.points[1].line,
               "no point and no line while the time isn't confirmed")
}
