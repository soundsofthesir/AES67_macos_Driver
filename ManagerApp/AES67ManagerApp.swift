//
// AES67ManagerApp.swift
// AES67 Manager - Build #18
// SwiftUI application for managing AES67 audio streams
// With menu bar integration and first-run wizard
//

import SwiftUI
import AppKit

@main
struct AES67ManagerApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var appDelegate
    @Environment(\.openWindow) private var openWindow
    @StateObject private var driverManager: DriverManager
    @StateObject private var menuBarManager: MenuBarManager
    @AppStorage("hasCompletedQuickStart") private var hasCompletedQuickStart = false
    @State private var showQuickStart = false

    init() {
        let driverMgr = DriverManager()
        _driverManager = StateObject(wrappedValue: driverMgr)
        _menuBarManager = StateObject(wrappedValue: MenuBarManager(driverManager: driverMgr))
    }

    var body: some Scene {
        // One window, which openWindow shows again after it was closed
        Window("AES67 Manager", id: "main") {
            ContentView()
                .environmentObject(driverManager)
                .environmentObject(menuBarManager)
                .frame(minWidth: 900, minHeight: 600)
                .background {
                    if #available(macOS 14, *) {
                        SettingsOpener(menuBarManager: menuBarManager)
                    }
                }
                .onAppear {
                    menuBarManager.showMainWindow = { openWindow(id: "main") }
                    // Show quick start wizard on first run
                    if !hasCompletedQuickStart {
                        showQuickStart = true
                    }
                }
                .sheet(isPresented: $showQuickStart) {
                    QuickStartView(isPresented: $showQuickStart)
                        .environmentObject(driverManager)
                }
        }
        .windowStyle(.hiddenTitleBar)
        .windowResizability(.contentSize)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("Import SDP File...") {
                    driverManager.importSDPFile()
                }
                .keyboardShortcut("o", modifiers: .command)
            }

            CommandGroup(after: .newItem) {
                Button("Add Send Stream...") {
                    openWindow(id: "main")
                    driverManager.showAddStreamSheet = true
                }
                .keyboardShortcut("n", modifiers: .command)

                Divider()

                Button("Refresh Status") {
                    driverManager.refreshStatus()
                }
                .keyboardShortcut("r", modifiers: .command)
            }

            SelectedStreamCommands()

            CommandGroup(replacing: .help) {
                Button("Quick Start Guide...") {
                    openWindow(id: "main")
                    showQuickStart = true
                }

                Divider()

                Button("AES67 Manager Help") {
                    if let url = URL(string: "https://github.com/soundsofthesir/AES67_macos_Driver#readme") {
                        NSWorkspace.shared.open(url)
                    }
                }
            }
        }

        Settings {
            SettingsView()
                .environmentObject(driverManager)
        }
    }
}

/// Gives the menu bar the action that opens Settings. From macOS 14 on, only
/// a view can get it, and the older showSettingsWindow: message does nothing.
@available(macOS 14, *)
private struct SettingsOpener: View {
    let menuBarManager: MenuBarManager
    @Environment(\.openSettings) private var openSettings

    var body: some View {
        Color.clear.onAppear {
            menuBarManager.showSettings = { openSettings() }
        }
    }
}

// AppDelegate to handle menu bar and app lifecycle
class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: Notification) {
        // Hide dock icon if user prefers menu bar only mode
        // Comment this out to keep dock icon visible
        // NSApp.setActivationPolicy(.accessory)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        // Keep app running when window is closed (menu bar mode)
        return false
    }
}
