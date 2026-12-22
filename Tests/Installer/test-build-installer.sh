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

mkdir -p "$WORK/bin" "$WORK/src" "$WORK/elsewhere/AES67Driver.driver/Contents/MacOS"
printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/security"
printf '#!/bin/sh\nexit 0\n' > "$WORK/elsewhere/aes67ctl"
cp "$WORK/elsewhere/aes67ctl" "$WORK/elsewhere/AES67Driver.driver/Contents/MacOS/AES67Driver"
chmod +x "$WORK/bin/security" "$WORK/elsewhere/aes67ctl" "$WORK/elsewhere/AES67Driver.driver/Contents/MacOS/AES67Driver"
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
echo "9.8.7-build.65" > "$WORK/src/VERSION.txt"

build() {
    OUT=$(cd "$WORK/src" && env -u DEVELOPER_ID_APP -u DEVELOPER_ID_INSTALLER -u NOTARY_PROFILE -u REQUIRE_SIGNING \
        PATH="$WORK/bin:$PATH" "$@" Installer/build-installer.sh 2>&1)
    STATUS=$?
}

echo "It packages the driver and aes67ctl it is given"
build DRIVER_BUILD_PATH="$WORK/elsewhere/AES67Driver.driver" CTL_BUILD_PATH="$WORK/elsewhere/aes67ctl"
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
CHECK=$(cd "$WORK/src" && "$ROOT/.github/scripts/check-package.sh" 2>&1) || fail "the package is wrong" "$CHECK"
LEFT=$(ls "$WORK/src/Installer/output")
[ "$LEFT" = "AES67Driver-9.8.7-universal.pkg" ] || fail "output/ has more or less than the package" "$LEFT"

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
