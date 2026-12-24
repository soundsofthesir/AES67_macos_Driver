import SwiftUI

enum WindowID {
    static let main = "main"
    static let checks = "checks"
}

@main
struct AES67ManagerApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate
    @Environment(\.openWindow) private var openWindow
    @StateObject private var model: ManagerModel
    @StateObject private var changes: StreamChanges
    @StateObject private var device = DeviceControl()

    init() {
        let settings = AppSettings(defaults: .standard)
        let model = ManagerModel(
            monitor: DriverMonitor(),
            settings: settings,
            interfaceNames: networkInterfaceNames,
            appNames: namesOfApps,
            appVersion: appVersion)
        _model = StateObject(wrappedValue: model)
        let search = NetworkSearch()
        _changes = StateObject(wrappedValue: StreamChanges(
            model: model, search: search, settings: settings, macSound: MacSound(settings: settings),
            macName: computerName, oldStreams: { readOldStreams() }))
        // Its aes67ctl would go on for up to 40 seconds
        NotificationCenter.default.addObserver(forName: NSApplication.willTerminateNotification, object: nil,
                                               queue: .main) { _ in search.search(on: nil) }
    }

    var body: some Scene {
        // One window, which openWindow shows again after it was closed
        Window("AES67 Manager", id: WindowID.main) {
            MainWindow(model: model, device: device, changes: changes)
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
