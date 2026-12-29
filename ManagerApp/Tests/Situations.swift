// Fixed data for the tests and the pictures: nothing here reads a driver.

import Foundation

/// 23 December 2026, 19:58 UTC
let situationTime = Date(timeIntervalSince1970: 1_798_055_880)

func madeAt(_ time: Date) -> UInt64 { UInt64(time.timeIntervalSince1970 * 1000) }

/// A stream with its counters. `first` is its first channel, from 1.
func reading(_ name: String, _ direction: StreamDirection = .receive, first: Int, count: Int,
             _ activity: StreamActivity? = .playing, address: String = "239.69.12.1", sender: String? = nil,
             interface: String? = "en0", total: DriverMessage.Counters? = nil,
             new: DriverMessage.Counters? = nil) -> StreamReading {
    let entry = DriverMessage.Entry(name: name, direction: direction, address: address, port: 5004,
                                    originAddress: sender, payloadType: 98, encoding: "L24", sampleRate: 48000, channels: count,
                                    packetTimeMs: 1, networkInterface: interface, firstDeviceChannel: first - 1,
                                    deviceChannels: count)
    let bytes = UInt64(count) * 144_000
    let usualTotal: DriverMessage.Counters = direction == .send
        ? .send(.init(packetsSent: 11_880_214, bytesSent: 11_880 * bytes))
        : .receive(.init(packetsReceived: 360_000, bytesReceived: 360 * bytes, lastPacketAgeMs: 1,
                         smallestMarginMs: 6.8))
    let usualNew: DriverMessage.Counters = direction == .send
        ? .send(.init(packetsSent: 1000, bytesSent: bytes))
        : .receive(.init(packetsReceived: 1000, bytesReceived: bytes))
    let state: DriverMessage.StreamStatus.State
    switch activity {
    case .waitingForApp: state = .waitingForIO
    case .failedToStart: state = .startFailed
    default: state = .running
    }
    let status = DriverMessage.StreamStatus(id: UUID(), state: state, connected: activity == .playing,
                                            counters: total ?? usualTotal)
    return StreamReading(id: name, entry: entry, isReadable: true, status: activity == .turnedOff ? nil : status,
                         activity: activity, change: CounterChange(seconds: 1, counters: new ?? usualNew))
}

func silent(_ name: String, seconds: UInt64?, first: Int, count: Int, address: String = "239.69.12.9",
            sender: String? = nil) -> StreamReading {
    reading(name, first: first, count: count, .noPackets, address: address, sender: sender,
            total: .receive(.init(packetsReceived: 90_000, lastPacketAgeMs: seconds.map { $0 * 1000 })),
            new: .receive(.init()))
}

func ptp(_ state: DriverMessage.Ptp.State = .locked, domain: Int = 0, isGrandmaster: Bool = false, isReceiving: Bool = true,
         grandmaster: String? = "00-1D-C1-FF-FE-D1-7B-F3", offset: Double? = 0.05,
         otherDomain: String? = nil) -> DriverMessage.Ptp {
    .init(state: state, domain: domain, receiving: isReceiving, grandmaster: grandmaster, isGrandmaster: isGrandmaster,
          offsetSamples: offset, pathDelayNs: grandmaster == nil ? nil : 84_200, ignoredGrandmaster: nil,
          otherDomain: otherDomain, pathDelayReport: nil)
}

let noClock: DriverMessage.Ptp = {
    var clock = ptp(.acquiring, grandmaster: nil, offset: nil,
                    otherDomain: "no master on domain 0; Announces on domain 3 from grandmaster 00-1D-C1-FF-FE-D1-7B-F3")
    clock.domainWithClock = 3
    return clock
}()

/// It follows a clock, but the last packets don't confirm its time
let unconfirmedClock: DriverMessage.Ptp = {
    var clock = ptp()
    clock.timeConfirmed = false
    return clock
}()

/// Its interface is down, as the driver then says it
let noNetwork = ptp(.acquiring, isReceiving: false, grandmaster: nil, offset: nil)

func driverData(_ streams: [StreamReading], ptp: DriverMessage.Ptp? = ptp(), at time: Date = situationTime,
                source: DriverMessage.Clock.Source = .ptp, isStable: Bool = true,
                loadSeenAt: Date? = nil, protocolMinor: Int = 1, users: [DeviceUser]? = nil,
                ptpInterface: String? = nil, commands: [String] = [],
                outputLatencySamples: Int = 48) -> DriverData {
    let clock = DriverMessage.Clock(source: source, sampleRate: 48000, stable: isStable, domain: 0)
    var status = DriverMessage.Status(madeAtMs: madeAt(time), clock: clock, ptp: ptp,
                                      streams: streams.compactMap(\.status))
    // Since the driver takes changes
    if !commands.isEmpty { status.outputLatencySamples = outputLatencySamples }
    let info = DriverMessage.Info(protocolMajor: 1, protocolMinor: protocolMinor, commands: commands, loadID: "1")
    var data = DriverData(version: "0.1.0 build 25 (abc1234)", info: info, status: status, streams: streams,
                          loadSeenAt: loadSeenAt, ptpInterface: ptpInterface)
    data.users = users
    data.revision = 7
    data.hasKey = true
    return data
}

extension StreamReading {
    /// With what a driver says since protocol 1.2
    func with(interface: String? = nil, runningFor seconds: UInt64? = nil, nextTryInMs: UInt64? = nil,
              wrongFormat: DriverMessage.WrongFormat? = nil) -> StreamReading {
        guard let status else { return self }
        var counters = status.counters
        if case .receive(var received) = counters {
            received.wrongFormat = wrongFormat
            counters = .receive(received)
        }
        var new = DriverMessage.StreamStatus(id: status.id, state: status.state, connected: status.connected,
                                             counters: counters)
        new.networkInterface = interface
        new.runningForMs = seconds.map { $0 * 1000 }
        new.nextTryInMs = nextTryInMs
        return StreamReading(id: id, entry: entry, isReadable: isReadable, status: new, activity: activity,
                             change: change, runningSince: seconds.map { situationTime.addingTimeInterval(-Double($0)) })
    }
}

/// The apps of the pictures, by their process IDs
let appNamesInUse: [Int32: String] = [501: "REAPER", 7332: "Safari Graphics and Media"]

let reaper = DeviceUser(object: 90, processID: 501, isRecording: true, isPlaying: true)
let browser = DeviceUser(object: 91, processID: 7332, isRecording: false, isPlaying: true)

enum Situation {
    static let stageBox = reading("Stage Box 1-8", first: 1, count: 8, sender: "10.46.70.20",
                                  total: .receive(.init(packetsReceived: 360_000, packetsLost: 3, reanchors: 1,
                                                        lastPacketAgeMs: 1, smallestMarginMs: 6.8)))
    static let mix = reading("FOH Mix", first: 9, count: 2, address: "239.69.12.9", sender: "10.46.70.31")
    static let playback = reading("Playback", .send, first: 1, count: 2, address: "239.69.1.2")
    static let stems = reading("Reaper stems", .send, first: 3, count: 8, address: "239.69.1.3")

    static let running = [stageBox, mix, playback, stems]

    static let faulty = [
        stageBox,
        silent("FOH Mix", seconds: 12, first: 9, count: 2, sender: "10.46.70.31"),
        reading("Comms Program", first: 11, count: 1, .wrongFormat, address: "239.69.13.1", sender: "10.46.70.35",
                total: .receive(.init(malformedPackets: 84_120)), new: .receive(.init(malformedPackets: 1000))),
        playback,
        reading("Reaper stems", .send, first: 3, count: 8, .failedToStart(reason: "No network interface \"en7\""),
                address: "239.69.1.3", total: .send(.init(packetsSent: 9_780_096)), new: .send(.init()))
    ]

    /// The same two with what a driver says since protocol 1.2
    static let runningNow = running.map { $0.with(interface: "en0", runningFor: 10_560) }
    static let faultyNow = [
        faulty[0].with(interface: "en0", runningFor: 10_560),
        faulty[1].with(interface: "en0", runningFor: 200_000),
        faulty[2].with(interface: "en0", runningFor: 10_560, wrongFormat: .init(payloadType: 98, payloadBytes: 288)),
        faulty[3].with(interface: "en0", runningFor: 10_560),
        faulty[4].with(nextTryInMs: 29_400)
    ]

    /// The network of the send streams is off
    static let sendingNowhere = [
        faulty[0].with(interface: "en0", runningFor: 10_560),
        reading("Playback", .send, first: 1, count: 2, .noNetwork, address: "239.69.1.2").with(interface: "en0")
    ]

    static let waiting = [
        reading("Stage Box 1-8", first: 1, count: 8, .waitingForApp, sender: "10.46.70.20"),
        reading("FOH Mix", first: 9, count: 2, .waitingForApp, address: "239.69.12.9")
    ]

    static let many = (1...DeviceChannels.limit).map { channel in
        reading(channel == 3 ? "Monitor desk, stage left, wedge 3 and side fill, spare feed from the splitter rack"
                    : "Intercom port \(channel)", first: channel, count: 1)
    }
}

/// With an ID that a request can name, as the driver's own streams have
func listed(_ stream: StreamReading, _ id: UUID = UUID()) -> StreamReading {
    StreamReading(id: id.uuidString, entry: stream.entry, isReadable: true, status: stream.status,
                  activity: stream.activity, change: stream.change, runningSince: stream.runningSince)
}
