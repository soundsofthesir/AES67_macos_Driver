import SwiftUI

struct SettingsView: View {
    private static let projectAddress = "https://github.com/soundsofthesir/AES67_macos_Driver"

    @ObservedObject var model: ManagerModel
    @State private var opensAtLogin = LaunchAtLogin.isEnabled

    var body: some View {
        VStack(spacing: 0) {
            Form {
                Toggle("Advanced view", isOn: $model.isAdvanced)
                Toggle("Show in menu bar", isOn: $model.isInMenuBar)
                Toggle("Open at login", isOn: Binding(get: { opensAtLogin }, set: setOpensAtLogin))
            }
            .formStyle(.grouped)
            copyright
        }
        .frame(width: 400)
        .fixedSize()
        // System Settings can change it too
        .onAppear { opensAtLogin = LaunchAtLogin.isEnabled }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            opensAtLogin = LaunchAtLogin.isEnabled
        }
    }

    @ViewBuilder private var copyright: some View {
        if let line = copyrightLine(Bundle.main.infoDictionary), let address = URL(string: Self.projectAddress) {
            Link(destination: address) {
                Text(verbatim: line)
                    .font(.caption)
                    .foregroundColor(.secondary)
                    .multilineTextAlignment(.center)
            }
            .help(Text(verbatim: Self.projectAddress))
            .accessibilityLabel(Text(verbatim: line))
            .padding([.horizontal, .bottom])
        }
    }

    private func setOpensAtLogin(_ isOn: Bool) {
        do {
            try LaunchAtLogin.set(isOn)
        } catch {
            showAlert(localized("Open at Login Not Changed"), error.localizedDescription)
        }
        opensAtLogin = LaunchAtLogin.isEnabled
    }
}
