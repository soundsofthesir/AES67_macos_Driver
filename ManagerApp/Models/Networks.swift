import Combine
import Foundation
import SystemConfiguration

/// A service of the Network settings, which can have any name
struct NetworkService: Equatable {
    enum Kind { case wired, wireless, bridge }

    /// "en0"
    let networkInterface: String
    let name: String
    let kind: Kind
}

/// A network that the driver can use
struct NetworkChoice: Identifiable, Equatable {
    enum State { case connected, noCable, wireless }

    /// The name of its interface: "en0"
    let id: String
    let name: String
    let state: State

    var stateText: String {
        switch state {
        case .connected: return localized("Connected")
        case .noCable: return localized("No cable")
        case .wireless: return localized("Sound can drop out")
        }
    }
}

/// What of the services can be chosen, in their order. `hasLink` is nil for an
/// interface that this Mac doesn't have now, as of an adapter that isn't plugged in.
/// Wi-Fi without a network can't be chosen, nor a bridge without a link, which
/// every Mac with Thunderbolt has.
func networkChoices(_ services: [NetworkService], addressed: Set<String>,
                    hasLink: (String) -> Bool?) -> [NetworkChoice] {
    var choices: [NetworkChoice] = []
    for service in services where !choices.contains(where: { $0.id == service.networkInterface }) {
        guard isInterfaceName(service.networkInterface),
              let hasLink = hasLink(service.networkInterface) else { continue }
        let isConnected = hasLink && addressed.contains(service.networkInterface)
        let state: NetworkChoice.State
        switch service.kind {
        case .wired where isConnected, .bridge where isConnected: state = .connected
        case .wired where !hasLink: state = .noCable
        case .wireless where isConnected: state = .wireless
        default: continue
        }
        choices.append(NetworkChoice(id: service.networkInterface, name: singleLine(service.name), state: state))
    }
    return choices
}

extension [NetworkChoice] {
    /// The one to offer first: `wanted` if it is there, or one with a cable
    func first(wanted: String?) -> String? {
        (first { $0.id == wanted } ?? first { $0.state == .connected } ?? first)?.id
    }

    /// For the arrow keys, which stop at the ends
    func next(to id: String?, by step: Int) -> String? {
        guard let index = firstIndex(where: { $0.id == id }) else { return first?.id }
        return self[Swift.min(Swift.max(index + step, 0), count - 1)].id
    }
}

/// The services with IPv4 that are on, in the order of the Network settings
func networkServices() -> [NetworkService] {
    guard let preferences = SCPreferencesCreate(nil, "AES67 Manager" as CFString, nil),
          let set = SCNetworkSetCopyCurrent(preferences) else { return [] }
    let order = SCNetworkSetGetServiceOrder(set) as? [String] ?? []
    let services = (SCNetworkSetCopyServices(set) as? [SCNetworkService] ?? []).filter { service in
        SCNetworkServiceGetEnabled(service)
            && SCNetworkServiceCopyProtocol(service, kSCNetworkProtocolTypeIPv4)
                .map(SCNetworkProtocolGetEnabled) == true
    }
    func place(_ service: SCNetworkService) -> Int {
        SCNetworkServiceGetServiceID(service).flatMap { order.firstIndex(of: $0 as String) } ?? order.count
    }
    return services.sorted { place($0) < place($1) }.compactMap { service in
        guard let interface = SCNetworkServiceGetInterface(service), let kind = kind(of: interface),
              let device = SCNetworkInterfaceGetBSDName(interface),
              let name = SCNetworkServiceGetName(service) else { return nil }
        return NetworkService(networkInterface: device as String, name: name as String, kind: kind)
    }
}

/// Nil for a VPN and others that carry no multicast of the local network
private func kind(of interface: SCNetworkInterface) -> NetworkService.Kind? {
    guard let type = SCNetworkInterfaceGetInterfaceType(interface) else { return nil }
    if CFEqual(type, kSCNetworkInterfaceTypeIEEE80211) { return .wireless }
    let wired = [kSCNetworkInterfaceTypeEthernet, kSCNetworkInterfaceTypeBond, kSCNetworkInterfaceTypeVLAN]
    if wired.contains(where: { CFEqual(type, $0) }) { return .wired }
    // SystemConfiguration has no constant for it
    return type as String == "Bridge" ? .bridge : nil
}

func readNetworks() -> NetworkReading {
    let services = networkServices()
    let addressed = Set(localNetworkAddresses().map(\.interface))
    return NetworkReading(
        choices: networkChoices(services, addressed: addressed) { isInterfaceHere($0) ? interfaceHasLink($0) : nil },
        names: Dictionary(services.map { ($0.networkInterface, singleLine($0.name)) },
                          uniquingKeysWith: { first, _ in first }))
}

/// Whether this Mac has the interface now
func isInterfaceHere(_ name: String) -> Bool { if_nametoindex(name) != 0 }

struct NetworkReading: Equatable {
    var choices: [NetworkChoice] = []
    /// Of all services, also those whose adapter isn't plugged in
    var names: [String: String] = [:]
}

/// The networks, up to date while a view shows them. Used on the main thread.
final class NetworkList: ObservableObject {
    @Published private(set) var reading: NetworkReading?

    private static let queueName = "com.aes67.manager.networks"
    private let queue = DispatchQueue(label: queueName, qos: .userInitiated)
    private let read: () -> NetworkReading
    private let watch: (DispatchQueue, @escaping () -> Void) -> AnyObject?
    private var watcher: AnyObject?
    private var watchers = 0

    /// `watch` calls its closure on the queue after each change, until its result is freed
    init(read: @escaping () -> NetworkReading = readNetworks,
         watch: @escaping (DispatchQueue, @escaping () -> Void) -> AnyObject? = { NetworkWatcher(on: $0, $1) }) {
        self.read = read
        self.watch = watch
    }

    /// Each view that shows them calls it once when it comes, and once when it goes
    func follow(_ isShown: Bool) {
        watchers += isShown ? 1 : -1
        guard watchers > 0 else {
            watcher = nil
            return
        }
        guard watcher == nil else { return }
        watcher = watch(queue) { [weak self] in self?.update() }
        queue.async { [weak self] in self?.update() }
    }

    private func update() {
        let new = read()
        DispatchQueue.main.async { [weak self] in
            guard let self, new != reading else { return }
            reading = new
        }
    }
}

/// Says when an interface, its cable, its address or a service changes
final class NetworkWatcher {
    private final class Target {
        let changed: () -> Void
        init(_ changed: @escaping () -> Void) { self.changed = changed }
    }

    private var store: SCDynamicStore?

    init(on queue: DispatchQueue, _ changed: @escaping () -> Void) {
        let target = Target(changed)
        // The store keeps the target for as long as it can call it, but only
        // from SCDynamicStoreCreate() on
        store = withExtendedLifetime(target) {
            var context = SCDynamicStoreContext(
                version: 0, info: Unmanaged.passUnretained(target).toOpaque(),
                retain: { UnsafeRawPointer(Unmanaged<Target>.fromOpaque($0).retain().toOpaque()) },
                release: { Unmanaged<Target>.fromOpaque($0).release() }, copyDescription: nil)
            return SCDynamicStoreCreate(nil, "AES67 Manager" as CFString, { _, _, info in
                guard let info else { return }
                Unmanaged<Target>.fromOpaque(info).takeUnretainedValue().changed()
            }, &context)
        }
        guard let store else { return }
        let patterns = ["State:/Network/Interface", "State:/Network/Interface/.*/Link",
                        "State:/Network/Interface/.*/IPv4", "Setup:/Network/Service/.*"]
        SCDynamicStoreSetNotificationKeys(store, nil, patterns as CFArray)
        SCDynamicStoreSetDispatchQueue(store, queue)
    }

    deinit { if let store { SCDynamicStoreSetDispatchQueue(store, nil) } }
}
