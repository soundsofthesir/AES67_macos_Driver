import Foundation

/// The values from the Settings window that other parts of the app use. One
/// that was never set, or can't be used, gives its default.
struct AppSettings {
    static let portRange = 1024...65535

    var defaults = UserDefaults.standard

    var isAutoRefreshOn: Bool {
        defaults.object(forKey: "autoRefresh") as? Bool ?? true
    }

    var defaultPort: UInt16 {
        let port = defaults.integer(forKey: "defaultPort")
        return Self.portRange.contains(port) ? UInt16(port) : 5004
    }

    var defaultTTL: UInt8 {
        let ttl = defaults.integer(forKey: "defaultMulticastTTL")
        return (1...255).contains(ttl) ? UInt8(ttl) : 32
    }
}
