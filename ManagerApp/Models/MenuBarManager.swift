//
// MenuBarManager.swift
// AES67 Manager - Menu Bar Integration
//
// Provides menu bar icon and quick access to driver controls
//

import SwiftUI
import AppKit
import ServiceManagement

class MenuBarManager: NSObject, ObservableObject {
    private var statusItem: NSStatusItem?
    private weak var driverManager: DriverManager?

    // Set by the main window, which has the SwiftUI actions for these
    var showMainWindow: () -> Void = {}
    var showSettings: () -> Void = {
        NSApp.sendAction(Selector(("showSettingsWindow:")), to: nil, from: nil)
    }

    init(driverManager: DriverManager) {
        self.driverManager = driverManager
        super.init()
        setupMenuBar()
    }

    func setupMenuBar() {
        // Create status bar item
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)

        if let button = statusItem?.button {
            // Use system audio icon
            button.image = NSImage(systemSymbolName: "waveform.circle.fill", accessibilityDescription: localized("AES67 Audio"))
            button.image?.isTemplate = true
            button.toolTip = localized("AES67 Audio Driver")
        }

        // Create menu
        updateMenu()

        // Update menu periodically
        Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            self?.updateMenu()
        }
    }

    func updateMenu() {
        guard let driverManager = driverManager else { return }

        // The Quick Start toggle; on until the user turns it off
        statusItem?.isVisible = UserDefaults.standard.object(forKey: "showInMenuBar") as? Bool ?? true

        let menu = NSMenu()

        // Status section
        let streamCount = driverManager.streams.count
        let statusTitle = streamCount == 0 ? localized("No Streams") : localized("%lld Streams", streamCount)
        let statusMenuItem = NSMenuItem(title: statusTitle, action: nil, keyEquivalent: "")
        statusMenuItem.isEnabled = false
        menu.addItem(statusMenuItem)

        // Driver status
        let driverStatus = driverManager.isDriverLoaded ? localized("✓ Driver Loaded") : localized("✗ Driver Not Loaded")
        let driverItem = NSMenuItem(title: driverStatus, action: nil, keyEquivalent: "")
        driverItem.isEnabled = false
        menu.addItem(driverItem)

        menu.addItem(NSMenuItem.separator())

        // Quick actions
        menu.addItem(NSMenuItem(title: localized("Open Manager"), action: #selector(openMainWindow), keyEquivalent: "o"))
        menu.addItem(NSMenuItem(title: localized("Add Send Stream..."), action: #selector(addStream), keyEquivalent: "n"))

        menu.addItem(NSMenuItem.separator())

        // Stream list (max 5)
        if streamCount > 0 {
            let streamsToShow = min(5, streamCount)
            for i in 0..<streamsToShow {
                let stream = driverManager.streams[i]
                let streamItem = NSMenuItem(
                    title: "  \(stream.name) (\(stream.multicastIP):\(stream.port))",
                    action: nil,
                    keyEquivalent: ""
                )
                streamItem.isEnabled = false
                menu.addItem(streamItem)
            }

            if streamCount > 5 {
                let moreItem = NSMenuItem(title: localized("  ... and %lld more", streamCount - 5), action: nil, keyEquivalent: "")
                moreItem.isEnabled = false
                menu.addItem(moreItem)
            }

            menu.addItem(NSMenuItem.separator())
        }

        // Settings
        menu.addItem(NSMenuItem(title: localized("Preferences..."), action: #selector(openPreferences), keyEquivalent: ","))

        menu.addItem(NSMenuItem.separator())

        // Launch at login
        let launchAtLoginItem = NSMenuItem(
            title: localized("Launch at Login"),
            action: #selector(toggleLaunchAtLogin),
            keyEquivalent: ""
        )
        launchAtLoginItem.state = LaunchAtLogin.isEnabled ? .on : .off
        menu.addItem(launchAtLoginItem)

        menu.addItem(NSMenuItem.separator())

        // Quit
        menu.addItem(NSMenuItem(title: localized("Quit AES67 Manager"), action: #selector(quit), keyEquivalent: "q"))

        // Set target for menu items
        for item in menu.items {
            item.target = self
        }

        // Assign menu to status item
        if let item = statusItem {
            item.menu = menu
        }
    }

    @objc func openMainWindow() {
        NSApp.activate(ignoringOtherApps: true)
        showMainWindow()
    }

    @objc func addStream() {
        openMainWindow()
        driverManager?.showAddStreamSheet = true
    }

    @objc func openPreferences() {
        NSApp.activate(ignoringOtherApps: true)
        showSettings()
    }

    @objc func toggleLaunchAtLogin() {
        do {
            try LaunchAtLogin.set(!LaunchAtLogin.isEnabled)
        } catch {
            NSApp.activate(ignoringOtherApps: true)
            let alert = NSAlert()
            alert.messageText = localized("Launch at Login Not Changed")
            alert.informativeText = error.localizedDescription
            alert.runModal()
        }
        updateMenu()
    }

    @objc func quit() {
        NSApp.terminate(nil)
    }
}

// MARK: - Launch at Login (SMAppService, macOS 13+)

enum LaunchAtLogin {
    static var isEnabled: Bool { SMAppService.mainApp.status == .enabled }

    static func set(_ enabled: Bool) throws {
        // Unregistering an app that isn't registered is an error
        guard enabled != isEnabled else { return }
        if enabled {
            try SMAppService.mainApp.register()
        } else {
            try SMAppService.mainApp.unregister()
        }
    }
}
