import Foundation

/// Where the device's clock comes from, as the Settings window names it
enum ClockChoice: CaseIterable {
    /// PTP is on, and this Mac only follows
    case network
    /// PTP is on, and this Mac gives the clock if its domain has none
    case thisMac
    /// PTP is off
    case off

    var text: String {
        switch self {
        case .network: return localized("From the network")
        case .thisMac: return localized("This Mac")
        case .off: return localized("Off")
        }
    }
}

/// The settings that the driver reads when Core Audio loads it, from ptp.json
/// and streams.json. Every user may read both files.
struct DriverSettings: Equatable {
    /// Whether somebody has set up anything: one of the files is there
    var hasFiles = false
    /// As ptp.json names it: "en0". It can be an address too. Nil if PTP may choose.
    var networkInterface: String?
    var clock = ClockChoice.off
    var domain = 0
    /// Delay requests go to the master alone, not to the whole network
    var isHybrid = false
    var latencyMs = DriverSettings.usualLatencyMs

    static let usualLatencyMs = 8.0
    static let latencies = 2.0...20.0
    static let domains = 0...127
}

extension DriverSettings {
    /// What the driver takes from the texts of the files, nil for one that isn't
    /// there. It leaves PTP off with a ptp.json that isn't valid.
    init(ptpFile: Data?, streamsFile: Data?) {
        hasFiles = ptpFile != nil || streamsFile != nil
        func object(_ data: Data?) -> [String: Any] {
            data.flatMap { try? JSONSerialization.jsonObject(with: $0) as? [String: Any] } ?? [:]
        }
        let (ptp, streams) = (object(ptpFile), object(streamsFile))
        networkInterface = (ptp["interface"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        if let domain = ptp["domain"] as? Int, Self.domains.contains(domain) { self.domain = domain }
        isHybrid = ptp["hybrid"] as? Bool ?? false
        // The driver can't measure the delay in both ways, and leaves PTP off
        let isRefused = isHybrid && ptp["peerDelay"] as? Bool == true
        if ptp["enabled"] as? Bool == true, !isRefused, !keepsPTPOff(streams["clockSource"] as? String ?? "auto") {
            clock = ptp["grandmaster"] as? Bool == true ? .thisMac : .network
        }
        if let latency = streams["latencyMs"] as? Double, Self.latencies.contains(latency) { latencyMs = latency }
    }
}

/// "mac" does, and the address of a stream: "239.69.1.1:5004", written as the
/// driver writes it. With any other text the driver uses "auto".
private func keepsPTPOff(_ clockSource: String) -> Bool {
    if clockSource == "mac" { return true }
    let parts = clockSource.split(separator: ":", omittingEmptySubsequences: false)
    guard parts.count == 2, let port = UInt16(parts[1]), port > 0, "\(port)" == parts[1] else { return false }
    var address = in_addr()
    return inet_pton(AF_INET, String(parts[0]), &address) == 1
}

let driverSettingsFolder = "/Library/Application Support/AES67Driver"

/// As much as the driver reads of each file
private let largestPTPFile = 64 << 10
private let largestStreamsFile = 4 << 20

func readDriverSettings(_ folder: String = driverSettingsFolder) -> DriverSettings {
    func file(_ name: String, limit: Int) -> Data? {
        let path = "\(folder)/\(name)"
        // One that can't be read is there too
        return readPlainFile(path, limit: limit) ?? (FileManager.default.fileExists(atPath: path) ? Data() : nil)
    }
    return DriverSettings(ptpFile: file("ptp.json", limit: largestPTPFile),
                          streamsFile: file("streams.json", limit: largestStreamsFile))
}

/// The first start is for a driver that runs with nothing set up: no ptp.json
/// and no streams.json, no stream in the driver, and none of an earlier version
/// of the app. Set up writes ptp.json, also with the clock off, so the screen
/// doesn't come again. The user must be an administrator.
func needsFirstStart(_ data: DriverData?, hasOldStreams: () -> Bool) -> Bool {
    guard let data, data.canChange, data.streams.isEmpty, data.settings?.hasFiles == false else { return false }
    return !hasOldStreams()
}
