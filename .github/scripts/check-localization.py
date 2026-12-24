#!/usr/bin/env python3
"""Checks the text of the Manager app against its .lproj folders.

    .github/scripts/check-localization.py [ManagerApp folder]

Fails when:
- a text in the Swift code is not in the English files, or the other way round
- an English text differs from its key, which is what the app shows without it
- a call of localized() has another number of arguments than its text
- a text for reading is not looked up: one with a \\( ) in it, which has a key
  that this script can't know, or a String that SwiftUI takes as it is
- a translation has a key that English doesn't, or other format specifiers
- a text field hides its label and has no accessibilityLabel(): VoiceOver would
  read only what is in it

A text that a translation lacks shows in English, so that is only a warning.
Needs no Mac.
"""

import pathlib
import plistlib
import re
import sys

# SwiftUI looks up a literal that is the first argument of these
SWIFTUI = (r"\b(?:Text|Button|Label|Toggle|Picker|Section|GroupBox|TextField|Stepper|Window|Menu|LabeledContent|Link"
           r"|DisclosureGroup|SecureField|CommandMenu)\(\s*"
           r"|\.(?:help|accessibilityLabel|accessibilityValue|accessibilityHint|navigationTitle|navigationSubtitle"
           r"|alert|confirmationDialog)\(\s*")
# Nothing looks up a literal in these places
PLAIN = (r"\b(?:title|text|label|message|withTitle|accessibilityDescription):\s*"
         r"|\b(?:messageText|informativeText|toolTip|message|addError|launchAtLoginError)\s*=\s*"
         r"|\bportRow\(\s*")
FIND = re.compile(rf"(?P<localized>\blocalized\(\s*)|(?P<swiftui>{SWIFTUI})|(?P<plain>{PLAIN})")
SPECIFIER = re.compile(r"%(?:(\d+)\$)?(?:#@(\w+)@|[-+ 0#]*\d*(?:\.\d+)?((?:ll|l|h|q|z)?[@a-zA-Z])|%)")
ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "0": "\0", '"': '"', "'": "'", "\\": "\\"}


def read_swift(path):
    """The code without comments and previews, as a list of characters and
    literals. A literal is a tuple of its line, its text, and whether it has a
    \\( ), of which the text leaves out the contents."""
    code = path.read_text(encoding="utf-8").split("\n#Preview")[0]
    parts, at = [], 0
    while at < len(code):
        if code.startswith("//", at):
            at = code.find("\n", at) if "\n" in code[at:] else len(code)
        elif code.startswith("/*", at):
            at = code.index("*/", at) + 2
        elif code.startswith('#"', at):  # a raw string, for a pattern
            at = code.index('"#', at) + 2
            parts.append("_")
        elif code[at] == '"':
            text, end = read_literal(code, at)
            parts.append((code.count("\n", 0, at) + 1, text, "\\(" in code[at:end]))
            at = end
        else:
            parts.append(code[at])
            at += 1
    return parts


def read_literal(code, at):
    """The text of the literal that starts at `at`, and where the code goes on."""
    text, at = "", at + 1
    while code[at] != '"':
        if code[at] != "\\":
            text += code[at]
            at += 1
        elif code[at + 1] == "(":
            depth, at = 1, at + 2
            while depth:
                if code[at] == '"':
                    at = read_literal(code, at)[1]
                    continue
                depth += {"(": 1, ")": -1}.get(code[at], 0)
                at += 1
        elif code[at + 1] == "u":
            end = code.index("}", at)
            text += chr(int(code[at + 3:end], 16))
            at = end + 1
        else:
            text += ESCAPES[code[at + 1]]
            at += 2
    return text, at + 1


def count_arguments(code, at):
    """The arguments after the first one of the call whose first one ends at `at`."""
    depth, count, is_empty = 0, 0, True
    while depth or code[at] != ")":
        if code[at] in "([{":
            depth += 1
        elif code[at] in ")]}":
            depth -= 1
        if code[at] == "," and not depth:
            count, is_empty = count + 1, True
        elif not code[at].isspace():
            is_empty = False
        at += 1
    return count


def modifiers_of_call(code, at):
    """The call whose ( is at `at`, with the modifiers after it."""
    start = at
    while True:
        depth = 0
        while True:
            depth += {"(": 1, ")": -1}.get(code[at], 0)
            at += 1
            if not depth:
                break
        modifier = re.compile(r"\s*\.\w+(?=\()").match(code, at)
        if not modifier:
            return code[start:at]
        at = modifier.end()


def used_texts(path, problems):
    """The keys in a Swift file, each with the first line it is on."""
    literals, code = [], ""
    for part in read_swift(path):
        if isinstance(part, tuple):
            literals.append((len(code), part))
            code += "\x01"  # stands for the literal
        else:
            code += part
    at_offset = dict(literals)
    for field in re.finditer(r"\bTextField(?=\()", code):
        call = modifiers_of_call(code, field.end())
        if ".labelsHidden()" in call and ".accessibilityLabel(" not in call:
            problems.append(f"{path}: a text field needs an accessibilityLabel(): {call[:50].replace(chr(1), "...")!r}")
    keys = {}
    for match in FIND.finditer(code):
        at = match.end()
        if at not in at_offset:
            if match["localized"] and not code[:match.start()].endswith("func "):
                problems.append(f"{path}: localized() needs a literal: {code[match.start():at + 30]!r}")
            continue
        line, text, has_value = at_offset[at]
        # A literal can go on with + "..."
        while more := re.compile(r"\x01\s*\+\s*(?=\x01)").match(code, at):
            at = more.end()
            text += at_offset[at][1]
            has_value = has_value or at_offset[at][2]
        where = f"{path}:{line}"
        if not match["localized"] and not re.search(r"[^\W\d_]", text):
            continue  # nothing to translate
        if has_value:
            problems.append(f'{where}: use localized("...", value) for a text with a value: "{text}"')
        elif match["plain"]:
            problems.append(f'{where}: use localized("{text}"), nothing looks this text up')
        else:
            keys.setdefault(text, where)
            if match["localized"] and count_arguments(code, at + 1) != len(specifiers(text)):
                problems.append(f'{where}: the arguments don\'t match "{text}"')
    return keys


def specifiers(text, variables=None):
    """The format specifiers of a text by the number of their argument. Each
    plural variable counts as the type of its value."""
    found, following = {}, 1
    for match in SPECIFIER.finditer(text):
        number, variable, kind = match.groups()
        if variable:
            kind = (variables or {}).get(variable, {}).get("NSStringFormatValueTypeKey", "?")
        if not kind:  # %%
            continue
        found[int(number or following)] = kind
        following += 0 if number else 1
    return found


def read_strings(path, problems):
    """A .strings file, in the form "key" = "text"; with comments."""
    code = path.read_text(encoding="utf-8")
    texts, at = {}, 0
    space = re.compile(r"(?:\s|//[^\n]*|/\*.*?\*/)*", re.DOTALL)

    def skip(token):
        nonlocal at
        at = space.match(code, at).end()
        if not code.startswith(token, at):
            sys.exit(f"{path}:{code.count(chr(10), 0, at) + 1}: expected {token}")

    while space.match(code, at).end() < len(code):
        skip('"')
        key, at = read_literal(code, at)
        skip("=")
        at += 1
        skip('"')
        text, at = read_literal(code, at)
        skip(";")
        at += 1
        if key in texts:
            problems.append(f'{path}: "{key}" is there twice')
        texts[key] = text
    return texts


def check_plural(path, key, entry, problems):
    """Checks one entry of a .stringsdict file against its key."""
    variables = {name: value for name, value in entry.items() if isinstance(value, dict)}
    text = entry["NSStringLocalizedFormatKey"]
    if specifiers(text, variables) != specifiers(key):
        problems.append(f'{path}: the format specifiers of "{key}" differ')
    names = {match[2] for match in SPECIFIER.finditer(text) if match[2]}
    if names != set(variables) or not names:
        problems.append(f'{path}: "{key}" doesn\'t use the variables that it has')
    for variable in variables.values():
        kind = variable.get("NSStringFormatValueTypeKey")
        if variable.get("NSStringFormatSpecTypeKey") != "NSStringPluralRuleType" or "other" not in variable:
            problems.append(f'{path}: "{key}" is not a plural rule with an "other"')
        for form, form_text in variable.items():
            if not form.startswith("NSString") and specifiers(form_text) not in ({}, {1: kind}):
                problems.append(f'{path}: the "{form}" of "{key}" has another format specifier')


def read_language(folder, problems):
    """The texts of one .lproj folder, with None for one that has plural forms."""
    texts = read_strings(folder / "Localizable.strings", problems)
    path = folder / "Localizable.stringsdict"
    for key, entry in (plistlib.loads(path.read_bytes()) if path.exists() else {}).items():
        check_plural(path, key, entry, problems)
        if key in texts:
            problems.append(f'{path}: "{key}" is in Localizable.strings too')
        texts[key] = None
    for key, text in texts.items():
        if text is not None and specifiers(text) != specifiers(key):
            problems.append(f'{folder}: the format specifiers of "{key}" differ')
    return texts


def main():
    app = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "ManagerApp")
    problems, used = [], {}
    sources = [app / "AES67ManagerApp.swift", *sorted(app.glob("Models/*.swift")), *sorted(app.glob("Views/*.swift"))]
    for path in sources:
        for key, where in used_texts(path, problems).items():
            used.setdefault(key, where)

    english = read_language(app / "Resources/en.lproj", problems)
    for key in used.keys() - english.keys():
        problems.append(f'{used[key]}: not in en.lproj: "{key}"')
    for key in english.keys() - used.keys():
        problems.append(f'en.lproj: no code uses "{key}"')
    for key, text in english.items():
        if text not in (None, key):
            problems.append(f'en.lproj: the text of "{key}" differs from the key')

    for folder in sorted((app / "Resources").glob("*.lproj")):
        if folder.name == "en.lproj":
            continue
        texts = read_language(folder, problems)
        problems += [f'{folder}: English doesn\'t have "{key}"' for key in texts.keys() - english.keys()]
        for key in sorted(english.keys() - texts.keys()):
            print(f'WARNING: {folder} has no "{key}"')

    for problem in sorted(problems):
        print(f"ERROR: {problem}".replace("\n", "\\n"), file=sys.stderr)
    if problems:
        sys.exit(1)
    print(f"{len(used)} texts, all in en.lproj")


if __name__ == "__main__":
    main()
