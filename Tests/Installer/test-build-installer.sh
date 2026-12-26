#!/bin/bash
#
# Tests Installer/build-installer.sh with a build directory that isn't build/
# (#128). A copy of the packaging files in a temp directory packages a made-up
# driver and aes67ctl, and .github/scripts/check-package.sh checks the result.
# Nothing is signed: a stand-in for security finds no certificates. Nothing is
# installed.
#
# Needs macOS for pkgbuild and productbuild.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
failures=0

fail() {
    echo "  FAIL: $1"
    [ -n "${2:-}" ] && echo "$2" | sed 's/^/    /'
    failures=$((failures + 1))
}

mkdir -p "$WORK/bin" "$WORK/src" "$WORK/elsewhere/AES67Driver.driver/Contents/"{MacOS,Helpers}
printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/security"
chmod +x "$WORK/bin/security"
echo '#include <stdio.h>
int main(void) { return puts(VERSION) < 0; }' > "$WORK/main.c"
clang() { command clang -DVERSION='"one"' "$@"; }
clang -mmacosx-version-min=13.0 -arch arm64 -arch x86_64 -o "$WORK/elsewhere/aes67ctl" "$WORK/main.c" &&
    clang -mmacosx-version-min=13.0 -arch arm64 -o "$WORK/arm64-only" "$WORK/main.c" &&
    clang -mmacosx-version-min=14.0 -arch arm64 -arch x86_64 -o "$WORK/needs-14" "$WORK/main.c" &&
    clang -mmacosx-version-min=14.0 -arch x86_64 -o "$WORK/intel-14" "$WORK/main.c" &&
    lipo -create "$WORK/arm64-only" "$WORK/intel-14" -output "$WORK/intel-needs-14" &&
    command clang -DVERSION='"two"' -mmacosx-version-min=13.0 -arch arm64 -arch x86_64 -o "$WORK/two" "$WORK/main.c" &&
    cp "$WORK/elsewhere/aes67ctl" "$WORK/elsewhere/AES67Driver.driver/Contents/MacOS/AES67Driver" &&
    cp "$WORK/elsewhere/aes67ctl" "$WORK/elsewhere/AES67Driver.driver/Contents/Helpers/aes67ctl" ||
    { echo "could not build the made-up binaries"; exit 1; }
cat > "$WORK/elsewhere/AES67Driver.driver/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key>
    <string>com.aes67driver.audiodevice</string>
    <key>CFBundleExecutable</key>
    <string>AES67Driver</string>
    <key>CFBundleVersion</key>
    <string>1</string>
</dict>
</plist>
PLIST
cp -R "$ROOT/Installer" "$ROOT/LICENSE" "$WORK/src/"
mkdir "$WORK/src/Tools"
cp "$ROOT/Tools/hardware-report.sh" "$WORK/src/Tools/"
echo "9.8.7-build.65" > "$WORK/src/VERSION.txt"
APP="$WORK/src/ManagerApp/AES67Manager.app/Contents"
mkdir -p "$APP/MacOS" "$APP/Resources/en.lproj"
cp "$WORK/elsewhere/aes67ctl" "$APP/MacOS/AES67Manager"
touch "$APP/Resources/en.lproj/Localizable.strings"
cp "$ROOT/ManagerApp/Resources/Info.plist" "$APP/"
plutil -insert CFBundleShortVersionString -string 9.8.7 "$APP/Info.plist"
plutil -insert CFBundleVersion -string 65 "$APP/Info.plist"

build() {
    OUT=$(cd "$WORK/src" && env -u DEVELOPER_ID_APP -u DEVELOPER_ID_INSTALLER -u NOTARY_PROFILE -u REQUIRE_SIGNING \
        PATH="$WORK/bin:$PATH" "$@" Installer/build-installer.sh 2>&1)
    STATUS=$?
}

echo "It packages the driver and aes67ctl it is given"
build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
CHECK=$(cd "$WORK/src" && "$ROOT/.github/scripts/check-package.sh" 2>&1) || fail "the package is wrong" "$CHECK"
cmp -s "$ROOT/Tools/hardware-report.sh" "$WORK/src/Installer/payload/usr/local/bin/aes67driver-report" ||
    fail "aes67driver-report is not the report script"
LEFT=$(ls "$WORK/src/Installer/output")
[ "$LEFT" = "AES67Driver-9.8.7-build.65-universal.pkg" ] || fail "output/ has more or less than the package" "$LEFT"
pkgutil --expand "$WORK/src/Installer/output/$LEFT" "$WORK/expanded"
grep -q '<pkg-info .* version="9\.8\.7\.65"' "$WORK/expanded/AES67Driver.pkg/PackageInfo" ||
    fail "the package version is not 9.8.7.65" "$(cat "$WORK/expanded/AES67Driver.pkg/PackageInfo")"

echo "It leaves the extended attributes of the files out of the package"
# Like com.apple.provenance, this attribute is still there after xattr -cr
mkdir "$WORK/attributes"
# shellcheck disable=SC2016  # expanded by the stand-in
printf '#!/bin/sh\nexec /usr/bin/xattr -wr com.example.kept yes "$2"\n' > "$WORK/attributes/xattr"
chmod +x "$WORK/attributes/xattr"
/usr/bin/xattr -w com.example.kept yes "$WORK/src/Installer/scripts/"*
build PATH="$WORK/attributes:$WORK/bin:$PATH" DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" \
    CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
CHECK=$(cd "$WORK/src" && "$ROOT/.github/scripts/check-package.sh" 2>&1) || fail "the package is wrong" "$CHECK"
pkgutil --expand "$WORK/src/Installer/output/$LEFT" "$WORK/clean"
for expanded in expanded clean; do
    lsbom "$WORK/$expanded/AES67Driver.pkg/Bom" > "$WORK/$expanded.list"
    # Without the times, which are those of the build
    bsdtar -tvf "$WORK/$expanded/AES67Driver.pkg/Payload" | awk '{print $1, $3, $4, $5, $9}' > "$WORK/$expanded.payload"
done
for list in list payload; do
    DIFFERENCE=$(diff "$WORK/expanded.$list" "$WORK/clean.$list") ||
        fail "the attributes changed the $list of the package" "$DIFFERENCE"
done

# What this macOS does with the attributes of the scripts, for the log
pkgbuild --root "$WORK/src/Installer/payload" --scripts "$WORK/src/Installer/scripts" --identifier com.example.test \
    --version 1 "$WORK/attributes.pkg" > /dev/null 2>&1
pkgutil --expand "$WORK/attributes.pkg" "$WORK/with"
mkdir "$WORK/raw"
xar -xf "$WORK/attributes.pkg" -C "$WORK/raw"
echo "  macOS $(sw_vers -productVersion): pkgbuild writes $(bsdtar -tf "$WORK/raw/Scripts" | grep -c '\._') ._ entries for" \
    "the scripts, pkgutil --expand gives $(find "$WORK/with/Scripts" -name '._*' | wc -l | tr -d ' ') files and" \
    "$(xattr -r "$WORK/with/Scripts" | grep -c com.example.kept) attributes"

echo "check-package.sh refuses a package with entries for extended attributes"
# Made by hand: what pkgbuild and pkgutil do with attributes depends on the
# version of macOS
GOOD="$WORK/src/Installer/output/$LEFT"
mkdir -p "$WORK/good" "$WORK/entries/usr/local/bin"
xar -xf "$GOOD" -C "$WORK/good"
echo attributes | tee "$WORK/entries/._preinstall" > "$WORK/entries/usr/local/bin/._aes67ctl"
addEntry() {  # <archive>, <file in entries/>
    bsdtar --format odc --no-mac-metadata -czf "$WORK/archive" "@$1" -C "$WORK/entries" "$2" && mv "$WORK/archive" "$1"
}
refusesEntries() {  # <part of the package>, <what it says>
    local part="$WORK/mixed/AES67Driver.pkg/$1"
    rm -rf "$WORK/mixed" && cp -R "$WORK/good" "$WORK/mixed"
    case "$1" in
        Payload) addEntry "$part" ./usr/local/bin/._aes67ctl ;;
        Scripts) addEntry "$part" ./._preinstall ;;
        Bom)
            { lsbom "$part"; printf './usr/local/bin/._aes67ctl\t100755\t0/0\t0\t0\n'; } > "$WORK/list"
            mkbom -i "$WORK/list" "$part"
            ;;
    esac
    rm "$GOOD"
    (cd "$WORK/mixed" && xar --compression none -cf "$GOOD" -- *)
    if CHECK=$(cd "$WORK/src" && "$ROOT/.github/scripts/check-package.sh" 2>&1); then
        fail "accepted ._ entries in $1"
    fi
    grep -q "$2" <<<"$CHECK" || fail "gave another reason" "$CHECK"
}
refusesEntries Payload "the payload has 1 \._ entries"
refusesEntries Bom "the list of files has \._ entries"
refusesEntries Scripts "the install scripts have \._ entries"

echo "check-package.sh refuses a package that would leave files of an older app behind"
plutil -remove 1 "$WORK/src/Installer/component.plist"
build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
if CHECK=$(cd "$WORK/src" && "$ROOT/.github/scripts/check-package.sh" 2>&1); then
    fail "accepted a package without the app in component.plist" "$OUT"
fi
grep -q "does not replace all of an installed com.aes67driver.manager" <<<"$CHECK" || fail "gave another reason" "$CHECK"
cp "$ROOT/Installer/component.plist" "$WORK/src/Installer/component.plist"

echo "It refuses a driver or an aes67ctl that is not universal (#403)"
build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/arm64-only"
[ "$STATUS" -ne 0 ] || fail "packaged an arm64-only aes67ctl" "$OUT"
grep -q "not a universal .*arm64-only" <<<"$OUT" || fail "did not name the arm64-only aes67ctl" "$OUT"
cp -R "$WORK/elsewhere/AES67Driver.driver" "$WORK/Thin.driver"
cp "$WORK/arm64-only" "$WORK/Thin.driver/Contents/MacOS/AES67Driver"
build DRIVER_BUILD_PATH="$WORK/Thin.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -ne 0 ] || fail "packaged an arm64-only driver" "$OUT"
grep -q "not a universal .*Thin.driver" <<<"$OUT" || fail "did not name the arm64-only driver" "$OUT"

echo "It refuses a driver or an aes67ctl that needs a newer macOS than 13.0 (#533)"
for ctl in needs-14 intel-needs-14; do
    build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/$ctl"
    [ "$STATUS" -ne 0 ] || fail "packaged $ctl as aes67ctl" "$OUT"
    grep -q "minimum macOS is .*14.0, expected 13.0: .*/$ctl" <<<"$OUT" || fail "did not name $ctl" "$OUT"
done
cp -R "$WORK/elsewhere/AES67Driver.driver" "$WORK/Newer.driver"
cp "$WORK/needs-14" "$WORK/Newer.driver/Contents/MacOS/AES67Driver"
build DRIVER_BUILD_PATH="$WORK/Newer.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -ne 0 ] || fail "packaged a driver that needs macOS 14" "$OUT"
grep -q "minimum macOS is 14.0, expected 13.0: .*Newer.driver" <<<"$OUT" || fail "did not name the newer driver" "$OUT"

echo "It refuses a Manager app that is missing, not universal, too new or of another version (#38)"
refusesApp() {  # <what it says>
    build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
    { [ "$STATUS" -ne 0 ] && grep -q "$1" <<<"$OUT"; } || fail "did not refuse with: $1" "$OUT"
}
cp "$WORK/arm64-only" "$APP/MacOS/AES67Manager"
refusesApp "not a universal .*AES67Manager"
cp "$WORK/needs-14" "$APP/MacOS/AES67Manager"
refusesApp "minimum macOS is 14.0, expected 13.0: .*AES67Manager"
cp "$WORK/elsewhere/aes67ctl" "$APP/MacOS/AES67Manager"
plutil -replace CFBundleVersion -string 64 "$APP/Info.plist"
refusesApp "the Manager app is 9.8.7-build.64, VERSION.txt says 9.8.7-build.65"
plutil -replace CFBundleVersion -string 65 "$APP/Info.plist"
mv "$WORK/src/ManagerApp" "$WORK/no-app"
refusesApp "Manager app not found"
mv "$WORK/no-app" "$WORK/src/ManagerApp"
echo "It refuses a driver without a good aes67ctl of its own, which AES67 Manager runs as root (#27)"
withHelper() {  # <file, or "" for none>: a driver with this one, whose path is in DRIVER
    DRIVER="$WORK/helper/AES67Driver.driver"
    rm -rf "$WORK/helper" && mkdir "$WORK/helper" && cp -R "$WORK/elsewhere/AES67Driver.driver" "$DRIVER"
    rm "$DRIVER/Contents/Helpers/aes67ctl"
    [ -z "$1" ] || cp "$1" "$DRIVER/Contents/Helpers/aes67ctl"
}
refusesHelper() {  # <what it says>
    build DRIVER_BUILD_PATH="$DRIVER" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
    { [ "$STATUS" -ne 0 ] && grep -q "$1" <<<"$OUT"; } || fail "did not refuse with: $1" "$OUT"
}
withHelper ""
refusesHelper "no aes67ctl in the driver"
ln -s "$WORK/elsewhere/aes67ctl" "$DRIVER/Contents/Helpers/aes67ctl"
refusesHelper "no aes67ctl in the driver"
withHelper "$WORK/arm64-only"
refusesHelper "not a universal .*Helpers/aes67ctl"
withHelper "$WORK/needs-14"
refusesHelper "minimum macOS is 14.0, expected 13.0: .*Helpers/aes67ctl"
withHelper "$WORK/two"
refusesHelper "the aes67ctl in the driver is another version"

echo "It signs the driver's own aes67ctl before the driver, with the hardened runtime and a timestamp (#27)"
mkdir "$WORK/signing"
cat > "$WORK/signing/security" <<'STUB'
#!/bin/sh
echo '  1) 0123456789ABCDEF "Developer ID Application: Nobody (TEST)"'
STUB
# shellcheck disable=SC2016  # expanded by the stand-in
printf '#!/bin/sh\necho "$*" >> "%s"\n' "$WORK/signed" > "$WORK/signing/codesign"
chmod +x "$WORK/signing/"*
build PATH="$WORK/signing:$PATH" DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" \
    CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
SIGNED=$(sed -n 's/^--force --options runtime --timestamp --sign Developer ID Application: Nobody (TEST) .*payload//p' "$WORK/signed")
[ "$SIGNED" = "/usr/local/bin/aes67ctl
/Library/Audio/Plug-Ins/HAL/AES67Driver.driver/Contents/Helpers/aes67ctl
/Library/Audio/Plug-Ins/HAL/AES67Driver.driver
/Applications/AES67Manager.app" ] || fail "signed something else, or in another order" "$(cat "$WORK/signed")"

echo "It packages build/ when it is given nothing, and fails when that is missing"
build
[ "$STATUS" -ne 0 ] || fail "exited 0 without a driver" "$OUT"
mv "$WORK/elsewhere" "$WORK/src/build"
build
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"

if [ "$failures" -ne 0 ]; then
    echo "build-installer: $failures failed"
    exit 1
fi
echo "build-installer: all passed"
