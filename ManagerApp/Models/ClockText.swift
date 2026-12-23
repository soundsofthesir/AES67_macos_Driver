import Foundation

/// The clock as the toolbar names it
enum ClockState: Equatable {
    case locked
    case locking
    /// PTP is on, and no clock is there or it has gone
    case none
    /// PTP is on, but can't listen: its interface is down or its sockets are closed
    case noNetwork
    /// This Mac is the clock of the network
    case thisMac
    /// The device follows a receive stream
    case fromStream
    /// PTP is off, and no stream sets the rate
    case off

    /// Nil for a state of a newer driver
    init?(_ status: DriverMessage.Status) {
        guard let ptp = status.ptp else {
            guard status.clock.source == .stream else {
                self = .off
                return
            }
            self = status.clock.stable ? .fromStream : .locking
            return
        }
        // The rest of the message says nothing then
        guard ptp.receiving else {
            self = .noNetwork
            return
        }
        if ptp.isGrandmaster {
            self = .thisMac
            return
        }
        switch ptp.state {
        case .locked: self = .locked
        case .acquiring: self = ptp.grandmaster == nil ? .none : .locking
        case .holdover: self = .none
        case .other: return nil
        }
    }

    var text: String {
        switch self {
        case .locked: return localized("Locked")
        case .locking: return localized("Locking")
        case .none, .noNetwork: return localized("None")
        case .thisMac: return localized("This Mac")
        case .fromStream: return localized("From a stream")
        case .off: return localized("Off")
        }
    }

    var isBad: Bool { self == .none || self == .noNetwork }

    /// In the menu, which has no bar to say why there is no clock
    var menuText: String { self == .noNetwork ? localized("No network") : text }
}

extension DriverData {
    /// A driver that has just started has no clock yet. Two Announces make one,
    /// and they usually come every 1 or 2 seconds.
    static let clockWait: TimeInterval = 8

    /// Nil while it isn't known, as just after the driver started
    var clockState: ClockState? {
        guard let status, let state = ClockState(status) else { return nil }
        if state.isBad, let loadSeenAt,
           abs(Double(status.madeAtMs) / 1000 - loadSeenAt.timeIntervalSince1970) < Self.clockWait { return nil }
        return state
    }
}

/// A fault of the whole network, for the bar at the top
struct NetworkFault: Equatable {
    let text: String
    let detail: String?

    /// `interfaces` are the names in the toolbar. The driver doesn't say which
    /// one PTP uses, so only a single one is named.
    init?(_ data: DriverData?, interfaces: [String]) {
        guard let state = data?.clockState, state.isBad, let ptp = data?.status?.ptp else { return nil }
        if state == .noNetwork {
            text = interfaces.count == 1 ? localized("PTP can't use %@.", interfaces[0])
                : localized("PTP can't use the network.")
            detail = nil
        } else {
            text = localized("No clock on domain %@.", "\(ptp.domain)")
            detail = ptp.otherDomainNumber.map { localized("Domain %@ has one.", "\($0)") }
        }
    }
}

extension DriverMessage.Ptp {
    /// The message has the other domain only in a sentence, from describe() in
    /// NetworkEngine/PTP/PtpOtherDomains.h
    var otherDomainNumber: Int? {
        guard let otherDomain, let found = otherDomain.range(of: "Announces on domain ") else { return nil }
        return Int(otherDomain[found.upperBound...].prefix { $0.isASCII && $0.isNumber })
    }
}

/// The names of the interfaces that the streams are set to, as System Settings
/// has them. Empty if the streams leave the choice to the driver, which doesn't
/// say what it chose. `names` gives an interface's name.
func interfaceTexts(_ streams: [StreamReading], names: [String: String], isAdvanced: Bool) -> [String] {
    usedInterfaces(streams).map { interface in
        guard let name = names[interface] else { return singleLine(interface) }
        return isAdvanced ? "\(name) (\(interface))" : name
    }
}

/// As the streams have them, "en0" or an address
func usedInterfaces(_ streams: [StreamReading]) -> [String] {
    Set(streams.filter(\.entry.isEnabled).compactMap(\.entry.networkInterface)).sorted()
}
