import Foundation

/// Channels on the AES67 virtual device. The driver rejects a mapping that
/// reaches past this.
let deviceChannelLimit = 128

/// Why a stream with `count` channels cannot be added, or nil when it can.
/// The driver rejects 0-channel streams, so the app must too (#277).
func streamChannelCountProblem(_ count: UInt16) -> String? {
    guard count > 0 else { return "Stream has 0 channels" }
    guard Int(count) <= deviceChannelLimit else {
        return "Stream has \(count) channels, more than the device's \(deviceChannelLimit)"
    }
    return nil
}

/// Why a channel mapping cannot be used, or nil when it can.
func mappingProblem(_ mapping: ChannelMappingInfo) -> String? {
    if mapping.streamChannelCount == 0 || mapping.deviceChannelCount == 0 {
        return "Mapping for \"\(mapping.streamName)\" has 0 channels"
    }
    let end = channelRangeEnd(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
    if end > deviceChannelLimit {
        return "Mapping for \"\(mapping.streamName)\" ends at device channel \(end - 1), " +
            "past the last channel \(deviceChannelLimit - 1)"
    }
    return nil
}

/// Encoding, sample rate and channel count from an SDP rtpmap line. A field
/// the line does not carry is nil.
struct RtpmapFormat {
    var encoding: String
    var sampleRate: UInt32?
    var channels: UInt16?
}

/// Parses an rtpmap line such as `a=rtpmap:97 L24/48000/8`. Returns nil when
/// the line has no L16/L24/AM824 format.
func parseRtpmapFormat(_ line: String) -> RtpmapFormat? {
    guard let match = line.range(of: #"(L\d+|AM824)/(\d+)(?:/(\d+))?"#, options: .regularExpression) else {
        return nil
    }
    let parts = line[match].components(separatedBy: "/")
    let sampleRate = parts.count >= 2 ? UInt32(parts[1]) : nil
    let channels = parts.count >= 3 ? UInt16(parts[2]) : nil
    return RtpmapFormat(encoding: parts[0], sampleRate: sampleRate, channels: channels)
}

/// A saved configuration with the streams and mappings the driver would
/// reject taken out, and one line per entry taken out.
struct ValidatedConfiguration {
    var streams: [StreamConfig]
    var mappings: [ChannelMappingInfo]
    var problems: [String]
}

func validateConfiguration(_ config: DriverConfiguration) -> ValidatedConfiguration {
    var problems: [String] = []

    let streams = config.streams.filter { stream in
        guard let problem = streamChannelCountProblem(stream.numChannels) else { return true }
        problems.append("Skipped stream \"\(stream.name)\": \(problem)")
        return false
    }

    let mappings = config.mappings.filter { mapping in
        guard let problem = mappingProblem(mapping) else { return true }
        problems.append("Skipped mapping: \(problem)")
        return false
    }

    return ValidatedConfiguration(streams: streams, mappings: mappings, problems: problems)
}
