import SwiftUI

enum WindowID {
    static let main = "main"
    static let checks = "checks"
}

@main
struct AES67ManagerApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate
    @Environment(\.openWindow) private var openWindow
    @StateObject private var model = ManagerModel(
        monitor: DriverMonitor(),
        settings: AppSettings(defaults: .standard),
        system: .init(isDriverInstalled: { DeviceControl.isDriverInstalled }, interfaceNames: networkInterfaceNames),
        appVersion: appVersion)
    @StateObject private var device = DeviceControl()

    var body: some Scene {
        // One window, which openWindow shows again after it was closed
        Window("AES67 Manager", id: WindowID.main) {
            MainWindow(model: model, device: device)
        }
        .windowToolbarStyle(.unified(showsTitle: false))
        .defaultSize(width: 900, height: 560)
        .commands { ManagerCommands(model: model, device: device) }

        Window("System Checks", id: WindowID.checks) { SystemChecksView() }
            .windowResizability(.contentSize)

        Settings { SettingsView(model: model) }

        MenuBarExtra(isInserted: $model.isInMenuBar) {
            MenuPanel(model: model) {
                NSApp.activate(ignoringOtherApps: true)
                openWindow(id: WindowID.main)
            }
        } label: {
            MenuBarSymbol(faultCount: model.faultCount)
        }
        .menuBarExtraStyle(.window)
    }
}

/// As the driver writes its own
private let appVersion: String = {
    let info = Bundle.main.infoDictionary
    let version = info?["CFBundleShortVersionString"] as? String ?? ""
    let build = info?["CFBundleVersion"] as? String ?? ""
    return build.isEmpty ? version : "\(version) build \(build)"
}()

final class AppDelegate: NSObject, NSApplicationDelegate {
    /// The menu bar item goes on without the window
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { false }
}
