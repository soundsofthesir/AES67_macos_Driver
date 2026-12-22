import Foundation

// Text that VoiceOver reads for values the views draw or shorten.

/// The level, 0 to 1, from which a meter shows clipping.
let clippingLevel: Float = 0.98

/// A level in whole decibels, with the minus sign as a word because VoiceOver
/// can skip the sign. Nil when there is no signal.
func spokenDecibels(_ levelDB: Float) -> String? {
    guard levelDB > ChannelLevelInfo.signalPresentThresholdDB,
          let whole = Int(exactly: levelDB.rounded()) else { return nil }
    let sign = whole < 0 ? "minus " : ""
    return "\(sign)\(abs(whole)) \(abs(whole) == 1 ? "decibel" : "decibels")"
}

/// The value of a level meter. `level` and `peak` are 0 to 1.
func spokenMeterValue(level: Float, levelDB: Float, peak: Float) -> String {
    var parts = [spokenDecibels(levelDB) ?? "No signal"]
    if let peakText = spokenDecibels(ChannelLevelInfo.linearToDB(peak)) {
        parts.append("peak \(peakText)")
    }
    if level >= clippingLevel {
        parts.append("clipping")
    }
    return parts.joined(separator: ", ")
}

/// "3 of 8 channels active", which the panel shows as "3/8 active".
func spokenActiveChannels(active: Int, total: Int) -> String {
    "\(active) of \(total) \(total == 1 ? "channel" : "channels") active"
}

/// `channelRangeText` with "to" in place of the dash.
func spokenChannelRange(start: UInt16, count: UInt16) -> String {
    channelRangeText(start: start, count: count).replacingOccurrences(of: " - ", with: " to ")
}

func spokenChannelCount(_ count: Int) -> String {
    "\(count) \(count == 1 ? "channel" : "channels")"
}

/// The device channels that a stream is mapped to.
func spokenMapping(_ mapping: ChannelMappingInfo) -> String {
    "Device channels \(spokenChannelRange(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount))"
}

/// The value of a stream's row on the Channel Mapping screen.
func spokenMappingRow(channels: UInt16, mapping: ChannelMappingInfo?) -> String {
    "\(spokenChannelCount(Int(channels))), \(mapping.map(spokenMapping) ?? "Not mapped")"
}

/// The value of a stream's row in the sidebar, where a symbol shows the
/// connection. It leaves out the signal, which the app does not measure yet.
func spokenStreamStatus(_ stream: StreamInfo) -> String {
    var parts = [stream.isConnected ? "Connected" : "Waiting"]
    parts.append(spokenChannelCount(Int(stream.numChannels)))
    parts.append("\(kilohertzText(stream.sampleRate)) kilohertz")
    parts.append(stream.encoding)
    if let mapping = stream.mapping {
        parts.append(spokenMapping(mapping))
    }
    return parts.joined(separator: ", ")
}

/// The value of a cell in the channel grid, which shows this by its colour.
/// `selectedStreamName` is nil when the selected stream does not use the channel.
/// It comes first, because `streamName` can be another stream that overlaps it.
func spokenDeviceChannel(streamName: String?, selectedStreamName: String?) -> String {
    if let selectedStreamName { return "\(selectedStreamName), selected stream" }
    return streamName ?? "Available"
}

/// The value of a cell in the Diagnostic grid, which shows the direction by its
/// colour. A direction that is not known is left out.
func spokenDiagnosticChannel(_ stream: StreamInfo?) -> String {
    guard let stream else { return "Unassigned" }
    switch stream.direction {
    case .receive: return "\(stream.name), input"
    case .send: return "\(stream.name), output"
    case nil: return stream.name
    }
}

/// The label of a row whose title ends with a colon.
func spokenTitle(_ title: String) -> String {
    title.hasSuffix(":") ? String(title.dropLast()) : title
}

/// A value with a leading minus sign as a word, because VoiceOver can skip the sign.
func spokenSign(_ value: String) -> String {
    value.hasPrefix("-") ? "minus \(value.dropFirst())" : value
}

/// The value of a Quick Start check, with its symbol as a word.
func spokenCheck(_ check: CheckResult) -> String {
    switch check.status {
    case .checking: return check.text
    case .ok: return "OK, \(check.text)"
    case .warning: return "Warning, \(check.text)"
    case .error: return "Error, \(check.text)"
    }
}

/// "1.5 seconds", which the Settings window shows as "1.5s".
func spokenSeconds(_ seconds: Double) -> String {
    "\(String(format: "%g", seconds)) \(seconds == 1 ? "second" : "seconds")"
}
