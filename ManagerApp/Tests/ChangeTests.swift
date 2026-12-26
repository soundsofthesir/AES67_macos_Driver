// How the app has the driver change its streams (#27, #38), run by main.swift.
// The driver's own tests hold it to the same files in Tests/ControlMessages.

import Foundation

private let key = String(repeating: "0123456789abcdef", count: 4)
let addedID = UUID(uuidString: "11111111-2222-3333-4444-555555555555")!
let removedID = UUID(uuidString: "BBBBBBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF")!

/// For what comes from another queue, however busy the Mac is
func waitUntil(_ name: String, _ condition: () -> Bool) {
    let deadline = Date().addingTimeInterval(10)
    while !condition() && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.002)) }
    expectTrue(condition(), name)
}

/// Stands in for the driver. It is used on the changer's queue, and read here
/// while nothing is sent.
final class FakeTarget: ChangeTarget {
    var keys: [String?] = [key]
    var answers: [RequestAnswer] = []
    /// The result of each request in turn, without its ID. None gives no answer.
    var results: [String?] = []
    var interfaces = ["en5"]
    var requests: [[String]] = []
    var keyReads = 0
    var resultReads = 0
    /// Runs on the main thread when the driver takes a request, with its number
    var onTaken: (Int) -> Void = { _ in }
    private var texts: [String] = []

    func readKey() -> String? {
        keyReads += 1
        return keys.count > 1 ? keys.removeFirst() : keys[0]
    }

    func write(_ request: String) -> RequestAnswer {
        requests.append(request.split(separator: "\n", maxSplits: 2).map(String.init))
        let answer = answers.isEmpty ? .taken : answers.removeFirst()
        guard answer == .taken else { return answer }
        let count = requests.count
        DispatchQueue.main.sync { onTaken(count) }
        if !results.isEmpty, let result = results.removeFirst() {
            texts.append("{\"id\": \"\(requests[count - 1][1])\", \(result)}")
        }
        return .taken
    }

    func readResults() -> String? {
        resultReads += 1
        return "{\"results\": [" + texts.joined(separator: ", ") + "]}"
    }

    func localInterfaces() -> [String] { interfaces }
}

let appliedResult = "\"applied\": true, \"saved\": true, \"added\": [{\"streamID\": \"\(addedID.uuidString.lowercased())\"}]"
let goneResult = "\"applied\": true, \"saved\": true"
func refusedResult(_ reason: String) -> String { "\"applied\": false, \"code\": \"x\", \"reason\": \"\(reason)\"" }

func testChanges(messagesFolder: String) {
    do {
        try testRequestTexts(messagesFolder)
        try testKeyFile()
    } catch {
        expectTrue(false, "changes: \(error)")
    }
    testChanger()
    testFreeInputs()
    testInterfaceChoice()
    testPreview()
    testAddresses()
    testAdding()
    testRemoving()
    testNoAnswer()
    testNotSent()
    testStillAnnounced()
    testCorrection()
    testCorrectionWithoutChange()
    testSending(messagesFolder: messagesFolder)
}

// MARK: - Texts

private func testRequestTexts(_ folder: String) throws {
    func sample(_ name: String) throws -> String {
        try String(contentsOfFile: "\(folder)/\(name).json", encoding: .utf8)
    }
    let sdp = ["v=0", "o=- 1 1 IN IP4 192.168.1.20", "s=B\u{fc}hne \"Links\"", "c=IN IP4 239.69.1.1/32", "t=0 0",
               "m=audio 5004 RTP/AVP 97", "a=rtpmap:97 L24/48000/2", "a=ptime:1", "a=recvonly"]
        .map { $0 + "\r\n" }.joined()
    expectEqual(StreamChange.receive(sdp: sdp, interface: "en0", firstInput: nil).json(revision: 7) + "\n",
                try sample("aesq-add-receive"), "request to receive")
    expectEqual(StreamChange.replace(addedID, sdp: sdp, channels: 2).json(revision: 7) + "\n",
                try sample("aesq-add-replace"), "request to replace a stream")
    expectEqual(StreamChange.remove([addedID, removedID]).json(revision: 8) + "\n", try sample("aesq-remove"),
                "request to remove")
    let entry = DriverMessage.Entry(name: "239.69.20.1", address: "239.69.20.1", port: 5004, sampleRate: 48000,
                                    channels: 8)
    expectEqual(StreamChange.receive(sdp: sdpText(for: entry) ?? "", interface: "en0", firstInput: 11)
        .json(revision: 7) + "\n", try sample("aesq-add-address"), "request to receive from an address")
    expectEqual(driverRequest(key: "k", id: "i", json: "{}"), "k\ni\n{}", "key, ID and JSON")

    let results = try DriverMessage.decode(DriverMessage.Results.self, from: try sample("aesq-results")).results
    expectEqual(results.map { "\($0.id) \($0.applied) \($0.saved.map(String.init) ?? "-") \($0.added?.count ?? 0)" }
        .joined(separator: ", "),
                "reloaded true - 0, added true true 1, added-in-parts true true 2, not-saved true false 1, "
                    + "removed true true 0, refused false - 0, no-code false - 0", "results")
    expectTrue(results[1].added == [.init(streamID: addedID)], "the new stream's ID")
    expectEqual(results[3].saveProblem ?? "nil", "Failed to replace streams.json: No space left on device", "not saved")
    expectEqual(results[5].reason ?? "nil", "The streams have changed meanwhile. Look at them again first", "refused")
}

private func testKeyFile() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let file = folder.appendingPathComponent("key").path
    let link = folder.appendingPathComponent("link").path
    try key.write(toFile: file, atomically: true, encoding: .utf8)
    try FileManager.default.createSymbolicLink(atPath: link, withDestinationPath: file)
    expectTrue(readKeyFile(file) == key, "the key")
    expectTrue(readKeyFile(link) == nil, "not through a link")
    let pipe = folder.appendingPathComponent("pipe")
    expectTrue(mkfifo(pipe.path, 0o600) == 0 && readKeyFile(pipe.path) == nil && readSDPFile(pipe) == nil,
               "nobody waits for a pipe")
    expectTrue(readSDPFile(URL(fileURLWithPath: "/dev/zero")) == nil, "nor reads a device")
    expectTrue(readKeyFile(folder.path) == nil && readKeyFile(folder.path + "/none") == nil, "no key file")
    try (key + "\n").write(toFile: file, atomically: true, encoding: .utf8)
    expectTrue(readKeyFile(file) == nil, "a file of another length")
    expectTrue(isDriverKey(key) && !isDriverKey(key.uppercased()) && !isDriverKey(String(key.dropLast())), "form of a key")
}

// MARK: - Asking the driver

private func outcome(_ target: FakeTarget) -> ChangeOutcome? {
    var outcome: ChangeOutcome?
    DriverChanger(target: target, pause: 0.0001).send(revision: 7, { interfaces in
        interfaces.first.map { .receive(sdp: "v=0", interface: $0, firstInput: nil) }
    }, done: { outcome = $0 })
    waitUntil("an outcome") { outcome != nil }
    return outcome
}

private func testChanger() {
    func target(_ results: [String?], _ change: (FakeTarget) -> Void = { _ in }) -> FakeTarget {
        let target = FakeTarget()
        target.results = results
        change(target)
        return target
    }
    let good = target([appliedResult])
    expectTrue(outcome(good) == .applied(added: [addedID], saveProblem: nil), "applied")
    expectTrue(good.requests.count == 1 && good.requests[0][0] == key && good.keyReads == 1, "one request with the key")
    expectTrue(outcome(good) != nil && good.keyReads == 2 && good.requests[0][1] != good.requests[1][1],
               "the key is read again and the ID is a new one for each change")

    expectTrue(outcome(target(["\"applied\": true, \"saved\": false, \"saveProblem\": \"Disk\\nfull\""]))
        == .applied(added: [], saveProblem: "Disk full"), "not saved")
    expectTrue(outcome(target([refusedResult("No input is free")])) == .refused("No input is free"), "refused")
    expectTrue(outcome(target(["\"applied\": false"])) == .refused("The driver gave no reason"), "refused without a reason")

    let silent = target([nil])
    let sent = StreamChange.receive(sdp: "v=0", interface: "en5", firstInput: nil)
    expectTrue(outcome(silent) == .noAnswer(sent), "no answer")
    expectTrue(silent.requests.count == 1 && silent.resultReads == 100, "a change without an answer isn't sent again")

    let restarted = target([appliedResult]) { $0.answers = [.wrongKey, .taken]; $0.keys = [String(key.reversed()), key] }
    expectTrue(outcome(restarted) == .applied(added: [addedID], saveProblem: nil), "the driver has a new key")
    expectTrue(restarted.requests.map { $0[0] } == [String(key.reversed()), key]
                   && restarted.requests[0][1] == restarted.requests[1][1], "the same request with the new key")
    let wrong = target([]) { $0.answers = [.wrongKey, .wrongKey, .taken] }
    expectTrue(outcome(wrong) == .refused("Only administrators can change streams") && wrong.requests.count == 2,
               "a key that the driver doesn't take")
    for noKey in [nil, "", "root:*:0:0"] {
        let locked = target([appliedResult]) { $0.keys = [noKey] }
        expectTrue(outcome(locked) == .refused("Only administrators can change streams") && locked.requests.isEmpty,
                   "nothing is sent without a key")
    }
    expectTrue(outcome(target([]) { $0.answers = [.failed] }) == .noAnswer(sent), "Core Audio failed")
    let unreadable = target([]) { $0.answers = [.unreadable] }
    expectTrue(outcome(unreadable) == .unreadable(sent) && unreadable.requests.count == 1,
               "a request that the driver can't read")
    expectTrue(outcome(target([]) { $0.interfaces = [] }) == .refused("No network"), "no interface")
}

// MARK: - Choices

private func testFreeInputs() {
    let streams = Situation.running  // inputs 1-8 and 9-10, outputs 1-10
    expectTrue(firstFreeChannel(8, .receive, among: streams) == 11 && firstFreeChannel(118, .receive, among: streams) == 11, "after the others")
    expectTrue(firstFreeChannel(119, .receive, among: streams) == nil && firstFreeChannel(1, .receive, among: Situation.many) == nil, "too few")
    expectTrue(firstFreeChannel(128, .receive, among: []) == 1, "all of them")
    let gap = [reading("A", first: 1, count: 2), reading("B", first: 5, count: 2)]
    expectTrue(firstFreeChannel(2, .receive, among: gap) == 3 && firstFreeChannel(3, .receive, among: gap) == 7, "in a gap that is large enough")
}

private func testInterfaceChoice() {
    var data = driverData(Situation.runningNow, protocolMinor: 2)
    expectEqual(chosenInterface(data, local: ["en5"]) ?? "nil", "en0", "the one of the streams")
    data.ptpInterface = "en7"
    expectEqual(chosenInterface(data, local: ["en5"]) ?? "nil", "en7", "the one of PTP first")
    let none = driverData([], protocolMinor: 2)
    expectEqual(chosenInterface(none, local: ["bridge0", "en5"]) ?? "nil", "en5", "one of this Mac's")
    expectTrue(chosenInterface(none, local: []) == nil, "none")
    let waiting = driverData([reading("A", first: 1, count: 1, interface: "en5")], protocolMinor: 2)
    expectEqual(chosenInterface(waiting, local: ["en0", "en5"]) ?? "nil", "en5", "of a stream that no app uses yet")
    expectEqual(chosenInterface(waiting, local: ["en0"]) ?? "nil", "en0", "not one that has gone")
    let address = driverData([reading("A", first: 1, count: 1, interface: "192.168.1.20")])
    expectEqual(chosenInterface(address, local: ["en5"]) ?? "nil", "en5", "never an address")
}

private func testPreview() {
    func text(_ sdp: String) -> String { SDPPreview(sdp)?.text ?? "nil" }
    let intercom = "v=0\no=- 18446744073709551999 18446744073709551999 IN IP4 10.46.70.60\ns=Intercom 1-8\n"
        + "c=IN IP4 239.69.20.1/32\nt=0 0\nm=audio 5004 RTP/AVP 98\na=rtpmap:98 L24/48000/8\na=ptime:1"
    expectEqual(text(intercom), "Intercom 1-8, 8 ch", "a session ID above 64 bits")
    expectEqual(text(intercom.replacingOccurrences(of: "\n", with: "\r\n")), "Intercom 1-8, 8 ch", "line ends of an SDP")
    expectEqual(text(intercom.replacingOccurrences(of: "48000/8", with: "48000")), "Intercom 1-8, 1 ch", "one channel")
    expectEqual(text("m=audio 5004 RTP/AVP 98\nm=audio 5006 RTP/AVP 98\na=rtpmap:98 L24/48000/8"), "", "the first audio")
    expectEqual(text(intercom.replacingOccurrences(of: "m=audio", with: "m=video")), "nil", "no audio")
    expectEqual(text(""), "nil", "nothing")
    expectEqual(text(intercom + "\u{0}"), "nil", "not a text")
    expectEqual(text(intercom + String(repeating: "\n", count: longestSDP)), "nil", "too long")

    expectEqual(text("s=A\u{202E}B\nm=audio 1 RTP/AVP 98"), "AB", "a name can't turn the text around it")
    let marks = ["\u{202A}", "\u{202E}", "\u{2066}", "\u{2069}"]
    expectEqual(singleLine("A" + marks.joined(separator: "\u{2028}") + "B"), "A B", "the first and last marks of each kind")
    expectEqual(singleLine("\u{5D0}\u{200F} B"), "\u{5D0}\u{200F} B", "other text stays")

    let file = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).sdp")
    defer { try? FileManager.default.removeItem(at: file) }
    func read(_ data: Data) -> String? {
        expectTrue((try? data.write(to: file)) != nil, "file written")
        return readSDPFile(file)
    }
    expectTrue(read(Data(intercom.utf8)) == intercom, "a file")
    expectTrue(read(Data(count: longestSDP + 1)) == nil, "a file that is too long")
    expectTrue(read(Data([0xff, 0xfe, 0x00])) == nil, "a file that isn't text")
    try? FileManager.default.removeItem(at: file)
    expectTrue(readSDPFile(file) == nil, "no file")
}

private func testAddresses() {
    expectTrue(StreamAddress(" 239.69.20.1 ") == StreamAddress(address: "239.69.20.1", port: 5004), "usual port")
    expectTrue(StreamAddress("239.69.20.1:5010")?.port == 5010, "another port")
    for wrong in ["", "239.69.20", "239.69.20.256", "239.69.20.1:", "239.69.20.1:0", "239.69.20.1:65536", "0.0.0.0",
                  "239.69.20.1:1:2", "name", "::1"] {
        expectTrue(StreamAddress(wrong) == nil, "not an address: \(wrong)")
    }
    let unicast = DriverMessage.Entry(name: "A\nB", address: "10.0.0.5", sourceAddress: "10.0.0.6", channels: 2)
    let sdp = sdpText(for: unicast) ?? ""
    expectTrue(sdp.contains("c=IN IP4 10.0.0.5\r\n") && sdp.contains("s=A B\r\n"), "no TTL, and a name in one line")
    expectTrue(sdp.contains("a=source-filter: incl IN IP4 10.0.0.5 10.0.0.6\r\n"), "only its sender")
    expectTrue(sdpText(for: .init(sampleRate: 1e300, channels: 2)) == nil, "an entry without what it needs")
}

// MARK: - Steps in the window

/// The window with a driver that has these streams, and its search
final class TestWindow {
    let target = FakeTarget()
    let model = ManagerModel(monitor: nil, settings: AppSettings(defaults: nil), interfaceNames: { [:] },
                             appNames: { _ in AppsInUse() }, appVersion: "1.0")
    let changes: StreamChanges
    var searched: [String] = []
    private var line: (Data) -> Void = { _ in }

    init(_ streams: [StreamReading], commands: [String] = ["add", "remove", "remap"],
         settings: AppSettings = AppSettings(defaults: nil), sound: SoundOutput? = nil, old: [OldStream] = []) {
        var started: (String, @escaping (Data) -> Void) -> Void = { _, _ in }
        changes = StreamChanges(model: model, changer: DriverChanger(target: target, pause: 0.0001),
                                search: NetworkSearch(start: { interface, line, _ in
                                    started(interface, line)
                                    return {}
                                }), settings: settings,
                                macSound: sound.map { MacSound(output: $0, settings: settings, settleTime: 0) },
                                macName: { "Studio Mac" }, oldStreams: { old }, localAddresses: { [("en5", "192.168.1.20")] })
        started = { [unowned self] in
            searched.append($0)
            line = $1
        }
        take(streams, commands: commands)
        model.setVisible(UUID(), true)
        RunLoop.main.run(until: Date().addingTimeInterval(0.01))
    }

    func take(_ streams: [StreamReading], commands: [String] = ["add", "remove", "remap"]) {
        model.take(.connected(driverData(streams, protocolMinor: 2, commands: commands)), at: situationTime)
    }

    func find(_ name: String, address: String, channels: Int = 2, rate: Int = 48000,
              origin: String = "10.0.0.9", problem: String? = nil) {
        let problem = problem.map { ", \"problem\": \"\($0)\"" } ?? ""
        line(Data("""
        {"stream": {"name": "\(name)", "address": "\(address)", "port": 5004, "channels": \(channels), \
        "sampleRate": \(rate), "sender": "\(origin)", "sdp": "v=0\\r\\no=- 1 1 IN IP4 \(origin)\\r\\ns=\(name)"\(problem)}}
        """.utf8))
    }

    func waitForDriver() { waitUntil("the driver answers") { !changes.isChanging } }
}

private func testAdding() {
    let window = TestWindow(Situation.runningNow)
    let (changes, model) = (window.changes, window.model)
    expectTrue(window.searched.isEmpty, "no search while a stream plays")
    changes.show(.network)
    expectTrue(changes.focus == .heading && model.shownPane == .network, "the list opens")
    waitUntil("a search") { window.searched == ["en0"] }
    window.find("A", address: "239.1.1.1")
    window.find("B", address: "239.1.1.2", rate: 96000)
    window.find("C", address: "239.1.1.3")
    window.find("Own", address: "239.69.1.2")
    expectEqual(changes.foundStreams.map(\.name).joined(separator: " "), "A B C", "not what this Mac sends")
    let found = changes.foundStreams
    expectTrue(changes.state(of: found[1]) == .unusable("96 kHz, this Mac runs at 48 kHz"), "another rate")

    let new = listed(reading("A", first: 11, count: 2, address: "239.1.1.1"), addedID)
    window.target.results = [refusedResult("Busy"), appliedResult]
    changes.add(found[0])
    expectTrue(changes.isChanging, "changing")
    window.waitForDriver()
    expectTrue(changes.reason(at: .found(found[0].id)) == "Busy" && changes.reason(at: .other) == nil, "why not")

    window.target.onTaken = { _ in window.take(Situation.runningNow + [new]) }
    changes.add(found[0])
    changes.add(found[2])
    window.waitForDriver()
    expectTrue(window.target.requests.count == 2 && changes.refusal == nil, "one change at a time")
    expectTrue(changes.state(of: found[0]) == .received(DeviceChannels(first: 11, count: 2)), "its inputs")
    expectTrue(changes.focus == .add(found[2].id) && model.shownPane == .network, "on to the next one")
    window.take(Situation.many)
    expectTrue(changes.state(of: found[2]) == .unusable("Not enough free inputs"), "no free input")

    window.take(Situation.runningNow)
    window.target.results = ["\"applied\": true, \"saved\": false, \"saveProblem\": \"Full\", \"added\": "
                                + "[{\"streamID\": \"\(addedID.uuidString)\"}]"]
    changes.show(.other)
    changes.add(StreamAddress(address: "239.1.1.1", port: 5004), channels: 2)
    window.waitForDriver()
    expectTrue(model.selectedStream?.id == new.id && model.shownPane == .stream && changes.focus == .heading,
               "the new stream shows")
    expectTrue(changes.saveProblem == "Full", "not saved")

    let old = TestWindow(Situation.runningNow, commands: ["reload"])
    old.changes.show(.network)
    old.changes.add(found[0])
    expectTrue(!old.model.canChange && !old.changes.isChanging && old.target.requests.isEmpty, "a driver without changes")
}

private func testRemoving() {
    let stream = listed(Situation.stageBox, removedID)
    let window = TestWindow([stream, Situation.playback])
    let changes = window.changes
    changes.ask(aboutRemoving: stream)
    expectTrue(changes.askedStream == stream.id && changes.focus == .keep && window.target.requests.isEmpty, "asks")
    changes.keep()
    expectTrue(changes.askedStream == nil && changes.focus == .remove, "keeps")

    window.target.results = [goneResult]
    window.target.onTaken = { _ in window.take([]) }
    changes.ask(aboutRemoving: stream)
    changes.remove(stream)
    window.waitForDriver()
    expectTrue(window.target.requests.first?[2].contains("[\"\(removedID.uuidString.lowercased())\"]") == true, "its ID")
    expectTrue(changes.askedStream == nil && window.model.shownPane == .network && changes.focus == .heading,
               "the last one goes: streams to add")
    changes.remove(Situation.stageBox)
    expectTrue(!changes.isChanging, "an entry without an ID of its own")

    changes.ask(aboutRemoving: stream)
    window.model.tab = .channels
    waitUntil("another tab ends the question") { changes.askedStream == nil }
}

/// The driver says nothing: the list tells
private func testNoAnswer() {
    let stream = listed(Situation.stageBox, removedID)
    let place = ChangePlace.stream(stream.id)
    let window = TestWindow([stream, Situation.playback])
    let changes = window.changes
    window.model.select(stream.id)
    window.target.results = [nil, nil, nil, nil]
    changes.ask(aboutRemoving: stream)
    changes.remove(stream)
    window.waitForDriver()
    expectEqual(changes.reason(at: place) ?? "nil", "No answer from the driver. The stream is still there", "not removed")
    expectTrue(window.target.requests.count == 1 && changes.askedStream == stream.id, "nothing is sent twice")
    window.take([Situation.playback])
    waitUntil("the driver was only late") { changes.refusal == nil }

    window.take([stream, Situation.playback])
    window.target.onTaken = { _ in window.take([Situation.playback]) }
    changes.ask(aboutRemoving: stream)
    changes.remove(stream)
    window.waitForDriver()
    expectTrue(changes.refusal == nil && changes.askedStream == nil && changes.focus == .heading, "it is removed")

    let address = StreamAddress(address: "239.1.1.1", port: 5004)
    window.target.onTaken = { _ in }
    changes.show(.other)
    changes.add(address, channels: 2)
    window.waitForDriver()
    expectEqual(changes.reason(at: .other) ?? "nil", "No answer from the driver. The stream wasn't added", "not added")
    var otherPort = reading("Port", first: 11, count: 2).entry
    (otherPort.address, otherPort.port) = ("239.1.1.1", 5006)
    let others = [with(otherPort, Situation.stageBox),
                  listed(reading("Sent", .send, first: 11, count: 2, address: "239.1.1.1"))]
    window.take([Situation.playback] + others)
    RunLoop.main.run(until: Date().addingTimeInterval(0.02))
    expectTrue(changes.refusal != nil, "other streams aren't it")
    let new = listed(reading("A", first: 13, count: 2, address: "239.1.1.1"), addedID)
    window.target.onTaken = { _ in window.take([Situation.playback] + others + [new]) }
    changes.add(address, channels: 2)
    window.waitForDriver()
    expectTrue(changes.refusal == nil && window.model.selectedStream?.id == new.id, "it is added, and shows")

    let sdp = (sdpText(for: .init(name: "Z", address: "239.1.1.2", port: 5004, channels: 2)) ?? "")
        .replacingOccurrences(of: "239.1.1.2", with: "239.001.01.2")
    let zeros = listed(reading("Z", first: 15, count: 2, address: "239.1.1.2"), removedID)
    window.target.onTaken = { _ in window.take([Situation.playback, new, zeros]) }
    window.target.results = [nil]
    changes.add(sdp: sdp)
    window.waitForDriver()
    expectTrue(changes.refusal == nil && window.model.selectedStream?.id == zeros.id, "an address with zeros in front")

    let lost = TestWindow([stream])
    lost.target.results = [nil]
    lost.target.onTaken = { _ in lost.model.take(.noValidAnswer(version: nil), at: situationTime) }
    lost.changes.remove(stream)
    lost.waitForDriver()
    expectEqual(lost.changes.reason(at: place) ?? "nil", "No answer from the driver", "without a list nobody knows")
    lost.take([stream])
    waitUntil("the list is back") {
        lost.changes.reason(at: place) == "No answer from the driver. The stream is still there"
    }
    lost.model.take(.noValidAnswer(version: nil), at: situationTime)
    waitUntil("the list goes away again") { lost.changes.reason(at: place) == "No answer from the driver" }

    // Core Audio says that too when it ends during the call
    let cut = TestWindow([stream])
    cut.target.answers = [.unreadable, .unreadable]
    cut.changes.remove(stream)
    cut.waitForDriver()
    expectEqual(cut.changes.reason(at: place) ?? "nil", "The driver can't read the request", "it is still there")
    cut.take([])
    waitUntil("it was only late") { cut.changes.refusal == nil }
}

/// Every step that can't be sent says why
private func testNotSent() {
    let stream = listed(Situation.stageBox, removedID)
    let window = TestWindow([stream])
    let changes = window.changes
    func reasons() -> [String?] {
        changes.remove(stream)
        let first = changes.reason(at: .stream(stream.id))
        changes.add(StreamAddress(address: "239.1.1.1", port: 5004), channels: 2)
        return [first, changes.reason(at: .other)]
    }
    window.model.take(.noDriver(isInstalled: true), at: situationTime)
    expectTrue(reasons() == ["No answer from the driver", "No answer from the driver"], "no driver")
    window.take([stream], commands: ["reload"])
    expectTrue(reasons() == ["Driver too old", "Driver too old"], "a driver without changes")
    var data = driverData([stream], protocolMinor: 2, commands: ["add", "remove"])
    data.hasKey = false
    window.model.take(.connected(data), at: situationTime)
    let administrators = "Only administrators can change streams"
    expectTrue(reasons() == [administrators, administrators], "no key")
    expectTrue(!changes.isChanging && window.target.requests.isEmpty, "nothing is sent")
}

/// "Use 2 ch": the button's own conditions, then the change
private func testCorrection() {
    let wrong = listed(Situation.faultyNow[2], removedID)  // 1 channel, on input 11, from 10.46.70.35
    let window = correcting(wrong)
    let changes = window.changes
    expectTrue(changes.correction(of: wrong) == nil, "not announced")
    window.find("Comms", address: "239.69.13.1", channels: 2)
    expectTrue(changes.correction(of: wrong) == nil, "another device's stream")
    window.find("Comms", address: "239.69.13.1", channels: 1, origin: "10.46.70.35")
    expectTrue(changes.correction(of: wrong) == nil, "announced with the same number of channels")
    window.find("Comms", address: "239.69.13.1", channels: 2, origin: "10.46.70.35", problem: "L20")
    expectTrue(changes.correction(of: wrong) == nil, "one that the driver can't receive")
    window.find("Comms", address: "239.69.13.1", channels: 2, rate: 96000, origin: "10.46.70.35")
    expectTrue(changes.correction(of: wrong) == nil, "one with another rate than the device's")
    window.find("Comms", address: "239.69.13.1", channels: 2, origin: "10.46.70.35")
    guard let found = changes.correction(of: wrong) else {
        expectTrue(false, "a correction")
        return
    }
    expectTrue(found.channels == 2 && found.sender == "10.46.70.35", "its own sender's")
    for other in [StreamActivity.playing, .noPackets] {
        let stream = StreamReading(id: wrong.id, entry: wrong.entry, isReadable: true, status: wrong.status,
                                   activity: other, change: wrong.change)
        expectTrue(changes.correction(of: stream) == nil, "only for a wrong format")
    }
    expectTrue(changes.correction(of: Situation.faultyNow[2]) == nil, "not for an entry without an ID")
    window.take([wrong], commands: ["reload"])
    expectTrue(changes.correction(of: wrong) == nil, "a driver without changes")
    window.take([wrong, Situation.stageBox])

    // Its next inputs are taken, so the driver gives it others
    let new = listed(reading("Comms", first: 13, count: 2, address: "239.69.13.1"), removedID)
    window.target.results = ["\"applied\": true, \"saved\": false, \"saveProblem\": \"Full\", \"added\": "
                                + "[{\"streamID\": \"\(removedID.uuidString.lowercased())\"}]"]
    window.target.onTaken = { _ in window.take([new, Situation.stageBox]) }
    changes.use(found, for: wrong)
    changes.use(found, for: wrong)
    window.waitForDriver()
    expectEqual(window.target.requests.map { $0[2] }.joined(separator: "; "), """
    {
    "command": "add",
    "revision": 7,
    "direction": "receive",
    "replacesStreamID": "\(removedID.uuidString.lowercased())",
    "sdp": "v=0\\r\\no=- 1 1 IN IP4 10.46.70.35\\r\\ns=Comms"
    }
    """, "one request")
    expectTrue(window.model.selectedStream?.channels == DeviceChannels(first: 13, count: 2)
                   && window.model.shownPane == .stream && changes.focus == .heading, "the window stays, with its new inputs")
    expectTrue(changes.refusal == nil && changes.saveProblem == "Full" && changes.correction(of: new) == nil, "done")

    let left = correcting(wrong)
    left.target.results = [appliedResult]
    left.target.onTaken = { _ in
        left.model.select(Situation.stageBox.id)
        left.changes.focus = nil
    }
    left.changes.use(found, for: wrong)
    left.waitForDriver()
    expectTrue(left.model.selectedStream?.id == Situation.stageBox.id && left.changes.focus == nil, "the user has left it")

    // Nobody knows which one it is
    let unknown = with(.init(name: "A", direction: .receive, address: "239.69.13.1", port: 5004, channels: 1), wrong)
    let two = correcting(unknown)
    two.find("A", address: "239.69.13.1", channels: 2)
    expectTrue(two.changes.correction(of: unknown)?.channels == 2, "of an unknown sender")
    two.find("B", address: "239.69.13.1", channels: 8, origin: "10.0.0.8")
    expectTrue(two.changes.correction(of: unknown) == nil, "of two that differ")
}

/// "Use 2 ch", when the driver refuses it or says nothing
private func testCorrectionWithoutChange() {
    let wrong = listed(Situation.faultyNow[2], removedID)
    let place = ChangePlace.stream(wrong.id)
    let new = listed(reading("Comms", first: 11, count: 2, address: "239.69.13.1"), removedID)
    let window = correcting(wrong)
    let changes = window.changes
    window.find("Comms", address: "239.69.13.1", channels: 2, origin: "10.46.70.35")
    guard let found = changes.correction(of: wrong) else {
        expectTrue(false, "a correction")
        return
    }
    func use() {
        changes.use(found, for: wrong)
        window.waitForDriver()
    }
    window.target.results = [refusedResult("No room"), nil, nil, nil, nil]
    use()
    expectTrue(changes.reason(at: place) == "No room" && window.model.selectedStream?.id == wrong.id
                   && changes.correction(of: wrong) == found, "why not, and the button stays")
    use()
    expectEqual(changes.reason(at: place) ?? "nil", "No answer from the driver. The stream hasn't changed", "not changed")
    expectTrue(window.target.requests.count == 2, "nothing is sent twice")
    window.take([new])
    waitUntil("the driver was only late") { changes.refusal == nil }

    window.take([wrong])
    window.target.onTaken = { _ in window.take([new]) }
    use()
    expectTrue(changes.refusal == nil && changes.focus == .heading, "it has changed")

    window.take([wrong, Situation.stageBox])
    window.target.onTaken = { _ in window.take([Situation.stageBox]) }
    use()
    expectEqual(changes.reasonOfGoneStream ?? "nil", "No answer from the driver. The stream is no longer there", "gone")

    window.take([wrong])
    window.model.select(wrong.id)
    window.target.onTaken = { _ in window.model.take(.noValidAnswer(version: nil), at: situationTime) }
    use()
    expectEqual(changes.reason(at: place) ?? "nil", "No answer from the driver", "without a list nobody knows")
    window.take([new])
    waitUntil("the list is back, with the change") { changes.refusal == nil }

    let count = window.target.requests.count
    window.model.take(.noDriver(isInstalled: true), at: situationTime)
    use()
    expectTrue(changes.reason(at: place) == "No answer from the driver" && window.target.requests.count == count, "not sent")
}

/// The window on a stream with a wrong format, while it searches
private func correcting(_ stream: StreamReading) -> TestWindow {
    let window = TestWindow([stream, Situation.stageBox])
    window.model.select(stream.id)
    waitUntil("a search for the stream") { window.searched == ["en0"] }
    return window
}

/// `stream` with another entry
private func with(_ entry: DriverMessage.Entry, _ stream: StreamReading) -> StreamReading {
    StreamReading(id: UUID().uuidString, entry: entry, isReadable: true, status: stream.status,
                  activity: stream.activity, change: stream.change)
}

private func testStillAnnounced() {
    func isAnnounced(source: String? = nil, origin: String? = nil) -> Bool {
        let silent = Situation.faultyNow.first { $0.activity == .noPackets }!
        var entry = silent.entry
        (entry.address, entry.port, entry.sourceAddress, entry.originAddress) = ("239.1.1.1", 5004, source, origin)
        let stream = with(entry, silent)
        let window = TestWindow([stream])
        window.model.select(stream.id)
        waitUntil("a search for the stream") { window.searched == ["en0"] }
        window.find("A", address: "239.1.1.1")  // from 10.0.0.9
        return window.changes.announcement(of: stream) != nil
    }
    expectTrue(isAnnounced() && isAnnounced(origin: "0.0.0.0"), "of an unknown sender")
    expectTrue(isAnnounced(source: "10.0.0.9") && isAnnounced(origin: "10.0.0.9"), "of its own sender")
    expectTrue(!isAnnounced(source: "10.0.0.8") && !isAnnounced(origin: "10.0.0.8"), "another device's stream")
}
