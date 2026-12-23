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

/// The index that an arrow key goes to in a list or grid of `count` items: the
/// first one when none is selected, and the same one at the edge.
func movedIndex(from index: Int?, by offset: Int, count: Int) -> Int? {
    guard count > 0 else { return nil }
    guard let index else { return 0 }
    let moved = index + offset
    return (0..<count).contains(moved) ? moved : index
}

/// The device channels of `mapping` with their side, "In 0 - 7" or "Out 0 - 7",
/// or nil when the direction isn't known.
func directedRangeText(_ mapping: ChannelMappingInfo, direction: StreamDirection?) -> String? {
    let range = channelRangeText(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount)
    switch direction {
    case .receive: return localized("In %@", range)
    case .send: return localized("Out %@", range)
    case nil: return nil
    }
}
