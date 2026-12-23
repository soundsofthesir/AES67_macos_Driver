// The streams on the network (#38), run by main.swift. The tests of aes67ctl
// hold it to the same lines in Tests/ControlMessages/browse.txt.

import Foundation

private func waitUntil(_ name: String, _ condition: () -> Bool) {
    let deadline = Date().addingTimeInterval(10)
    while !condition() && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.002)) }
    expectTrue(condition(), name)
}

func testSearch(messagesFolder: String) {
    do {
        try testSearchLines(messagesFolder)
    } catch {
        expectTrue(false, "browse.txt: \(error)")
    }
    testRounds()
    testCommand()
}

private func found(_ line: SearchLine?) -> FoundStream? {
    if case .found(let stream) = line { return stream }
    return nil
}

private func testSearchLines(_ folder: String) throws {
    let lines = try String(contentsOfFile: "\(folder)/browse.txt", encoding: .utf8).split(separator: "\n")
        .map { SearchLine(Data($0.utf8)) }
    guard lines.count == 6, let stage = found(lines[0]), let odd = found(lines[1]), let desk = found(lines[2]),
          let console = found(lines[3]), let latin = found(lines[4]) else {
        expectTrue(false, "six lines")
        return
    }
    expectTrue(stage.name == "B\u{fc}hne \"Links\"" && stage.address == "239.69.1.1" && stage.port == 5004
                   && stage.channels == 2 && stage.sampleRate == 48000 && stage.problem == nil, "a stream")
    expectTrue(stage.sdp?.hasPrefix("v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=B\u{fc}hne") == true, "its SDP as it came")
    expectEqual(stage.details ?? "nil", "239.69.1.1:5004, 192.168.1.20", "in the advanced view")
    expectTrue(stage.state(among: [], deviceRate: 48000) == .canBeAdded, "it can be added")
    expectTrue(stage.state(among: [], deviceRate: nil) == .canBeAdded, "also while the rate isn't known")
    expectTrue(odd.state(among: [], deviceRate: 48000) == .unusable("32 kHz, this Mac runs at 48 kHz"), "another rate")
    expectTrue(odd.state(among: [], deviceRate: nil) == .unusable("The device can't run at 32 kHz"), "aes67ctl's reason")
    expectTrue(desk.name == "Desk" && desk.details == "192.168.1.22", "a stream that can't be read")
    expectTrue(desk.state(among: [], deviceRate: 48000)
        == .unusable("Its description can't be read: its line a=ptime:fast"), "why it can't be read")
    expectTrue(console.name == "FOH-Console" && console.details == nil
                   && console.state(among: [], deviceRate: 48000) == .unusable("Announces no AES67 streams"), "no stream")
    expectTrue(latin.name == "B\u{FFFD}hne" && latin.sdp == nil && latin.state(among: [], deviceRate: 48000)
        == .unusable("Its description isn't valid UTF-8 text"), "an SDP that isn't text")
    expectTrue(lines[5] == .denied, "denied")
    for other in ["", "text", "{}", "{\"new\": {}}", "{\"stream\": {\"name\": \"A\"}}", "{\"denied\": false}"] {
        expectTrue(SearchLine(Data(other.utf8)) == nil, "not a line: \(other)")
    }
}

private func stream(_ name: String, port: Int = 5004) -> Data {
    Data("""
    {"stream": {"name": "\(name)", "address": "239.1.1.1", "port": \(port), "channels": 2, "sampleRate": 48000, \
    "sender": "10.0.0.9", "sdp": "v=0"}}
    """.utf8)
}

private func testRounds() {
    var starts: [String] = []
    var stops = 0
    var line: (Data) -> Void = { _ in }
    var end: (SearchEnd) -> Void = { _ in }
    let search = NetworkSearch(start: { interface, newLine, newEnd in
        starts.append(interface)
        (line, end) = (newLine, newEnd)
        return { stops += 1 }
    }, pause: 0.01, retryPause: 0.01, accessWait: 0.05)
    func names() -> String { search.streams.map(\.name).joined(separator: " ") }

    search.search(on: "en0")
    search.search(on: "en0")
    expectTrue(starts == ["en0"] && search.isSearching, "one search")
    line(stream("A", port: 1))
    line(stream("B", port: 2))
    line(stream("A2", port: 1))
    expectEqual(names(), "A2 B", "a stream with a new name keeps its place")
    end(.complete)
    expectTrue(!search.isSearching, "the first search is over")
    waitUntil("the next search") { starts.count == 2 }
    expectTrue(!search.isSearching, "without a word")
    line(stream("C", port: 3))
    line(stream("B", port: 2))
    expectEqual(names(), "A2 B C", "nothing goes before the end")
    end(.complete)
    expectEqual(names(), "B C", "a stream that has gone")

    waitUntil("the third search") { starts.count == 3 }
    line(Data("{\"denied\": true}".utf8))
    end(.failed(""))
    expectTrue(search.isDenied && search.problem == nil, "no access")
    waitUntil("another try") { starts.count == 4 }
    expectTrue(search.isDenied, "still none")
    waitUntil("a search that goes on has access") { !search.isDenied && search.isSearching }
    line(stream("B", port: 2))
    end(.failed("can't listen"))
    expectEqual(search.problem ?? "nil", "can't listen", "failed")
    waitUntil("a try after a failure") { starts.count == 5 }
    end(.complete)
    expectTrue(search.problem == nil, "it works again")

    waitUntil("the sixth search") { starts.count == 6 }
    search.search(on: "en7")
    expectTrue(stops == 1 && starts.last == "en7" && search.isSearching, "another interface")
    for port in 1...300 { line(stream("A", port: port)) }
    line(stream("Last", port: 256))
    expectTrue(search.streams.count == 256 && search.streams.last?.name == "Last", "no more than 256")
    search.search(on: nil)
    expectTrue(stops == 2 && !search.isSearching, "the end")
    RunLoop.main.run(until: Date().addingTimeInterval(0.05))
    expectTrue(starts.count == 7, "no search after it")
}

private func testCommand() {
    var lines: [String] = []
    var end: SearchEnd?
    func run(_ script: String) -> () -> Void {
        lines = []
        end = nil
        return startCommand("/bin/sh", ["-c", script], line: { lines.append(String(decoding: $0, as: UTF8.self)) },
                            ended: { end = $0 })
    }
    _ = run("printf 'a\\nb'; sleep 0.05; printf 'c\\n\\nrest'")
    waitUntil("the command ends") { end != nil }
    expectTrue(lines == ["a", "bc", ""] && end == .complete, "whole lines")
    _ = run("echo a; echo 'no such option' >&2; echo more >&2; exit 2")
    waitUntil("the command fails") { end != nil }
    expectTrue(lines == ["a"] && end == .failed("no such option"), "its first line about it")

    let start = Date()
    let stop = run("echo a; exec /bin/sleep 60")
    waitUntil("a line at once") { lines == ["a"] }
    stop()
    RunLoop.main.run(until: Date().addingTimeInterval(0.1))
    expectTrue(end == nil && Date().timeIntervalSince(start) < 30, "nothing comes after it is stopped")
    end = nil
    _ = startCommand("/nonexistent", [], line: { _ in }, ended: { end = $0 })
    waitUntil("no such command") { end != nil }
    if case .failed(let reason) = end { expectTrue(!reason.isEmpty, "why it can't start") } else { expectTrue(false, "failed") }
}
