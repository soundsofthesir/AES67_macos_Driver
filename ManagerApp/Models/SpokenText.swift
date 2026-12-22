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
