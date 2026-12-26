#!/bin/bash
#
# build-installer.sh
# Builds the .pkg that installs the driver, aes67ctl, aes67driver-report, the
# uninstaller, the Manager app and the keepalive LaunchDaemon (the daemon is
# written by scripts/configure-driver).
#
#   ./build-installer.sh            package what is already built
#   ./build-installer.sh --build    rebuild first (incrementally)
#
# It packages what is in build/. DRIVER_BUILD_PATH and CTL_BUILD_PATH name a
# driver and an aes67ctl built elsewhere; CMake's installer target sets them.
# ManagerApp/build.sh always builds the app in ManagerApp/.
#
# Signing is automatic when the keychain has the certificates:
#   "Developer ID Application"  signs the driver, both copies of aes67ctl and
#                               the Manager app
#   "Developer ID Installer"    signs the .pkg
# Set DEVELOPER_ID_APP / DEVELOPER_ID_INSTALLER to pick one when there are
# several. Notarization runs when NOTARY_PROFILE names a profile made with
#   xcrun notarytool store-credentials <profile> --apple-id ... --team-id ...
# A release must be signed and notarized; set REQUIRE_SIGNING=1 to fail
# instead of building an unsigned package.
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$PROJECT_ROOT/build"
OUTPUT_DIR="$SCRIPT_DIR/output"
PAYLOAD_DIR="$SCRIPT_DIR/payload"
SCRIPTS_DIR="$SCRIPT_DIR/scripts"

DRIVER_NAME="AES67Driver.driver"
DRIVER_BUILD_PATH="${DRIVER_BUILD_PATH:-$BUILD_DIR/$DRIVER_NAME}"
CTL_BUILD_PATH="${CTL_BUILD_PATH:-$BUILD_DIR/aes67ctl}"
APP_NAME="AES67Manager.app"
APP_BUILD_PATH="$PROJECT_ROOT/ManagerApp/$APP_NAME"
APP_PAYLOAD_PATH="$PAYLOAD_DIR/Applications/$APP_NAME"

# The copy that AES67 Manager runs as root
DRIVER_CTL="Contents/Helpers/aes67ctl"

PACKAGE_ID="com.aes67.driver"
VERSION="$(tr -d '[:space:]' < "$PROJECT_ROOT/VERSION.txt")"
# 0.1.0.25 from "0.1.0-build.25", so that macOS and an MDM can tell two releases
# of 0.1.0 apart. It counts as newer than 0.1.0, which all packages had up to
# 0.1.0-alpha.6.
PACKAGE_VERSION="${VERSION/-build./.}"
FINAL_PKG="$OUTPUT_DIR/AES67Driver-${VERSION}-universal.pkg"
COMPONENT_PKG="$OUTPUT_DIR/AES67Driver.pkg"
RESOURCES_DIR="$OUTPUT_DIR/resources"

fail() { echo "ERROR: $1" >&2; exit 1; }

# The Manager app belongs to the driver in the same package: same version, and
# the same Macs
check_app() {
    local binary="$APP_BUILD_PATH/Contents/MacOS/AES67Manager" plist="$APP_BUILD_PATH/Contents/Info.plist"
    local arch minimum app_version
    [ -x "$binary" ] || fail "Manager app not found at $APP_BUILD_PATH (run with --build)"
    for arch in arm64 x86_64; do
        lipo "$binary" -verify_arch "$arch" ||
            fail "not a universal (arm64 and x86_64) binary: $binary"
    done
    minimum="$(xcrun vtool -show-build "$binary" | awk '/minos/ {print $2}' | sort -u | paste -sd ' ' -)" ||
        fail "cannot read the minimum macOS of $binary"
    [ "$minimum" = "13.0" ] || fail "minimum macOS is ${minimum:-unknown}, expected 13.0: $binary"
    app_version="$(plutil -extract CFBundleShortVersionString raw "$plist")-build.$(plutil -extract CFBundleVersion raw "$plist")" ||
        fail "cannot read the version of $APP_BUILD_PATH"
    [ "$app_version" = "$VERSION" ] ||
        fail "the Manager app is $app_version, VERSION.txt says $VERSION (run with --build)"
}

# First valid identity whose name starts with $1, or "". $2 is an optional
# find-identity policy (-p codesigning); installer certificates need none.
find_identity() {
    security find-identity -v ${2:+"$2"} 2>/dev/null \
        | sed -nE "s/.*\"($1[^\"]*)\".*/\1/p" | head -1
}

# Rebuild so a stale binary never ships, for example an aes67ctl without the
# keepalive command (#201).
if [ "${1:-}" = "--build" ]; then
    cmake -S "$PROJECT_ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD_DIR" --target AES67Driver aes67ctl
    "$PROJECT_ROOT/ManagerApp/build.sh" --force
fi

[ -d "$DRIVER_BUILD_PATH" ] || fail "driver not found at $DRIVER_BUILD_PATH (run with --build)"
[ -x "$CTL_BUILD_PATH" ] || fail "aes67ctl not found at $CTL_BUILD_PATH (run with --build)"
[ -x "$DRIVER_BUILD_PATH/$DRIVER_CTL" ] && [ ! -L "$DRIVER_BUILD_PATH/$DRIVER_CTL" ] ||
    fail "no aes67ctl in the driver at $DRIVER_BUILD_PATH/$DRIVER_CTL (run with --build)"
# The package name and Distribution.xml promise both architectures and macOS 13
for binary in "$DRIVER_BUILD_PATH/Contents/MacOS/AES67Driver" "$DRIVER_BUILD_PATH/$DRIVER_CTL" "$CTL_BUILD_PATH"; do
    # One architecture a call: lipo of Xcode 27.3 refuses two
    for arch in arm64 x86_64; do
        lipo "$binary" -verify_arch "$arch" ||
            fail "not a universal (arm64 and x86_64) binary: $binary"
    done
    # Each architecture has its own minimum. A value left in the CMake cache can
    # make it newer than the macOS 13 that preinstall accepts.
    minimum="$(xcrun vtool -show-build "$binary" | awk '/minos/ {print $2}' | sort -u | paste -sd ' ' -)" ||
        fail "cannot read the minimum macOS of $binary"
    [ "$minimum" = "13.0" ] ||
        fail "minimum macOS is ${minimum:-unknown}, expected 13.0: $binary (delete CMakeCache.txt in its build directory and rebuild)"
done
# Two builds of it could take different options
[ "$("$DRIVER_BUILD_PATH/$DRIVER_CTL" version | head -1)" = "$("$CTL_BUILD_PATH" version | head -1)" ] ||
    fail "the aes67ctl in the driver is another version than $CTL_BUILD_PATH (run with --build)"
check_app
for s in preinstall postinstall configure-driver; do
    [ -x "$SCRIPTS_DIR/$s" ] || fail "installer script missing or not executable: $SCRIPTS_DIR/$s"
done

APP_ID="${DEVELOPER_ID_APP:-$(find_identity "Developer ID Application" "-pcodesigning")}"
INSTALLER_ID="${DEVELOPER_ID_INSTALLER:-$(find_identity "Developer ID Installer")}"
if [ "${REQUIRE_SIGNING:-0}" = "1" ]; then
    [ -n "$APP_ID" ] || fail "no Developer ID Application certificate"
    [ -n "$INSTALLER_ID" ] || fail "no Developer ID Installer certificate"
    [ -n "${NOTARY_PROFILE:-}" ] || fail "NOTARY_PROFILE is not set"
fi

echo "Packaging $PACKAGE_ID $PACKAGE_VERSION"

# Payload mirrors the install locations.
chmod -R u+w "$PAYLOAD_DIR" 2>/dev/null || true
rm -rf "$OUTPUT_DIR" "$PAYLOAD_DIR"
mkdir -p "$OUTPUT_DIR" "$PAYLOAD_DIR/Library/Audio/Plug-Ins/HAL" "$PAYLOAD_DIR/usr/local/bin" \
    "$PAYLOAD_DIR/Applications"
cp -R "$DRIVER_BUILD_PATH" "$PAYLOAD_DIR/Library/Audio/Plug-Ins/HAL/$DRIVER_NAME"
cp "$CTL_BUILD_PATH" "$PAYLOAD_DIR/usr/local/bin/aes67ctl"
cp -R "$APP_BUILD_PATH" "$APP_PAYLOAD_PATH"
cp "$SCRIPT_DIR/uninstall.sh" "$PAYLOAD_DIR/usr/local/bin/aes67driver-uninstall"
install -m 755 "$PROJECT_ROOT/Tools/hardware-report.sh" "$PAYLOAD_DIR/usr/local/bin/aes67driver-report"
# Drop quarantine and other extended attributes. com.apple.provenance is
# protected and stays; its entries leave the package after pkgbuild.
xattr -cr "$PAYLOAD_DIR"

if [ -n "$APP_ID" ]; then
    echo "Signing binaries with: $APP_ID"
    # The copy in the driver before the driver, whose signature covers it
    for target in "$PAYLOAD_DIR/usr/local/bin/aes67ctl" \
                  "$PAYLOAD_DIR/Library/Audio/Plug-Ins/HAL/$DRIVER_NAME/$DRIVER_CTL" \
                  "$PAYLOAD_DIR/Library/Audio/Plug-Ins/HAL/$DRIVER_NAME"; do
        codesign --force --options runtime --timestamp --sign "$APP_ID" "$target"
        codesign --verify --strict "$target"
    done
    codesign --verify --deep --strict "$PAYLOAD_DIR/Library/Audio/Plug-Ins/HAL/$DRIVER_NAME"
    codesign --force --options runtime --timestamp --sign "$APP_ID" "$APP_PAYLOAD_PATH"
    codesign --verify --deep --strict "$APP_PAYLOAD_PATH"
fi

pkgbuild \
    --root "$PAYLOAD_DIR" \
    --component-plist "$SCRIPT_DIR/component.plist" \
    --identifier "$PACKAGE_ID" \
    --version "$PACKAGE_VERSION" \
    --scripts "$SCRIPTS_DIR" \
    --install-location "/" \
    "$COMPONENT_PKG"

# pkgbuild writes root:wheel and mode 755 for /Applications, and Installer can
# give an existing folder what the package says. Write what macOS has, as
# Apple's own packages do, or administrators could no longer drag apps there.
#
# pkgbuild also adds a ._ entry for each file or folder with an extended
# attribute. macOS gives com.apple.provenance to the files that some programs
# write, so it depends on who starts the build. Take these entries out of the
# list, the payload and the scripts. bsdtar copies the other entries from
# archive to archive, with their owners and modes, and writes no file to disk.
EXPANDED="$OUTPUT_DIR/component"
pkgutil --expand "$COMPONENT_PKG" "$EXPANDED"
lsbom "$EXPANDED/Bom" | sed -E -e $'/^([^\t]*\\/)?\\._[^\t\\/]*(\t|$)/d' \
    -e $'s|^(\\./Applications)\t[0-7]+\t0/0|\\1\t40775\t0/80|' > "$OUTPUT_DIR/files.txt"
mkbom -i "$OUTPUT_DIR/files.txt" "$EXPANDED/Bom"
/usr/bin/bsdtar --format odc --options 'gzip:!timestamp' --exclude '._*' \
    -czf "$OUTPUT_DIR/Payload" "@$EXPANDED/Payload"
mv "$OUTPUT_DIR/Payload" "$EXPANDED/Payload"
find "$EXPANDED/Scripts" -name '._*' -delete
FILE_COUNT="$(wc -l < "$OUTPUT_DIR/files.txt" | tr -d ' ')"
sed -i '' -E "s/(<payload numberOfFiles=\")[0-9]+/\1$FILE_COUNT/" "$EXPANDED/PackageInfo"
pkgutil --flatten "$EXPANDED" "$COMPONENT_PKG"

DIST_XML="$OUTPUT_DIR/Distribution.xml"
sed "s/@PACKAGE_VERSION@/$PACKAGE_VERSION/" "$SCRIPT_DIR/Distribution.xml" > "$DIST_XML"

# What the Installer window shows. The license is LICENSE itself, followed by
# the notices of the code linked into the driver.
mkdir "$RESOURCES_DIR"
cp "$SCRIPT_DIR"/*.html "$RESOURCES_DIR/"
{ cat "$PROJECT_ROOT/LICENSE"; echo; cat "$SCRIPT_DIR/third-party-licenses.txt"; } > "$RESOURCES_DIR/license.txt"

PRODUCT_SIGN_ARGS=()
if [ -n "$INSTALLER_ID" ]; then
    echo "Signing package with: $INSTALLER_ID"
    PRODUCT_SIGN_ARGS=(--sign "$INSTALLER_ID" --timestamp)
fi
productbuild \
    --distribution "$DIST_XML" \
    --package-path "$OUTPUT_DIR" \
    --resources "$RESOURCES_DIR" \
    ${PRODUCT_SIGN_ARGS[@]+"${PRODUCT_SIGN_ARGS[@]}"} \
    "$FINAL_PKG"
rm -rf "$COMPONENT_PKG" "$DIST_XML" "$RESOURCES_DIR" "$EXPANDED" "$OUTPUT_DIR/files.txt"

if [ -n "$INSTALLER_ID" ] && [ -n "${NOTARY_PROFILE:-}" ]; then
    echo "Notarizing..."
    xcrun notarytool submit "$FINAL_PKG" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$FINAL_PKG"
    spctl --assess --type install -vv "$FINAL_PKG"
fi

echo ""
echo "Package: $FINAL_PKG"
pkgutil --payload-files "$FINAL_PKG" | grep -E 'aes67ctl$|\.driver$|\.app$'
if [ -z "$INSTALLER_ID" ]; then
    echo "UNSIGNED: no Developer ID Installer certificate in the keychain."
elif [ -z "${NOTARY_PROFILE:-}" ]; then
    echo "Signed but NOT notarized: set NOTARY_PROFILE to notarize."
else
    echo "Signed, notarized and stapled."
fi
