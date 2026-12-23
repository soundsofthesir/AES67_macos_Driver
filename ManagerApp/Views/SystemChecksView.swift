import SwiftUI

/// What the Mac itself says about its network. It sends nothing.
struct SystemChecksView: View {
    private static let ports: [(name: String, port: UInt16)] = [
        (localized("PTP event"), 319), (localized("PTP general"), 320),
        (localized("RTP audio"), 5004), (localized("SAP discovery"), 9875)
    ]

    @State private var network: NetworkChecks?
    @State private var portStates: [UInt16: PortState] = [:]

    var body: some View {
        Form {
            Section {
                row(localized("Network interface"), network?.interface ?? .checking)
                row(localized("Multicast route"), network?.multicastRoute ?? .checking)
                row(localized("macOS firewall"), network?.firewall ?? .checking)
            }
            Section("UDP ports") {
                ForEach(Self.ports, id: \.port) { item in
                    LabeledContent(localized("%1$@, %2$@", item.name, "\(item.port)"),
                                   value: portStates[item.port]?.text ?? "")
                }
            }
            HStack {
                Button("Firewall Settings", action: openFirewallSettings)
                Spacer()
                Button("Check Again", action: check).disabled(network == nil)
            }
        }
        .formStyle(.grouped)
        .frame(width: 440)
        .fixedSize()
        .onAppear(perform: check)
    }

    private func row(_ title: String, _ check: CheckResult) -> some View {
        LabeledContent(title) {
            if check.status == .warning { FaultText(text: check.text) } else { Text(check.text) }
        }
    }

    private func check() {
        network = nil
        portStates = [:]
        DispatchQueue.global(qos: .userInitiated).async {
            let checks = runNetworkChecks()
            let states = Dictionary(uniqueKeysWithValues: Self.ports.map { ($0.port, checkUDPPort($0.port)) })
            DispatchQueue.main.async {
                network = checks
                portStates = states
            }
        }
    }

    private func openFirewallSettings() {
        if let url = URL(string: firewallSettingsAddress), NSWorkspace.shared.open(url) { return }
        showAlert(localized("The Firewall Settings Can't Be Opened"), "")
    }
}
