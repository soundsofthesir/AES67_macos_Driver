// New send streams, other channels for a stream, and the streams of an earlier
// version (#27, #38). ChangeTests.swift runs them and has the driver's stand-in.

import CoreAudio
import Foundation

func testSending(messagesFolder: String) {
    do {
        try testSendTexts(messagesFolder)
        try testOldFile()
    } catch {
        expectTrue(false, "sending: \(error)")
    }
    testFreeAddress()
    testNames()
    testPlan()
    testMoveStates()
    testStartSending()
    testMacSound()
    testSlowCoreAudio()
    testSoundOfOthers()
    testSoundWords()
    testTypedAddress()
    testNoAnswerToSending()
    testMoving()
    testOldStates()
    testOldOffer()
}

// MARK: - Texts

private func testSendTexts(_ folder: String) throws {
    func sample(_ name: String) throws -> String {
        try String(contentsOfFile: "\(folder)/\(name).json", encoding: .utf8)
    }
    let address = StreamAddress(address: "239.69.20.1", port: 5004)
    let stream = NewSendStream(name: "Studio Mac", channels: 16, address: address, firstOutput: 9)
    expectEqual(StreamChange.send(stream, interface: "en0").json(revision: 7) + "\n", try sample("aesq-add-send-app"),
                "request to send")
    let short = NewSendStream(name: "A", channels: 1, address: address, packetTimeMs: 0.125)
    let text = StreamChange.send(short, interface: "en0").json(revision: 7)
    expectTrue(text.contains("\"ptime\": 0.125") && !text.contains("deviceChannelStart"), "a packet time, no output")
    expectEqual(StreamChange.move(addedID, first: 17).json(revision: 9) + "\n", try sample("aesq-remap"),
                "request to move")

    let results = try DriverMessage.decode(DriverMessage.Results.self, from: try sample("aesq-remap-results")).results
    expectEqual(results.map { "\($0.id) \($0.applied) \($0.saved.map(String.init) ?? "-")" }.joined(separator: ", "),
                "moved true true, moved-not-saved true false, moved-and-started true true, channels-in-use false -, "
                    + "past-the-last false -, not-found false -, not-readable false -", "results of moving")
    expectEqual(results[3].reason ?? "nil", "Inputs 17 to 24 are in use by \"Stage box\"", "why it isn't moved")
}

// MARK: - Choices

private func testFreeAddress() {
    func free(_ count: Int, _ own: String?, _ taken: Set<String> = []) -> String {
        freeSendAddress(count: count, ownAddress: own, taken: taken) ?? "nil"
    }
    expectEqual(free(1, "192.168.1.20"), "239.69.20.1", "the first one, by the Mac's own address")
    expectEqual(free(1, nil), "239.69.0.1", "without an address")
    let taken: Set = ["239.69.20.1", "239.69.20.3"]
    expectEqual(free(1, "192.168.1.20", taken), "239.69.20.2", "between two others")
    expectEqual(free(2, "192.168.1.20", taken), "239.69.20.4", "two in a row")
    let full = Set((1...254).map { "239.69.255.\($0)" })
    expectEqual(free(16, "10.0.0.255", full), "239.69.0.1", "on to the next range")
    let all = Set((0...255).flatMap { third in (1...254).map { "239.69.\(third).\($0)" } })
    expectEqual(free(1, "10.0.0.1", all), "nil", "none is free")
    expectTrue(sendStreamCount(1) == 1 && sendStreamCount(8) == 1 && sendStreamCount(16) == 2, "a stream for each 8")
}

private func testNames() {
    expectEqual(usableStreamName(" Studio\nMac "), "Studio Mac", "one line")
    expectEqual(usableStreamName("A\u{202E}B\u{2066}C"), "ABC", "no marks for the direction of text")
    let long = usableStreamName(String(repeating: "\u{fc}", count: 40))
    expectTrue(long.utf8.count == 56, "room for the channels that the driver adds")
}

private func plan(_ streams: [StreamReading], channels: Int = 2, typed: String? = nil, found: [FoundStream] = [],
                  sound: NewStreamForm.Sound = .mac, latency: Int = 48, isMacSoundHere: Bool = false) -> NewStreamPlan {
    let form = NewStreamForm(name: "A", channels: channels, sound: sound, typedAddress: typed)
    let data = driverData(streams, protocolMinor: 2, commands: ["add"], outputLatencySamples: latency)
    return NewStreamPlan(form, data: data, found: found, ownAddress: "192.168.1.20", isMacSoundHere: isMacSoundHere)
}

private func testPlan() {
    let quiet = "The Mac's speakers go quiet."
    let stops = "Sound stops for a moment."
    let first = plan([])
    expectTrue(first.outputs == DeviceChannels(first: 1, count: 2) && first.usesMacSound && first.canStart, "the first one")
    expectTrue(first.warnings == [quiet], "the Mac's sound goes there")
    expectTrue(plan([], latency: 47).warnings == [stops, quiet], "packets longer than the output latency")
    expectTrue(plan([], sound: .apps).warnings.isEmpty, "only apps that choose the device")
    expectTrue(!plan([], channels: 1).offersMacSound && plan([], channels: 1).warnings.isEmpty, "one channel is only the left side")
    expectTrue(plan([], isMacSoundHere: true).warnings.isEmpty, "the sound goes there already")
    let too = ["The Mac's sound goes to this stream too."]
    expectTrue(plan([], sound: .apps, isMacSoundHere: true).warnings == too, "not only the apps' sound")
    expectTrue(plan([], channels: 1, isMacSoundHere: true).warnings == too, "its left side")
    let left = reading("Left", .send, first: 1, count: 1)
    expectTrue(plan([left], isMacSoundHere: true).warnings == too, "its right side")
    expectTrue(plan(Situation.running, sound: .apps, isMacSoundHere: true).warnings.isEmpty, "later outputs have none of it")

    let next = plan(Situation.running)  // outputs 1-10
    expectTrue(next.outputs?.first == 11 && !next.offersMacSound && !next.usesMacSound && next.warnings.isEmpty,
               "the Mac's sound isn't on later outputs")
    let full = plan([reading("A", .send, first: 1, count: 120)], channels: 16)
    expectTrue(full.outputs == nil && !full.canStart, "too few outputs")

    let other = FoundStream(id: "x", name: "Other", address: "239.69.20.1", port: 5010)
    let own = reading("Received", first: 1, count: 2, address: "239.69.20.2")
    expectEqual(plan([own], found: [other]).address?.address ?? "nil", "239.69.20.3",
                "not another device's address, nor one that is received")
    expectTrue(plan([], typed: "239.1.1.1:5010").address == StreamAddress(address: "239.1.1.1", port: 5010), "typed")
    for wrong in ["", "239.1.1", "192.168.1.5"] {
        expectTrue(plan([], typed: wrong).address == nil && !plan([], typed: wrong).canStart, "can't send to \(wrong)")
    }
    expectTrue(newPacketSamples(sampleRate: 44100) == 48 && newPacketSamples(sampleRate: 96000) == 96, "packets")
}

private func testMoveStates() {
    let streams = Situation.running  // inputs 1-8 and 9-10
    func state(_ first: Int?, of stream: StreamReading = Situation.mix) -> MoveState {
        MoveState(first: first, stream: stream, among: streams)
    }
    expectEqual(state(11).text(.receive), "Inputs 11-12", "free")
    expectTrue(state(11).canMove && !state(11).isProblem, "it can go there")
    expectTrue(state(10).canMove, "over its own old ones")
    expectTrue(state(9) == .unchanged(DeviceChannels(first: 9, count: 2)!) && !state(9).canMove && !state(9).isProblem,
               "where it is")
    expectEqual(state(8).text(.receive), "1-8 used by Stage Box 1-8", "another stream has one")
    expectTrue(state(8).isProblem && !state(8).canMove, "it can't go there")
    expectEqual(state(128).text(.receive), "1 to 127", "past the last")
    expectTrue(state(nil) == .notThere(last: 127) && state(0) == .notThere(last: 127), "no number")
    expectEqual(state(1, of: Situation.playback).text(.send), "Outputs 1-2", "outputs aren't inputs")
}

// MARK: - Steps in the window

/// A value that the test sets while the sound's queue reads it
@propertyWrapper
private final class Locked<Value> {
    private let lock = NSLock()
    private var value: Value
    init(wrappedValue: Value) { value = wrappedValue }
    var wrappedValue: Value {
        get { lock.withLock { value } }
        set { lock.withLock { value = newValue } }
    }
}

private final class FakeSound: SoundOutput {
    @Locked var current: AudioObjectID? = 1
    @Locked var driverDevice: AudioObjectID? = 9
    @Locked var devices: [AudioObjectID: String] = [1: "Speakers", 2: "Headphones", 9: "AES67"]
    @Locked var takes = true
    /// Tells the app of a change that somebody else made
    @Locked var changed: () -> Void = {}
    /// What Core Audio waits for before it takes the listener
    var hang: DispatchSemaphore?
    @Locked private(set) var isListening = false
    func listen(on queue: DispatchQueue, _ changed: @escaping () -> Void) {
        // Not for ever, so that a wait on the main thread fails the test
        _ = hang?.wait(timeout: .now() + 5)
        self.changed = { queue.sync(execute: changed) }
        isListening = true
    }
    func name(of device: AudioObjectID) -> String? { devices[device].map { "Mac " + $0 } }
    func uid(of device: AudioObjectID) -> String? { devices[device] }
    func device(withUID uid: String) -> AudioObjectID? { devices.first { $0.value == uid }?.key }
    var onUse: () -> Void = {}
    /// Whether `current` stays as it was at first
    var takesLater = false
    func use(_ device: AudioObjectID) -> Bool {
        onUse()
        if takes && !takesLater { current = device }
        return takes
    }
}

/// Settings that leave no file. Any thread can use them, as the real ones.
private final class MemoryDefaults: UserDefaults {
    private let lock = NSLock()
    private var values: [String: Any] = [:]
    override func object(forKey name: String) -> Any? { lock.withLock { values[name] } }
    override func string(forKey name: String) -> String? { object(forKey: name) as? String }
    override func bool(forKey name: String) -> Bool { object(forKey: name) as? Bool ?? false }
    override func set(_ value: Any?, forKey name: String) { lock.withLock { values[name] = value } }
    override func set(_ value: Bool, forKey name: String) { set(value as Any?, forKey: name) }
}

private func withSettings(_ test: (AppSettings) -> Void) { test(AppSettings(defaults: MemoryDefaults())) }

private func testStartSending() {
    let sound = FakeSound()
    let window = TestWindow([Situation.stageBox], sound: sound)
    let changes = window.changes
    changes.show(.newStream)
    expectTrue(changes.form.name == "Studio Mac" && changes.form.channels == 2 && changes.focus == .heading, "the form")
    waitUntil("a search for the addresses in use") { window.searched == ["en5"] }
    window.find("Other", address: "239.69.20.1")
    expectEqual(changes.newStreamPlan.address?.address ?? "nil", "239.69.20.2", "not another device's")
    changes.typeAddress()
    expectTrue(changes.form.typedAddress == "239.69.20.2" && changes.focus == .address, "the address to change")

    window.target.results = [refusedResult("Busy"), appliedResult]
    changes.startSending()
    window.waitForDriver()
    RunLoop.main.run(until: Date().addingTimeInterval(0.02))
    expectTrue(changes.reason(at: .newStream) == "Busy" && window.model.shownPane == .newStream, "why not")
    expectTrue(sound.current == 1, "a refusal leaves the Mac's sound alone")

    let new = listed(reading("Studio Mac", .send, first: 1, count: 2, address: "239.69.20.2"), addedID)
    window.target.onTaken = { _ in window.take([Situation.stageBox, new]) }
    changes.startSending()
    window.waitForDriver()
    let request = window.target.requests.last?[2] ?? ""
    expectTrue(request.contains("\"sessionName\": \"Studio Mac\"") && request.contains("\"deviceChannelStart\": 0")
                   && request.contains("\"connectionAddress\": \"239.69.20.2\""), "what the form had")
    expectTrue(window.model.selectedStream?.id == new.id && changes.focus == .heading, "the new stream shows")
    waitUntil("the Mac's sound goes there") { sound.current == 9 }

    let silent = FakeSound()
    silent.takes = false
    let other = TestWindow([], sound: silent)
    other.changes.show(.newStream)
    other.target.results = [appliedResult]
    other.target.onTaken = { _ in other.take([new]) }
    other.changes.startSending()
    waitUntil("why the Mac's sound isn't sent") {
        other.changes.reason(at: .stream(new.id)) == "The Mac's sound output didn't change"
    }

    let apps = TestWindow([], sound: FakeSound())
    apps.changes.show(.newStream)
    apps.changes.form.sound = .apps
    apps.changes.form.name = " "
    apps.target.results = [appliedResult]
    apps.changes.startSending()
    apps.waitForDriver()
    expectTrue(apps.target.requests.first?[2].contains("\"sessionName\": \"239.69.20.1\"") == true, "a name in any case")
}

private func testMacSound() {
    withSettings { settings in
        let output = FakeSound()
        let sound = MacSound(output: output, settings: settings, settleTime: 0)
        expectTrue(sound.takeBack() && output.current == 1, "nothing to take back")
        output.onUse = { expectTrue(settings.earlierSoundOutput == "Speakers", "saved before the change") }
        expectTrue(sound.send() && output.current == 9, "sent")
        output.onUse = {}
        expectTrue(sound.look() == SoundState(isHere: true, isFromApp: true, earlierName: "Mac Speakers"), "from the app")
        expectTrue(sound.send() && settings.earlierSoundOutput == "Speakers", "sent already")
        output.takes = false
        expectTrue(!sound.takeBack() && settings.earlierSoundOutput == "Speakers", "macOS refuses: it stays saved")
        output.takes = true
        expectTrue(sound.takeBack() && output.current == 1 && settings.earlierSoundOutput == "Speakers", "asked for")
        sound.isCarried = false
        sound.settle()
        expectTrue(settings.earlierSoundOutput == nil && sound.look() == SoundState(), "forgotten once it is there")

        output.takes = false
        expectTrue(!sound.send() && settings.earlierSoundOutput == nil, "macOS refuses AES67 Device")
        output.takes = true
        _ = sound.send()
        output.current = 2
        expectTrue(!sound.look().isHere && settings.earlierSoundOutput == "Speakers", "a look changes nothing")
        sound.isCarried = nil
        sound.settle()
        expectTrue(settings.earlierSoundOutput == "Speakers", "nor does anything without the streams")
        sound.isCarried = true
        sound.settle()
        expectTrue(settings.earlierSoundOutput == "Headphones", "the last other output")
        output.current = 9
        sound.settle()
        expectTrue(sound.look() == SoundState(isHere: true, isFromApp: true, earlierName: "Mac Headphones"), "back again")
        expectTrue(sound.takeBack() && output.current == 2, "to the headphones")
        settings.earlierSoundOutput = nil
        sound.settle()
        expectTrue(settings.earlierSoundOutput == nil, "nothing without \"All Mac sound\"")

        output.current = 1
        _ = sound.send()
        output.devices[1] = nil
        expectTrue(sound.takeBack() && output.current == 9 && settings.earlierSoundOutput == "Speakers", "unplugged")
        expectTrue(sound.look() == SoundState(isHere: true, isFromApp: true), "without a name")
        output.devices[1] = "Speakers"
        expectTrue(sound.look().earlierName == "Mac Speakers", "plugged in again")
        output.driverDevice = nil
        output.current = 2
        sound.settle()
        expectTrue(!sound.send() && !sound.look().isHere && settings.earlierSoundOutput == "Speakers",
                   "the driver has gone: macOS chose, not the user")
    }
    withSettings { settings in
        let output = FakeSound()
        output.takesLater = true
        let sound = MacSound(output: output, settings: settings, settleTime: 60)
        expectTrue(sound.send() && output.current == 1 && sound.look().isHere && settings.earlierSoundOutput == "Speakers",
                   "macOS can need a moment")
        sound.isCarried = false
        sound.settle()
        expectTrue(settings.earlierSoundOutput == "Speakers", "and isn't there yet")
    }
}

/// Core Audio can hang for many seconds, also while the app starts
private func testSlowCoreAudio() {
    withSettings { settings in
        settings.earlierSoundOutput = "Speakers"
        let output = FakeSound()
        output.current = 2
        let hang = DispatchSemaphore(value: 0)
        output.hang = hang
        let window = TestWindow([stems], settings: settings, sound: output)
        var states: [SoundState] = []
        let watch = window.changes.sound.$state.sink { states.append($0) }
        window.changes.show(.newStream)
        expectTrue(window.model.data?.streams.count == 1 && window.model.shownPane == .newStream, "the window is ready")
        letItRun()
        expectTrue(!output.isListening && states == [SoundState()], "while Core Audio hangs")
        hang.signal()
        waitUntil("the sound's state comes") { output.isListening && settings.earlierSoundOutput == nil && states.count == 3 }
        expectTrue(states == [SoundState(), SoundState(isFromApp: true, earlierName: "Mac Speakers"), SoundState()],
                   "a look first, and then what has changed")
        output.current = 9
        output.changed()
        waitUntil("and the changes after it") { window.changes.sound.state.isHere }
        watch.cancel()
    }
    withSettings { settings in
        settings.earlierSoundOutput = "Speakers"
        let output = FakeSound()
        let hang = DispatchSemaphore(value: 0)
        output.hang = hang
        let steps = SoundSteps(MacSound(output: output, settings: settings, settleTime: 0.1))
        steps.take(isCarried: false)
        RunLoop.main.run(until: Date().addingTimeInterval(0.15))
        let answered = Date()
        hang.signal()
        waitUntil("the output is forgotten") { settings.earlierSoundOutput == nil }
        expectTrue(Date().timeIntervalSince(answered) >= 0.1, "macOS gets its moment after the hang")
    }
}

/// A window whose Mac sends its sound with `streams`
private func soundWindow(_ settings: AppSettings, _ streams: [StreamReading]) -> (TestWindow, FakeSound) {
    let output = FakeSound()
    _ = MacSound(output: output, settings: settings, settleTime: 0).send()
    let window = TestWindow(streams, settings: settings, sound: output)
    waitUntil("the sound goes to AES67 Device") { window.changes.sound.state.isFromApp }
    return (window, output)
}

private func letItRun() { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }

private let playback = listed(Situation.playback, addedID)  // outputs 1-2
private let stems = listed(Situation.stems)

/// Only the user's own Remove or Move starts the sound elsewhere
private func testSoundOfOthers() {
    withSettings { settings in
        let (window, output) = soundWindow(settings, [playback, stems])
        window.target.results = [goneResult, goneResult]
        window.target.onTaken = { window.take($0 == 1 ? [playback] : []) }
        window.changes.remove(stems)
        window.waitForDriver()
        letItRun()
        expectTrue(output.current == 9 && !window.changes.isMacSoundLost, "outputs 1 and 2 are still sent")
        window.changes.remove(playback)
        window.waitForDriver()
        waitUntil("the Mac plays on its speakers again") { output.current == 1 && !window.changes.sound.isTakingBack }
        output.changed()
        waitUntil("nothing is left to do") { !window.changes.isMacSoundLost && settings.earlierSoundOutput == nil }
    }
    withSettings { settings in
        let (window, output) = soundWindow(settings, [playback, stems, Situation.stageBox])
        let box = listed(Situation.stageBox, removedID)
        let changes = window.changes
        window.take([stems, box])
        letItRun()
        expectTrue(output.current == 9 && changes.isMacSoundLost, "somebody else removes it: only words")
        window.target.results = [goneResult]
        window.target.onTaken = { _ in window.take([stems]) }
        changes.remove(box)
        window.waitForDriver()
        letItRun()
        expectTrue(output.current == 9 && changes.isMacSoundLost, "nor when another stream goes")

        output.takes = false
        changes.sound.takeBack()
        waitUntil("macOS refuses") { changes.sound.isRefused }
        expectTrue(changes.isMacSoundLost && changes.sound.state.earlierName == "Mac Speakers", "another try")
        output.devices[1] = nil
        output.changed()
        waitUntil("no button without the output") { changes.sound.state.earlierName == nil }
        expectTrue(changes.isMacSoundLost && !changes.sound.isRefused, "it still says so")
        output.devices[1] = "Speakers"
        output.changed()
        waitUntil("the button comes again") { changes.sound.state.earlierName == "Mac Speakers" }
        output.takes = true
        changes.sound.takeBack()
        waitUntil("the user's own click") { output.current == 1 && !changes.isMacSoundLost }
    }
    withSettings { settings in
        let (window, output) = soundWindow(settings, [playback])
        output.current = 2
        output.changed()
        waitUntil("the user or macOS chooses headphones") { !window.changes.sound.state.isHere }
        output.current = 9
        output.changed()
        waitUntil("and AES67 Device") { window.changes.sound.state.isHere }
        expectEqual(window.changes.soundWarning(removing: playback) ?? "nil", "The Mac's sound goes back to Mac Headphones.",
                    "the last other output")
        window.take([])
        waitUntil("the bar") { window.changes.isMacSoundLost && window.changes.sound.state.earlierName == "Mac Headphones" }
    }
    withSettings { settings in
        let (window, output) = soundWindow(settings, [playback])
        output.current = 2
        output.changed()
        waitUntil("headphones") { settings.earlierSoundOutput == "Headphones" }
        window.take([])
        waitUntil("no stream carries the sound: forgotten") { settings.earlierSoundOutput == nil }
        output.current = 9
        output.changed()
        waitUntil("the user's own choice") { window.changes.sound.state.isHere && !window.changes.sound.state.isFromApp }
        expectTrue(!window.changes.isMacSoundLost, "no bar")
    }
    withSettings { settings in
        settings.earlierSoundOutput = "Speakers"
        let output = FakeSound()
        output.current = 9
        let late = TestWindow([stems], settings: settings, sound: output)
        waitUntil("it went while the app was closed") { late.changes.isMacSoundLost }
        late.model.take(.noDriver(isInstalled: true), at: situationTime)
        expectTrue(!late.changes.isMacSoundLost, "without a list nobody knows")
        output.current = 2
        let other = TestWindow([stems], settings: settings, sound: output)
        waitUntil("a look at the start") { settings.earlierSoundOutput == nil }
        expectTrue(!other.changes.isMacSoundLost, "another output")
    }
}

/// What the question says before
private func testSoundWords() {
    let words = "The Mac's sound goes back to Mac Speakers."
    withSettings { settings in
        let (window, output) = soundWindow(settings, [playback, stems])
        let changes = window.changes
        expectEqual(changes.soundWarning(removing: playback) ?? "nil", words, "removed")
        expectTrue(changes.soundWarning(removing: stems) == nil, "another stream")
        changes.askWhere(toMove: playback)
        expectTrue(changes.soundWarning(moving: playback) == nil, "where it is")
        changes.typedChannel = "2"
        expectTrue(changes.soundWarning(moving: playback) == nil, "still on output 2")
        changes.typedChannel = "21"
        expectEqual(changes.soundWarning(moving: playback) ?? "nil", words, "away from outputs 1 and 2")

        output.devices[1] = nil
        output.changed()
        waitUntil("unplugged") { changes.sound.state.earlierName == nil }
        expectTrue(changes.soundWarning(moving: playback) == nil, "not when it won't happen")
        output.devices[1] = "Speakers"
        output.changed()
        waitUntil("plugged in") { changes.sound.state.earlierName != nil }
        window.target.results = [goneResult]
        changes.move(playback, to: 21)
        window.waitForDriver()
        letItRun()
        expectTrue(output.current == 9, "not while the list has it on outputs 1 and 2")
        let moved = listed(reading("Playback", .send, first: 21, count: 2), addedID)
        window.target.results = [goneResult]
        window.target.onTaken = { _ in window.take([moved, stems]) }
        changes.move(playback, to: 21)
        waitUntil("the Mac's sound goes back") { output.current == 1 }
    }
    withSettings { settings in
        let (window, _) = soundWindow(settings, [playback, listed(Situation.playback)])
        expectTrue(window.changes.soundWarning(removing: playback) == nil, "another stream has outputs 1 and 2 too")
    }
    withSettings { settings in
        let output = FakeSound()
        let window = TestWindow([], settings: settings, sound: output)
        window.changes.show(.newStream)
        expectEqual(window.changes.newStreamPlan.warnings.joined(), "The Mac's speakers go quiet.", "on the speakers")
        settings.earlierSoundOutput = "Headphones"
        output.current = 9
        window.take([])
        waitUntil("with each status") { window.changes.newStreamPlan.warnings.isEmpty }
        output.current = 1
        window.take([Situation.stageBox])
        waitUntil("also back again") { !window.changes.newStreamPlan.warnings.isEmpty }
        expectTrue(settings.earlierSoundOutput == "Headphones", "without a change of what is saved")
    }
}

private func testTypedAddress() {
    let other = FoundStream(id: "x", name: "FOH Mix", address: "239.69.20.2", port: 5004)
    let used = plan([], typed: "239.69.20.2", found: [other])
    expectTrue(used.addressProblem == "239.69.20.2 used by FOH Mix" && !used.canStart, "found on the network")
    expectEqual(plan([], channels: 16, typed: "239.69.20.1", found: [other]).addressProblem ?? "nil",
                "239.69.20.2 used by FOH Mix", "the second part's address")
    expectTrue(plan([], channels: 8, typed: "239.69.20.1", found: [other]).canStart, "one part ends before it")
    let own = reading("Own", first: 1, count: 2, address: "239.69.20.3")
    expectEqual(plan([own], typed: "239.69.20.3").addressProblem ?? "nil", "239.69.20.3 used by Own", "this driver's")
    for (typed, channels) in [("239.255.255.255", 16), ("239.255.255.253", 32)] {
        expectEqual(plan([], channels: channels, typed: typed).addressProblem ?? "nil",
                    "Too few addresses up to 239.255.255.255", "the driver doesn't go on in the next range")
    }
    expectTrue(plan([], channels: 32, typed: "239.69.20.252:5010").address
        == StreamAddress(address: "239.69.20.252", port: 5010), "up to the last one")
    expectTrue(plan([], channels: 8, typed: "239.69.20.255").canStart, "the last one")

    let window = TestWindow([own])
    window.changes.show(.newStream)
    waitUntil("a search") { !window.searched.isEmpty }
    window.find("Gone", address: "239.69.20.1", origin: "192.168.1.20")
    window.find("Other", address: "239.69.20.2", origin: "10.0.0.9")
    window.changes.typeAddress()
    expectEqual(window.changes.form.typedAddress ?? "nil", "239.69.20.1", "one that this Mac no longer sends to is free")
    window.changes.form.typedAddress = "239.69.20.2"
    expectEqual(window.changes.newStreamPlan.addressProblem ?? "nil", "239.69.20.2 used by Other", "another Mac's isn't")
    window.changes.form.typedAddress = "239.69.20.3"
    expectEqual(window.changes.newStreamPlan.addressProblem ?? "nil", "239.69.20.3 used by Own", "nor one that it sends to")
}

private func testNoAnswerToSending() {
    let window = TestWindow([Situation.stageBox])
    let changes = window.changes
    let new = listed(reading("Studio Mac", .send, first: 1, count: 2, address: "239.69.20.1"), addedID)
    changes.show(.newStream)
    window.target.results = [nil, nil, nil, nil, nil]
    changes.startSending()
    window.waitForDriver()
    expectEqual(changes.reason(at: .newStream) ?? "nil", "No answer from the driver. The stream wasn't added", "not there")
    window.target.onTaken = { _ in window.take([Situation.stageBox, new]) }
    changes.startSending()
    window.waitForDriver()
    expectTrue(changes.refusal == nil && window.model.selectedStream?.id == new.id, "it is there, and shows")

    let place = ChangePlace.stream(new.id)
    changes.askWhere(toMove: new)
    changes.move(new, to: 21)
    window.waitForDriver()
    expectEqual(changes.reason(at: place) ?? "nil", "No answer from the driver. The stream hasn't moved", "not moved")
    window.target.onTaken = { _ in window.take([Situation.stageBox]) }
    changes.move(new, to: 21)
    window.waitForDriver()
    expectEqual(changes.reasonOfGoneStream ?? "nil", "No answer from the driver. The stream is no longer there", "gone")
    let moved = listed(reading("Studio Mac", .send, first: 21, count: 2, address: "239.69.20.1"), addedID)
    window.target.onTaken = { _ in window.take([Situation.stageBox, moved]) }
    changes.move(new, to: 21)
    window.waitForDriver()
    expectTrue(changes.refusal == nil && changes.movedStream == nil, "moved")
}

private func testMoving() {
    let stream = listed(Situation.mix, addedID)
    let window = TestWindow([Situation.stageBox, stream])
    let changes = window.changes
    changes.ask(aboutRemoving: stream)
    changes.askWhere(toMove: stream)
    expectTrue(changes.movedStream == stream.id && changes.askedStream == nil && changes.focus == .firstChannel,
               "one question at a time")
    changes.cancelMove()
    expectTrue(changes.movedStream == nil && changes.focus == .change && window.target.requests.isEmpty, "cancelled")

    changes.askWhere(toMove: stream)
    expectEqual(changes.typedChannel, "9", "where it is")
    changes.typedChannel = " 17"
    expectTrue(changes.moveState(of: stream) == .free(DeviceChannels(first: 17, count: 2)!), "as typed")
    changes.typedChannel = "17"
    window.target.results = [refusedResult("In use"), goneResult]
    changes.move(stream, to: 17)
    window.waitForDriver()
    expectTrue(changes.movedStream == stream.id && changes.reason(at: .stream(stream.id)) == "In use", "refused")
    expectEqual(changes.typedChannel, "17", "what the user typed stays")
    changes.move(stream, to: 21)
    window.waitForDriver()
    expectTrue(window.target.requests.last?[2].contains("\"deviceChannelStart\": 20") == true, "counted from 0")
    expectTrue(changes.movedStream == nil && changes.refusal == nil && changes.focus == .change, "moved")

    expectTrue(window.model.canMove, "a driver with the command")
    window.take([stream], commands: ["add", "remove"])
    expectTrue(!window.model.canMove && window.model.canChange, "an older one")

    let playing = listed(Situation.playback)
    window.model.take(.connected(driverData([playing], protocolMinor: 2, commands: ["add", "remap"],
                                            outputLatencySamples: 0)), at: situationTime)
    expectTrue(changes.warningOfMove(playing) == nil, "a stream that plays goes on")
    let unloaded = StreamReading(id: playing.id, entry: playing.entry, isReadable: true, status: nil, activity: nil,
                                 change: nil)
    expectEqual(changes.warningOfMove(unloaded) ?? "nil", "Sound stops for a moment.", "one that can start by it")
}

// MARK: - An earlier version's streams

private func oldStream(_ name: String, _ direction: String?, address: String = "239.5.5.5", port: Int = 5004,
                       channels: Int = 2, rate: Int = 48000) -> String {
    let way = direction.map { "\"direction\": \"\($0)\", " } ?? ""
    return """
    {"id": "\(UUID().uuidString)", "name": "\(name)", \(way)"multicastIP": "\(address)", "port": \(port), \
    "encoding": "L24", "sampleRate": \(rate), "numChannels": \(channels), "payloadType": 97, "ptpDomain": 0}
    """
}

private func withOldFile(_ text: String, _ test: (URL) throws -> Void) throws {
    let file = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).json")
    try Data(text.utf8).write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    try test(file)
    expectTrue(try Data(contentsOf: file) == Data(text.utf8), "the file stays as it was")
}

private func testOldFile() throws {
    let streams = [oldStream("Desk\\nLeft", nil), "{\"name\": \"damaged\"}", oldStream("Out", "send", port: 5010),
                   oldStream("Nowhere", "receive", address: "desk.local")]
    try withOldFile("{\"version\": \"1.0\", \"streams\": [\(streams.joined(separator: ", "))]}") { file in
        let old = readOldStreams(file)
        expectEqual(old.map { "\($0.id) \($0.name) \($0.entry.port ?? 0)" }.joined(separator: ", "),
                    "0 Desk Left 5004, 2 Out 5010", "those that can be used")
        expectTrue(old.first?.direction == nil && old.last?.direction == .send, "the first versions had no direction")
    }
    for wrong in ["", "[]", "{\"streams\": 3}", String(repeating: " ", count: (1 << 20) + 1)] {
        try withOldFile(wrong) { expectTrue(readOldStreams($0).isEmpty, "no streams in it") }
    }
    expectTrue(readOldStreams(URL(fileURLWithPath: "/nonexistent")).isEmpty, "no file")
    let pipe = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString)")
    defer { try? FileManager.default.removeItem(at: pipe) }
    expectTrue(mkfifo(pipe.path, 0o600) == 0 && readOldStreams(pipe).isEmpty, "nobody waits for a pipe")
    let many = (0..<200).map { oldStream("S\($0)", $0 == 0 ? "send" : "receive", address: $0 == 1 ? "no" : "239.5.5.5") }
    try withOldFile("{\"streams\": [\(many.joined(separator: ", "))]}") {
        expectTrue(readOldStreams($0).count == 128 && readOldStreams($0).last?.id == 128, "the first 128 that can be used")
    }
}

private func old(_ id: Int, _ direction: StreamDirection? = nil, address: String = "239.5.5.5", channels: Int = 2,
                 rate: Double = 48000) -> OldStream {
    OldStream(id: id, entry: .init(name: "Old \(id)", direction: direction, address: address, port: 5004,
                                   payloadType: 97, encoding: "L24", sampleRate: rate, channels: channels))
}

private func testOldStates() {
    func state(_ stream: OldStream, _ streams: [StreamReading] = Situation.running) -> OldState {
        stream.state(among: streams, deviceRate: 48000)
    }
    expectTrue(state(old(1)) == .canBeAdded([.receive, .send]), "either way, if the file doesn't say")
    expectTrue(state(old(1, .send)) == .canBeAdded([.send]), "as the file says")
    expectTrue(state(old(1, address: "239.69.1.2")) == .current(DeviceChannels(first: 1, count: 2), .send), "sent already")
    expectTrue(state(old(1, .receive, address: "239.69.1.2")) == .canBeAdded([.receive]), "sent, but not received")
    expectTrue(state(old(1, rate: 96000)) == .unusable("96 kHz, this Mac runs at 48 kHz"), "another rate")
    expectTrue(state(old(1, address: "10.0.0.5")) == .canBeAdded([.receive]), "no sending to one device")
    expectTrue(state(old(1, .send, address: "10.0.0.5")) == .unusable("Not a multicast address"), "nor if it was so")
    expectTrue(state(old(1, .send, channels: 0)) == .unusable("Not enough free outputs"), "no channels")
    expectTrue(state(old(1), Situation.many) == .canBeAdded([.send]), "no free input")
}

private func testOldOffer() {
    let streams = [old(0, .receive), old(1, address: "239.5.5.6")]
    withSettings { settings in
        let window = TestWindow([Situation.stageBox], settings: settings, old: streams)
        let changes = window.changes
        expectTrue(window.model.shownPane == .oldStreams && changes.oldStreams == streams, "offered")
        RunLoop.main.run(until: Date().addingTimeInterval(0.02))
        expectTrue(window.target.requests.isEmpty && !settings.hasOfferedOldStreams, "nothing is added on its own")

        let new = listed(reading("Old 1", .send, first: 1, count: 2, address: "239.5.5.6"), addedID)
        window.target.results = [refusedResult("Busy"), appliedResult]
        changes.add(streams[1], .send)
        window.waitForDriver()
        expectTrue(changes.reason(at: .old(1)) == "Busy", "why not")
        window.target.onTaken = { _ in window.take([Situation.stageBox, new]) }
        changes.add(streams[1], .send)
        window.waitForDriver()
        expectTrue(window.target.requests.count == 2 && window.target.requests[1][2].contains("\"direction\": \"send\"")
                       && window.target.requests[1][2].contains("239.5.5.6"), "only the one that the user picks")
        expectTrue(changes.state(of: streams[1]) == .current(DeviceChannels(first: 1, count: 2), .send)
                       && window.model.shownPane == .oldStreams && changes.focus == .old(0, .receive), "on to the next one")
        changes.closeOldStreams()
        expectTrue(settings.hasOfferedOldStreams && window.model.shownPane == .stream, "done")

        let later = TestWindow([Situation.stageBox], settings: settings, old: streams)
        expectTrue(later.model.shownPane == .stream && later.changes.oldStreams.isEmpty, "only once")
    }
    withSettings { settings in
        let left = TestWindow([Situation.stageBox], settings: settings, old: streams)
        left.changes.show(.network)
        expectTrue(settings.hasOfferedOldStreams, "also done when the user goes elsewhere")
    }
    withSettings { settings in
        let menu = TestWindow([Situation.stageBox], settings: settings, old: streams)
        menu.model.select(Situation.stageBox.id)
        waitUntil("a stream chosen in the menu ends the offer too") { settings.hasOfferedOldStreams }
        let odd = old(3, .receive, rate: 48000.5)
        menu.changes.add(odd, .receive)
        expectEqual(menu.changes.reason(at: .old(3)) ?? "nil", "This stream can't be added", "never without a word")
    }
    withSettings { settings in
        let known = TestWindow([reading("A", first: 1, count: 2, address: "239.5.5.5")], settings: settings,
                               old: [streams[0]])
        expectTrue(known.model.shownPane == .stream && settings.hasOfferedOldStreams, "the driver has them all")
    }
    let older = TestWindow([Situation.stageBox], commands: ["reload"], old: streams)
    expectTrue(older.model.shownPane == .stream, "a driver without changes")
}
