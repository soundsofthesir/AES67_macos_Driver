import Foundation

/// The clock as the toolbar names it
enum ClockState: Equatable {
    case locked
    case locking
    /// PTP is on, and no clock is there or it has gone
    case none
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
        case .none: return localized("None")
        case .thisMac: return localized("This Mac")
        case .fromStream: return localized("From a stream")
        case .off: return localized("Off")
        }
    }
}

/// A fault of the whole network, for the bar at the top
struct NetworkFault: Equatable {
    let text: String
    let detail: String?

    init?(_ status: DriverMessage.Status?) {
        guard let status, let ptp = status.ptp, ClockState(status) == ClockState.none else { return nil }
        text = localized("No clock on domain %@.", "\(ptp.domain)")
        detail = ptp.otherDomainNumber.map { localized("Domain %@ has one.", "\($0)") }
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
func networkText(_ streams: [StreamReading], names: [String: String], isAdvanced: Bool) -> String {
    let interfaces = Set(streams.filter(\.entry.isEnabled).compactMap(\.entry.networkInterface)).sorted()
    return interfaces.map { interface in
        guard let name = names[interface] else { return singleLine(interface) }
        return isAdvanced ? "\(name) (\(interface))" : name
    }.joined(separator: ", ")
}
