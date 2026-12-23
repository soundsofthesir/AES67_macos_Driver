import SwiftUI

struct ManagerCommands: Commands {
    @ObservedObject var model: ManagerModel
    @ObservedObject var device: DeviceControl
    @Environment(\.openWindow) private var openWindow

    var body: some Commands {
        CommandGroup(replacing: .newItem) {}

        CommandGroup(before: .toolbar) {
            ForEach(Array(model.tabs.enumerated()), id: \.element) { index, tab in
                Button(tab.title) {
                    model.tab = tab
                    openWindow(id: WindowID.main)
                }
                .keyboardShortcut(KeyEquivalent(Character("\(index + 1)")), modifiers: .command)
            }
            Divider()
        }

        CommandMenu("Driver") {
            Menu("Sample Rate") {
                ForEach(DeviceControl.sampleRates, id: \.self) { rate in
                    Toggle(localized("%@ kHz", kilohertzText(rate)), isOn: Binding(
                        get: { model.data?.status?.clock.sampleRate == rate },
                        set: { _ in device.changeSampleRate(to: rate) }
                    ))
                }
            }
            .disabled(model.connection == .noDriver)

            Button("Restart Core Audio") { device.restartCoreAudio() }
                .disabled(device.isRestarting)

            Divider()

            Button("System Checks") { openWindow(id: WindowID.checks) }
        }

        CommandGroup(replacing: .help) {
            Button("AES67 Manager Help") {
                if let url = URL(string: "https://github.com/soundsofthesir/AES67_macos_Driver#readme") {
                    NSWorkspace.shared.open(url)
                }
            }
        }
    }
}
