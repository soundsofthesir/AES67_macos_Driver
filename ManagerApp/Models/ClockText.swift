import Foundation

/// The clock as the toolbar names it
enum ClockState: Equatable {
    case locked
    /// PTP hears a clock, but isn't locked to it yet or its time isn't
    /// confirmed. Or the device is about to follow a receive stream
    case unlocked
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
            self = status.clock.stable ? .fromStream : .unlocked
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
        case .locked: self = ptp.timeConfirmed == false ? .unlocked : .locked
        case .acquiring: self = ptp.grandmaster == nil ? .none : .unlocked
        case .holdover: self = .none
        case .other: return nil
        }
    }

    var text: String {
        switch self {
        case .locked: return localized("Locked")
        case .unlocked, .none, .noNetwork: return localized("Unlocked")
        case .thisMac: return localized("This Mac")
        case .fromStream: return localized("From a stream")
        case .off: return localized("Off")
        }
    }

    var isBad: Bool { self == .none || self == .noNetwork }

    /// The offset is from the driver's own idea of the time, so while that isn't confirmed it says nothing
    var showsOffset: Bool { !isBad && self != .unlocked }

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

    /// `names` and `isAdvanced` are for the name of PTP's interface
    init?(_ data: DriverData?, names: [String: String] = [:], isAdvanced: Bool = false) {
        guard let data, let state = data.clockState, state.isBad, let ptp = data.status?.ptp else { return nil }
        if state == .noNetwork {
            text = data.ptpInterface.map {
                localized("PTP can't use %@.", interfaceText($0, names: names, isAdvanced: isAdvanced))
            } ?? localized("PTP can't use the network.")
            detail = nil
        } else {
            text = localized("No clock on domain %@.", "\(ptp.domain)")
            detail = ptp.domainWithClock.map { localized("Domain %@ has one.", "\($0)") }
        }
    }
}

/// An interface as System Settings names it, or its own name if `names` lacks it
func interfaceText(_ interface: String, names: [String: String], isAdvanced: Bool) -> String {
    guard let name = names[interface] else { return singleLine(interface) }
    // macOS has "Ethernet Adapter (en4)" for adapters without a name
    let suffix = " (\(interface))"
    return isAdvanced && !name.hasSuffix(suffix) ? name + suffix : name
}

extension DriverData {
    /// The interfaces that the streams and PTP use now, as "en0". From a driver
    /// that doesn't say, the ones that the streams are set to, which can be
    /// addresses. Those leave out a choice that is the driver's own.
    var usedInterfaces: [String] {
        let used = reportsInterfaces
            ? (status?.streams ?? []).map(\.networkInterface) + [status?.ptp?.networkInterface]
            : streams.filter(\.entry.isEnabled).map(\.entry.networkInterface)
        return Set(used.compactMap { $0 }).sorted()
    }
}
