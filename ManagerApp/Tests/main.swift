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

expectEqual(channelRangeText(start: 0, count: 0), "None", "zero count at 0")
expectEqual(channelRangeText(start: 8, count: 0), "None", "zero count at 8")
expectEqual(channelRangeText(start: 0, count: 1), "0 - 0", "single channel")
expectEqual(channelRangeText(start: 8, count: 8), "8 - 15", "eight channels")
expectEqual(channelRangeText(start: UInt16.max, count: 2), "65535 - 65536", "no overflow")

if failures > 0 {
    exit(1)
}
print("ManagerApp helper tests passed")
