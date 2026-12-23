import Foundation

/// Where the text of the app comes from: the .lproj folders in the app bundle.
/// The tests set it to ManagerApp/Resources.
var textBundle = Bundle.main

/// Decides the plural forms and how numbers are written. Nil is the user's
/// locale; the tests set one of their own.
var textLocale: Locale?

/// Nil is the Mac's own time zone
var textTimeZone: TimeZone?

/// The text for `key` in the user's language. The key is the English text.
/// Without a translation it is also the result, except that only
/// Localizable.stringsdict has the singular forms.
///
/// `key` must be a literal, so that .github/scripts/check-localization.py can
/// find it. The arguments must match its format specifiers, which the compiler
/// doesn't check: a String for %@, an Int for %lld and a Double for %g or %.1f.
///
/// %lld writes 48000 as "48,000", as SwiftUI's Text does. Pass a String for %@
/// where the digits must stay together, as in a port number.
///
/// SwiftUI looks up a plain literal itself, as in Text("Port"). It doesn't look
/// up a String that is passed to a view, so that needs this function.
func localized(_ key: String, _ arguments: CVarArg...) -> String {
    let text = textBundle.localizedString(forKey: key, value: nil, table: nil)
    return arguments.isEmpty ? text : String(format: text, locale: textLocale ?? .current, arguments: arguments)
}

/// A count with the user's thousands separators
func countText(_ count: UInt64) -> String {
    count.formatted(.number.locale(textLocale ?? .current))
}

/// A measured value with one decimal
func decimalText(_ value: Double) -> String {
    // Not "-0.0"
    let rounded = (value * 10).rounded() / 10
    return (rounded == 0 ? 0 : rounded)
        .formatted(.number.precision(.fractionLength(1)).locale(textLocale ?? .current))
}
