// What the window says in each situation (#38), run by main.swift

import Foundation

func testWindow(messagesFolder: String) {
    testChannels()
    testStreamTexts()
    testClockTexts()
    testNetworkTexts()
    testNewFacts()
    testAppNames()
    testStats()
    testProblems()
    do {
        try testSampleFiles(messagesFolder)
    } catch {
        expectTrue(false, "sample files: \(error)")
    }
}

private func blocks(_ streams: [StreamReading], _ direction: StreamDirection = .receive) -> String {
    channelBlocks(streams, direction: direction).map { "\($0.channels.text) \($0.name ?? "free")" }
        .joined(separator: ", ")
}

private func testChannels() {
    expectEqual(DeviceChannels(first: 9, count: 2)?.text(.receive) ?? "nil", "Inputs 9-10", "inputs")
    expectEqual(DeviceChannels(first: 11, count: 1)?.text(.receive) ?? "nil", "Input 11", "one input")
    expectEqual(DeviceChannels(first: 3, count: 8)?.text(.send) ?? "nil", "Outputs 3-10", "outputs")
    expectEqual(DeviceChannels(first: 128, count: 1)?.text(.send) ?? "nil", "Output 128", "last output")
    expectEqual(DeviceChannels(first: 9, count: 2)?.spokenText(.receive) ?? "nil", "Inputs 9 to 10", "spoken inputs")
    for (first, count) in [(0, 1), (1, 0), (1, 129), (128, 2), (129, 1), (.max, 1), (1, .max), (.min, .min), (5, -1)] {
        expectTrue(DeviceChannels(first: first, count: count) == nil, "\(count) channels from \(first)")
    }

    expectEqual(blocks([]), "1-128 free", "empty device")
    expectEqual(blocks(Situation.running), "1-8 Stage Box 1-8, 9-10 FOH Mix, 11-128 free", "inputs in use")
    expectEqual(blocks(Situation.running, .send), "1-2 Playback, 3-10 Reaper stems, 11-128 free", "outputs in use")
    let gap = [reading("B", first: 127, count: 2), reading("A", first: 2, count: 1)]
    expectEqual(blocks(gap), "1 free, 2 A, 3-126 free, 127-128 B", "free channels between streams")
    let shared = [reading("A", first: 1, count: 8), reading("B", first: 3, count: 2)]
    expectEqual(blocks(shared), "1-8 A, 3-4 B, 9-128 free", "two streams on the same channels")
    expectTrue(channelBlocks(Situation.many, direction: .receive).count == 128, "no free input")
    expectTrue(Set(channelBlocks(gap, direction: .receive).map(\.id)).count == 4, "a row has an ID of its own")
}

private func testStreamTexts() {
    let faulty = Situation.faulty
    func row(_ stream: StreamReading) -> String { stream.fault?.text ?? stream.rowText }
    expectEqual(faulty.map(row).joined(separator: ", "),
                "Inputs 1-8, No packets for 12 s, Wrong format, Outputs 1-2, Could not start", "rows")
    expectEqual(faulty[0].spokenRowText, "Inputs 1 to 8", "row for VoiceOver")
    expectEqual(faulty[1].spokenRowText, "No packets for 12 s", "fault for VoiceOver")
    expectEqual(row(silent("A", seconds: nil, first: 1, count: 1)), "No packets", "no packet ever")
    expectEqual(row(silent("A", seconds: 200, first: 1, count: 1)), "No packets for 3 min", "minutes")
    expectEqual(row(silent("A", seconds: .max / 1000, first: 1, count: 1)), "No packets for 596 h", "a wrong age")
    expectEqual(row(reading("A", first: 1, count: 1, .turnedOff)), "Off", "turned off")
    expectEqual(row(reading("A", first: 1, count: 1, nil)), "Input 1", "not known yet")
    expectEqual(row(Situation.waiting[0]), "Inputs 1-8", "waiting: the sidebar says it once, over the streams")
    expectTrue(StreamGroups(Situation.waiting).isWaitingForApp && !StreamGroups(faulty).isWaitingForApp, "waiting")
    expectEqual(row(reading("A", first: 400, count: 2)), "", "channels that the device doesn't have")

    func facts(_ stream: StreamReading, among streams: [StreamReading]) -> String { text(stream.faultFacts(among: streams)) }
    expectEqual(facts(faulty[1], among: faulty), "Other streams: Arriving", "one silent stream")
    let allSilent = [faulty[1], silent("B", seconds: 3, first: 1, count: 1)]
    expectEqual(facts(allSilent[0], among: allSilent), "Other streams: Not arriving", "all silent")
    expectEqual(facts(faulty[1], among: [faulty[1], faulty[3]]), "", "send streams say nothing about it")
    expectEqual(facts(faulty[2], among: faulty), "", "wrong format, from a driver that doesn't say which")
    expectEqual(facts(faulty[4], among: faulty), "Reason: No network interface \"en7\"", "failed start")
    expectEqual(facts(reading("A", first: 1, count: 1, .failedToStart(reason: nil)), among: []), "", "no reason yet")
    expectEqual(facts(faulty[0], among: faulty), "", "no fault")

    expectEqual(text(faulty[0].networkFacts),
                "Address: 239.69.12.1:5004; Sender: 10.46.70.20; Format: L24, 48 kHz, 1 ms", "advanced, receive")
    expectEqual(text(faulty[3].networkFacts), "Address: 239.69.1.2:5004; Format: L24, 48 kHz, 1 ms", "advanced, send")
    expectEqual(kilohertzText(44100), "44.1", "44.1 kHz")

    expectEqual(singleLine("B\u{fc}hne \"Links\" \\ 1\t\u{7}\n2\u{2028}3"), "B\u{fc}hne \"Links\" \\ 1 2 3",
        "name in one line")
    expectEqual(singleLine("e\u{301} \u{1F468}\u{200D}\u{1F469}"), "e\u{301} \u{1F468}\u{200D}\u{1F469}",
        "joined characters")
    let mixed = [reading("C", first: 9, count: 1), reading("S", .send, first: 1, count: 1),
                 reading("None", first: 500, count: 1), reading("A", first: 1, count: 1)]
    expectEqual(StreamGroups(mixed).all.map(\.name).joined(separator: " "), "A C None S", "order of the sidebar")
}

/// What the driver says since protocol 1.2, each present and missing
private func testNewFacts() {
    func facts(_ stream: StreamReading) -> String { text(stream.faultFacts(among: [])) }
    func wrong(_ type: Int, _ bytes: Int, _ change: (inout DriverMessage.Entry) -> Void = { _ in }) -> String {
        let stream = Situation.faulty[2].with(wrongFormat: .init(payloadType: type, payloadBytes: bytes))
        var entry = stream.entry
        change(&entry)
        return facts(StreamReading(id: "A", entry: entry, isReadable: true, status: stream.status,
                                   activity: stream.activity, change: stream.change))
    }
    expectEqual(wrong(98, 288), "Set up as: 1 ch, 144 bytes per packet; Sent as: 288 bytes per packet", "another size")
    expectEqual(wrong(97, 144), "Set up as: payload type 98; Sent as: payload type 97", "another type")
    expectEqual(wrong(97, 1440), "Set up as: payload type 98, 1 ch, 144 bytes per packet; "
                    + "Sent as: payload type 97, 1,440 bytes per packet", "both")
    expectEqual(wrong(98, 144), "", "nothing that differs")
    expectEqual(wrong(98, 288) { $0.packetTimeMs = 0.333 },
                "Set up as: 1 ch, 48 bytes per packet; Sent as: 288 bytes per packet", "333 us are 16 samples")
    expectEqual(wrong(98, 288) { $0.sampleRate = 44100 }, "Set up as: 1 ch; Sent as: 288 bytes per packet",
                "44.1 kHz has more than one size, and this is none of them")
    expectEqual(wrong(97, 135) { $0.sampleRate = 44100 }, "Set up as: payload type 98; Sent as: payload type 97",
                "the size can be right at 44.1 kHz")
    expectEqual(wrong(98, 288) { $0 = .init() }, "Sent as: payload type 98, 288 bytes per packet", "an empty entry")
    expectEqual(wrong(98, 288) { $0.channels = .max; $0.packetTimeMs = 1e300 },
                "Set up as: 9,223,372,036,854,775,807 ch; Sent as: 288 bytes per packet",
                "numbers too large to use")
    let old = reading("A", first: 1, count: 1).with(wrongFormat: .init(payloadType: 97, payloadBytes: 288))
    expectEqual(facts(old), "", "an old packet of a stream that plays")
    expectEqual(facts(silent("A", seconds: 3, first: 1, count: 1).with(wrongFormat: .init(payloadType: 97, payloadBytes: 9))),
                "", "wrong packets that have stopped")

    func next(_ wait: UInt64?) -> String { facts(Situation.faulty[4].with(nextTryInMs: wait)) }
    let reason = "Reason: No network interface \"en7\""
    expectEqual(next(29_400), reason + "; Next try: In 30 s", "next try")
    expectEqual(next(1), reason + "; Next try: In 1 s", "in a moment")
    expectEqual(next(0), reason + "; Next try: Now", "due")
    expectEqual(next(.max).contains("In ") ? "yes" : "no", "yes", "a wrong time")
    expectEqual(next(nil), reason, "not known")
    // Read once a second and a little late, it goes down in steps of one
    let shown = (0..<29).map { next(UInt64(29_650 - $0 * 1_012)) }
    expectTrue(Set(shown).count == 29, "the seconds count down")

    func since(_ stream: StreamReading) -> [String] {
        [SendStats(stream).since.text] + ReceiveStats(stream).details.filter { $0.name == "Since" }.map(\.figure.text)
    }
    expectTrue(since(Situation.runningNow[0]) == ["5:02\u{202F}PM", "5:02\u{202F}PM"], "since: \(since(Situation.runningNow[0]))")
    expectTrue(since(Situation.faultyNow[1])[0].hasPrefix("Dec 21"), "since another day: \(since(Situation.faultyNow[1]))")
    expectTrue(since(Situation.running[0]) == [""], "an older driver")
    let now = Situation.faultyNow
    let report = statsReport(driverData(now), history: FaultHistory(), appVersion: "1", now: situationTime)
        .components(separatedBy: "\n")
    expectTrue(report.contains("Send\tPackets/s\tMbit/s\tSent\tSkipped\tErrors\tSince")
                   && report.contains("Reaper stems\t0\t0.0\t9,780,096\t0\t0\t"), "since in the report")
}

private func testAppNames() {
    func name(_ path: String?, _ listed: String? = nil, isInDock: Bool = false, user: UInt32? = 501) -> String {
        appName(ProcessFacts(path: path, userID: user, listedName: listed, isInDock: isInDock),
                bundleName: { "<\($0)>" }) ?? "nil"
    }
    expectEqual(name("/Applications/REAPER.app/Contents/MacOS/REAPER", "REAPER", isInDock: true), "REAPER", "an app")
    expectEqual(name("/Applications/Google Chrome.app/Contents/Frameworks/F.framework/Helpers/Google Chrome Helper.app"
                        + "/Contents/MacOS/Google Chrome Helper", "Google Chrome Helper"),
                "</Applications/Google Chrome.app>", "a helper inside its app")
    expectEqual(name("/Applications/Xcode.app/Contents/Developer/Applications/Simulator.app/Contents/MacOS/Simulator",
                     "Simulator", isInDock: true), "Simulator", "an app inside another")
    let gpu = "/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.GPU.xpc/Contents/MacOS/com.apple.WebKit.GPU"
    expectEqual(name(gpu, "Safari Graphics and Media"), "Safari Graphics and Media", "WebKit's helper, as macOS names it")
    let ctl = "/usr/local/bin/aes67ctl"
    expectEqual(name(ctl, user: nobodyUserID), "nil", "the keepalive service")
    expectEqual(name(ctl), "aes67ctl", "its program, started by someone else")
    expectEqual(name(ctl, user: nil), "aes67ctl", "a user that isn't known")
    expectEqual(name("/Users/me/build/aes67ctl", user: nobodyUserID), "aes67ctl", "another program of that name")
    expectEqual(name("/opt/tool", user: nobodyUserID), "tool", "another process of that user")
    expectEqual(name("/usr/sbin/coreaudiod"), "nil", "a part of macOS")
    expectEqual(name(gpu), "nil", "a part of macOS that isn't listed")
    expectEqual(name("/opt/homebrew/bin/ffplay"), "ffplay", "a command")
    expectEqual(name(nil), "nil", "a process that has ended")
    expectTrue(sortedNames(["safari", "REAPER", "safari", "", "A\nB"]) == ["A B", "REAPER", "safari"], "each name once")

    // This process and launchd, which belongs to another user
    expectTrue(processFacts(getpid()).path?.hasSuffix("/TestManagerAppHelpers") == true, "path of this process")
    expectEqual(processFacts(1).path ?? "nil", "/sbin/launchd", "path of another user's process")
    expectTrue(processFacts(getpid()).userID == geteuid() && processFacts(1).userID == 0, "users of both")
    expectTrue(processFacts(-1) == ProcessFacts(), "no such process")

    let apps = appsInUse([reaper, browser, DeviceUser(object: 92, processID: 502, isRecording: true, isPlaying: false)]) {
        [501: "REAPER", 7332: "Safari", 502: "REAPER"][$0]
    }
    expectTrue(apps == AppsInUse(recording: ["REAPER"], playing: ["REAPER", "Safari"]), "an app of both directions")
}

private func text(_ facts: [Fact]) -> String { facts.map { "\($0.label): \($0.value)" }.joined(separator: "; ") }

private func testClockTexts() {
    func clock(_ ptp: DriverMessage.Ptp?, _ source: DriverMessage.Clock.Source = .ptp,
               isStable: Bool = true, loadSeenAt: Date? = nil) -> String {
        let data = driverData([], ptp: ptp, source: source, isStable: isStable, loadSeenAt: loadSeenAt)
        let fault = NetworkFault(data)
        return [data.clockState?.text ?? "nil", fault?.text, fault?.detail].compactMap { $0 }.joined(separator: " | ")
    }
    expectEqual(clock(ptp()), "Locked", "locked, from a driver that doesn't check the time")
    var confirmed = ptp()
    confirmed.timeConfirmed = true
    expectEqual(clock(confirmed), "Locked", "locked, and the time is confirmed")
    expectEqual(clock(unconfirmedClock), "Unlocked", "the time isn't confirmed, which is no fault")
    var thisMac = ptp(isGrandmaster: true)
    thisMac.timeConfirmed = true
    expectEqual(clock(thisMac), "This Mac", "this Mac is the clock and says so")
    expectEqual(clock(ptp(.acquiring)), "Unlocked", "a clock is there")
    expectEqual(clock(noClock), "Unlocked | No clock on domain 0. | Domain 3 has one.", "clock on another domain")
    expectEqual(clock(ptp(.acquiring, domain: 7, grandmaster: nil)), "Unlocked | No clock on domain 7.", "no clock at all")
    var gone = ptp(.holdover)
    expectEqual(clock(gone), "Unlocked | No clock on domain 0.", "the clock has gone, from an older driver")
    gone.timeConfirmed = false
    expectEqual(clock(gone), "Unlocked | No clock on domain 0.", "the clock has gone")
    expectEqual(clock(ptp(.acquiring, grandmaster: nil,
        otherDomain: "no master on domain 0; no more Announces on other domains")),
                "Unlocked | No clock on domain 0.", "the other domain has gone too")
    expectEqual(clock(ptp(isGrandmaster: true)), "This Mac", "this Mac is the clock")
    expectEqual(clock(ptp(.other)), "nil", "state of a newer driver")
    expectEqual(clock(nil, .internal), "Off", "PTP is off")
    expectEqual(clock(nil, .stream), "From a stream", "a stream sets the rate")
    expectEqual(clock(nil, .stream, isStable: false), "Unlocked", "not yet")
    expectTrue(NetworkFault(nil) == nil, "no status")

    func showsOffset(_ ptp: DriverMessage.Ptp) -> Bool? { driverData([], ptp: ptp).clockState?.showsOffset }
    expectTrue(showsOffset(confirmed) == true && showsOffset(thisMac) == true, "a graph of the offset while locked")
    expectTrue(showsOffset(ptp()) == true, "also from a driver that doesn't check the time")
    expectTrue(showsOffset(unconfirmedClock) == false && showsOffset(ptp(.acquiring)) == false, "none while unlocked")
    expectTrue(showsOffset(noClock) == false && showsOffset(noNetwork) == false, "nor without a clock")

    expectEqual(clock(noNetwork), "Unlocked | PTP can't use the network.", "PTP can't listen")
    expectEqual(ClockState.noNetwork.menuText, "No network", "the same in the menu")

    // Just after the driver started
    for ptp in [noClock, noNetwork] {
        expectEqual(clock(ptp, loadSeenAt: situationTime.addingTimeInterval(-7)), "nil", "not known yet")
        expectTrue(clock(ptp, loadSeenAt: situationTime.addingTimeInterval(-9)).hasPrefix("Unlocked | "), "known by now")
        expectTrue(clock(ptp, loadSeenAt: situationTime.addingTimeInterval(3600)).hasPrefix("Unlocked | "), "clock set back")
    }
    expectEqual(clock(ptp(), loadSeenAt: situationTime), "Locked", "a lock counts at once")
    var onlyText = noClock
    onlyText.domainWithClock = nil
    expectEqual(clock(onlyText), "Unlocked | No clock on domain 0.", "the number isn't taken from the sentence")

    let unplugged = driverData([], ptp: noNetwork, protocolMinor: 2, ptpInterface: "en0")
    func fault(_ names: [String: String], _ isAdvanced: Bool = false) -> String {
        NetworkFault(unplugged, names: names, isAdvanced: isAdvanced)?.text ?? "nil"
    }
    expectEqual(fault(["en0": "Ethernet"]), "PTP can't use Ethernet.", "the interface that PTP used")
    expectEqual(fault(["en0": "Ethernet"], true), "PTP can't use Ethernet (en0).", "the same, advanced")
    expectEqual(fault([:]), "PTP can't use en0.", "an interface without a name")
}

private func testNetworkTexts() {
    let names = ["en0": "Ethernet", "en7": "USB LAN", "10.0.0.5": "Ethernet", "en4": "Ethernet Adapter (en4)"]
    func network(_ interfaces: [String?], _ isAdvanced: Bool = false) -> String {
        texts(driverData(interfaces.map { reading("A", first: 1, count: 1, interface: $0) }), isAdvanced)
    }
    func texts(_ data: DriverData, _ isAdvanced: Bool = false) -> String {
        data.usedInterfaces.map { interfaceText($0, names: names, isAdvanced: isAdvanced) }.joined(separator: ", ")
    }
    expectEqual(network(["en0", "en0", nil]), "Ethernet", "one network")
    expectEqual(network(["en0"], true), "Ethernet (en0)", "advanced")
    expectEqual(network(["en4"], true), "Ethernet Adapter (en4)", "a name of macOS that has the interface")
    expectEqual(network(["en7", "en0"]), "Ethernet, USB LAN", "two networks")
    expectEqual(network(["en9"], true), "en9", "an interface that has gone")
    expectEqual(network(["10.0.0.5"]), "Ethernet", "set by its address")
    expectEqual(network([nil]), "", "the driver chooses")

    // Since protocol 1.2 the driver says which ones are in use
    var clock = ptp()
    clock.networkInterface = "en7"
    let streams = [reading("A", first: 1, count: 1, interface: nil).with(interface: "en0"),
                   reading("B", .send, first: 1, count: 1, .failedToStart(reason: nil), interface: "en9").with()]
    expectEqual(texts(driverData(streams, protocolMinor: 2)), "Ethernet", "one that is set and can't be used isn't there")
    expectEqual(texts(driverData(streams, ptp: clock, protocolMinor: 2)), "Ethernet, USB LAN", "PTP's too")
    clock.networkInterface = "en0"
    expectEqual(texts(driverData(streams, ptp: clock, protocolMinor: 2), true), "Ethernet (en0)", "the same one once")
    expectEqual(texts(driverData([streams[1]], ptp: nil, protocolMinor: 2)), "", "none in use")
}

private func testStats() {
    func figures(_ figures: [Figure]) -> String {
        figures.map { ($0.isBad ? "!" : "") + ($0.text.isEmpty ? "-" : $0.text) }.joined(separator: " ")
    }
    func receive(_ stream: StreamReading) -> String {
        let row = ReceiveStats(stream)
        return figures([row.packets, row.margin, row.lost, row.late, row.missed, row.refused])
    }
    func send(_ stream: StreamReading) -> String {
        let row = SendStats(stream)
        return figures([row.packets, row.bitRate, row.sent, row.skipped, row.errors])
    }
    let faulty = Situation.faulty
    expectEqual(receive(faulty[0]), "1,000 6.8 3 0 0 0", "an old loss isn't bad")
    expectEqual(receive(faulty[1]), "!0 - 0 0 0 0", "no packets")
    expectEqual(receive(faulty[2]), "0 - 0 0 0 !84,120 (+1,000)", "wrong format")
    expectEqual(receive(Situation.waiting[0]), "- - - - - -", "waiting for an app")
    expectEqual(send(faulty[3]), "1,000 2.3 11,880,214 0 0", "send stream")
    expectEqual(send(faulty[4]), "!0 0.0 9,780,096 0 0", "send stream that could not start")

    let bad = reading("A", first: 1, count: 1,
                      total: .receive(.init(packetsReceived: 5000, packetsLost: 7, outOfOrderPackets: 2, lateDrops: 3,
                                            earlyDrops: 4, foreignDrops: 9, missedPlayout: 5, smallestMarginMs: -0.04)),
                      new: .receive(.init(packetsReceived: 998, packetsLost: 2, outOfOrderPackets: 2, lateDrops: 3,
                                          earlyDrops: 1, foreignDrops: 9, missedPlayout: 1)))
    expectEqual(receive(bad), "998 !0.0 !7 (+2) !3 (+3) !5 (+1) 0", "what goes wrong now")
    expectEqual(figures(ReceiveStats(bad).details.map(\.figure)), "0.0 !4 (+1) 2 9 0", "details")
    let failing = reading("A", .send, first: 1, count: 1, total: .send(.init(packetsSent: 10, sendErrors: 6,
        packetsSkipped: 4)),
                          new: .send(.init(packetsSent: 0, sendErrors: 5, packetsSkipped: 1)))
    expectEqual(send(failing), "0 0.0 10 !4 (+1) !6 (+5)", "sends that fail")

    expectEqual(text(clockFacts(driverData([]))),
                "State: Locked; Clock ID: 00-1D-C1-FF-FE-D1-7B-F3; PTP domain: 0; Path delay: 84.2 \u{b5}s", "clock facts")
    var confirmed = ptp()
    confirmed.timeConfirmed = true
    confirmed.largestPossibleErrorNs = 101_300
    expectEqual(text(clockFacts(driverData([], ptp: confirmed))),
                "State: Locked; Clock ID: 00-1D-C1-FF-FE-D1-7B-F3; PTP domain: 0; Path delay: 84.2 \u{b5}s; "
                    + "Largest possible error: 101.3 \u{b5}s", "clock facts with the largest possible error")
    expectEqual(text(clockFacts(driverData([], ptp: unconfirmedClock))),
                "State: Unlocked; Clock ID: 00-1D-C1-FF-FE-D1-7B-F3; PTP domain: 0; Path delay: 84.2 \u{b5}s",
                "clock facts while the time isn't confirmed")

    var history = FaultHistory()
    history.add(driverData(faulty), at: situationTime)
    let report = statsReport(driverData(faulty), history: history, appVersion: "0.1.0 build 25", now: situationTime)
    for line in ["Driver\t0.1.0 build 25 (abc1234)", "Comms Program\t0\t\t0\t0\t0\t84,120 (+1,000)\t0.0\t0\t0\t0\t0",
                 "Reaper stems\t0\t0.0\t9,780,096\t0\t0", "\tFOH Mix\tNo packets for 12 s"] {
        expectTrue(report.components(separatedBy: "\n").contains(line), "report has \"\(line)\":\n\(report)")
    }
}

private func testProblems() {
    func problem(_ connection: DriverConnection) -> String {
        guard let problem = DriverProblem(connection, appVersion: "1.0") else { return "nil" }
        return ([problem.title] + problem.facts.map { "\($0.label) \($0.value)" } + (problem.action == nil ? [] : ["restart"]))
            .joined(separator: " | ")
    }
    expectEqual(problem(.notReadYet), "nil", "not read yet")
    expectEqual(problem(.connected(driverData([]))), "nil", "connected")
    expectEqual(problem(.noDriver(isInstalled: true)), "Driver not loaded | restart", "not loaded")
    expectEqual(problem(.noDriver(isInstalled: false)), "Driver not installed", "not installed")
    expectEqual(problem(.tooOld(version: "0.1.0 build 24")), "Driver too old | Version 0.1.0 build 24", "old driver")
    expectEqual(problem(.tooOld(version: nil)), "Driver too old", "old driver without a version")
    expectEqual(problem(.otherProtocol(major: 2, minor: 0, version: "3.0")),
                "AES67 Manager too old | Version 1.0 | Driver 3.0", "old app")
    expectEqual(problem(.otherProtocol(major: 0, minor: 0, version: "0.1")), "Driver too old | Version 0.1",
        "older protocol")
    expectEqual(problem(.noValidAnswer(version: "2.0")), "No answer from the driver | Version 2.0", "no answer")
}

/// The driver's own messages, as the window shows them
private func testSampleFiles(_ folder: String) throws {
    func read(_ name: String) throws -> String { try String(contentsOfFile: "\(folder)/\(name).json", encoding: .utf8) }
    let list = try DriverMessage.decode(DriverMessage.StreamList.self, from: read("aesl"))
    let status = try DriverMessage.decode(DriverMessage.Status.self, from: read("aess"))
    let streams = streamReadings(list: list, status: status, earlier: nil)
    let groups = StreamGroups(streams)
    func rows(_ streams: [StreamReading]) -> String {
        streams.map { "\($0.name): \($0.fault?.text ?? $0.rowText)" }.joined(separator: "; ")
    }
    expectEqual(rows(groups.receive), "B\u{fc}hne \"Links\" \\ 1: Inputs 1-2; Talkback: Input 3", "sample, receive")
    expectEqual(rows(groups.send), "Mac to desk: Could not start", "sample, send")
    expectEqual(rows(groups.other), "Edited by hand: Could not start", "sample, without a direction")
    expectEqual(text(groups.other[0].faultFacts(among: streams)), "Reason: Can't read the entry", "sample, reason")
    expectEqual(text(groups.send[0].networkFacts), "Address: 239.69.1.2:5004; Format: L24, 48 kHz, 0.125 ms",
        "sample, facts")
    expectTrue(ClockState(status) == .locked, "sample, clock")

    let withoutClock = try DriverMessage.decode(DriverMessage.Status.self, from: read("aess-no-master"))
    let data = DriverData(version: nil, info: .init(protocolMajor: 1, protocolMinor: 1, commands: [], loadID: ""),
                          status: withoutClock, streams: [])
    let fault = NetworkFault(data)
    expectTrue(fault?.text == "No clock on domain 0." && fault?.detail == "Domain 1 has one.", "sample without a clock")
}
