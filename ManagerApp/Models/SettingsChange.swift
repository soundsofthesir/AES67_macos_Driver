import Foundation

/// What `aes67ctl setup --keep` changes. All that is nil stays as it is, and so
/// does every stream.
struct SettingsChange: Equatable {
    var networkInterface: String?
    var clock: ClockChoice?
    var domain: Int?
    var isHybrid: Bool?
    var latencyMs: Double?

    var isEmpty: Bool { self == SettingsChange() }

    /// The words after aes67ctl: only fixed ones, numbers in range and the name
    /// of an interface, which has letters and digits only. Never a name that
    /// somebody typed. Nil if a value isn't one of those.
    var arguments: [String]? {
        guard !isEmpty else { return nil }
        var words = ["setup", "--keep"]
        if let networkInterface {
            guard isInterfaceName(networkInterface) else { return nil }
            words += ["--interface", networkInterface]
        }
        switch clock {
        case .network: words.append("--no-ptp-grandmaster")
        case .thisMac: words.append("--ptp-grandmaster")
        case .off: words.append("--no-ptp")
        case nil: break
        }
        if let domain {
            guard DriverSettings.domains.contains(domain) else { return nil }
            words += ["--ptp-domain", "\(domain)"]
        }
        if let isHybrid { words.append(isHybrid ? "--ptp-hybrid" : "--no-ptp-hybrid") }
        if let latencyMs {
            guard DriverSettings.latencies.contains(latencyMs) else { return nil }
            words += ["--latency", latencyText(latencyMs)]
        }
        return words
    }
}

/// "8" or "4.5", as aes67ctl reads it in every language
func latencyText(_ milliseconds: Double) -> String { String(format: "%.4g", milliseconds) }

/// The Settings as the user has changed them
struct SettingsDraft: Equatable {
    static let usualLatencies = [2.0, 4, 8, 12, 20]

    /// The file's settings, and the network that they come down to
    let saved: DriverSettings
    let savedInterface: String?

    var networkInterface: String?
    var clock: ClockChoice
    var typedDomain: String
    var isHybrid: Bool
    var latencyMs: Double

    init(_ settings: DriverSettings, networkInterface: String?) {
        saved = settings
        savedInterface = networkInterface
        self.networkInterface = networkInterface
        clock = settings.clock
        typedDomain = "\(settings.domain)"
        isHybrid = settings.isHybrid
        latencyMs = settings.latencyMs
    }

    /// Nil if the text isn't a domain that the driver can use
    var domain: Int? {
        let text = typedDomain.trimmingCharacters(in: .whitespaces)
        guard (1...3).contains(text.utf8.count), text.utf8.allSatisfy((48...57).contains), let domain = Int(text),
              DriverSettings.domains.contains(domain) else { return nil }
        return domain
    }

    /// The saved one and the chosen one always. Of the others only those longer
    /// than `packetTime`, as sound can't play before its packet is complete.
    func latencies(longerThan packetTime: Double) -> [Double] {
        Set(Self.usualLatencies.filter { $0 > packetTime } + [saved.latencyMs, latencyMs]).sorted()
    }

    /// The same changes to newer settings. What the user hasn't changed is as
    /// the new ones have it.
    func moved(to settings: DriverSettings, networkInterface newInterface: String?) -> SettingsDraft {
        var draft = SettingsDraft(settings, networkInterface: newInterface)
        if networkInterface != savedInterface { draft.networkInterface = networkInterface }
        if clock != saved.clock { draft.clock = clock }
        if typedDomain != "\(saved.domain)" { draft.typedDomain = typedDomain }
        if isHybrid != saved.isHybrid { draft.isHybrid = isHybrid }
        if latencyMs != saved.latencyMs { draft.latencyMs = latencyMs }
        return draft
    }

    /// Only what differs. The domain and the delay requests count only while
    /// the advanced view shows them. Nil if the domain isn't one.
    func change(isAdvanced: Bool) -> SettingsChange? {
        var change = SettingsChange()
        if clock != saved.clock { change.clock = clock }
        // PTP that is turned on gets the network that the window shows
        let needsNetwork = change.clock != nil && saved.clock == .off && saved.networkInterface == nil
        if networkInterface != savedInterface || needsNetwork {
            change.networkInterface = networkInterface
        }
        if latencyMs != saved.latencyMs { change.latencyMs = latencyMs }
        guard isAdvanced else { return change }
        guard let domain else { return nil }
        if domain != saved.domain { change.domain = domain }
        if isHybrid != saved.isHybrid { change.isHybrid = isHybrid }
        return change
    }
}
