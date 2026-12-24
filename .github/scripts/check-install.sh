#!/usr/bin/env bash
#
# check-install.sh
# Installs the build into a temporary root with DESTDIR and asserts the layout
# the installer and the README describe. cmake --install is otherwise only
# exercised on a user's Mac, where a wrong destination is an interruption.
#
#   .github/scripts/check-install.sh [build-dir]

set -euo pipefail

BUILD="${1:-build}"
fail() { echo "ERROR: $1" >&2; exit 1; }

stage="$(mktemp -d "${TMPDIR:-/tmp}/aes67-install.XXXXXX")"
trap 'rm -rf "$stage"' EXIT

# DESTDIR also tells the install rules to skip configure-driver, which is what
# the .pkg's postinstall runs instead
DESTDIR="$stage" cmake --install "$BUILD" >/dev/null

expected=(
    "Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/MacOS/AES67Driver"
    "Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Info.plist"
    "Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl"
    "usr/local/bin/aes67ctl"
    "usr/local/bin/aes67driver-uninstall"
    "usr/local/bin/aes67driver-report"
    "Applications/AES67Manager.app/Contents/MacOS/AES67Manager"
    "Applications/AES67Manager.app/Contents/Resources/en.lproj/Localizable.strings"
    "Applications/AES67Manager.app/Contents/Resources/en.lproj/Localizable.stringsdict"
    "usr/local/share/doc/AES67Driver/README.md"
    "usr/local/share/doc/AES67Driver/VERSION.txt"
)
for path in "${expected[@]}"; do
    [ -e "$stage/$path" ] || fail "install is missing $path"
done

[ -x "$stage/usr/local/bin/aes67ctl" ] || fail "aes67ctl did not install executable"
# AES67 Manager runs this one as root. A link could lead to a file that a user can change
helper="$stage/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl"
[ -x "$helper" ] && [ ! -L "$helper" ] || fail "the driver's own aes67ctl is not an executable file"
[ "$("$helper" version | head -1)" = "$("$stage/usr/local/bin/aes67ctl" version | head -1)" ] ||
    fail "the two copies of aes67ctl have different versions"
[ -x "$stage/usr/local/bin/aes67driver-uninstall" ] || fail "the uninstaller did not install executable"
[ -x "$stage/usr/local/bin/aes67driver-report" ] || fail "the report command did not install executable"

# CI builds the spikes in Tools/ too, and they must never be installed
probes="$(find "$stage" -name '*Probe*')"
[ -z "$probes" ] || fail "a spike was installed: $probes"

shopt -s nullglob
examples=("$stage/usr/local/share/doc/AES67Driver/examples/"*.sdp)
shopt -u nullglob
[ "${#examples[@]}" -gt 0 ] || fail "no example SDP files installed"

codesign --verify --deep --strict "$stage/Library/Audio/Plug-Ins/HAL/AES67Driver.driver" || \
    fail "installed driver bundle does not pass codesign --verify --deep --strict"

echo "install layout: ${#expected[@]} paths and ${#examples[@]} example SDP files, signature valid"
