import Foundation

/// What the Settings window stores. One that was never set has its default.
struct AppSettings {
    private enum Key {
        static let advancedView = "advancedView"
        static let showInMenuBar = "showInMenuBar"
    }

    /// Nil keeps nothing, for tests and pictures
    var defaults: UserDefaults?

    var isAdvanced: Bool {
        get { defaults?.object(forKey: Key.advancedView) as? Bool ?? false }
        nonmutating set { defaults?.set(newValue, forKey: Key.advancedView) }
    }

    var isInMenuBar: Bool {
        get { defaults?.object(forKey: Key.showInMenuBar) as? Bool ?? true }
        nonmutating set { defaults?.set(newValue, forKey: Key.showInMenuBar) }
    }
}
