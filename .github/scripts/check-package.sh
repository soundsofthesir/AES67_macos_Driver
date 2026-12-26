#!/usr/bin/env bash
#
# check-package.sh
# Expands the unsigned .pkg built by Installer/build-installer.sh and asserts
# what it installs, so a packaging change that drops the driver, aes67ctl or
# the uninstaller, or shows the wrong license, fails here instead of on a user's Mac.
#
#   .github/scripts/check-package.sh [pkg]

set -euo pipefail

fail() { echo "ERROR: $1" >&2; exit 1; }

pkg="${1:-}"
if [ -z "$pkg" ]; then
    pkg="$(ls -1 Installer/output/AES67Driver-*.pkg 2>/dev/null | head -1 || true)"
fi
[ -n "$pkg" ] && [ -f "$pkg" ] || fail "no package: run Installer/build-installer.sh first"

version="$(tr -d '[:space:]' < VERSION.txt)"
case "$(basename "$pkg")" in
    "AES67Driver-$version-universal.pkg") ;;
    *) fail "$(basename "$pkg") is not AES67Driver-$version-universal.pkg, the version in VERSION.txt" ;;
esac

files="$(pkgutil --payload-files "$pkg")"
for expected in \
    "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver" \
    "/Applications/AES67Manager.app/Contents/MacOS/AES67Manager" \
    "/Applications/AES67Manager.app/Contents/Resources/en.lproj/Localizable.strings" \
    "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl" \
    "/usr/local/bin/aes67ctl" \
    "/usr/local/bin/aes67driver-uninstall" \
    "/usr/local/bin/aes67driver-report"; do
    grep -Fq -- "$expected" <<<"$files" || fail "package payload is missing $expected"
done
# pkgbuild adds these for extended attributes, which come from the Mac that
# built the package and not from the build
attributes="$(grep -E '(^|/)\._' <<<"$files" || true)"
[ -z "$attributes" ] ||
    fail "the payload has $(wc -l <<<"$attributes" | tr -d ' ') ._ entries, the first is $(head -1 <<<"$attributes")"

# The install scripts are what create the keepalive daemon and its config
expanded="$(mktemp -d "${TMPDIR:-/tmp}/aes67-pkg.XXXXXX")"
trap 'rm -rf "$expanded"' EXIT
pkgutil --expand "$pkg" "$expanded/pkg"
# Every user can run the commands, and only root can change them
bom="$(find "$expanded/pkg" -maxdepth 2 -name Bom | head -1)"
[ -n "$bom" ] || fail "expanded package has no list of files"
modes="$(lsbom -p fmug "$bom")"
attributes="$(cut -f1 <<<"$modes" | grep -E '(^|/)\._' || true)"
[ -z "$attributes" ] || fail "the list of files has ._ entries, the first is $(head -1 <<<"$attributes")"
count="$(wc -l <<<"$modes" | tr -d ' ')"
grep -Fq "<payload numberOfFiles=\"$count\"" "$expanded/pkg/AES67Driver.pkg/PackageInfo" ||
    fail "PackageInfo does not have the $count files of the list"
[ "$(wc -l <<<"$files" | tr -d ' ')" = "$count" ] || fail "the payload does not have the $count files of the list"
for command in aes67ctl aes67driver-uninstall aes67driver-report; do
    grep -Fxq -- "./usr/local/bin/$command"$'\t100755\t0\t0' <<<"$modes" ||
        fail "$command is not owned by root:wheel with mode 755"
done
# Every user can open the app, and only root can change it
app="./Applications/AES67Manager.app"
for entry in "$app"$'\t40755\t0\t0' "$app/Contents/MacOS/AES67Manager"$'\t100755\t0\t0'; do
    grep -Fxq -- "$entry" <<<"$modes" || fail "the Manager app is not owned by root:wheel with mode 755"
done
grep -Fxq -- "./Applications"$'\t40775\t0\t80' <<<"$modes" ||
    fail "the package would change the owner or mode of /Applications"
# Only a bundle that is listed here is replaced as a whole. Otherwise files of
# an older one can stay in it and break its signature.
package_info="$expanded/pkg/AES67Driver.pkg/PackageInfo"
replaced="$(sed -n '/<upgrade-bundle>/,/<\/upgrade-bundle>/p' "$package_info")"
for bundle in com.aes67driver.audiodevice com.aes67driver.manager; do
    [[ "$replaced" == *"<bundle id=\"$bundle\""* ]] ||
        fail "the package does not replace all of an installed $bundle"
done
# With a bundle in <relocate>, Installer puts the new one where it finds another
# copy, for example in a build folder, and not where the package says
relocated="$(sed -n '/<relocate>/,/<\/relocate>/p' "$package_info")"
[[ "$relocated" != *"<bundle "* ]] ||
    fail "the package installs a bundle somewhere else if it finds another copy"
# AES67 Manager runs this copy as root, and only if nobody else can change it or
# a folder above it
helper="./Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl"
grep -Fxq -- "$helper"$'\t100755\t0\t0' <<<"$modes" ||
    fail "the driver's own aes67ctl is not a file of root:wheel with mode 755"
folder="$(dirname "$helper")"
while [ "$folder" != "." ]; do
    grep -Fxq -- "$folder"$'\t40755\t0\t0' <<<"$modes" || fail "$folder is not owned by root:wheel with mode 755"
    folder="$(dirname "$folder")"
done
[ -f "$expanded/pkg/Distribution" ] || fail "expanded package has no Distribution"
# The receipt gets this version. Without the build number, every release of 0.1.0
# looks the same to macOS and to an MDM (#175).
package_version="${version%-build.*}.${version##*-build.}"
for file in AES67Driver.pkg/PackageInfo Distribution; do
    grep -Fq " version=\"$package_version\"" "$expanded/pkg/$file" ||
        fail "$file does not have the package version $package_version"
done
# Without it Installer asks for Rosetta on Apple Silicon
grep -q 'hostArchitectures="arm64,x86_64"' "$expanded/pkg/Distribution" ||
    fail "Distribution does not name both architectures"
# The license shown is LICENSE, byte for byte, then the third-party notices
license="$expanded/pkg/Resources/license.txt"
[ -f "$license" ] || fail "package has no license text"
{ cat LICENSE; echo; cat Installer/third-party-licenses.txt; } | cmp - "$license" ||
    fail "the license shown is not LICENSE and the third-party notices"
grep -q "Victor Gaydov" "$license" || fail "libASPL's notice is missing"
scripts="$(find "$expanded/pkg" -maxdepth 2 -type d -name Scripts | head -1)"
[ -n "$scripts" ] || fail "expanded package has no install scripts"
for script in preinstall postinstall configure-driver; do
    [ -x "$scripts/$script" ] || fail "install scripts are missing $script, or it can't be run"
done
# From the archive itself: what pkgutil --expand makes of these entries can
# depend on the version of macOS
mkdir "$expanded/raw"
xar -xf "$pkg" -C "$expanded/raw"
entries="$(bsdtar -tf "$expanded/raw/AES67Driver.pkg/Scripts")"
attributes="$(grep -E '(^|/)\._' <<<"$entries" || true)"
[ -z "$attributes" ] || fail "the install scripts have ._ entries: $(xargs <<<"$attributes")"
# launchd opens an output file as the service's user, nobody, and doesn't start
# the service if that fails (#648)
if grep -Eq '<key>Standard(Out|Error)Path</key>' "$scripts/configure-driver"; then
    fail "the keepalive service names an output file, so it can't start when that file is missing"
fi

echo "package $pkg contains the driver with its own aes67ctl, the Manager app, aes67ctl, the uninstaller, the report command, the install scripts and the licenses"
