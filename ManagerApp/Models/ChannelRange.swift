import Foundation

/// Text for the inclusive channel range `start` to `start + count - 1`.
/// A count of 0 has no channels, so it returns "None" instead of computing
/// `count - 1`, which traps on UInt16.
func channelRangeText(start: UInt16, count: UInt16) -> String {
    guard count > 0 else { return localized("None") }
    let last = Int(start) + Int(count) - 1
    return "\(start) - \(last)"
}

/// One past the last channel of the range `start` to `start + count - 1`, as
/// Int so a malformed `start + count` above 65535 does not trap on UInt16.
func channelRangeEnd(start: UInt16, count: UInt16) -> Int {
    Int(start) + Int(count)
}
