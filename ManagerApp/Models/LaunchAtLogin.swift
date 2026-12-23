import ServiceManagement

enum LaunchAtLogin {
    static var isEnabled: Bool { SMAppService.mainApp.status == .enabled }

    /// Opens the Login Items settings if the app was turned off there: only the
    /// user can allow it again.
    static func set(_ enabled: Bool) throws {
        // Unregistering an app that isn't registered is an error
        guard enabled != isEnabled else { return }
        guard enabled else {
            try SMAppService.mainApp.unregister()
            return
        }
        do {
            try SMAppService.mainApp.register()
        } catch {
            guard SMAppService.mainApp.status == .requiresApproval else { throw error }
        }
        if SMAppService.mainApp.status == .requiresApproval { SMAppService.openSystemSettingsLoginItems() }
    }
}
