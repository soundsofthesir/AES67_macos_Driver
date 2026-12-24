import Foundation

/// What the Settings window stores. One that was never set has its default.
struct AppSettings {
    private enum Key {
        static let advancedView = "advancedView"
        static let showInMenuBar = "showInMenuBar"
        static let earlierSoundOutput = "earlierSoundOutput"
        static let oldStreamsOffered = "oldStreamsOffered"
    }

    /// Nil keeps nothing, for tests and pictures
    var defaults: UserDefaults?

    var isAdvanced: Bool {
        get { defaults?.object(forKey: Key.advancedView) as? Bool ?? false }
        nonmutating set { defaults?.set(newValue, forKey: Key.advancedView) }
    }

    /// The UID of the Mac's sound output before the app sent its sound to AES67 Device
    var earlierSoundOutput: String? {
        get { defaults?.string(forKey: Key.earlierSoundOutput) }
        nonmutating set { defaults?.set(newValue, forKey: Key.earlierSoundOutput) }
    }

    /// Whether the user has seen the streams of an earlier version
    var hasOfferedOldStreams: Bool {
        get { defaults?.bool(forKey: Key.oldStreamsOffered) ?? false }
        nonmutating set { defaults?.set(newValue, forKey: Key.oldStreamsOffered) }
    }

    var isInMenuBar: Bool {
        get { defaults?.object(forKey: Key.showInMenuBar) as? Bool ?? true }
        nonmutating set { defaults?.set(newValue, forKey: Key.showInMenuBar) }
    }
}

/// The copyright line of the Settings window, from the app's Info.plist. The
/// text there starts with "Copyright", which the sign already says.
func copyrightLine(_ info: [String: Any]?) -> String? {
    guard let text = info?["NSHumanReadableCopyright"] as? String else { return nil }
    let word = "Copyright "
    let line = text.hasPrefix(word) ? String(text.dropFirst(word.count)) : text
    return line.isEmpty ? nil : line
}
