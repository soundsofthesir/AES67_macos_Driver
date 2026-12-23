import SwiftUI

struct SettingsView: View {
    @ObservedObject var model: ManagerModel
    @State private var opensAtLogin = LaunchAtLogin.isEnabled

    var body: some View {
        Form {
            Toggle("Advanced view", isOn: $model.isAdvanced)
            Toggle("Show in menu bar", isOn: $model.isInMenuBar)
            Toggle("Open at login", isOn: Binding(get: { opensAtLogin }, set: setOpensAtLogin))
        }
        .formStyle(.grouped)
        .frame(width: 400)
        .fixedSize()
        // System Settings can change it too
        .onAppear { opensAtLogin = LaunchAtLogin.isEnabled }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            opensAtLogin = LaunchAtLogin.isEnabled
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
