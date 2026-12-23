import Foundation

/// Channels on the AES67 virtual device. The driver rejects a mapping that
/// reaches past this.
let deviceChannelLimit = 128

/// Why a stream was not added when its rate is not the device's.
func sampleRateProblem(streamRate: UInt32, deviceRate: Double) -> String {
    localized("The stream is %1$@ kHz and the device is %2$@ kHz",
              kilohertzText(streamRate), kilohertzText(UInt32(deviceRate)))
}

/// Why the device keeps its rate, when it can't be changed to `rate`.
func rateChangeProblem(_ rate: UInt32) -> String {
    localized("The device can't be changed to %@ kHz", kilohertzText(rate))
}

/// Why a stream with `count` channels cannot be added, or nil when it can.
/// The driver rejects 0-channel streams, so the app must too (#277).
func streamChannelCountProblem(_ count: UInt16) -> String? {
    guard count > 0 else { return localized("Stream has 0 channels") }
    guard Int(count) <= deviceChannelLimit else {
        return localized("Stream has %1$@ channels, more than the device's %2$lld", "\(count)", deviceChannelLimit)
    }
    return nil
}

/// The IPv4 address in `text`, or nil when it isn't one.
func ipv4Address(_ text: String) -> UInt32? {
    var address = in_addr()
    guard inet_pton(AF_INET, text, &address) == 1 else { return nil }
    return UInt32(bigEndian: address.s_addr)
}

func isMulticast(_ address: UInt32) -> Bool {
    (224...239).contains(address >> 24)
}

/// Why a stream can't use `address`, or nil when it can. The app only sends
/// to multicast groups. The driver also receives unicast streams.
func streamAddressProblem(_ address: String, direction: StreamDirection) -> String? {
    guard let number = ipv4Address(address) else { return localized("Invalid address: %@", address) }
    switch direction {
    case .send:
        return isMulticast(number) ? nil : localized("Multicast range is 224.0.0.0 - 239.255.255.255")
    case .receive:
        return (1...239).contains(number >> 24) ? nil : localized("Invalid address: %@", address)
    }
}

/// The port typed in a text field, or nil when it isn't one.
func portNumber(_ text: String) -> UInt16? {
    UInt16(text.trimmingCharacters(in: .whitespacesAndNewlines))
}

/// Why a stream can't use `port`, or nil when it can. A received stream has
/// the port that its sender chose, so only 0 is refused, as in the driver.
func streamPortProblem(_ port: UInt16?, direction: StreamDirection) -> String? {
    switch direction {
    case .send:
        if let port, AppSettings.portRange.contains(Int(port)) { return nil }
        return localized("Port must be 1024-65535")
    case .receive:
        return port == nil || port == 0 ? localized("Invalid port: %@", "\(port ?? 0)") : nil
    }
}

/// Why the driver would refuse a stream next to `streams`, or nil when it
/// wouldn't: the rule of validateUniqueGroup in NetworkEngine/StreamManager.cpp
/// (#176). Saved streams with an unknown direction are not compared.
func duplicateStreamProblem(address: String, port: UInt16, direction: StreamDirection,
                            streams: [StreamInfo]) -> String? {
    for other in streams where other.direction == direction && other.port == port {
        // Older versions could save an address with a space after it
        let otherAddress = other.multicastIP.trimmingCharacters(in: .whitespacesAndNewlines)
        if otherAddress == address {
            return localized("\"%1$@\" already uses %2$@", other.name, "\(address):\(port)")
        }
        // Only one receiver on a port gets its unicast packets (#106)
        if direction == .receive && (isUnicast(address) || isUnicast(otherAddress)) {
            return localized("\"%1$@\" already uses port %2$@", other.name, "\(port)")
        }
    }
    return nil
}

private func isUnicast(_ address: String) -> Bool {
    guard let number = ipv4Address(address) else { return false }
    return !isMulticast(number)
}

/// Why a stream was not added.
enum AddStreamProblem: Equatable {
    case refused(String)
    case sampleRateMismatch(streamRate: UInt32, deviceRate: Double)
    case notSaved  // DriverManager has shown an alert
}

/// Why `stream` cannot be added next to `streams`, or nil when it can. The
/// rate comes last: a mismatch means that a new device rate is all it takes,
/// so the app doesn't change the rate for a stream that fails anyway (#451).
/// Without a driver there is no device rate (nil), and none to differ from.
func addStreamProblem(_ stream: StreamInfo, direction: StreamDirection,
                      streams: [StreamInfo], deviceRate: Double?) -> AddStreamProblem? {
    let networkProblem = streamAddressProblem(stream.multicastIP, direction: direction)
        ?? streamPortProblem(stream.port, direction: direction)
        ?? duplicateStreamProblem(address: stream.multicastIP, port: stream.port, direction: direction,
                                  streams: streams)
    // The driver refuses a stream whose packets don't fit in one network packet (#100)
    if let problem = networkProblem
        ?? streamChannelCountProblem(stream.numChannels)
        ?? packetSizeProblem(channels: stream.numChannels, sampleRate: stream.sampleRate, encoding: stream.encoding,
                             packetTimeMs: stream.packetTimeMs, direction: direction)
        ?? sendChannelProblem(channels: stream.numChannels, direction: direction)
        ?? noFreeBlockProblem(count: stream.numChannels, direction: direction, streams: streams) {
        return .refused(problem)
    }
    guard let deviceRate, stream.sampleRate != UInt32(deviceRate) else { return nil }
    return .sampleRateMismatch(streamRate: stream.sampleRate, deviceRate: deviceRate)
}

/// The most channels the driver sends in one stream (kMaxSendStreamChannels in
/// Driver/SDPParser.h). Received streams may have more.
let maxSendStreamChannels = 8

/// Why a stream has too many channels to send, or nil when it doesn't. The
/// driver checks this after the packet size, which allows fewer at high rates.
func sendChannelProblem(channels: UInt16, direction: StreamDirection) -> String? {
    guard direction == .send, Int(channels) > maxSendStreamChannels else { return nil }
    return localized("A send stream carries at most %lld channels.", maxSendStreamChannels)
        + " " + localized("Use two or more send streams.")
}

/// The most audio bytes a send stream puts in one packet, as the driver
/// allows (kMaxSendPayloadBytes in Driver/SDPParser.h, #100).
let maxSendPayloadBytes = 1440

/// The most audio bytes the driver receives in one packet
/// (kMaxReceivePayloadBytes in Driver/SDPParser.h).
let maxReceivePayloadBytes = 1500

/// The raw values are saved in config.json.
enum StreamDirection: String {
    case send
    case receive
}

/// The packet time, in ms, of a new send stream, as the driver's own default
/// (standardPacketTimeMs in Driver/SDPParser.h). AES67's packet at 44.1 kHz is
/// 48 frames, which is 1.09: 1 would mean 44 (#522).
func standardPacketTimeMs(sampleRate: UInt32) -> Double {
    sampleRate == 44100 ? 1.09 : 1.0
}

/// Frames in one packet: sample rate x packet time, rounded, as the driver
/// counts them (framesPerPacket in Driver/SDPParser.h).
func framesPerPacket(sampleRate: UInt32, packetTimeMs: Double) -> Int {
    let frames = Double(sampleRate) * packetTimeMs / 1000.0
    return frames >= 1.0 ? Int(frames + 0.5) : 1
}

/// The fewest and most frames a received packet may hold, as the driver's
/// receiver counts them (packetFrameRange in Driver/SDPParser.h). Where one
/// packet time isn't a whole number of frames, senders alternate the two
/// counts either side.
func packetFrameRange(sampleRate: UInt32, packetTimeMs: Double) -> (fewest: Int, most: Int) {
    let exact = Double(sampleRate) * packetTimeMs / 1000.0
    if exact < 1.0 || abs(exact - exact.rounded()) < 0.05 {
        let frames = framesPerPacket(sampleRate: sampleRate, packetTimeMs: packetTimeMs)
        return (frames, frames)
    }
    return (Int(exact.rounded(.down)), Int(exact.rounded(.up)))
}

/// 48000 is "48", 44100 is "44.1"
func kilohertzText(_ sampleRate: UInt32) -> String {
    let rest = sampleRate % 1000
    guard rest != 0 else { return "\(sampleRate / 1000)" }
    var decimals = String(String(1000 + rest).dropFirst())
    while decimals.hasSuffix("0") { decimals.removeLast() }
    return "\(sampleRate / 1000).\(decimals)"
}

/// Why packets of a stream don't fit in one network packet, or nil when they
/// do. The same rule as the driver's packetSizeProblem(). Its message also
/// names a shorter packet time, which the Manager can't set. This one never
/// says that more than maxSendStreamChannels can be sent.
func packetSizeProblem(channels: UInt16, sampleRate: UInt32, encoding: String,
                       packetTimeMs: Double = 1.0, direction: StreamDirection) -> String? {
    let limit = direction == .send ? maxSendPayloadBytes : maxReceivePayloadBytes
    // An unusable packet time counts as the AES67 default of 1 ms, so no
    // frame count below can overflow
    let packetTime = isUsablePacketTime(packetTimeMs, sampleRate: sampleRate) ? packetTimeMs : 1.0
    // The transmitter always sends framesPerPacket frames; a receiver must
    // take the largest packet a sender may send
    let frames = direction == .send
        ? framesPerPacket(sampleRate: sampleRate, packetTimeMs: packetTime)
        : packetFrameRange(sampleRate: sampleRate, packetTimeMs: packetTime).most
    let bytesPerChannel = frames * (encoding == "L16" ? 2 : 3)
    let bytes = bytesPerChannel * Int(channels)
    guard bytes > limit else { return nil }
    let fitting = limit / bytesPerChannel
    let most = direction == .send ? min(fitting, maxSendStreamChannels) : fitting
    var sentences = [localized("%1$lld channels don't fit in one packet at %2$@ kHz.",
                               Int(channels), kilohertzText(sampleRate))]
    if direction == .receive {
        sentences.append(localized(
            "Its packets carry %1$@ bytes of audio and the driver receives at most %2$@.", "\(bytes)", "\(limit)"))
    }
    if most == 0 {
        sentences.append(localized("Not even 1 channel fits at this packet time."))
        return sentences.joined(separator: " ")
    }
    sentences.append(localized("The most is %lld.", most))
    if direction == .send {
        sentences.append(localized("Use two or more send streams."))
        if most >= 8 {
            sentences.append(localized("Streams of 8 channels work with every AES67 receiver."))
        }
    }
    return sentences.joined(separator: " ")
}

/// The most frames a packet may carry (kMaxFramesPerPacket in Driver/SDPParser.h).
let maxFramesPerPacket = 512

/// Whether `packetTimeMs` gives 1 to maxFramesPerPacket frames at
/// `sampleRate`, the driver's rule for a usable packet time. Anything else
/// (0, negative, 1e300) would overflow the frame counts.
func isUsablePacketTime(_ packetTimeMs: Double, sampleRate: UInt32) -> Bool {
    let frames = Double(sampleRate) * packetTimeMs / 1000.0
    return frames.isFinite && frames >= 1.0 && frames < Double(maxFramesPerPacket) + 0.5
}

/// The packet time in an SDP `a=ptime:` line, in milliseconds, or nil when
/// the line has none or it isn't usable at `sampleRate`.
func parsePacketTime(_ line: String, sampleRate: UInt32) -> Double? {
    guard let range = line.range(of: "ptime:") else { return nil }
    let value = line[range.upperBound...].trimmingCharacters(in: .whitespaces)
    guard let ms = Double(value), isUsablePacketTime(ms, sampleRate: sampleRate) else { return nil }
    return ms
}

/// Why a channel mapping cannot be used, or nil when it can.
func mappingProblem(_ mapping: ChannelMappingInfo) -> String? {
    if mapping.streamChannelCount == 0 || mapping.deviceChannelCount == 0 {
        return localized("Mapping for \"%@\" has 0 channels", mapping.streamName)
    }
    let end = channelRangeEnd(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
    if end > deviceChannelLimit {
        return localized("Mapping for \"%1$@\" ends at device channel %2$@, past the last channel %3$@",
                         mapping.streamName, "\(end - 1)", "\(deviceChannelLimit - 1)")
    }
    return nil
}

/// Whether two streams with these directions use the same set of device
/// channels. The device numbers its inputs and outputs apart (#542). A stream
/// with an unknown direction can be on either, so it counts for both.
func sharesDeviceChannels(_ first: StreamDirection?, _ second: StreamDirection?) -> Bool {
    first == nil || second == nil || first == second
}

/// The mappings on the inputs (.receive), on the outputs (.send), or on both (nil).
private func mappings(of streams: [StreamInfo], direction: StreamDirection?) -> [ChannelMappingInfo] {
    streams.filter { sharesDeviceChannels($0.direction, direction) }.compactMap(\.mapping)
}

/// The first stream mapped to a device input (.receive) or output (.send).
func streamOnChannel(_ channel: Int, direction: StreamDirection, streams: [StreamInfo]) -> StreamInfo? {
    streams.first { stream in
        guard sharesDeviceChannels(stream.direction, direction), let mapping = stream.mapping else { return false }
        return channel >= Int(mapping.deviceChannelStart)
            && channel < channelRangeEnd(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
    }
}

/// The first device channel of the lowest block of `count` channels that no
/// stream of this direction uses, or nil when there is no such block (#165).
func firstFreeChannelBlock(count: UInt16, direction: StreamDirection?, streams: [StreamInfo]) -> UInt16? {
    guard count > 0 else { return nil }
    var start = 0
    let used = mappings(of: streams, direction: direction).filter { $0.deviceChannelCount > 0 }
        .sorted { $0.deviceChannelStart < $1.deviceChannelStart }
    for mapping in used {
        if start + Int(count) <= Int(mapping.deviceChannelStart) { break }
        start = max(start, channelRangeEnd(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount))
    }
    return start + Int(count) <= deviceChannelLimit ? UInt16(start) : nil
}

/// Why `count` channels cannot be mapped, or nil when a free block is left.
func noFreeBlockProblem(count: UInt16, direction: StreamDirection?, streams: [StreamInfo]) -> String? {
    guard firstFreeChannelBlock(count: count, direction: direction, streams: streams) == nil else { return nil }
    return localized("No %lld free device channels in a row are left", Int(count))
}

/// `streams` with those in `streamIDs` mapped to the first block that no other
/// stream uses, how many that were, and why the rest found no block. Those keep
/// the mapping they had.
func autoMapped(_ streams: [StreamInfo], streamIDs: [UUID])
    -> (streams: [StreamInfo], mappedCount: Int, problems: [String]) {
    var changed = streams
    var mappedCount = 0
    var problems: [String] = []
    for index in changed.indices where streamIDs.contains(changed[index].id) {
        let stream = changed[index]
        let others = changed.filter { $0.id != stream.id }
        if let start = firstFreeChannelBlock(count: stream.numChannels, direction: stream.direction,
                                             streams: others) {
            changed[index].mapping = ChannelMappingInfo(stream, start: start)
            mappedCount += 1
        } else if let problem = noFreeBlockProblem(count: stream.numChannels, direction: stream.direction,
                                                    streams: others) {
            problems.append("\"\(stream.name)\": \(problem)")
        }
    }
    return (changed, mappedCount, problems)
}

/// `streams` without the mappings of those in `streamIDs`.
func unmapped(_ streams: [StreamInfo], streamIDs: [UUID]) -> [StreamInfo] {
    streams.map { stream in
        var changed = stream
        if streamIDs.contains(stream.id) { changed.mapping = nil }
        return changed
    }
}

/// Device inputs (.receive) or outputs (.send) in use. A channel that two
/// mappings share counts once.
func usedChannelCount(_ streams: [StreamInfo], direction: StreamDirection) -> Int {
    var used = Set<Int>()
    for mapping in mappings(of: streams, direction: direction) {
        let end = channelRangeEnd(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
        used.formUnion(Int(mapping.deviceChannelStart)..<end)
    }
    return used.count
}

/// Two mappings that share device channels.
struct MappingOverlap {
    let text: String
    /// The same for as long as the two streams share the same channels
    let key: String
}

/// How to remove an overlap, shown below the list of them.
let mappingOverlapFix = localized("Clear these mappings and map them again.")

/// One entry for each pair of mappings that share device channels. Versions
/// before #165 was fixed could save such mappings.
func mappingOverlaps(_ streams: [StreamInfo]) -> [MappingOverlap] {
    var overlaps: [MappingOverlap] = []
    for (index, firstStream) in streams.enumerated() {
        for secondStream in streams.dropFirst(index + 1) {
            guard sharesDeviceChannels(firstStream.direction, secondStream.direction),
                  let first = firstStream.mapping, let second = secondStream.mapping else { continue }
            let start = max(first.deviceChannelStart, second.deviceChannelStart)
            let end = min(channelRangeEnd(start: first.deviceChannelStart, count: first.deviceChannelCount),
                          channelRangeEnd(start: second.deviceChannelStart, count: second.deviceChannelCount))
            guard Int(start) < end else { continue }
            let range = channelRangeText(start: start, count: UInt16(end - Int(start)))
            let streamIDs = [first.streamID.uuidString, second.streamID.uuidString].sorted()
            overlaps.append(MappingOverlap(
                text: localized("\"%1$@\" and \"%2$@\" both use device channels %3$@",
                                first.streamName, second.streamName, range),
                key: (streamIDs + [range]).joined(separator: " ")
            ))
        }
    }
    return overlaps
}

/// The overlaps to show at launch: all of them when one is new or has changed
/// since the last launch, otherwise none (#451). Remembers them in `defaults`.
func overlapsToShowAtLaunch(_ streams: [StreamInfo], defaults: UserDefaults = .standard) -> [MappingOverlap] {
    let overlaps = mappingOverlaps(streams)
    let shown = Set(defaults.stringArray(forKey: "shownMappingOverlaps") ?? [])
    defaults.set(overlaps.map(\.key), forKey: "shownMappingOverlaps")
    return overlaps.contains { !shown.contains($0.key) } ? overlaps : []
}

/// A saved configuration with the streams and mappings the driver would
/// reject taken out, and one line per entry taken out. A stream whose ID or
/// direction can't be read stays, also with one line for each (#630).
struct ValidatedConfiguration {
    var streams: [StreamConfig]
    var mappings: [ChannelMappingInfo]
    var problems: [String]
}

/// `text` from a file as one short line, so that it can't stretch an alert
private func alertText(_ text: String) -> String {
    let maxLength = 40
    let line = text.components(separatedBy: CharacterSet.newlines.union(.controlCharacters)).joined(separator: " ")
    return line.count > maxLength ? String(line.prefix(maxLength)) + "..." : line
}

func validateConfiguration(_ config: DriverConfiguration) -> ValidatedConfiguration {
    var problems: [String] = []

    let streams = config.streams.filter { stream in
        if let problem = streamChannelCountProblem(stream.numChannels) {
            problems.append(localized("Skipped stream \"%1$@\": %2$@", alertText(stream.name), problem))
            return false
        }
        // StreamInfo gives the stream a new ID, which no saved mapping has
        if UUID(uuidString: stream.id) == nil {
            problems.append(localized("Skipped ID \"%1$@\" of stream \"%2$@\". Map its channels again if needed.",
                                      alertText(stream.id), alertText(stream.name)))
        }
        // Files from schema 1 have no direction, so a missing one is fine
        if let direction = stream.direction, StreamDirection(rawValue: direction) == nil {
            problems.append(localized(
                "Skipped direction \"%1$@\" of stream \"%2$@\". It now counts for inputs and outputs.",
                alertText(direction), alertText(stream.name)))
        }
        return true
    }

    let mappings = config.mappings.filter { mapping in
        guard let problem = mappingProblem(mapping) else { return true }
        problems.append(localized("Skipped mapping: %@", problem))
        return false
    }

    return ValidatedConfiguration(streams: streams, mappings: mappings, problems: problems)
}
