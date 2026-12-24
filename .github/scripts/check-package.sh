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
    "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl" \
    "/usr/local/bin/aes67ctl" \
    "/usr/local/bin/aes67driver-uninstall" \
    "/usr/local/bin/aes67driver-report"; do
    grep -Fq -- "$expected" <<<"$files" || fail "package payload is missing $expected"
done

# The install scripts are what create the keepalive daemon and its config
expanded="$(mktemp -d "${TMPDIR:-/tmp}/aes67-pkg.XXXXXX")"
trap 'rm -rf "$expanded"' EXIT
pkgutil --expand "$pkg" "$expanded/pkg"
# Every user can run the commands, and only root can change them
bom="$(find "$expanded/pkg" -maxdepth 2 -name Bom | head -1)"
[ -n "$bom" ] || fail "expanded package has no list of files"
modes="$(lsbom -p fmug "$bom")"
for command in aes67ctl aes67driver-uninstall aes67driver-report; do
    grep -Fxq -- "./usr/local/bin/$command"$'\t100755\t0\t0' <<<"$modes" ||
        fail "$command is not owned by root:wheel with mode 755"
done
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
    [ -f "$scripts/$script" ] || fail "install scripts are missing $script"
done
# launchd opens an output file as the service's user, nobody, and doesn't start
# the service if that fails (#648)
if grep -Eq '<key>Standard(Out|Error)Path</key>' "$scripts/configure-driver"; then
    fail "the keepalive service names an output file, so it can't start when that file is missing"
fi

echo "package $pkg contains the driver with its own aes67ctl, aes67ctl, the uninstaller, the report command, the install scripts and the licenses"
