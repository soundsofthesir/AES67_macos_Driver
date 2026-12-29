// Tests for how the app gets the driver's live data (#27), run by main.swift.
// The driver's own tests hold it to the same files in Tests/ControlMessages.

import CoreAudio
import Foundation

private let firstID = "11111111-2222-3333-4444-555555555555"
private let sampleTime: UInt64 = 1_766_400_000_123

/// Stands in for the driver. Its device is number 7.
private final class FakeDriver: DriverSource {
    var device: AudioObjectID? = 7
    var installed = true
    var texts: [DriverProperty: String] = [:]
    var failing: Set<DriverProperty> = []
    var reads: [DriverProperty: Int] = [:]
    var readOnMainThread = false
    var coreAudioListens = 0
    var listDevices: [AudioObjectID] = []
    var handler: (DriverEvent) -> Void = { _ in }
    /// Runs before each read
    var onRead: (DriverProperty) -> Void = { _ in }

    func setEventHandler(_ handler: @escaping (DriverEvent) -> Void) { self.handler = handler }
    func listenToCoreAudio() { coreAudioListens += 1 }
    func listenToStreamList(of device: AudioObjectID) { listDevices.append(device) }
    func findDevice() -> AudioObjectID? { device }
    func isInstalled() -> Bool { installed }
    var hasKey = true
    func canReadKey() -> Bool { hasKey }
    var settings: DriverSettings?
    func readSettings() -> DriverSettings? { settings }
    var userAnswer: [DeviceUser]? = [reaper]
    func users(of device: AudioObjectID) -> [DeviceUser]? { userAnswer }

    func read(_ property: DriverProperty, of device: AudioObjectID) -> DriverAnswer {
        if Thread.isMainThread { readOnMainThread = true }
        reads[property, default: 0] += 1
        onRead(property)
        guard device == self.device, let text = texts[property] else { return .missing }
        return failing.contains(property) ? .failed : .text(text)
    }
}

private struct Samples {
    let info: String
    let status: String
    let noMaster: String
    let list: String
    let descriptions: String

    init(folder: String) throws {
        func read(_ name: String) throws -> String {
            try String(contentsOfFile: "\(folder)/\(name).json", encoding: .utf8)
        }
        info = try read("aesi")
        status = try read("aess")
        noMaster = try read("aess-no-master")
        list = try read("aesl")
        descriptions = try read("aesd")
    }

    func driver() -> FakeDriver {
        let driver = FakeDriver()
        driver.texts = [.version: "0.1.0 build 24 (abc1234)", .info: info, .status: status, .streams: list,
                        .descriptions: descriptions]
        return driver
    }

    func status(at time: UInt64) -> String {
        status.replacingOccurrences(of: "\(sampleTime)", with: "\(time)")
    }
}

private func data(_ connection: DriverConnection) -> DriverData? {
    if case .connected(let data) = connection { return data }
    return nil
}

private func date(_ milliseconds: UInt64) -> Date { Date(timeIntervalSince1970: Double(milliseconds) / 1000) }

func testDriver(messagesFolder: String) {
    do {
        let samples = try Samples(folder: messagesFolder)
        try testSampleMessages(samples)
        try testOtherMessages(samples)
        try testActivities(samples)
        testCounterChanges()
        testDriverUIDs()
        testConnections(samples)
        testLateProperties(samples)
        testMayChange(samples)
        testStatusReads(samples)
        testDriverEvents(samples)
        testDescriptions(samples)
        testPtpInterface(samples)
        testUsers(samples)
        testProcessList()
        testFailingSends(samples)
        testMonitor(samples)
    } catch {
        expectTrue(false, "driver messages: \(error)")
    }
}

// MARK: - Messages

private func testSampleMessages(_ samples: Samples) throws {
    let info = try DriverMessage.decode(DriverMessage.Info.self, from: samples.info)
    expectTrue(info == .init(protocolMajor: 1, protocolMinor: 3, commands: ["reload", "add", "remove", "remap"],
                             loadID: "0f8fad5b-d9cb-469f-a165-70867728950e"), "aesi")

    let status = try DriverMessage.decode(DriverMessage.Status.self, from: samples.status)
    expectTrue(status.madeAtMs == sampleTime, "time of the status")
    expectTrue(status.clock == .init(source: .ptp, sampleRate: 48000, stable: true, domain: 305_419_896), "clock")
    expectTrue(status.ptp == .init(state: .locked, domain: 0, receiving: true, grandmaster: "00-1D-C1-FF-FE-D1-7B-F3",
                                   isGrandmaster: false, offsetSamples: -0.125, pathDelayNs: 1250.5,
                                   ignoredGrandmaster: nil, otherDomain: nil,
                                   pathDelayReport: "being measured, 00-1D-C1-FF-FE-D1-7B-F3 answers Delay_Req",
                                   networkInterface: "en0", fixedInterface: true, timeConfirmed: true,
                                   largestPossibleErrorNs: 16250.5),
               "PTP")
    expectTrue(status.streams.map(\.networkInterface) == ["en0", nil, nil], "interface of each stream")
    expectTrue(status.streams.map(\.runningForMs) == [360_500, nil, nil], "how long each stream runs")
    expectTrue(status.streams.map(\.nextTryInMs) == [nil, 29500, nil], "when each is tried again")
    expectTrue(status.streams.map(\.state) == [.running, .startFailed, .waitingForIO], "states")
    expectTrue(status.streams.first?.id == UUID(uuidString: firstID) && status.streams.first?.connected == true,
               "first stream")
    expectTrue(status.streams.first?.counters == .receive(.init(
        packetsReceived: 360_000, packetsLost: 3, malformedPackets: 1, outOfOrderPackets: 2,
        bytesReceived: 103_680_000, lateDrops: 4, earlyDrops: 5, foreignDrops: 6, missedPlayout: 7, reanchors: 8,
        lastPacketAgeMs: 1, smallestMarginMs: 2.375, wrongFormat: .init(payloadType: 97, payloadBytes: 576))), "receive counters")
    expectTrue(status.streams[1].counters == .send(.init(packetsSent: 48000, sendErrors: 2, bytesSent: 6_912_000,
                                                         packetsSkipped: 9)), "send counters")
    expectTrue(status.streams[2].counters == .receive(.init()), "counters of a waiting stream")

    let noMaster = try DriverMessage.decode(DriverMessage.Status.self, from: samples.noMaster)
    expectTrue(noMaster.clock.source == .internal && noMaster.ptp?.state == .acquiring, "no master")
    expectTrue(noMaster.ptp?.ignoredGrandmaster?.hasSuffix("not in expectedGrandmasters") == true &&
                   noMaster.ptp?.otherDomain?.hasPrefix("no master on domain 0") == true, "sentences")
    expectTrue(noMaster.ptp?.domainWithClock == 1 && noMaster.ptp?.networkInterface == nil
                   && noMaster.ptp?.fixedInterface == false, "the other domain")

    let descriptions = try DriverMessage.decode(DriverMessage.Descriptions.self, from: samples.descriptions)
    expectTrue(descriptions.descriptions.map(\.id) == [status.streams[1].id], "stream with a description")
    expectTrue(descriptions.descriptions.first?.sdp.hasPrefix("v=0\r\no=- 1 3975552000 IN IP4 192.168.1.20\r\n") == true
                   && descriptions.descriptions.first?.sdp.hasSuffix("a=recvonly\r\n") == true, "SDP with its line ends")

    let list = try DriverMessage.decode(DriverMessage.StreamList.self, from: samples.list)
    expectTrue(list.revision == 7 && list.streams.map(\.readable) == [true, true, true, false], "list")
    expectTrue(list.streams[0].entry == .init(
        id: UUID(uuidString: firstID), isEnabled: true, name: "Bühne \"Links\" \\ 1\t\u{7}", direction: .receive,
        address: "239.69.1.1", port: 5004, sourceAddress: nil, originAddress: "192.168.1.20", payloadType: 96, encoding: "L24",
        sampleRate: 48000, channels: 2, packetTimeMs: 1, networkInterface: "en0", firstDeviceChannel: 0,
        deviceChannels: 2), "entry")
    expectTrue(list.streams[1].entry.direction == .send && list.streams[1].entry.packetTimeMs == 0.125, "send entry")
    expectTrue(list.streams[2].entry.isEnabled == false && list.streams[2].entry.firstDeviceChannel == 2,
               "entry that is turned off")
    // Its port is a text
    expectTrue(list.streams[3].entry == .init(name: "Edited by hand"), "entry that the driver can't read")
}

private func testOtherMessages(_ samples: Samples) throws {
    func fails<Message: Decodable>(_ type: Message.Type, _ text: String, _ name: String) {
        expectTrue((try? DriverMessage.decode(type, from: text)) == nil, name)
    }
    for text in ["", " ", "null", "[]", "{}", "{\"revision\": -1, \"streams\": []}", "\u{0}"] {
        fails(DriverMessage.Info.self, text, "aesi is \(text)")
        fails(DriverMessage.Status.self, text, "aess is \(text)")
        fails(DriverMessage.StreamList.self, text, "aesl is \(text)")
        fails(DriverMessage.Descriptions.self, text, "aesd is \(text)")
    }
    fails(DriverMessage.Info.self, String(samples.info.dropLast(4)), "aesi cut off")
    fails(DriverMessage.Status.self, String(samples.status.prefix(samples.status.count / 2)), "aess cut off")
    fails(DriverMessage.StreamList.self, String(samples.list.dropLast(4)), "aesl cut off")

    // The driver's messages without streams, which it has before it has loaded
    let status = try DriverMessage.decode(DriverMessage.Status.self, from: """
        {"madeAtMs": 0, "clock": {"source": "internal", "stable": false, "domain": 0}, "streams": []}
        """)
    expectTrue(status.ptp == nil && status.clock.sampleRate == nil && status.streams.isEmpty, "empty status")
    let list = try DriverMessage.decode(DriverMessage.StreamList.self, from: "{\"revision\": 0, \"streams\": []}")
    expectTrue(list.streams.isEmpty, "empty list")

    // A newer minor version: more fields, and names that this app doesn't know
    let newer = try DriverMessage.decode(DriverMessage.Status.self, from: samples.status
        .replacingOccurrences(of: "\"clock\": {", with: "\"new\": [{}], \"clock\": {\"new\": null,")
        .replacingOccurrences(of: "\"waitingForIO\"", with: "\"paused\"")
        .replacingOccurrences(of: "\"locked\"", with: "\"new\"")
        .replacingOccurrences(of: "\"counters\": {", with: "\"counters\": {\"new\": 1.5,"))
    expectTrue(newer.streams.map(\.state) == [.running, .startFailed, .other] && newer.ptp?.state == .other,
               "status from a newer driver")
    // And from protocol 1.1, which has none of the later fields
    let fields = [",\n\"networkInterface\": \"en0\"", ",\n\"runningForMs\": 360500", ",\n\"nextTryInMs\": 29500",
                  ",\n\"wrongFormat\": {\n\"payloadType\": 97,\n\"payloadBytes\": 576\n}"]
    let before = try DriverMessage.decode(DriverMessage.Status.self, from: fields.reduce(samples.status) { text, field in
        expectTrue(text.contains(field), "the sample has \(field)")
        return text.replacingOccurrences(of: field, with: "")
    })
    expectTrue(before.ptp?.networkInterface == nil && before.ptp?.state == .locked, "PTP of 1.1")
    expectTrue(before.streams.allSatisfy { $0.networkInterface == nil && $0.runningForMs == nil && $0.nextTryInMs == nil }
                   && before.streams.map(\.state) == [.running, .startFailed, .waitingForIO], "streams of 1.1")
    if case .receive(let counters) = before.streams[0].counters {
        expectTrue(counters.wrongFormat == nil && counters.smallestMarginMs == 2.375, "counters of 1.1")
    }
    let noNumber = try DriverMessage.decode(DriverMessage.Status.self, from: samples.noMaster
        .replacingOccurrences(of: ",\n\"domainWithClock\": 1", with: ""))
    expectTrue(noNumber.ptp?.domainWithClock == nil && noNumber.ptp?.otherDomain != nil, "other domain of 1.1")
    // And from 1.0
    let older = try DriverMessage.decode(DriverMessage.Status.self, from: samples.status
        .replacingOccurrences(of: ",\n\"smallestMarginMs\": 2.375", with: ""))
    if case .receive(let counters) = older.streams[0].counters {
        expectTrue(counters.smallestMarginMs == nil && counters.lastPacketAgeMs == 1, "no margin from protocol 1.0")
    }

    // The largest numbers, a number that was too large for JSON, and entries that aren't objects
    let odd = try DriverMessage.decode(DriverMessage.StreamList.self, from: """
        {"revision": 18446744073709551615, "streams": [{"entry": null, "readable": false},
        {"entry": [1], "readable": false}, {"entry": {"sdp": 3, "mapping": {"streamID": "x"}}, "readable": false},
        {"entry": {"enabled": null, "sdp": {"port": null, "numChannels": 1e300, "direction": "sendrecv"}},
        "readable": false}]}
        """)
    expectTrue(odd.revision == .max && odd.streams.prefix(3).allSatisfy { $0.entry == .init() }, "odd entries")
    expectTrue(odd.streams[3].entry == .init(direction: .send), "odd fields")
}

// MARK: - Streams

private func received(_ packets: UInt64, malformed: UInt64 = 0, lost: UInt64 = 0, late: UInt64 = 0,
                      outOfOrder: UInt64 = 0, age: UInt64? = nil) -> DriverMessage.Counters {
    .receive(.init(packetsReceived: packets, packetsLost: lost, malformedPackets: malformed,
                   outOfOrderPackets: outOfOrder, lateDrops: late, lastPacketAgeMs: age))
}

private func stream(_ counters: DriverMessage.Counters, _ state: DriverMessage.StreamStatus.State = .running,
                    connected: Bool = false) -> DriverMessage.StreamStatus {
    .init(id: UUID(uuidString: firstID)!, state: state, connected: connected, counters: counters)
}

private func activity(_ status: DriverMessage.StreamStatus?, after earlier: DriverMessage.StreamStatus? = nil,
                      reason: String? = nil, isEnabled: Bool = true) -> StreamActivity? {
    let listed = DriverMessage.ListedStream(entry: .init(isEnabled: isEnabled), readable: true,
                                            notRunningReason: reason)
    let change = counterChange(from: earlier, at: 1000, to: status, at: 2000)
    return streamActivity(listed, status: status, earlier: earlier, change: change)
}

private func testActivities(_ samples: Samples) throws {
    let playing = stream(received(5000, age: 1), connected: true)
    expectTrue(activity(playing) == .playing, "packets arrive")
    expectTrue(activity(stream(.send(.init())), after: nil) == .playing, "a send stream runs")
    expectTrue(activity(stream(received(0), .waitingForIO), after: playing) == .waitingForApp, "no app")
    expectTrue(activity(stream(received(0), .startFailed), reason: "No interface") ==
                   .failedToStart(reason: "No interface"), "failed start")
    expectTrue(activity(stream(received(0), .startFailed)) == .failedToStart(reason: nil),
               "failed start before the list has the reason")
    expectTrue(activity(stream(received(0), .other)) == nil, "state of a newer driver")

    // Not loaded: only the list has it
    expectTrue(activity(nil, reason: "Same ID") == .failedToStart(reason: "Same ID"), "not loaded")
    expectTrue(activity(nil, reason: "Turned off in streams.json", isEnabled: false) == .turnedOff, "turned off")
    expectTrue(activity(nil) == nil, "no status yet")

    // No packets
    let silent = stream(received(5000, age: 1500))
    expectTrue(activity(silent) == .noPackets, "packets stopped, one reading")
    expectTrue(activity(silent, after: playing) == .noPackets, "packets stopped")
    expectTrue(activity(stream(received(0))) == nil, "no packet yet, one reading")
    expectTrue(activity(stream(received(0)), after: stream(received(0), .waitingForIO)) == nil, "just started")
    expectTrue(activity(stream(received(0)), after: playing) == nil, "just started again")
    expectTrue(activity(stream(received(0)), after: stream(received(0))) == .noPackets, "no packet in a second")

    // Wrong format
    let wrong = stream(received(0, malformed: 1000))
    expectTrue(activity(wrong) == nil, "unusable packets, one reading")
    expectTrue(activity(wrong, after: stream(received(0))) == .wrongFormat, "only unusable packets")
    expectTrue(activity(wrong, after: wrong) == .noPackets, "unusable packets stopped")
    expectTrue(activity(stream(received(0, malformed: 2)), after: stream(received(0))) == .noPackets, "stray packets")
    expectTrue(activity(stream(received(6000, malformed: 1000, age: 1), connected: true), after: playing) == .playing,
               "another sender's unusable packets beside the stream")

    // The sample files together
    let list = try DriverMessage.decode(DriverMessage.StreamList.self, from: samples.list)
    let status = try DriverMessage.decode(DriverMessage.Status.self, from: samples.status)
    let readings = streamReadings(list: list, status: status, earlier: nil)
    expectTrue(readings.map(\.activity) == [.playing, .failedToStart(reason: "No network interface \"en7\""),
                                            .waitingForApp, .failedToStart(reason: "Can't read the entry")],
               "activities of the sample: \(readings.map(\.activity))")
    expectTrue(readings.map(\.id) == [firstID, "66666666-7777-8888-9999-AAAAAAAAAAAA",
                                      "BBBBBBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF", "entry 3"], "IDs of the sample")

    // Two entries with one ID: the driver loads the first
    let copied = DriverMessage.StreamList(revision: 1, streams: [
        list.streams[0], .init(entry: list.streams[0].entry, readable: true, notRunningReason: "Same ID")
    ])
    let copies = streamReadings(list: copied, status: status, earlier: nil)
    expectTrue(copies.map(\.activity) == [.playing, .failedToStart(reason: "Same ID")] &&
                   copies[0].id != copies[1].id && copies[1].status == nil, "two entries with one ID")
}

private func testCounterChanges() {
    func change(_ old: DriverMessage.Counters, _ new: DriverMessage.Counters,
                _ times: (UInt64, UInt64) = (1000, 2500)) -> CounterChange? {
        counterChange(from: stream(old), at: times.0, to: stream(new), at: times.1)
    }
    let old = received(1000, lost: 5, late: 2, outOfOrder: 1)
    expectTrue(change(old, received(2500, lost: 8, late: 4, outOfOrder: 1, age: 3)) ==
                   .init(seconds: 1.5, counters: received(1500, lost: 3, late: 2, age: 3)), "counters since then")
    // A packet counted as lost came after all
    expectTrue(change(old, received(2500, lost: 4, late: 2, outOfOrder: 2)) ==
                   .init(seconds: 1.5, counters: received(1500, outOfOrder: 1)), "never below 0")
    expectTrue(change(old, received(20, lost: 7)) == .init(seconds: 1.5, counters: received(20, lost: 7)),
               "stream started again")
    expectTrue(change(.send(.init(packetsSent: 10, sendErrors: 1)), .send(.init(packetsSent: 30, sendErrors: 4))) ==
                   .init(seconds: 1.5, counters: .send(.init(packetsSent: 20, sendErrors: 3))), "send counters")
    expectTrue(change(old, .send(.init())) == nil, "another direction")
    expectTrue(change(old, old, (1000, 1000)) == nil, "same reading")
    expectTrue(change(old, old, (2000, 1000)) == nil, "clock set back")
    expectTrue(counterChange(from: nil, at: nil, to: stream(old), at: 1000) == nil, "first reading")
}

private func testDriverUIDs() {
    expectTrue(isDriverDeviceUID("com.aes67.driver.device"), "UID")
    expectTrue(isDriverDeviceUID("com.aes67.driver.device.Stage left Mac"), "UID of a renamed device")
    expectTrue(isDriverDeviceUID("com.aes67.driver.device.\u{301}x"), "name that starts with a combining mark")
    expectTrue(!isDriverDeviceUID("com.aes67.driver.device2"), "another device")
    expectTrue(!isDriverDeviceUID("BuiltInSpeakerDevice"), "speaker")
}

// MARK: - Session

private func testConnections(_ samples: Samples) {
    let version = "0.1.0 build 24 (abc1234)"
    func connection(_ change: (FakeDriver) -> Void) -> DriverConnection {
        let driver = samples.driver()
        change(driver)
        let session = DriverSession(source: driver, now: { date(sampleTime) })
        session.setWatched(true)
        session.start()
        return session.connection
    }
    let connected = data(connection { _ in })
    expectTrue(connected?.version == version && connected?.info.protocolMinor == 3 &&
                   connected?.status?.madeAtMs == sampleTime && connected?.streams.count == 4, "connected")

    expectTrue(connection { $0.device = nil } == .noDriver(isInstalled: true), "no driver")
    expectTrue(connection { $0.texts[.info] = nil } == .tooOld(version: version), "driver without aesi")
    expectTrue(connection { $0.texts = [:] } == .tooOld(version: nil), "driver without a version")
    expectTrue(connection { driver in
        driver.texts[.info] = nil
        driver.onRead = { if $0 == .info { driver.device = nil } }
    } == .noDriver(isInstalled: true), "device gone meanwhile")
    expectTrue(connection { $0.texts[.info] = "{\"protocolMajor\": 2, \"new\": {}}" } ==
                   .otherProtocol(major: 2, minor: nil, version: version), "another major number")
    expectTrue(connection { $0.texts[.info] = samples.info.replacingOccurrences(of: "Minor\": 1", with: "Minor\": 9") }
                   != .noValidAnswer(version: version), "a newer minor number")
    for property in [DriverProperty.info, .status, .streams] {
        expectTrue(connection { $0.failing = [property] } == .noValidAnswer(version: version), "\(property) fails")
        expectTrue(connection { $0.texts[property] = "{" } == .noValidAnswer(version: version), "\(property) damaged")
    }

    // Another major number: nothing else is read, however long someone looks
    let driver = samples.driver()
    driver.texts[.info] = "{\"protocolMajor\": 2}"
    let session = DriverSession(source: driver)
    session.start()
    session.setWatched(true)
    session.readAgain()
    expectTrue(driver.reads[.status] == nil && driver.reads[.streams] == nil && driver.reads[.info] == 1,
               "another protocol isn't read")
}

/// Whether the window can offer changes
private func testMayChange(_ samples: Samples) {
    let driver = samples.driver()
    func connect() -> DriverData? {
        let session = DriverSession(source: driver)
        session.start()
        return data(session.connection)
    }
    expectTrue(connect()?.canChange == true && connect()?.revision == 7, "a driver and a user that can change streams")
    driver.hasKey = false
    expectTrue(connect().map { $0.takesChanges && !$0.canChange } == true, "a user without access to the key")
    driver.hasKey = true
    driver.texts[.info] = samples.info.replacingOccurrences(of: "\"remove\"", with: "\"other\"")
    expectTrue(connect().map { !$0.takesChanges && !$0.canChange } == true, "a driver without a command")

    driver.texts[.info] = samples.info
    let session = DriverSession(source: driver)
    session.start()
    driver.texts[.streams] = samples.list.replacingOccurrences(of: "\"revision\": 7", with: "\"revision\": 8")
    session.handle(.streamListChanged)
    expectTrue(data(session.connection)?.revision == 8, "the revision of a new list")
}

private func testLateProperties(_ samples: Samples) {
    let driver = samples.driver()
    driver.texts[.info] = nil
    let session = DriverSession(source: driver, now: { date(sampleTime) })
    session.setWatched(true)
    session.start()
    session.readAgain()
    driver.texts[.info] = samples.info
    session.readAgain()
    expectTrue(data(session.connection) != nil, "a device whose properties answer late")

    driver.texts[.info] = nil
    session.handle(.coreAudioRestarted)
    let reads = driver.reads[.info] ?? 0
    for _ in 0..<20 { session.readAgain() }
    expectTrue(driver.reads[.info] == reads + DriverSession.mostTooOldReads, "an old driver isn't asked for ever")
}

private func testStatusReads(_ samples: Samples) {
    let driver = samples.driver()
    var now = sampleTime + 60_000
    let session = DriverSession(source: driver, now: { date(now) })
    session.start()
    session.readAgain()
    expectTrue(driver.reads[.status] == nil && driver.reads[.streams] == 1, "status isn't read while nobody looks")
    expectTrue(data(session.connection)?.streams.first?.entry.port == 5004, "but the list is there")

    // From before the pause
    session.setWatched(true)
    expectTrue(data(session.connection) != nil && data(session.connection)?.status == nil && session.wantsStatusSoon,
               "an old status isn't shown")
    driver.texts[.status] = samples.status(at: now - 1900)
    session.readAgain()
    expectTrue(data(session.connection)?.status?.madeAtMs == now - 1900 && !session.wantsStatusSoon, "a new one is")
    expectTrue(data(session.connection)?.streams.first?.change == nil, "one reading has no change")

    // The next second
    now += 1000
    driver.texts[.status] = samples.status(at: now)
        .replacingOccurrences(of: "\"packetsLost\": 3", with: "\"packetsLost\": 5")
    session.readAgain()
    let lost: (DriverSession) -> UInt64? = {
        guard case .receive(let counters) = data($0.connection)?.streams.first?.change?.counters else { return nil }
        return counters.packetsLost
    }
    expectTrue(lost(session) == 2, "lost since the last reading")
    session.readAgain()
    expectTrue(lost(session) == 2, "the same status again changes nothing")

    // One that the driver made at once, because its list may have changed: the
    // change goes on from the reading before
    now += 200
    driver.texts[.status] = samples.status(at: now)
        .replacingOccurrences(of: "\"packetsLost\": 3", with: "\"packetsLost\": 6")
    session.readAgain()
    expectTrue(lost(session) == 3 && data(session.connection)?.streams.first?.change?.seconds == 3.1,
               "no change within half a second")

    // The driver stops making new ones
    now += 5000
    session.readAgain()
    expectTrue(data(session.connection)?.status != nil && session.wantsStatusSoon, "an old one leaves the last")
    for _ in 1..<DriverSession.mostOldReads { session.readAgain() }
    expectTrue(data(session.connection) != nil && data(session.connection)?.status == nil && !session.wantsStatusSoon,
               "but not for long")

    driver.texts[.status] = samples.status(at: now)
    session.readAgain()
    session.setWatched(false)
    let reads = driver.reads[.status]
    session.readAgain()
    expectTrue(driver.reads[.status] == reads && data(session.connection)?.status == nil, "nobody looks any more")

    // Core Audio restarted, and no notice of it came yet
    session.setWatched(true)
    now += 1000
    driver.texts[.info] = samples.info.replacingOccurrences(of: "0f8fad5b", with: "bbbbbbbb")
    driver.texts[.status] = samples.status(at: now)
    session.readAgain()
    expectTrue(data(session.connection)?.info.loadID.hasPrefix("bbbbbbbb") == true &&
                   data(session.connection)?.streams.first?.change == nil, "the status is from another load")
    session.setWatched(false)

    // A read that fails while the driver is replaced
    session.setWatched(true)
    driver.device = nil
    session.readAgain()
    expectTrue(session.connection == .noDriver(isInstalled: true), "driver gone")
    driver.device = 9
    session.readAgain()
    expectTrue(data(session.connection)?.status != nil && driver.listDevices.last == 9, "driver back")
}

private func testDriverEvents(_ samples: Samples) {
    let driver = samples.driver()
    var now = sampleTime
    let session = DriverSession(source: driver, now: { date(now) })
    session.start()
    session.setWatched(true)
    expectTrue(driver.coreAudioListens == 1 && driver.listDevices == [7], "listens at start")

    driver.texts[.streams] = "{\"revision\": 8, \"streams\": []}"
    session.handle(.streamListChanged)
    expectTrue(data(session.connection)?.streams.isEmpty == true, "another list")

    let reads = driver.reads
    session.handle(.devicesChanged)
    expectTrue(driver.reads == reads, "another app's device changes nothing")

    // Core Audio restarts: the device is gone, and then there with a new load
    driver.device = nil
    session.handle(.coreAudioRestarted)
    expectTrue(session.connection == .noDriver(isInstalled: true) && driver.coreAudioListens == 2, "restart")
    now += 1000
    driver.device = 7
    driver.texts[.streams] = samples.list
    driver.texts[.info] = samples.info.replacingOccurrences(of: "0f8fad5b", with: "aaaaaaaa")
    driver.texts[.status] = samples.status(at: now)
    session.handle(.devicesChanged)
    expectTrue(data(session.connection)?.info.loadID.hasPrefix("aaaaaaaa") == true && driver.listDevices == [7, 7] &&
                   data(session.connection)?.streams.count == 4, "everything is read again")

    // A restart that was over before anyone noticed: only the load ID tells.
    // The new counters are higher, so nothing else could
    now += 1000
    driver.texts[.info] = samples.info
    driver.texts[.status] = samples.status(at: now).replacingOccurrences(of: "360000", with: "370000")
    session.handle(.coreAudioRestarted)
    expectTrue(data(session.connection)?.status?.madeAtMs == now &&
                   data(session.connection)?.streams.first?.change == nil, "no change across two loads")
}

private func testDescriptions(_ samples: Samples) {
    let driver = samples.driver()
    var now = sampleTime
    let session = DriverSession(source: driver, now: { date(now) })
    let sendID = UUID(uuidString: "66666666-7777-8888-9999-aaaaaaaaaaaa")!
    func sdps() -> [UUID: String]? { data(session.connection)?.descriptions }
    session.start()
    session.setWatched(true)
    session.readAgain()
    expectTrue(sdps() == [:] && driver.reads[.descriptions] == nil, "nobody wants an SDP")
    session.setWantsDescriptions(true)
    expectTrue(sdps()?[sendID]?.hasPrefix("v=0\r\n") == true, "read at once")
    for text in ["{", "{\"descriptions\": []}"] {
        driver.texts[.descriptions] = text
        session.readAgain()
        expectTrue(sdps() == [:], "SDPs are \(text)")
    }
    driver.texts[.descriptions] = samples.descriptions
    session.readAgain()
    expectTrue(sdps()?.count == 1, "and there again")
    now += 5000
    session.readAgain()
    expectTrue(sdps() == [:], "none with an old status")
    now = sampleTime
    session.readAgain()
    session.setWantsDescriptions(false)
    let reads = driver.reads[.descriptions]
    session.readAgain()
    expectTrue(sdps() == [:] && driver.reads[.descriptions] == reads, "nobody wants one any more")

    // A driver before 1.2 doesn't have them
    let older = samples.driver()
    older.texts[.info] = samples.info.replacingOccurrences(of: "Minor\": 3", with: "Minor\": 1")
    let olderSession = DriverSession(source: older, now: { date(sampleTime) })
    olderSession.start()
    olderSession.setWatched(true)
    olderSession.setWantsDescriptions(true)
    olderSession.readAgain()
    expectTrue(older.reads[.descriptions] == nil && data(olderSession.connection)?.reportsInterfaces == false,
               "an older driver isn't asked")
}

private func testPtpInterface(_ samples: Samples) {
    let driver = samples.driver()
    let session = DriverSession(source: driver, now: { date(sampleTime) })
    session.start()
    session.setWatched(true)
    expectTrue(data(session.connection)?.ptpInterface == "en0", "PTP's interface")
    // The driver names none once PTP can't use it
    driver.texts[.status] = samples.status
        .replacingOccurrences(of: "\"networkInterface\": \"en0\",\n\"fixedInterface\"", with: "\"fixedInterface\"")
    session.readAgain()
    expectTrue(data(session.connection)?.status?.ptp?.networkInterface == nil
                   && data(session.connection)?.ptpInterface == "en0", "the last one stays")
    // Another load can have other settings
    driver.texts[.info] = samples.info.replacingOccurrences(of: "0f8fad5b", with: "cccccccc")
    session.readAgain()
    expectTrue(data(session.connection) != nil && data(session.connection)?.ptpInterface == nil, "not after a restart")

    // It can have moved to another interface before that one failed too
    driver.texts[.status] = samples.status
        .replacingOccurrences(of: "\"fixedInterface\": true", with: "\"fixedInterface\": false")
    session.readAgain()
    expectTrue(data(session.connection)?.status?.ptp?.networkInterface == "en0"
                   && data(session.connection)?.ptpInterface == nil, "none for certain if PTP chooses it")
}

private func testUsers(_ samples: Samples) {
    let driver = samples.driver()
    let session = DriverSession(source: driver, now: { date(sampleTime) })
    func users() -> [DeviceUser]? { data(session.connection)?.users }
    session.start()
    session.setWantsUsers(true)
    expectTrue(users() == nil, "nobody looks at the status")
    session.setWatched(true)
    expectTrue(users() == [reaper], "who uses the device")
    driver.userAnswer = []
    session.readAgain()
    expectTrue(users() == [], "nobody any more")
    driver.userAnswer = nil
    session.readAgain()
    expectTrue(users() == nil && data(session.connection)?.status != nil, "a macOS without the list")
    driver.userAnswer = [browser]
    driver.device = 8
    session.handle(.coreAudioRestarted)
    expectTrue(users() == [browser], "read again after a restart")
    session.setWantsUsers(false)
    expectTrue(users() == nil, "not wanted any more")
    session.setWantsUsers(true)
    driver.device = nil
    session.handle(.devicesChanged)
    expectTrue(data(session.connection) == nil, "no device")
}

/// Core Audio with processes by their objects
private struct FakeProcesses: AudioProcessSource {
    struct Process {
        var id: Int32?
        var input: [AudioObjectID] = []
        var output: [AudioObjectID] = []
        var isRunningInput = false
        var isRunningOutput = false
    }
    var list: [AudioObjectID]?
    var known: [AudioObjectID: Process] = [:]
    static let microphone: AudioObjectID = 3, speakers: AudioObjectID = 4, headset: AudioObjectID = 5

    func canUse(_ device: AudioObjectID, _ direction: StreamDirection) -> Bool {
        device != (direction == .receive ? Self.speakers : Self.microphone)
    }
    func processes() -> [AudioObjectID]? { list }
    func processID(of process: AudioObjectID) -> Int32? { known[process]?.id }
    func devices(of process: AudioObjectID, _ direction: StreamDirection) -> [AudioObjectID] {
        (direction == .receive ? known[process]?.input : known[process]?.output) ?? []
    }
    func isRunning(_ process: AudioObjectID, _ direction: StreamDirection) -> Bool {
        (direction == .receive ? known[process]?.isRunningInput : known[process]?.isRunningOutput) ?? false
    }
}

private func testProcessList() {
    func users(_ list: [AudioObjectID]?, _ known: [AudioObjectID: FakeProcesses.Process] = [:]) -> [DeviceUser]? {
        deviceUsers(of: 7, from: FakeProcesses(list: list, known: known))
    }
    // Core Audio has the device in both lists, also of a process that only plays
    let both = FakeProcesses.Process(id: 501, input: [7], output: [7], isRunningInput: true, isRunningOutput: true)
    let player = FakeProcesses.Process(id: 7332, input: [7], output: [7], isRunningOutput: true)
    expectTrue(users(nil) == nil, "a macOS without the list")
    expectTrue(users([]) == [], "no process")
    expectTrue(users([90, 91], [90: both, 91: player]) == [reaper, browser], "two at once, one of both directions")
    expectTrue(users([90, 91], [91: player]) == [browser], "one that has gone since the list was read")
    var ended = player
    ended.id = nil
    expectTrue(users([91], [91: ended]) == [], "one that goes before its ID is read")
    var stopped = player
    stopped.isRunningOutput = false
    expectTrue(users([91], [91: stopped]) == [], "open, but not running")
    let elsewhere = FakeProcesses.Process(id: 5, input: [3], output: [], isRunningInput: true)
    expectTrue(users([90], [90: elsewhere]) == [], "records from another device")

    // With other devices too: what Core Audio says can be about those
    func directions(_ others: [AudioObjectID], input: Bool = true, output: Bool = true) -> String {
        let used = [7] + others
        let user = users([90], [90: .init(id: 5, input: used, output: used, isRunningInput: input, isRunningOutput: output)])
        return [user?.first?.isRecording == true ? "records" : nil, user?.first?.isPlaying == true ? "plays" : nil]
            .compactMap { $0 }.joined(separator: " ")
    }
    expectEqual(directions([FakeProcesses.microphone]), "plays", "a microphone of another device")
    expectEqual(directions([FakeProcesses.speakers]), "records", "speakers of another device")
    expectEqual(directions([FakeProcesses.headset]), "records plays", "another device of both directions")
    expectEqual(directions([FakeProcesses.microphone, FakeProcesses.speakers]), "records plays", "two other devices")
    expectEqual(directions([FakeProcesses.headset], input: false), "plays", "only plays")
    expectEqual(directions([FakeProcesses.headset], output: false), "records", "only records")

    // This Mac's own list, which has no such device
    if let list = CoreAudioProcesses().processes() {
        expectTrue((deviceUsers(of: AudioObjectID(kAudioObjectSystemObject), from: CoreAudioProcesses()) ?? []).isEmpty, "\(list.count) processes")
    }
}

/// While a network is off, the driver says that its send streams run. It starts
/// them again after longer and longer pauses.
private func testFailingSends(_ samples: Samples) {
    let driver = samples.driver()
    let id = "66666666-7777-8888-9999-AAAAAAAAAAAA"
    func useAddress(_ address: String) {
        driver.texts[.streams] = """
            {"revision": 1, "streams": [{"entry": {"sdp": {"direction": "sendonly", "connectionAddress": "\(address)"},
             "mapping": {"streamID": "\(id)"}}, "readable": true}]}
            """
    }
    useAddress("239.69.1.2")
    var time = sampleTime
    let session = DriverSession(source: driver, now: { date(time) })
    func expectActivity(sent: Int, failed: Int, runningFor running: Int, _ expected: StreamActivity?, _ name: String) {
        time += 1000
        driver.texts[.status] = """
            {"madeAtMs": \(time), "clock": {"source": "internal", "sampleRate": 48000, "stable": false, "domain": 0},
             "streams": [{"id": "\(id)", "direction": "send", "state": "running", "connected": true,
             "runningForMs": \(running),
             "counters": {"packetsSent": \(sent), "sendErrors": \(failed), "bytesSent": 1, "packetsSkipped": 0}}]}
            """
        session.readAgain()
        expectLast(expected, name)
    }
    var history = FaultHistory()
    func expectLast(_ expected: StreamActivity?, _ name: String) {
        guard let reading = data(session.connection) else { return expectTrue(false, "\(name): connected") }
        history.add(reading, at: date(time))
        let stream = reading.streams.first
        expectTrue(stream?.activity == expected, "\(name): \(String(describing: stream?.activity))")
        expectTrue((stream?.runningSince == nil) == (expected == .noNetwork), "\(name): since")
    }
    session.start()
    session.setWatched(true)
    expectActivity(sent: 9000, failed: 500, runningFor: 3_600_000, .playing, "old failures")
    expectActivity(sent: 10_000, failed: 500, runningFor: 3_601_000, .playing, "runs")
    expectActivity(sent: 10_300, failed: 1200, runningFor: 3_602_000, .playing, "some still went out")
    expectActivity(sent: 10_300, failed: 2200, runningFor: 200, .noNetwork, "the driver started it again")
    expectActivity(sent: 10_300, failed: 3200, runningFor: 1200, .noNetwork, "every packet fails")
    expectActivity(sent: 10_300, failed: 9200, runningFor: 7200, .noNetwork, "long after the driver's last try")
    expectActivity(sent: 10_900, failed: 9600, runningFor: 600, .playing, "the network is back")
    expectActivity(sent: 10_900, failed: 9605, runningFor: 1600, .playing, "a few failures")
    expectActivity(sent: 0, failed: 1000, runningFor: 1000, .noNetwork, "counts from 0 again")

    // The window closes and opens
    session.setWatched(false)
    session.setWatched(true)
    expectLast(nil, "one reading alone")
    expectTrue(history.records.first?.isOver == false, "the fault isn't over")
    expectActivity(sent: 0, failed: 2000, runningFor: 2000, .noNetwork, "it goes on")
    expectTrue(history.records.count == 2, "still the same fault: \(history.records.map(\.text))")

    useAddress("10.46.70.20")
    session.handle(.streamListChanged)
    expectActivity(sent: 0, failed: 3000, runningFor: 3000, .playing, "to one receiver, which can be off")
}

// MARK: - Monitor

private func testMonitor(_ samples: Samples) {
    let driver = samples.driver()
    let lock = NSLock()
    var statusReads = 0
    var listReads = 0
    // The first status is old, as after a pause
    driver.onRead = { property in
        if property == .streams { lock.withLock { listReads += 1 } }
        guard property == .status else { return }
        lock.withLock { statusReads += 1 }
        let old = driver.reads[.status] == 1
        driver.texts[.status] = samples.status(at: UInt64(Date().timeIntervalSince1970 * 1000) - (old ? 60_000 : 0))
    }
    let count = { lock.withLock { statusReads } }
    func wait(_ name: String, until condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(10)
        while !condition() && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.005)) }
        expectTrue(condition(), name)
    }

    var monitor: DriverMonitor? = DriverMonitor(source: driver, readInterval: 0.02, retryInterval: 0.01)
    wait("monitor connects") { data(monitor!.connection) != nil }
    expectTrue(count() == 0, "monitor reads no status while nobody looks")

    var window = monitor?.watch(.live)
    var menu = monitor?.watch(.live)
    wait("monitor reads again and again") { count() > 5 && data(monitor!.connection)?.status != nil }
    window = nil
    let before = count()
    wait("one of two still looks") { count() > before + 3 }

    // The menu bar symbol alone
    var symbol = monitor?.watch(.background)
    menu = nil
    // It reads the list only after it has changed its pace
    let lists = lock.withLock { listReads }
    driver.handler(.streamListChanged)
    wait("the pace has changed") { lock.withLock { listReads } > lists }
    let slow = count()
    RunLoop.main.run(until: Date().addingTimeInterval(0.2))
    expectTrue(count() == slow && data(monitor!.connection)?.status != nil, "the symbol needs few reads")
    window = monitor?.watch(.live)
    wait("a window is live at once") { count() > slow + 3 }
    window = nil

    symbol = nil
    wait("monitor forgets the status") { data(monitor!.connection)?.status == nil }
    let after = count()
    RunLoop.main.run(until: Date().addingTimeInterval(0.2))
    expectTrue(count() == after, "monitor stops when nobody looks")
    expectTrue(window == nil && menu == nil && symbol == nil, "no watch is left")

    driver.handler(.streamListChanged)
    driver.handler(.coreAudioRestarted)
    wait("monitor takes events") { driver.coreAudioListens == 2 }
    expectTrue(!driver.readOnMainThread, "monitor never reads on the main thread")

    weak var gone: DriverMonitor?
    gone = monitor
    monitor = nil
    wait("monitor ends") { gone == nil }
}
