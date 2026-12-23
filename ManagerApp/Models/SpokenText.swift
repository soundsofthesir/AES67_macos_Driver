import Foundation

// Text that VoiceOver reads for values the views draw or shorten.

/// The level, 0 to 1, from which a meter shows clipping.
let clippingLevel: Float = 0.98

/// A level in whole decibels, with the minus sign as a word because VoiceOver
/// can skip the sign. Nil when there is no signal.
func spokenDecibels(_ levelDB: Float) -> String? {
    guard levelDB > ChannelLevelInfo.signalPresentThresholdDB,
          let whole = Int(exactly: levelDB.rounded()) else { return nil }
    return whole < 0 ? localized("minus %lld decibels", -whole) : localized("%lld decibels", whole)
}

/// The value of a level meter. `level` and `peak` are 0 to 1.
func spokenMeterValue(level: Float, levelDB: Float, peak: Float) -> String {
    var parts = [spokenDecibels(levelDB) ?? localized("No signal")]
    if let peakText = spokenDecibels(ChannelLevelInfo.linearToDB(peak)) {
        parts.append(localized("peak %@", peakText))
    }
    if level >= clippingLevel {
        parts.append(localized("clipping"))
    }
    return parts.joined(separator: ", ")
}

/// "3 of 8 channels active", which the panel shows as "3/8 active".
func spokenActiveChannels(active: Int, total: Int) -> String {
    localized("%1$lld of %2$lld channels active", active, total)
}

/// `channelRangeText` with "to" in place of the dash.
func spokenChannelRange(start: UInt16, count: UInt16) -> String {
    guard count > 0 else { return channelRangeText(start: start, count: count) }
    return localized("%1$@ to %2$@", "\(start)", "\(channelRangeEnd(start: start, count: count) - 1)")
}

func spokenChannelCount(_ count: Int) -> String {
    localized("%lld channels", count)
}

/// `directedRangeText` in whole words.
func spokenDirectedRange(_ mapping: ChannelMappingInfo, direction: StreamDirection?) -> String? {
    let range = spokenChannelRange(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
    switch direction {
    case .receive: return localized("Inputs %@", range)
    case .send: return localized("Outputs %@", range)
    case nil: return nil
    }
}

/// The device channels that a stream is mapped to.
func spokenMapping(_ mapping: ChannelMappingInfo, direction: StreamDirection?) -> String {
    spokenDirectedRange(mapping, direction: direction)
        ?? localized("Device channels %@",
                     spokenChannelRange(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount))
}

/// The value of a stream's row on the Channel Mapping screen.
func spokenMappingRow(channels: UInt16, mapping: ChannelMappingInfo?, direction: StreamDirection?) -> String {
    let mappingText = mapping.map { spokenMapping($0, direction: direction) } ?? localized("Not mapped")
    return "\(spokenChannelCount(Int(channels))), \(mappingText)"
}

/// The value of a stream's row in the sidebar, where a symbol shows the
/// connection. It leaves out the signal, which the app does not measure yet.
func spokenStreamStatus(_ stream: StreamInfo) -> String {
    var parts = [stream.isConnected ? localized("Connected") : localized("Waiting")]
    parts.append(spokenChannelCount(Int(stream.numChannels)))
    parts.append(localized("%@ kilohertz", kilohertzText(stream.sampleRate)))
    parts.append(stream.encoding)
    if let mapping = stream.mapping {
        parts.append(spokenMapping(mapping, direction: stream.direction))
    }
    return parts.joined(separator: ", ")
}

/// The value of a cell in the channel grid, which shows this by its colour.
/// `selectedStreamName` is nil when the selected stream does not use the channel.
/// It comes first, because `streamName` can be another stream that overlaps it.
func spokenDeviceChannel(streamName: String?, selectedStreamName: String?) -> String {
    if let selectedStreamName { return localized("%@, selected stream", selectedStreamName) }
    return streamName ?? localized("Available")
}

/// The value of a cell in the Diagnostic grid, which shows the direction by its
/// colour. A direction that is not known is left out.
func spokenDiagnosticChannel(_ stream: StreamInfo?) -> String {
    guard let stream else { return localized("Unassigned") }
    switch stream.direction {
    case .receive: return localized("%@, input", stream.name)
    case .send: return localized("%@, output", stream.name)
    case nil: return stream.name
    }
}

/// The label of a row whose title ends with a colon.
func spokenTitle(_ title: String) -> String {
    title.hasSuffix(":") ? String(title.dropLast()) : title
}

/// A value with a leading minus sign as a word, because VoiceOver can skip the sign.
func spokenSign(_ value: String) -> String {
    value.hasPrefix("-") ? localized("minus %@", String(value.dropFirst())) : value
}

/// The value of a Quick Start check, with its symbol as a word.
func spokenCheck(_ check: CheckResult) -> String {
    switch check.status {
    case .checking: return check.text
    case .ok: return localized("OK, %@", check.text)
    case .warning: return localized("Warning, %@", check.text)
    case .error: return localized("Error, %@", check.text)
    }
}

/// "1.5 seconds", which the Settings window shows as "1.5s".
func spokenSeconds(_ seconds: Double) -> String {
    seconds == 1 ? localized("1 second") : localized("%@ seconds", String(format: "%g", seconds))
}
