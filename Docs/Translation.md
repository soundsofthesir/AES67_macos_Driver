# Translating the Manager app

The Manager app is in English. Its texts are in `ManagerApp/Resources/en.lproj`:

- `Localizable.strings` has the texts, one per line, as `"key" = "text";`. The key is the English text.
- `Localizable.stringsdict` has the texts with a count in them, with a form for each plural.

They are plain files because `ManagerApp/build.sh` calls `swiftc` directly. A string catalog (`.xcstrings`) would need Xcode's build system.

## Add a language

1. Copy `en.lproj` to a folder with the language code, such as `de.lproj` or `pt-BR.lproj`.
2. Translate the text to the right of each `=`. Leave the key as it is.
3. Keep each `%@`, `%lld` and `%g`: the app puts a value there. Where the values come in another order, number them: `%2$@ ... %1$@`. Keep the `**` around bold text.
4. In `Localizable.stringsdict`, translate the `<string>` texts, but not the `<key>` names or the lines with `NSString...RuleType` and `lld`. Add the plural forms that the language has: `zero`, `one`, `two`, `few`, `many`. `other` is always needed. A text in `Localizable.strings` with a `%lld` can move to this file if the language needs plural forms for it.
5. Run `python3 .github/scripts/check-localization.py`. It needs no Mac. It fails on an unknown key or a wrong `%`, and lists the texts that are missing. Those show in English.
6. Build the app. `build.sh` copies every `.lproj` folder into it, and macOS picks the language from System Settings.

Not translated: stream names, SDP, file names, log lines, messages from macOS, and the driver and `aes67ctl`.

## Add or change a text in the code

- `Text("No streams")` and other SwiftUI views look up a plain literal themselves.
- Everything else needs `localized("...")` from `ManagerApp/Models/Localization.swift`: a text with a value in it (`localized("%lld streams", count)`), and a `String` that goes to a view, an alert or a menu.
- Add the text to `en.lproj`, with the key and the text the same. CI's Lint job fails if the code and `en.lproj` differ.
