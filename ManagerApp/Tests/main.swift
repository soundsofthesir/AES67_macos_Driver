// Tests for ManagerApp helpers that build without SwiftUI. Run by ctest
// (ManagerAppHelpers); exits non-zero on the first failure.

import Foundation

var failures = 0

func expectEqual(_ actual: String, _ expected: String, _ name: String) {
    if actual != expected {
        print("FAIL \(name): got \"\(actual)\", expected \"\(expected)\"")
        failures += 1
    }
}

// The texts come from the folder that ctest passes, in English on every Mac
guard CommandLine.arguments.count > 2, let resources = Bundle(path: CommandLine.arguments[1] + "/en.lproj") else {
    print("Usage: TestManagerAppHelpers <ManagerApp/Resources> <Tests/ControlMessages>")
    exit(2)
}
textBundle = resources
textLocale = Locale(identifier: "en_US")

// #178: texts from Localizable.strings and .stringsdict
func testLocalizedTexts() throws {
    expectEqual(localized("Port"), "Port", "text without a value")
    expectEqual(localized("%lld Streams", 1), "1 Stream", "one stream")
    expectEqual(localized("%lld Streams", 2), "2 Streams", "two streams")
    expectEqual(localized("%1$lld streams, %2$lld inputs, %3$lld outputs", 1, 8, 1), "1 stream, 8 inputs, 1 output",
                "three plurals")
    expectEqual(localized("%lld Hz", 48000), "48,000 Hz", "number as SwiftUI writes it")
    expectEqual(localized("%@ Hz", "48000"), "48000 Hz", "number passed as text")
    expectEqual(localized("not in the file: %@", "x"), "not in the file: x", "text that isn't in the file")

    // Another language can put the values in another order
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).lproj")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    try #""%1$@ to %2$@" = "up to %2$@, from %1$@";"#
        .write(to: folder.appendingPathComponent("Localizable.strings"), atomically: true, encoding: .utf8)
    guard let translation = Bundle(path: folder.path) else {
        print("FAIL no bundle at \(folder.path)")
        failures += 1
        return
    }
    textBundle = translation
    defer { textBundle = resources }
    expectEqual(spokenChannelRange(start: 8, count: 8), "up to 15, from 8", "translated text")
}
do {
    try testLocalizedTexts()
} catch {
    print("FAIL localized texts: \(error)")
    failures += 1
}

expectEqual(channelRangeText(start: 0, count: 0), "None", "zero count at 0")
expectEqual(channelRangeText(start: 8, count: 0), "None", "zero count at 8")
expectEqual(channelRangeText(start: 0, count: 1), "0 - 0", "single channel")
expectEqual(channelRangeText(start: 8, count: 8), "8 - 15", "eight channels")
expectEqual(channelRangeText(start: UInt16.max, count: 2), "65535 - 65536", "no overflow")

// #178: what VoiceOver reads for meters, counts and ranges
func expectMeter(_ level: Float, _ levelDB: Float, _ peak: Float, _ expected: String, _ name: String) {
    expectEqual(spokenMeterValue(level: level, levelDB: levelDB, peak: peak), expected, name)
}
expectMeter(0, -60, 0, "No signal", "silent meter")
expectMeter(0.25, -12.04, 0.5, "minus 12 decibels, peak minus 6 decibels", "level and peak in whole decibels")
expectMeter(0.25, -12.04, 0, "minus 12 decibels", "no peak")
expectMeter(0, -60, 0.5, "No signal, peak minus 6 decibels", "peak held after the signal stops")
expectMeter(0.9, -0.92, 0.9, "minus 1 decibel, peak minus 1 decibel", "one decibel")
expectMeter(0.97, -0.26, 0.97, "0 decibels, peak 0 decibels", "no minus zero, and no clipping yet")
expectMeter(1, 0, 1, "0 decibels, peak 0 decibels, clipping", "clipping")
expectMeter(.nan, .nan, .infinity, "No signal", "levels that aren't numbers")
expectEqual(spokenActiveChannels(active: 3, total: 8), "3 of 8 channels active", "active channels")
expectEqual(spokenActiveChannels(active: 1, total: 1), "1 of 1 channel active", "one active channel")
expectEqual(spokenChannelRange(start: 8, count: 8), "8 to 15", "spoken range")
expectEqual(spokenChannelRange(start: 8, count: 0), "None", "spoken empty range")

// #178: what VoiceOver reads for rows and cells that show a state by colour or symbol
func testSpokenRows() {
    var stream = StreamInfo(id: UUID(), name: "Stage", multicastIP: "239.0.0.1", port: 5004,
                            encoding: "L24", sampleRate: 44100, numChannels: 8)
    expectEqual(spokenStreamStatus(stream), "Waiting, 8 channels, 44.1 kilohertz, L24", "waiting stream")
    stream.isConnected = true

    let mapping = ChannelMappingInfo(streamID: stream.id, streamName: stream.name, streamChannelCount: 8,
                                     deviceChannelStart: 8, deviceChannelCount: 8)
    stream.mapping = mapping
    expectEqual(spokenStreamStatus(stream),
                "Connected, 8 channels, 44.1 kilohertz, L24, Device channels 8 to 15",
                "connected, with a mapping")

    expectEqual(spokenMappingRow(channels: 8, mapping: mapping, direction: nil), "8 channels, Device channels 8 to 15",
                "mapped row")
    expectEqual(spokenMappingRow(channels: 8, mapping: mapping, direction: .send), "8 channels, Outputs 8 to 15",
                "mapped row of a send stream")
    expectEqual(spokenMappingRow(channels: 1, mapping: nil, direction: .receive), "1 channel, Not mapped",
                "row without a mapping")

    expectEqual(spokenDeviceChannel(streamName: nil, selectedStreamName: nil), "Available", "free channel")
    expectEqual(spokenDeviceChannel(streamName: "Stage", selectedStreamName: nil), "Stage", "assigned channel")
    expectEqual(spokenDeviceChannel(streamName: "Stage", selectedStreamName: "Stage"), "Stage, selected stream",
                "channel of the selected stream")
    expectEqual(spokenDeviceChannel(streamName: "Stage", selectedStreamName: "Choir"), "Choir, selected stream",
                "channel where the selected stream overlaps another")

    // #542: a range says which side of the device it is on, when that is known
    expectEqual(directedRangeText(mapping, direction: .receive) ?? "nil", "In 8 - 15", "range of a receive stream")
    expectEqual(directedRangeText(mapping, direction: .send) ?? "nil", "Out 8 - 15", "range of a send stream")
    expectTrue(directedRangeText(mapping, direction: nil) == nil, "range without a known direction")
    stream.direction = .receive
    expectEqual(spokenStreamStatus(stream), "Connected, 8 channels, 44.1 kilohertz, L24, Inputs 8 to 15",
                "connected receive stream")
    stream.direction = nil

    // #476: the direction is read only when it is known
    expectEqual(spokenDiagnosticChannel(nil), "Unassigned", "channel without a stream")
    expectEqual(spokenDiagnosticChannel(stream), "Stage", "channel of a stream without a known direction")
    stream.direction = .receive
    expectEqual(spokenDiagnosticChannel(stream), "Stage, input", "channel of a receive stream")
    stream.direction = .send
    expectEqual(spokenDiagnosticChannel(stream), "Stage, output", "channel of a send stream")
}
testSpokenRows()

expectEqual(spokenCheck(.checking), "Checking...", "check that is running")
expectEqual(spokenCheck(CheckResult(status: .ok, text: "Off")), "OK, Off", "check that passed")
expectEqual(spokenCheck(CheckResult(status: .warning, text: "On")), "Warning, On", "check with a warning")
expectEqual(spokenCheck(CheckResult(status: .error, text: "Driver not loaded")), "Error, Driver not loaded",
            "check that failed")
expectEqual(spokenTitle("PTP event (UDP 319):"), "PTP event (UDP 319)", "title with a colon")
expectEqual(spokenTitle("Locked"), "Locked", "title without a colon")
expectEqual(spokenSign("-250"), "minus 250", "negative offset")
expectEqual(spokenSign("250"), "250", "positive offset")
expectEqual(spokenSign("Unknown"), "Unknown", "value that is not a number")
expectEqual(spokenSeconds(0.5), "0.5 seconds", "half a second")
expectEqual(spokenSeconds(1), "1 second", "one second")

func expectTrue(_ condition: Bool, _ name: String) {
    if !condition {
        print("FAIL \(name)")
        failures += 1
    }
}

// start + count above 65535 must not trap (#277)
expectTrue(channelRangeEnd(start: UInt16.max, count: UInt16.max) == 131_070, "range end past UInt16")
expectEqual(channelRangeText(start: UInt16.max, count: UInt16.max), "65535 - 131069", "range text past UInt16")

// #126: what the Settings window stores reaches the rest of the app
func testAppSettings() {
    let suite = "AES67ManagerTests.\(UUID().uuidString)"
    guard let defaults = UserDefaults(suiteName: suite) else {
        expectTrue(false, "test settings created")
        return
    }
    defer { defaults.removePersistentDomain(forName: suite) }
    let settings = AppSettings(defaults: defaults)

    expectTrue(settings.isAutoRefreshOn, "auto-refresh is on when never set")
    expectTrue(settings.defaultPort == 5004, "port when never set")
    expectTrue(settings.defaultTTL == 32, "TTL when never set")

    defaults.set(false, forKey: "autoRefresh")
    defaults.set(6000, forKey: "defaultPort")
    defaults.set(5, forKey: "defaultMulticastTTL")
    expectTrue(!settings.isAutoRefreshOn, "auto-refresh turned off")
    expectTrue(settings.defaultPort == 6000, "port from Settings")
    expectTrue(settings.defaultTTL == 5, "TTL from Settings")

    // Older versions stored any number typed in the port field
    for port in [-1, 80, 70000] {
        defaults.set(port, forKey: "defaultPort")
        expectTrue(settings.defaultPort == 5004, "unusable port \(port)")
    }
    defaults.set(256, forKey: "defaultMulticastTTL")
    expectTrue(settings.defaultTTL == 32, "unusable TTL")
}
testAppSettings()

expectTrue(streamChannelCountProblem(0) != nil, "0 channels rejected")
expectTrue(streamChannelCountProblem(1) == nil, "1 channel accepted")
expectTrue(streamChannelCountProblem(128) == nil, "128 channels accepted")
expectTrue(streamChannelCountProblem(129) != nil, "129 channels rejected")

// Mappings: 0 channels and ranges past the device or UInt16 are rejected
func mapping(stream: UInt16, start: UInt16, count: UInt16) -> ChannelMappingInfo {
    ChannelMappingInfo(streamID: UUID(), streamName: "m", streamChannelCount: stream,
                       deviceChannelStart: start, deviceChannelCount: count)
}
expectTrue(mappingProblem(mapping(stream: 8, start: 0, count: 8)) == nil, "valid mapping")
expectTrue(mappingProblem(mapping(stream: 8, start: 120, count: 8)) == nil, "mapping ending at 127")
expectTrue(mappingProblem(mapping(stream: 8, start: 121, count: 8)) != nil, "mapping past 127")
expectTrue(mappingProblem(mapping(stream: 0, start: 0, count: 8)) != nil, "0 stream channels")
expectTrue(mappingProblem(mapping(stream: 8, start: 0, count: 0)) != nil, "0 device channels")
expectTrue(mappingProblem(mapping(stream: 8, start: UInt16.max, count: 8)) != nil, "mapping past UInt16")

// A saved config with a 0-channel stream and mapping loads without them (#277)
let goodID = "11111111-1111-1111-1111-111111111111"
let zeroID = "22222222-2222-2222-2222-222222222222"
let savedConfig = """
{
  "version": "1.0.7",
  "streams": [
    {"id": "\(goodID)", "name": "Good", "multicastIP": "239.1.1.1", "port": 5004,
     "encoding": "L24", "sampleRate": 48000, "numChannels": 8, "payloadType": 97, "ptpDomain": 0},
    {"id": "\(zeroID)", "name": "Empty", "multicastIP": "239.1.1.2", "port": 5004,
     "encoding": "L24", "sampleRate": 48000, "numChannels": 0, "payloadType": 97, "ptpDomain": 0}
  ],
  "mappings": [
    {"streamID": "\(goodID)", "streamName": "Good", "streamChannelCount": 8,
     "deviceChannelStart": 0, "deviceChannelCount": 8},
    {"streamID": "\(zeroID)", "streamName": "Empty", "streamChannelCount": 0,
     "deviceChannelStart": 8, "deviceChannelCount": 0},
    {"streamID": "\(goodID)", "streamName": "Overflow", "streamChannelCount": 8,
     "deviceChannelStart": 65535, "deviceChannelCount": 8}
  ]
}
"""
do {
    let decoded = try JSONDecoder().decode(DriverConfiguration.self, from: Data(savedConfig.utf8))
    let validated = validateConfiguration(decoded)
    expectTrue(validated.streams.map(\.name) == ["Good"], "0-channel stream skipped")
    expectTrue(validated.mappings.map(\.streamName) == ["Good"], "bad mappings skipped")
    expectTrue(validated.problems.count == 3, "one problem per skipped entry")
} catch {
    print("FAIL saved config decode: \(error)")
    failures += 1
}

// #126: a config edited by hand can't crash the app. Counts the app can't use
// are skipped, and numbers that don't fit make the file unreadable.
func testEditedChannelCounts() throws {
    func load(_ count: String) throws -> ValidatedConfiguration {
        let text = savedConfig.replacingOccurrences(of: "\"numChannels\": 8", with: "\"numChannels\": \(count)")
        return validateConfiguration(try JSONDecoder().decode(DriverConfiguration.self, from: Data(text.utf8)))
    }
    expectTrue(try load("128").streams.map(\.name) == ["Good"], "128 channels loaded")
    for count in ["0", "129", "65535"] {
        let config = try load(count)
        expectTrue(config.streams.isEmpty, "saved stream with \(count) channels skipped")
        expectTrue(config.problems.contains { $0.hasPrefix("Skipped stream \"Good\"") }, "\(count) channels reported")
    }
    for count in ["-1", "65536", "1.5"] {
        expectTrue((try? load(count)) == nil, "file with \(count) channels is unreadable")
    }
}
do {
    try testEditedChannelCounts()
} catch {
    expectTrue(false, "edited channel counts: \(error)")
}

// #630: a stream whose ID or direction can't be read stays, and the alert names it
func testUnreadableIDAndDirection() {
    func load(id: String, direction: String?) -> ValidatedConfiguration {
        var stream = StreamInfo(id: UUID(), name: "Good", multicastIP: "239.1.1.1", port: 5004,
                                encoding: "L24", sampleRate: 48000, numChannels: 8)
        stream.mapping = ChannelMappingInfo(stream, start: 0)
        var config = DriverConfiguration([stream])
        config.streams[0].id = id
        config.streams[0].direction = direction
        return validateConfiguration(config)
    }
    let idProblem = "Skipped ID \"x\" of stream \"Good\". Map its channels again if needed."
    let directionProblem = "Skipped direction \"Send\" of stream \"Good\". It now counts for inputs and outputs."

    expectTrue(load(id: "x", direction: "send").problems == [idProblem], "invalid ID reported")
    expectTrue(load(id: goodID, direction: "Send").problems == [directionProblem], "unknown direction reported")
    let fineDirections: [String?] = [nil, "send", "receive"]
    for direction in fineDirections {
        expectTrue(load(id: goodID, direction: direction).problems.isEmpty,
                   "direction \(direction ?? "missing") not reported")
    }

    let both = load(id: "x", direction: "Send")
    expectTrue(both.problems == [idProblem, directionProblem], "invalid ID and unknown direction reported")
    expectTrue(both.streams.map(\.name) == ["Good"], "stream with an invalid ID and unknown direction stays")

    let long = String(repeating: "x", count: 500)
    let short = String(repeating: "x", count: 40) + "..."
    expectTrue(load(id: long, direction: "a\nb").problems == [
        "Skipped ID \"\(short)\" of stream \"Good\". Map its channels again if needed.",
        "Skipped direction \"a b\" of stream \"Good\". It now counts for inputs and outputs."
    ], "a long ID and a line break don't stretch the alert")

    // The app saves the list after the alert, so the next launch has nothing to report
    let streams = both.streams.map { StreamInfo($0, mappings: both.mappings) }
    expectTrue(validateConfiguration(DriverConfiguration(streams)).problems.isEmpty, "reported once")
}
testUnreadableIDAndDirection()

// The same from the file's text, as the app reads it
func testIDAndDirectionInFile() throws {
    func problems(id: String, direction: String) throws -> [String] {
        let text = savedConfig.replacingOccurrences(
            of: "\"id\": \"\(goodID)\"", with: "\"id\": \"\(id)\", \"direction\": \"\(direction)\"")
        let config = try JSONDecoder().decode(DriverConfiguration.self, from: Data(text.utf8))
        return validateConfiguration(config).problems.filter {
            $0.hasPrefix("Skipped ID") || $0.hasPrefix("Skipped direction")
        }
    }
    let lowerCase = try problems(id: "abcdefab-cdef-abcd-efab-cdefabcdefab", direction: "send")
    expectTrue(lowerCase.isEmpty, "lower-case ID not reported")
    let wrong = try problems(id: "x", direction: "Send")
    expectTrue(wrong.count == 2, "invalid ID and unknown direction in the file reported")
}
do {
    try testIDAndDirectionInFile()
} catch {
    expectTrue(false, "ID and direction in the file: \(error)")
}

/// One stream for each mapping, all with the same direction
func mapped(_ mappings: [ChannelMappingInfo], _ direction: StreamDirection?) -> [StreamInfo] {
    mappings.map { mapping in
        StreamInfo(id: mapping.streamID, name: mapping.streamName, multicastIP: "239.0.0.9", port: 5004,
                   direction: direction, encoding: "L16", sampleRate: 48000, numChannels: mapping.streamChannelCount,
                   mapping: mapping)
    }
}
func receiving(_ mappings: [ChannelMappingInfo]) -> [StreamInfo] { mapped(mappings, .receive) }

// #165: a new stream takes the first free block, not the sum of all channel counts
func expectBlock(_ count: UInt16, _ mappings: [ChannelMappingInfo], _ expected: UInt16?, _ name: String) {
    let block = firstFreeChannelBlock(count: count, direction: .receive, streams: receiving(mappings))
    expectTrue(block == expected, "\(name): got \(String(describing: block))")
}
let low = mapping(stream: 8, start: 0, count: 8)
let second = mapping(stream: 8, start: 8, count: 8)
let high = mapping(stream: 8, start: 120, count: 8)
expectBlock(8, [], 0, "empty device")
expectBlock(8, [low, second], 16, "after the last mapping")
expectBlock(8, [second], 0, "block of a removed stream used again")
expectBlock(9, [second], 16, "gap one channel too small")
expectBlock(8, [mapping(stream: 8, start: 16, count: 8), low], 8, "gap between unsorted mappings")
expectBlock(8, [mapping(stream: 32, start: 0, count: 32), second], 32, "mapping inside another")
expectBlock(112, [low, high], 8, "gap filled exactly")
expectBlock(113, [low, high], nil, "no gap large enough")
expectBlock(1, [mapping(stream: 128, start: 0, count: 128)], nil, "full device")
expectBlock(8, [mapping(stream: 0, start: 4, count: 0)], 0, "mapping of 0 channels ignored")
expectBlock(0, [], nil, "0 channels")
expectTrue(noFreeBlockProblem(count: 112, direction: .receive, streams: receiving([low, high])) == nil,
           "no problem when a block is free")
expectEqual(noFreeBlockProblem(count: 113, direction: .receive, streams: receiving([low, high])) ?? "",
            "No 113 free device channels in a row are left", "no free block text")
expectEqual(noFreeBlockProblem(count: 1, direction: .receive,
                               streams: receiving([mapping(stream: 128, start: 0, count: 128)])) ?? "",
            "No free device channel is left", "no free channel text")

expectTrue(usedChannelCount([], direction: .receive) == 0, "no channels used")
expectTrue(usedChannelCount(receiving([low, high]), direction: .receive) == 16, "used channels of separate mappings")
expectTrue(usedChannelCount(receiving([low, mapping(stream: 8, start: 4, count: 8)]), direction: .receive) == 12,
           "shared channels count once")

expectTrue(mappingOverlaps(receiving([low, second, high])).isEmpty, "mappings side by side don't overlap")
expectTrue(mappingOverlaps(receiving([low, mapping(stream: 8, start: 4, count: 8), high])).map(\.text)
    == ["\"m\" and \"m\" both use device channels 4 - 7"], "overlap reported once")

// #542: the device numbers its inputs and outputs apart
func testChannelsPerDirection() {
    let all = mapping(stream: 128, start: 0, count: 128)
    func newStreamProblem(_ direction: StreamDirection, next streams: [StreamInfo]) -> AddStreamProblem? {
        let stream = StreamInfo(id: UUID(), name: "new", multicastIP: "239.0.0.1", port: 5004,
                                encoding: "L24", sampleRate: 48000, numChannels: 8)
        return addStreamProblem(stream, direction: direction, streams: streams, deviceRate: 48000)
    }
    func block(_ direction: StreamDirection?, next streams: [StreamInfo]) -> UInt16? {
        firstFreeChannelBlock(count: 8, direction: direction, streams: streams)
    }
    let full = AddStreamProblem.refused("No 8 free device channels in a row are left")
    let directions: [(StreamDirection, StreamDirection)] = [(.receive, .send), (.send, .receive)]
    for (used, other) in directions {
        expectTrue(newStreamProblem(other, next: mapped([all], used)) == nil, "\(other) stream when \(used) is full")
        expectTrue(newStreamProblem(used, next: mapped([all], used)) == full, "\(used) stream when \(used) is full")
        expectTrue(newStreamProblem(used, next: mapped([all], nil)) == full, "\(used) stream, unknown one uses all")
        expectTrue(block(other, next: mapped([low], used)) == 0, "first \(other) stream after a \(used) stream")
        expectTrue(block(used, next: mapped([low], used)) == 8, "second \(used) stream")
        expectTrue(block(used, next: mapped([low], nil)) == 8, "\(used) stream after an unknown one")
    }
    let both = mapped([low], .receive) + mapped([second], .send)
    expectTrue(block(nil, next: both) == 16, "unknown direction needs a block free both ways")

    // Channels 4 - 11 out, next to 0 - 7 in
    let shifted = mapping(stream: 8, start: 4, count: 8)
    let pair = mapped([low], .receive) + mapped([shifted], .send)
    expectTrue(mappingOverlaps(pair).isEmpty, "an input and an output don't overlap")
    expectTrue(mappingOverlaps(mapped([low, shifted], .send)).count == 1, "two send streams overlap")
    expectTrue(mappingOverlaps(mapped([low, shifted], nil)).count == 1, "two unknown directions overlap")
    expectTrue(mappingOverlaps(mapped([low], .receive) + mapped([shifted], nil)).count == 1,
               "an input and an unknown direction overlap")

    let three = pair + mapped([high], .send)
    expectTrue(usedChannelCount(three, direction: .receive) == 8, "used inputs")
    expectTrue(usedChannelCount(three, direction: .send) == 16, "used outputs")
    expectTrue(usedChannelCount(mapped([low], nil), direction: .receive) == 8, "unknown direction counts as input")
    expectTrue(usedChannelCount(mapped([low], nil), direction: .send) == 8, "unknown direction counts as output")

    func id(_ channel: Int, _ direction: StreamDirection) -> UUID? {
        streamOnChannel(channel, direction: direction, streams: pair)?.id
    }
    expectTrue(id(5, .receive) == low.streamID, "stream on input 5")
    expectTrue(id(5, .send) == shifted.streamID, "stream on output 5")
    expectTrue(id(3, .send) == nil && id(12, .send) == nil, "outputs either side are free")
    expectTrue(id(8, .receive) == nil, "input after the last one is free")
}
testChannelsPerDirection()

// #451: the launch alert shows an overlap once, until it changes
func testOverlapsAtLaunch() {
    let suite = "AES67ManagerTests.\(UUID().uuidString)"
    guard let defaults = UserDefaults(suiteName: suite) else {
        expectTrue(false, "test settings created")
        return
    }
    defer { defaults.removePersistentDomain(forName: suite) }
    func shown(_ mappings: [ChannelMappingInfo]) -> Int {
        overlapsToShowAtLaunch(receiving(mappings), defaults: defaults).count
    }

    var other = mapping(stream: 8, start: 4, count: 8)
    let third = mapping(stream: 8, start: 124, count: 4)
    expectTrue(shown([low, second, high]) == 0, "no overlap")
    expectTrue(shown([low, other]) == 1, "new overlap shown")
    expectTrue(shown([low, other]) == 0, "same overlap not shown again")
    expectTrue(shown([other, low]) == 0, "order of the streams doesn't matter")
    other.deviceChannelStart = 6
    expectTrue(shown([low, other]) == 1, "changed overlap shown")
    expectTrue(shown([low, other, high, third]) == 2, "all shown when one is new")
    expectTrue(shown([low, other]) == 0, "nothing shown when one is fixed")
    expectTrue(shown([low]) == 0, "all fixed")
    expectTrue(shown([low, other]) == 1, "overlap that came back shown")
}
testOverlapsAtLaunch()

// #615: mapping or clearing several streams is one change to the list
func testMappingAll() {
    let streams = mapped([low, high], .send) + mapped([second], .receive)
    let ids = streams.map(\.id)
    let cleared = unmapped(streams, streamIDs: ids)
    expectTrue(cleared.map(\.id) == ids && cleared.allSatisfy { $0.mapping == nil }, "all mappings cleared")
    let one = unmapped(streams, streamIDs: [ids[1]])
    expectTrue(one.map { $0.mapping == nil } == [false, true, false], "one mapping cleared")

    func starts(_ streams: [StreamInfo]) -> [UInt16?] { streams.map { $0.mapping?.deviceChannelStart } }
    let all = autoMapped(cleared, streamIDs: ids)
    expectTrue(starts(all.streams) == [0, 8, 0], "each stream after the one before it")
    expectTrue(all.mappedCount == 3 && all.problems.isEmpty, "all streams mapped")
    expectTrue(starts(autoMapped(one, streamIDs: [ids[1]]).streams) == [0, 8, 8], "only the given stream mapped")

    var wide = cleared
    wide[0].numChannels = 121
    let partly = autoMapped(wide, streamIDs: ids)
    expectTrue(starts(partly.streams) == [0, nil, 0] && partly.mappedCount == 2, "one stream finds no block")
    expectTrue(partly.problems == ["\"m\": No 8 free device channels in a row are left"], "stream without a block")
}
testMappingAll()

// #100: send packets at the driver's per-rate limits, L24 in 1 ms packets, and
// never more than the 8 channels of a send stream (#615)
let sendLimits: [(UInt32, UInt16)] = [(88200, 5), (96000, 5),
                                      (176400, 2), (192000, 2), (352800, 1), (384000, 1)]
for (rate, most) in sendLimits {
    expectTrue(packetSizeProblem(channels: most, sampleRate: rate, encoding: "L24", direction: .send) == nil,
               "\(most) send channels at \(rate) Hz accepted")
    let problem = packetSizeProblem(channels: most + 1, sampleRate: rate, encoding: "L24", direction: .send)
    expectTrue(problem?.contains("The most is \(most).") == true, "\(most + 1) send channels at \(rate) Hz refused")
}
expectEqual(packetSizeProblem(channels: 16, sampleRate: 48000, encoding: "L24", direction: .send) ?? "",
            "16 channels don't fit in one packet at 48 kHz. The most is 8. Use two or more send streams. " +
                "Streams of 8 channels work with every AES67 receiver.",
            "send packet error text")
expectTrue(packetSizeProblem(channels: 11, sampleRate: 44100, encoding: "L24", direction: .send)?
    .contains("at 44.1 kHz") == true, "44.1 kHz written as such")

// #615: 9 to 15 channels fit in a packet, but the driver sends at most 8
func testSendChannels() {
    func problem(_ channels: UInt16, _ encoding: String, _ rate: UInt32, _ direction: StreamDirection)
        -> AddStreamProblem? {
        let stream = StreamInfo(id: UUID(), name: "new", multicastIP: "239.0.0.1", port: 5004,
                                encoding: encoding, sampleRate: rate, numChannels: channels)
        return addStreamProblem(stream, direction: direction, streams: [], deviceRate: Double(rate))
    }
    let tooMany = AddStreamProblem.refused(
        "A send stream carries at most 8 channels. Use two or more send streams.")
    for rate: UInt32 in [44100, 48000] {
        for (encoding, most) in [("L24", 10), ("L16", 15)] as [(String, UInt16)] {
            expectTrue(problem(8, encoding, rate, .send) == nil, "send 8 channels of \(encoding) at \(rate) Hz")
            for channels in 9...most {
                expectTrue(problem(channels, encoding, rate, .send) == tooMany,
                           "\(channels) send channels of \(encoding) at \(rate) Hz refused")
                expectTrue(problem(channels, encoding, rate, .receive) == nil,
                           "receive \(channels) channels of \(encoding) at \(rate) Hz")
            }
        }
    }

    // One saved by an older version still loads, and can be mapped again
    var old = StreamInfo(id: UUID(), name: "old", multicastIP: "239.0.0.1", port: 5004, direction: .send,
                         encoding: "L24", sampleRate: 48000, numChannels: 10)
    old.mapping = ChannelMappingInfo(old, start: 4)
    let loaded = validateConfiguration(DriverConfiguration([old]))
    expectTrue(loaded.streams.count == 1 && loaded.mappings.count == 1 && loaded.problems.isEmpty,
               "saved send stream of 10 channels loads")
    let again = autoMapped(unmapped([old], streamIDs: [old.id]), streamIDs: [old.id])
    expectTrue(again.streams.first?.mapping?.deviceChannelCount == 10, "saved send stream of 10 channels mapped again")
}
testSendChannels()

// #100: receive streams up to the 1500 bytes the driver receives, L16 and L24
let receiveCases: [(String, Double, UInt16)] = [("L24", 0.25, 41), ("L16", 0.125, 125), ("L24", 1, 10), ("L16", 1, 15)]
for (encoding, ptime, most) in receiveCases {
    expectTrue(packetSizeProblem(channels: most, sampleRate: 48000, encoding: encoding, packetTimeMs: ptime,
                                 direction: .receive) == nil,
               "\(most) receive channels of \(encoding) in \(ptime) ms accepted")
    let problem = packetSizeProblem(channels: most + 1, sampleRate: 48000, encoding: encoding, packetTimeMs: ptime,
                                    direction: .receive)
    expectTrue(problem?.contains("at most 1500") == true && problem?.contains("The most is \(most).") == true,
               "\(most + 1) receive channels of \(encoding) in \(ptime) ms refused")
}
// 1 ms at 44.1 kHz is 44 or 45 frames: the 45-frame packets must fit
let oddProblem = packetSizeProblem(channels: 17, sampleRate: 44100, encoding: "L16", direction: .receive)
expectTrue(oddProblem?.contains("1530 bytes") == true && oddProblem?.contains("The most is 16.") == true,
           "17 receive channels of L16 at 44.1 kHz refused on the 45-frame packet")
expectTrue(packetSizeProblem(channels: 16, sampleRate: 44100, encoding: "L16", direction: .receive) == nil,
           "16 receive channels of L16 at 44.1 kHz accepted")
expectTrue(packetSizeProblem(channels: 6, sampleRate: 96000, encoding: "L24", direction: .send)?
    .contains("8 channels") == false, "a 96 kHz send refusal doesn't suggest 8 channels")
expectTrue(parsePacketTime("a=ptime:0.250", sampleRate: 48000) == 0.25, "ptime 0.250 parsed")
expectTrue(parsePacketTime("ptime:4", sampleRate: 48000) == 4, "ptime 4 parsed")
expectTrue(parsePacketTime("a=ptime:x", sampleRate: 48000) == nil, "bad ptime ignored")
// Values that would overflow the frame counts are ignored, and never trap
expectTrue(parsePacketTime("a=ptime:1e300", sampleRate: 48000) == nil, "ptime 1e300 ignored")
expectTrue(parsePacketTime("a=ptime:0", sampleRate: 48000) == nil, "ptime 0 ignored")
expectTrue(parsePacketTime("a=ptime:-1", sampleRate: 48000) == nil, "negative ptime ignored")
expectTrue(parsePacketTime("a=ptime:20", sampleRate: 48000) == nil, "ptime over 512 frames ignored")
expectTrue(parsePacketTime("a=ptime:10", sampleRate: 48000) == 10, "ptime of 480 frames parsed")
for ms in [1e300, 0, -1, Double.infinity] {
    expectTrue(packetSizeProblem(channels: 2, sampleRate: 48000, encoding: "L24", packetTimeMs: ms,
                                 direction: .receive) == nil,
               "ptime \(ms) counts as 1 ms in the packet check")
}

// The receive message, word for word as the driver writes it
expectEqual(packetSizeProblem(channels: 17, sampleRate: 44100, encoding: "L16", direction: .receive) ?? "",
            "17 channels don't fit in one packet at 44.1 kHz. Its packets carry 1530 bytes of audio and the " +
                "driver receives at most 1500. The most is 16.",
            "receive packet error text")

// #164: the saved configuration is never lost
func savedStream(_ name: String, ttl: UInt8 = 32) -> StreamConfig {
    StreamConfig(StreamInfo(id: UUID(), name: name, multicastIP: "239.1.1.1", port: 5004, ttl: ttl,
                            encoding: "L24", sampleRate: 48000, numChannels: 2))
}

func problem(_ body: () throws -> Void) -> ConfigurationProblem? {
    do {
        try body()
        return nil
    } catch {
        return error as? ConfigurationProblem
    }
}

func isUnreadable(_ problem: ConfigurationProblem?) -> Bool {
    if case .unreadable = problem { return true }
    return false
}

func testConfigurationStore(in folder: URL) throws {
    let url = folder.appendingPathComponent("AES67Driver/config.json")
    func text(_ file: URL) -> String? { try? String(contentsOf: file, encoding: .utf8) }
    func put(_ content: String) throws { try content.write(to: url, atomically: true, encoding: .utf8) }

    // No file yet: loads nothing, and the first save makes the folder
    var store = ConfigurationStore(url: url)
    expectTrue(try store.load() == nil, "no file loads as nothing")
    try store.save(DriverConfiguration(streams: [savedStream("First", ttl: 5)]))
    expectTrue(text(store.backupURL) == nil, "no backup of a file that wasn't there")
    let first = try store.load()
    expectTrue(first?.schemaVersion == DriverConfiguration.currentSchemaVersion, "schema version saved")
    expectTrue(first?.streams.first.map { StreamInfo($0, mappings: []).ttl } == 5, "TTL kept")

    // The next save keeps the previous file as the backup
    let firstText = text(url)
    try store.save(DriverConfiguration(streams: [savedStream("Second")]))
    expectTrue(firstText != nil && text(store.backupURL) == firstText, "backup is the previous file")

    // A file from before the schema version loads, with the default TTL and its mapping
    try put(savedConfig)
    let old = try store.load()
    expectTrue(old?.streams.count == 2, "older file loads")
    let oldStream = old.flatMap { config in config.streams.first.map { StreamInfo($0, mappings: config.mappings) } }
    expectTrue(oldStream?.ttl == 32, "older file gets TTL 32")
    expectTrue(oldStream != nil && oldStream?.direction == nil, "older file has no direction")
    expectTrue(oldStream?.packetTimeMs == 1, "older file gets a packet time of 1 ms")
    expectTrue(oldStream?.mapping?.streamName == "Good", "older file keeps its mapping")
    expectTrue(text(url) == savedConfig, "loading doesn't change the file")

    // A file with a missing entry stays as it is, and so does the backup
    let backup = text(store.backupURL)
    let damaged = savedConfig.replacingOccurrences(of: "\"payloadType\": 97, ", with: "")
    try put(damaged)
    expectTrue(isUnreadable(problem { _ = try store.load() }), "damaged file reported")
    expectTrue(isUnreadable(problem { try store.save(DriverConfiguration()) }), "save over damaged file refused")
    expectTrue(text(url) == damaged && text(store.backupURL) == backup, "damaged file and backup unchanged")

    // Repaired while the app is open: the app hasn't loaded it, so it still stays
    try put(savedConfig)
    expectTrue(isUnreadable(problem { try store.save(DriverConfiguration()) }), "save over repaired file refused")
    expectTrue(text(url) == savedConfig, "repaired file unchanged")

    // Starting over keeps every file set aside
    try put(damaged)
    let aside = try store.setAside()
    try store.save(DriverConfiguration(streams: [savedStream("New")]))
    expectTrue(text(aside) == damaged, "damaged file kept under another name")
    expectTrue(try store.load()?.streams.map(\.name) == ["New"], "new file saved after starting over")
    try put("")
    expectTrue(isUnreadable(problem { try store.save(DriverConfiguration()) }), "file damaged after loading stays")
    let secondAside = try store.setAside()
    expectTrue(secondAside != aside && text(aside) == damaged, "first file set aside not replaced")

    // A newer file stays, also when it appears after loading or can't be decoded here
    try store.save(DriverConfiguration())
    _ = try store.load()
    let newer = "{\"schemaVersion\": 99, \"streams\": {}}"
    try put(newer)
    expectTrue(problem { try store.save(DriverConfiguration()) } == .newerVersion(99), "save over newer file refused")
    expectTrue(problem { _ = try store.load() } == .newerVersion(99), "newer file reported")
    expectTrue(text(url) == newer, "newer file unchanged")

    // Once the user has moved the file away, saving works again
    try FileManager.default.removeItem(at: url)
    expectTrue(problem { try store.save(DriverConfiguration()) } == nil && text(url) != nil, "save after file moved")
}

// #476: the direction is saved, and a file without a known one still opens
func testSavedDirection(in folder: URL) throws {
    let url = folder.appendingPathComponent("direction.json")
    var store = ConfigurationStore(url: url)
    let directions: [StreamDirection?] = [.send, .receive, nil]
    let streams = directions.map { direction -> StreamInfo in
        var stream = StreamInfo(savedStream("Stream"), mappings: [])
        stream.direction = direction
        return stream
    }
    func loadedDirections() throws -> [StreamDirection?] {
        let saved = try store.load()?.streams ?? []
        return saved.map { StreamInfo($0, mappings: []).direction }
    }

    try store.save(DriverConfiguration(streams))
    expectTrue(try loadedDirections() == directions, "directions kept")

    let text = try String(contentsOf: url, encoding: .utf8)
    try text.replacingOccurrences(of: "\"send\"", with: "\"other\"").write(to: url, atomically: true, encoding: .utf8)
    expectTrue(try loadedDirections() == [nil, .receive, nil], "direction that this app does not know")
}

// #166: a stream whose save is refused is not added, so nothing reports it as added
func testAddRefused(in folder: URL) throws {
    let url = folder.appendingPathComponent("refused.json")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    try "damaged".write(to: url, atomically: true, encoding: .utf8)
    var store = ConfigurationStore(url: url)
    var streams: [StreamInfo] = []
    let stream = StreamInfo(savedStream("Added"), mappings: [])

    expectTrue(isUnreadable(problem { try store.add(stream, to: &streams) }), "refused save reported")
    expectTrue(streams.isEmpty, "stream not added when the save is refused")
    expectTrue(try String(contentsOf: url, encoding: .utf8) == "damaged", "file unchanged by a refused add")

    try store.setAside()
    try store.add(stream, to: &streams)
    expectTrue(streams.map(\.name) == ["Added"], "stream added after starting over")
    expectTrue(try store.load()?.streams.map(\.name) == ["Added"], "added stream saved")
}

// #615: a change shows only once it is saved, and a later save doesn't write
// one that failed
func testChangeRefused(in folder: URL) throws {
    let url = folder.appendingPathComponent("changes.json")
    var store = ConfigurationStore(url: url)
    func text() throws -> String { try String(contentsOf: url, encoding: .utf8) }
    func savedNames() throws -> [String]? { try store.load()?.streams.map(\.name) }

    var streams = ["A", "B", "C"].enumerated().map { index, name -> StreamInfo in
        var stream = StreamInfo(savedStream(name), mappings: [])
        stream.mapping = ChannelMappingInfo(stream, start: UInt16(index * 2))
        return stream
    }
    let all = streams
    try store.save(DriverConfiguration(streams))
    let saved = try text()

    // The file is damaged while the app is open: nothing changes
    try "damaged".write(to: url, atomically: true, encoding: .utf8)
    expectTrue(isUnreadable(problem { try store.replace(&streams, with: Array(all.dropFirst())) }), "removal refused")
    expectTrue(streams.map(\.name) == ["A", "B", "C"], "stream stays when its removal isn't saved")
    expectTrue(isUnreadable(problem { try store.replace(&streams, with: unmapped(all, streamIDs: all.map(\.id))) }),
               "clearing refused")
    expectTrue(streams.allSatisfy { $0.mapping != nil }, "mappings stay when clearing them isn't saved")
    expectTrue(try text() == "damaged", "file unchanged by refused changes")

    // Repaired: another change saves only itself, and the removal works when tried again
    try saved.write(to: url, atomically: true, encoding: .utf8)
    try store.replace(&streams, with: unmapped(all, streamIDs: [all[1].id]))
    expectTrue(try savedNames() == ["A", "B", "C"], "refused removal not saved later")
    try store.replace(&streams, with: Array(all.dropFirst()))
    expectTrue(streams.map(\.name) == ["B", "C"], "stream removed")
    expectTrue(try savedNames() == ["B", "C"], "removal saved")

    // Clearing all mappings is one save, so the backup has every one of them
    try store.replace(&streams, with: all)
    try store.replace(&streams, with: unmapped(all, streamIDs: all.map(\.id)))
    expectTrue(try store.load()?.mappings.isEmpty == true, "cleared mappings saved")
    let backup = try JSONDecoder().decode(DriverConfiguration.self, from: Data(contentsOf: store.backupURL))
    expectTrue(backup.mappings.map(\.streamName) == ["A", "B", "C"], "backup has all mappings")
}

// #615: the device's rate changes only for a stream that is saved
func testAddWithNewRate(in folder: URL) throws {
    let url = folder.appendingPathComponent("rate.json")
    var store = ConfigurationStore(url: url)
    var streams = [StreamInfo(savedStream("First"), mappings: [])]
    try store.save(DriverConfiguration(streams))
    let stream = StreamInfo(savedStream("Added"), mappings: [])
    var rateChanges = 0

    let saved = try String(contentsOf: url, encoding: .utf8)
    try "damaged".write(to: url, atomically: true, encoding: .utf8)
    expectTrue(isUnreadable(problem {
        try store.add(stream, to: &streams, changeRate: { rateChanges += 1; return true })
    }), "add refused")
    expectTrue(rateChanges == 0 && streams.count == 1, "rate kept when the stream isn't saved")

    try saved.write(to: url, atomically: true, encoding: .utf8)
    expectTrue(try store.add(stream, to: &streams, changeRate: { false }) == .rateRefused, "rate refused by the device")
    expectTrue(streams.map(\.name) == ["First"], "stream not added without its rate")
    expectTrue(try store.load()?.streams.map(\.name) == ["First"], "stream not saved without its rate")
    expectTrue(try String(contentsOf: store.backupURL, encoding: .utf8) == saved,
               "backup doesn't have the stream that wasn't added")

    // The file is damaged between the two saves: the stream stays, and the list says so
    var kept = streams
    expectTrue(try store.add(stream, to: &kept, changeRate: {
        try? "damaged".write(to: url, atomically: true, encoding: .utf8)
        return false
    }) == .addedWithoutRate, "stream can't be taken out again")
    expectTrue(kept.map(\.name) == ["First", "Added"], "stream that is still saved stays in the list")
    try saved.write(to: url, atomically: true, encoding: .utf8)

    expectTrue(try store.add(stream, to: &streams, changeRate: { rateChanges += 1; return true }) == .added,
               "stream added")
    expectTrue(rateChanges == 1 && streams.map(\.name) == ["First", "Added"], "rate changed once")
}

let testFolder = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString)")
do {
    try testConfigurationStore(in: testFolder)
    try testSavedDirection(in: testFolder)
    try testAddRefused(in: testFolder)
    try testChangeRefused(in: testFolder)
    try testAddWithNewRate(in: testFolder)
} catch {
    print("FAIL configuration store: \(error)")
    failures += 1
}
try? FileManager.default.removeItem(at: testFolder)

// #166: a refused bind is a permission problem, never reported as a firewall
expectTrue(PortState(bindError: 0) == .free, "bind worked")
expectTrue(PortState(bindError: EADDRINUSE) == .inUse, "port in use")
expectEqual(PortState(bindError: EACCES).text, "No permission", "EACCES text")
expectTrue(PortState(bindError: EADDRNOTAVAIL) == .failed(EADDRNOTAVAIL), "other bind error")

func testPortInUse() {
    let holder = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
    defer { close(holder) }
    var address = sockaddr_in()
    address.sin_family = sa_family_t(AF_INET)
    var length = socklen_t(MemoryLayout<sockaddr_in>.size)
    let isBound = withUnsafeMutablePointer(to: &address) { pointer in
        pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            bind(holder, $0, length) == 0 && getsockname(holder, $0, &length) == 0
        }
    }
    expectTrue(isBound, "test socket bound")
    expectTrue(checkUDPPort(UInt16(bigEndian: address.sin_port)) == .inUse, "port held by another socket")
}
testPortInUse()

// #166: what osascript says after asking for the password
func restartResult(_ status: Int32, _ errorText: String) -> RestartOutcome {
    restartOutcome(CommandResult(status: status, errorText: errorText))
}
expectTrue(restartResult(0, "") == .restarted, "restart worked")
expectTrue(restartResult(1, "0:66: execution error: User canceled. (-128)\n") == .cancelled, "password cancelled")
expectTrue(restartResult(1, "0:66: execution error: No matching processes were found (1)\n")
    == .failed("No matching processes were found (1)"), "restart error text")
expectTrue(restartResult(1, "") == .failed("Exit code 1"), "restart error without text")
do {
    let result = try runCommand("/bin/sh", ["-c", "echo problem >&2; exit 3"])
    expectTrue(result.status == 3 && result.errorText == "problem\n", "command status and error text")
} catch {
    expectTrue(false, "command ran: \(error)")
}
expectTrue((try? runCommand("/nonexistent", [])) == nil, "missing command throws")

expectEqual(sampleRateProblem(streamRate: 48000, deviceRate: 44100),
            "The stream is 48 kHz and the device is 44.1 kHz", "sample rate problem text")

// #163: one parser for every SDP import. It keeps what the sender wrote, and
// refuses what the driver can't play.
let riedelSDP = """
v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=Riedel Artist IFB
i=Intercom Feed Back 8 Channels
t=0 0
a=clock-domain:PTPv2 0
m=audio 5006 RTP/AVP 96
c=IN IP4 239.69.83.171/15
a=rtpmap:96 L16/96000/6
a=ptime:0.25
a=ts-refclk:ptp=IEEE1588-2008:00-1B-21-AC-B5-4F:domain-nmbr=3
"""

func testSDPFields() throws {
    let parsed = try parseSDP(riedelSDP.replacingOccurrences(of: "\n", with: "\r\n"), fallbackName: "file")
    // Through the saved form, as the app keeps it
    let stream = StreamInfo(StreamConfig(parsed), mappings: [])
    expectEqual(stream.name, "Riedel Artist IFB", "SDP name")
    expectEqual(stream.description ?? "", "Intercom Feed Back 8 Channels", "SDP description")
    expectEqual(stream.multicastIP, "239.69.83.171", "SDP address")
    expectTrue(stream.port == 5006, "SDP port")
    expectTrue(stream.ttl == 15, "SDP TTL")
    expectTrue(stream.payloadType == 96, "SDP payload type")
    expectTrue(stream.ptpDomain == 3, "SDP PTP domain")
    expectEqual(stream.encoding, "L16", "SDP encoding")
    expectTrue(stream.sampleRate == 96000 && stream.numChannels == 6, "SDP rate and channels")
    expectTrue(stream.packetTimeMs == 0.25, "SDP packet time")
}

/// The Riedel SDP with `old` replaced by `new`
func editedSDP(_ old: String, _ new: String) throws -> StreamInfo {
    expectTrue(riedelSDP.contains(old), "test SDP has \(old)")
    return try parseSDP(riedelSDP.replacingOccurrences(of: old, with: new), fallbackName: "file")
}

func testSDPVariants() throws {
    expectEqual(try editedSDP("s=Riedel Artist IFB", "s=-").name, "file", "SDP without a name")
    expectTrue(try editedSDP("/15", "").ttl == 32, "SDP without a TTL")
    expectTrue(try editedSDP("96000/6", "96000").numChannels == 1, "no channel count means 1")
    expectTrue(try editedSDP("a=ptime:0.25", "a=maxptime:4").packetTimeMs == 1, "SDP without a packet time")

    // The format of another payload type, and later sections, are not the stream's
    let otherFormat = try editedSDP("a=rtpmap:96", "a=rtpmap:97 L24/48000/2\na=rtpmap:96")
    expectTrue(otherFormat.encoding == "L16" && otherFormat.numChannels == 6, "format of the m= line's payload type")
    let second = "\nm=audio 6000 RTP/AVP 98\nc=IN IP4 239.9.9.9/1\na=rtpmap:98 L24/48000/2"
    let first = try parseSDP(riedelSDP + second, fallbackName: "file")
    expectTrue(first.port == 5006 && first.multicastIP == "239.69.83.171" && first.payloadType == 96,
               "first audio section used")
    let video = try editedSDP("m=audio", "m=video 7000 RTP/AVP 99\nc=IN IP4 239.8.8.8/2\nm=audio")
    expectTrue(video.port == 5006 && video.ttl == 15, "video section skipped")

    // PTP domains, as senders write them
    let clock = "ptp=IEEE1588-2008:00-1B-21-AC-B5-4F:domain-nmbr=3"
    let domains: [(String, Int)] = [
        ("ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:5", 5),
        ("ptp=IEEE1588-2019:00:1D:C1:D1:7B:F3:12", 12),
        ("ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3", 0),
        ("localmac=00-1B-21-AC-B5-4F", 0)
    ]
    for (text, domain) in domains {
        expectTrue(try editedSDP(clock, text).ptpDomain == domain, "PTP domain of \(text)")
    }
    let clockDomain = riedelSDP.replacingOccurrences(of: "a=ts-refclk:" + clock, with: "")
    expectTrue(try parseSDP(clockDomain, fallbackName: "").ptpDomain == 0, "PTPv2 0 is domain 0")
    expectTrue(try parseSDP(clockDomain.replacingOccurrences(of: "PTPv2 0", with: "PTPv2 7"), fallbackName: "")
        .ptpDomain == 7, "PTPv2 7 is domain 7")
}

// #615: the packet time as the driver reads it. testPacketTimeWithRange in
// Tests/TestSDPParser.cpp has these cases too.
func testPacketTimeForms() throws {
    // The rate, the lines, and the packet time, or nil when the SDP is refused
    let cases: [(String, String, Double?)] = [
        ("48000", "a=ptime 0.125", 0.125),
        ("48000", "a=ptime\t0.125\na=framecount:1-12", 0.125),
        ("48000", "a=ptime 0.25:", 0.25),
        ("48000", "a=ptime 0.25::", 1),
        ("48000", "a=ptime fast", 1),
        ("48000", "a=framecount:1-48", 1),
        ("48000", "a=framecount: 48 - 192", 1),
        ("48000", "a=framecount:48-1", 1),
        ("48000", "a=framecount:6-12", nil),
        ("48000", "a=framecount:64-128", nil),
        ("48000", "a=ptime fast\na=framecount:1-12", nil),
        ("48000", "a=framecount:1-12\na=framecount:48", 1),
        ("48000", "a=framecount:48\na=framecount:1-12", nil),
        ("96000", "a=framecount:1-48", nil),
        ("96000", "a=framecount:1-96", 1),
        ("44100", "a=framecount:1-44", 1),
        ("44100", "a=framecount:48-64", 1),
        ("44100", "a=framecount:1-16", nil)
    ]
    for (rate, lines, expected) in cases {
        let text = riedelSDP.replacingOccurrences(of: "L16/96000/6", with: "L16/\(rate)/2")
            .replacingOccurrences(of: "a=ptime:0.25", with: lines)
        let packetTime = try? parseSDP(text, fallbackName: "file").packetTimeMs
        expectTrue(packetTime == expected, "\(lines) at \(rate) Hz: got \(String(describing: packetTime))")
    }
}
expectSDPProblem("a=ptime:0.25", "a=framecount:6-12", .packetTime("a=framecount:6-12"))
expectSDPProblem("a=ptime:0.25", "a=ptime 20", .packetTime("20"))

// #472: lines before m= count unless the audio section has its own
func testSessionLevelLines() throws {
    let connection = "c=IN IP4 239.69.83.171/15"
    let early = try parseSDP(riedelSDP
        .replacingOccurrences(of: connection + "\n", with: "")
        .replacingOccurrences(of: "a=ptime:0.25\n", with: "")
        .replacingOccurrences(of: "t=0 0", with: connection + "\nt=0 0\na=ptime:0.25"), fallbackName: "file")
    expectTrue(early.multicastIP == "239.69.83.171" && early.ttl == 15, "session level address and TTL")
    expectTrue(early.packetTimeMs == 0.25, "session level packet time")
    let both = try editedSDP("t=0 0", "c=IN IP4 239.7.7.7/3\nt=0 0\na=ptime:4")
    expectTrue(both.multicastIP == "239.69.83.171" && both.ttl == 15, "audio section's address comes first")
    expectTrue(both.packetTimeMs == 0.25, "audio section's packet time comes first")
}

func expectSDPProblem(_ old: String, _ new: String, _ expected: SDPProblem) {
    do {
        _ = try editedSDP(old, new)
        expectTrue(false, "SDP with \"\(new)\" refused")
    } catch {
        expectTrue(error as? SDPProblem == expected, "SDP with \"\(new)\": got \(error)")
    }
}
expectSDPProblem(riedelSDP, " \n", .empty)
expectSDPProblem("m=audio", "m=video", .noAudio)
expectSDPProblem("5006", "0", .audioDisabled)
expectSDPProblem("5006", "70000", .port("70000"))
expectSDPProblem("AVP 96", "AVP 10", .payloadType("10"))
expectSDPProblem("AVP 96", "AVP 97", .noFormat)
expectSDPProblem("L16", "AM824", .encoding("AM824"))
expectSDPProblem("L16", "opus", .encoding("opus"))
expectSDPProblem("L16", "L20", .encoding("L20"))
expectSDPProblem("96000", "0", .sampleRate("0"))
expectSDPProblem("96000/6", "96000/x", .channelCount("x"))
expectSDPProblem("c=IN IP4 239.69.83.171/15", "", .noAddress)
expectSDPProblem("239.69.83.171", "239.69.83", .address("239.69.83"))
expectSDPProblem("/15", "/300", .ttl("300"))
for packetTime in ["20", "0", "-1", "x", ""] {
    expectSDPProblem("a=ptime:0.25", "a=ptime:" + packetTime, .packetTime(packetTime))
}
expectSDPProblem("nmbr=3", "nmbr=300", .ptpDomain("300"))
expectEqual(SDPProblem.audioDisabled.localizedDescription, "The audio in the SDP is turned off (port 0)",
            "SDP problem text")

// #451: the rate is the last thing to stop a stream, so the app offers a new
// device rate only when the stream can then be added
func testAddStreamProblem() throws {
    let imported = try parseSDP(riedelSDP, fallbackName: "file")
    func problem(_ stream: StreamInfo, used: UInt16, deviceRate: Double?) -> AddStreamProblem? {
        let other = StreamInfo(id: UUID(), name: "other", multicastIP: "239.0.0.1", port: 5004, direction: .receive,
                               encoding: "L16", sampleRate: 96000, numChannels: used,
                               mapping: mapping(stream: used, start: 0, count: used))
        return addStreamProblem(stream, direction: .receive, streams: [other], deviceRate: deviceRate)
    }
    expectTrue(problem(imported, used: 122, deviceRate: 96000) == nil, "stream fits")
    expectTrue(problem(imported, used: 122, deviceRate: 48000)
        == .sampleRateMismatch(streamRate: 96000, deviceRate: 48000), "only the rate differs")
    // #615: without a driver there is no rate to differ from. The other rules stay.
    expectTrue(problem(imported, used: 122, deviceRate: nil) == nil, "any rate without a driver")
    expectTrue(problem(imported, used: 123, deviceRate: nil)
        == .refused("No 6 free device channels in a row are left"), "no free channels without a driver")
    expectTrue(problem(imported, used: 123, deviceRate: 48000)
        == .refused("No 6 free device channels in a row are left"), "no free channels, whatever the rate")
    var empty = imported
    empty.numChannels = 0
    expectTrue(problem(empty, used: 8, deviceRate: 48000) == .refused("Stream has 0 channels"), "0 channels (#277)")
    var large = imported
    large.numChannels = 64
    guard case .refused = problem(large, used: 8, deviceRate: 48000) else {
        expectTrue(false, "packets too large, whatever the rate")
        return
    }
}

// #505: every way to add a stream checks its address and port
func testAddressAndPort() throws {
    for address in ["224.0.0.0", "239.0.0.1", "239.255.255.255"] {
        expectTrue(streamAddressProblem(address, direction: .send) == nil, "send to \(address)")
        expectTrue(streamAddressProblem(address, direction: .receive) == nil, "receive \(address)")
    }
    for address in ["hello", "", "239.0.0", "239.0.0.256", "239.0.0.1 ", "+239.0.0.1", "239.0.0.1/32"] {
        for direction in [StreamDirection.send, .receive] {
            expectEqual(streamAddressProblem(address, direction: direction) ?? "nil", "Invalid address: \(address)",
                        "\(direction) \"\(address)\"")
        }
    }
    // The driver receives unicast streams. The app sends to multicast groups only.
    expectTrue(streamAddressProblem("192.168.1.20", direction: .receive) == nil, "receive unicast")
    expectEqual(streamAddressProblem("192.168.1.20", direction: .send) ?? "nil",
                "Multicast range is 224.0.0.0 - 239.255.255.255", "send unicast")
    expectEqual(streamAddressProblem("240.0.0.1", direction: .receive) ?? "nil", "Invalid address: 240.0.0.1",
                "receive above the multicast range")

    expectTrue(portNumber("5004 ") == 5004, "port with a space")
    expectTrue(portNumber("x") == nil && portNumber("65536") == nil && portNumber("") == nil, "not a port")
    for port in [1024, 5004, 65535] as [UInt16] {
        expectTrue(streamPortProblem(port, direction: .send) == nil, "send to port \(port)")
    }
    for port in [nil, 0, 1023] as [UInt16?] {
        expectEqual(streamPortProblem(port, direction: .send) ?? "nil", "Port must be 1024-65535",
                    "send to a port out of range")
    }
    expectTrue(streamPortProblem(1023, direction: .receive) == nil, "receive on the sender's port")
    expectEqual(streamPortProblem(0, direction: .receive) ?? "nil", "Invalid port: 0", "receive on port 0")

    // Before the rate, so that the app doesn't change it for nothing
    var stream = try parseSDP(riedelSDP, fallbackName: "file")
    stream.multicastIP = "hello"
    expectTrue(addStreamProblem(stream, direction: .send, streams: [], deviceRate: 48000)
        == .refused("Invalid address: hello"), "stream with a wrong address")
    stream.multicastIP = "239.0.0.1"
    stream.port = 80
    expectTrue(addStreamProblem(stream, direction: .send, streams: [], deviceRate: 48000)
        == .refused("Port must be 1024-65535"), "stream with a wrong port")
}

// #505: the driver refuses a second stream on the same address and port (#176)
func testDuplicateStreams() throws {
    func saved(_ address: String, _ port: UInt16, _ direction: StreamDirection?) -> StreamInfo {
        StreamInfo(id: UUID(), name: "Studio A", multicastIP: address, port: port, direction: direction,
                   encoding: "L24", sampleRate: 48000, numChannels: 2)
    }
    func expectDuplicate(_ address: String, _ port: UInt16, _ direction: StreamDirection, of other: StreamInfo,
                         _ expected: String?, _ name: String) {
        expectEqual(duplicateStreamProblem(address: address, port: port, direction: direction, streams: [other])
            ?? "nil", expected ?? "nil", name)
    }
    let group = "239.0.0.1"
    let sameGroup = "\"Studio A\" already uses 239.0.0.1:5004"
    expectDuplicate(group, 5004, .send, of: saved(group, 5004, .send), sameGroup, "two senders")
    expectDuplicate(group, 5004, .receive, of: saved(group, 5004, .receive), sameGroup, "two receivers")
    expectDuplicate(group, 5004, .send, of: saved("239.0.0.1 ", 5004, .send), sameGroup, "saved with a space")
    expectDuplicate(group, 5004, .send, of: saved(group, 5006, .send), nil, "another port")
    expectDuplicate(group, 5004, .receive, of: saved("239.0.0.2", 5004, .receive), nil, "another group")
    expectDuplicate(group, 5004, .send, of: saved(group, 5004, .receive), nil, "send to a received group")
    expectDuplicate(group, 5004, .receive, of: saved(group, 5004, .send), nil, "receive a sent group")
    expectDuplicate(group, 5004, .send, of: saved(group, 5004, nil), nil, "unknown direction")

    // A unicast receiver needs a port that no other receiver has (#106)
    let samePort = "\"Studio A\" already uses port 5004"
    let host = "192.168.1.20"
    expectDuplicate(host, 5004, .receive, of: saved(group, 5004, .receive), samePort, "unicast after multicast")
    expectDuplicate(group, 5004, .receive, of: saved(host, 5004, .receive), samePort, "multicast after unicast")
    expectDuplicate(host, 5006, .receive, of: saved(group, 5004, .receive), nil, "unicast on another port")
    expectDuplicate(host, 5004, .receive, of: saved(group, 5004, .send), nil, "unicast on a sender's port")
    expectDuplicate(group, 5004, .receive, of: saved("hello", 5004, .receive), nil, "saved address that isn't one")

    // An SDP imported twice
    var imported = try parseSDP(riedelSDP, fallbackName: "file")
    imported.direction = .receive
    expectTrue(addStreamProblem(imported, direction: .receive, streams: [imported], deviceRate: 96000)
        == .refused("\"Riedel Artist IFB\" already uses 239.69.83.171:5006"), "SDP imported twice")

    // Streams saved before these rules still load
    let old = [saved(group, 5004, .send), saved(group, 5004, .send), saved("hello", 80, .send)]
    let loaded = validateConfiguration(DriverConfiguration(old))
    expectTrue(loaded.streams.count == 3 && loaded.problems.isEmpty, "saved streams that break the rules load")
}

// #505: Add Stream, Settings and the SDP import say it when the rate can't be changed
expectEqual(rateChangeProblem(96000), "The device can't be changed to 96 kHz", "refused rate")
expectEqual(rateChangeProblem(44100), "The device can't be changed to 44.1 kHz", "refused rate with a fraction")

// #472: an exported SDP gives the same stream back. The driver's parser gets
// the same text in testManagerExport (Tests/TestSDPParser.cpp).
let exportedSDP = """
v=0
o=- 1729346400 1 IN IP4 127.0.0.1
s=Studio A
i=Main mix
c=IN IP4 239.69.83.171/15
t=0 0
a=clock-domain:PTPv2 3
m=audio 5006 RTP/AVP 98
a=rtpmap:98 L16/96000/6
a=ptime:0.25
a=recvonly

""".replacingOccurrences(of: "\n", with: "\r\n")

func testSDPExport() throws {
    var stream = StreamInfo(id: UUID(), name: "Studio A", description: "Main mix", multicastIP: "239.69.83.171",
                            port: 5006, ttl: 15, encoding: "L16", sampleRate: 96000, numChannels: 6,
                            payloadType: 98, packetTimeMs: 0.25, ptpDomain: 3)
    expectEqual(sdpText(for: stream, sessionID: 1729346400), exportedSDP, "exported SDP")
    try expectSameAfterExport(stream, "all fields")

    // #581: the Mac's address, only when the Mac sends the stream and has one address
    let withAddress = exportedSDP.replacingOccurrences(of: "127.0.0.1", with: "192.168.1.20")
    expectEqual(sdpText(for: stream, address: "192.168.1.20", sessionID: 1729346400), withAddress, "sender's address")
    expectTrue(senderAddress(of: stream, macAddresses: ["192.168.1.20"]) == nil, "direction not known")
    stream.direction = .receive
    expectTrue(senderAddress(of: stream, macAddresses: ["192.168.1.20"]) == nil, "another device sends it")
    stream.direction = .send
    expectEqual(senderAddress(of: stream, macAddresses: ["192.168.1.20"]) ?? "", "192.168.1.20", "one address")
    expectTrue(senderAddress(of: stream, macAddresses: ["192.168.1.20", "10.0.0.5"]) == nil, "two addresses")
    expectTrue(senderAddress(of: stream, macAddresses: []) == nil, "no address")
    expectEqual(ipv4Text(0xC0A8_0114), "192.168.1.20", "address as text")
    stream.direction = nil

    stream.description = nil
    stream.encoding = "L24"
    stream.sampleRate = 48000
    stream.ptpDomain = 0
    for packetTime in [0.125, 0.333, 1, 4] {
        stream.packetTimeMs = packetTime
        try expectSameAfterExport(stream, "packet time \(packetTime)")
    }
    expectTrue(sdpText(for: stream).contains("a=ptime:4\r\n"), "whole packet time")

    // #522: a new 44.1 kHz stream has AES67's 48-frame packets, and a saved one keeps its packet time
    stream.sampleRate = 44100
    stream.packetTimeMs = standardPacketTimeMs(sampleRate: 44100)
    expectTrue(framesPerPacket(sampleRate: 44100, packetTimeMs: stream.packetTimeMs) == 48, "48 frames at 44.1 kHz")
    expectTrue(sdpText(for: stream).contains("a=ptime:1.09\r\n"), "packet time of a new 44.1 kHz stream")
    try expectSameAfterExport(stream, "new 44.1 kHz stream")
    stream.packetTimeMs = 1
    let saved = StreamInfo(StreamConfig(stream), mappings: [])
    expectTrue(sdpText(for: saved).contains("a=ptime:1\r\n"), "packet time of a saved 44.1 kHz stream")
    for rate: UInt32 in [48000, 88200, 96000, 176400, 192000] {
        expectTrue(standardPacketTimeMs(sampleRate: rate) == 1, "1 ms at \(rate) Hz")
    }
    stream.sampleRate = 48000
    stream.packetTimeMs = 4

    // A line break in a text can't add a line to the SDP
    stream.name = "Studio\r\na=ptime:1"
    stream.description = "Main\nmix\0"
    let imported = try parseSDP(sdpText(for: stream), fallbackName: "file")
    expectEqual(imported.name, "Studio a=ptime:1", "line break in the name")
    expectEqual(imported.description ?? "", "Main mix", "line break in the description")
    expectTrue(imported.packetTimeMs == 4, "packet time not from the name")
    stream.name = " "
    expectEqual(try parseSDP(sdpText(for: stream), fallbackName: "file").name, "file", "export without a name")
}

// #615: only a multicast address is written with a TTL, as in the driver
func testExportedAddress() throws {
    func connection(_ address: String) -> String? {
        var config = savedStream("Studio A", ttl: 15)
        config.multicastIP = address
        return sdpText(for: StreamInfo(config, mappings: [])).components(separatedBy: "\r\n")
            .first { $0.hasPrefix("c=") }
    }
    expectEqual(connection("239.0.0.1") ?? "", "c=IN IP4 239.0.0.1/15", "multicast address")
    expectEqual(connection("192.168.1.20") ?? "", "c=IN IP4 192.168.1.20", "unicast address")
    expectEqual(connection("239.0.0.1 ") ?? "", "c=IN IP4 239.0.0.1/15", "address saved with a space")
}

/// Compares the saved forms, which hold every field that the app keeps
func expectSameAfterExport(_ stream: StreamInfo, _ name: String) throws {
    func saved(_ stream: StreamInfo) throws -> String {
        var config = StreamConfig(stream)
        config.id = ""
        let encoder = JSONEncoder()
        encoder.outputFormatting = .sortedKeys
        return String(decoding: try encoder.encode(config), as: UTF8.self)
    }
    expectEqual(try saved(parseSDP(sdpText(for: stream), fallbackName: "file")), try saved(stream),
                "import of an export: \(name)")
}

do {
    try testSDPFields()
    try testSDPVariants()
    try testPacketTimeForms()
    try testSessionLevelLines()
    try testAddStreamProblem()
    try testAddressAndPort()
    try testDuplicateStreams()
    try testSDPExport()
    try testExportedAddress()
} catch {
    expectTrue(false, "SDP import: \(error)")
}

// #468: Quick Start says OK only for what it tested
let ethernetFlags = UInt32(IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST)
expectTrue(isLocalNetwork(flags: ethernetFlags), "Ethernet")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_UP)), "interface turned off")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_RUNNING)), "not running")
expectTrue(!isLocalNetwork(flags: ethernetFlags & ~UInt32(IFF_MULTICAST)), "no multicast")
expectTrue(!isLocalNetwork(flags: ethernetFlags | UInt32(IFF_LOOPBACK)), "loopback")
expectTrue(!isLocalNetwork(flags: ethernetFlags | UInt32(IFF_POINTOPOINT)), "VPN")

// #471: an unplugged port can stay UP and RUNNING
expectTrue(hasLink(["Active": true]), "link")
expectTrue(!hasLink(["Active": false]), "no link")
expectTrue(hasLink(nil) && hasLink([:]), "link state not known")
expectTrue(localNetworkInterfaces { _ in false }.isEmpty, "interfaces without a link left out")

func expectCheck(_ check: CheckResult, _ status: CheckStatus, _ text: String, _ name: String) {
    expectTrue(check.status == status, "\(name): status")
    expectEqual(check.text, text, name)
}
expectCheck(interfaceCheck(["en0"]), .ok, "Found active interface", "one interface")
expectCheck(interfaceCheck([]), .warning, "No active interface", "no interface")

let routeOutput = """
   route to: 239.69.0.1
destination: 224.0.0.0
       mask: 240.0.0.0
  interface: en0
      flags: <UP,DONE,CLONING,STATIC,MULTICAST>
"""
expectCheck(multicastRouteCheck(routeOutput, interfaces: ["en0", "en5"]), .ok, "en0", "route to a local network")
expectCheck(multicastRouteCheck(routeOutput.replacingOccurrences(of: "en0", with: "utun4"), interfaces: ["en0"]),
            .warning, "utun4, not an active local network", "route to a VPN")
expectCheck(multicastRouteCheck("", interfaces: ["en0"]), .warning, "No route", "no route")
expectCheck(multicastRouteCheck(nil, interfaces: ["en0"]), .warning, "Unknown", "route command failed")

// #620: the firewall isn't in Privacy & Security
expectEqual(URL(string: firewallSettingsAddress)?.absoluteString ?? "nil",
            "x-apple.systempreferences:com.apple.Network-Settings.extension?Firewall", "firewall settings")
expectCheck(firewallCheck("Firewall is disabled. (State = 0)\n"), .ok, "Off", "firewall off")
expectCheck(firewallCheck("Firewall is enabled. (State = 1)\n"), .warning, "On", "firewall on")
expectCheck(firewallCheck("Firewall is blocking all non-essential incoming connections. (State = 2)\n"),
            .warning, "On, blocks all incoming connections", "firewall blocks all")
expectCheck(firewallCheck("Something else"), .warning, "Unknown", "firewall text not known")
expectCheck(firewallCheck(nil), .warning, "Unknown", "firewall command failed")

expectEqual(commandOutput("/bin/sh", ["-c", "echo text; echo problem >&2"]) ?? "nil", "text\n", "command output")
expectTrue(commandOutput("/bin/sh", ["-c", "echo text; exit 3"]) == nil, "failed command has no output")
expectTrue(commandOutput("/nonexistent", []) == nil, "missing command has no output")
let commandStart = Date()
expectTrue(commandOutput("/bin/sleep", ["60"], timeLimit: 0.2) == nil, "command over its time limit has no output")
expectTrue(Date().timeIntervalSince(commandStart) < 30, "command stopped at its time limit")

// #479: a command over its time limit is stopped even when it ignores SIGTERM
func testCommandIgnoringSIGTERM() {
    let pidFile = FileManager.default.temporaryDirectory.appendingPathComponent("aes67-\(UUID().uuidString).pid")
    defer { try? FileManager.default.removeItem(at: pidFile) }
    // sleep keeps the shell's process ID, and ignores SIGTERM as the shell does
    let script = "trap '' TERM; echo $$ > \"$0\"; exec /bin/sleep 60"
    expectTrue(commandOutput("/bin/sh", ["-c", script, pidFile.path]) == nil, "ignored SIGTERM gives no output")

    let pidText = (try? String(contentsOf: pidFile, encoding: .utf8)) ?? ""
    guard let pid = pid_t(pidText.trimmingCharacters(in: .whitespacesAndNewlines)) else {
        expectTrue(false, "process ID of the command written")
        return
    }
    // The process ID stays in use for a moment, until Process has read the exit status
    let deadline = Date().addingTimeInterval(10)
    while kill(pid, 0) == 0 && Date() < deadline { usleep(50_000) }
    let isStopped = kill(pid, 0) != 0
    expectTrue(isStopped, "command that ignores SIGTERM stopped")
    if !isStopped { kill(pid, SIGKILL) }
}
testCommandIgnoringSIGTERM()

// #616: the arrow keys choose a channel in a grid 16 wide, or a stream in a list
func expectMove(_ index: Int?, _ offset: Int, _ count: Int, _ expected: Int?, _ name: String) {
    let moved = movedIndex(from: index, by: offset, count: count)
    expectTrue(moved == expected, "\(name): got \(String(describing: moved))")
}
expectMove(nil, 16, 128, 0, "first key selects the first channel")
expectMove(17, 1, 128, 18, "right")
expectMove(17, -1, 128, 16, "left")
expectMove(17, 16, 128, 33, "down")
expectMove(17, -16, 128, 1, "up")
expectMove(3, -16, 128, 3, "up in the first row")
expectMove(125, 16, 128, 125, "down in the last row")
expectMove(127, 1, 128, 127, "right at the last channel")
expectMove(0, -1, 128, 0, "left at the first channel")
expectMove(nil, 1, 0, nil, "no streams")

// #27: the driver's live data
testDriver(messagesFolder: CommandLine.arguments[2])

if failures > 0 {
    exit(1)
}
print("ManagerApp helper tests passed")
