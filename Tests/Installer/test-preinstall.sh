#!/bin/bash
#
# Tests Installer/scripts/preinstall without touching the machine.
# A copy of the script runs with its log and driver path moved into a temp
# directory, and with stand-ins for the commands that report on the Mac
# (sw_vers, uname, df, id).
#
# Cases:
#   - no installer script uses /tmp, where any user can plant a symlink (#127)
#   - a normal run passes and starts a new log
#   - an Intel Mac gets no warning: the driver is universal (#128)
#   - when the log can't be written, the checks still run and decide (#127)
#   - the install stops when a check fails or can't be read, or without root
#   - the package replaces the driver whatever its version, as preinstall says (#516)
#
# Runs on macOS (ctest) and Linux (Tests/Linux/run-portable-tests.sh).
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SCRIPT="$ROOT/Installer/scripts/preinstall"
failures=0

fail() {
    echo "  FAIL: $1"
    [ -n "${2:-}" ] && echo "$2" | sed 's/^/    /'
    failures=$((failures + 1))
}

setup() {
    WORK=$(mktemp -d)
    LOG="$WORK/log/install.log"
    mkdir -p "$WORK/bin" "$WORK/log"
    printf '#!/bin/sh\necho "${FAKE_OS-15.1}"\n' > "$WORK/bin/sw_vers"
    printf '#!/bin/sh\necho "${FAKE_ARCH-arm64}"\n' > "$WORK/bin/uname"
    printf '#!/bin/sh\necho "/dev/disk1 900000 100000 ${FAKE_FREE_KB-800000} 10%% /"\n' > "$WORK/bin/df"
    printf '#!/bin/sh\necho "${FAKE_UID-0}"\n' > "$WORK/bin/id"
    chmod +x "$WORK"/bin/*

    # The checkout may use CRLF line endings; strip CRs so bash can parse the copy
    tr -d '\r' < "$SCRIPT" | sed \
        -e "s|^LOG_FILE=.*|LOG_FILE=\"$LOG\"|" \
        -e "s|^INSTALL_DIR=.*|INSTALL_DIR=\"$WORK/HAL\"|" \
        > "$WORK/preinstall"
    if grep -v '^[[:space:]]*#' "$WORK/preinstall" | grep -vF "$WORK" | grep -n '/var/'; then
        echo "ABORT: preinstall uses the path above, which this test doesn't redirect"
        rm -rf "$WORK"
        exit 1
    fi
}

run_script() {
    OUT=$(PATH="$WORK/bin:$PATH" bash "$WORK/preinstall" 2>&1)
    STATUS=$?
}

echo "No installer script uses /tmp"
FOUND=$(grep -n '/tmp' "$ROOT"/Installer/scripts/*)
[ -z "$FOUND" ] || fail "a root script names /tmp" "$FOUND"

echo "A normal run passes and starts a new log"
setup
echo "old install" > "$LOG"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
grep -q "Pre-installation checks complete" "$LOG" || fail "result not logged" "$OUT"
grep -q "old install" "$LOG" && fail "the old log was kept" "$OUT"
rm -rf "$WORK"

echo "An Intel Mac passes without a warning"
setup
FAKE_ARCH=x86_64 run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
echo "$OUT" | grep -qi "WARNING:\|may not work on Intel" && fail "warned about Intel" "$OUT"
rm -rf "$WORK"

echo "When the log can't be written, the checks still run and decide"
setup
rmdir "$WORK/log"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS because of the log" "$OUT"
echo "$OUT" | grep -q "Pre-installation checks complete" || fail "checks not finished" "$OUT"
FAKE_OS=12.7 run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 on macOS 12" "$OUT"
echo "$OUT" | grep -q "ERROR: This driver requires macOS 13" || fail "no reason given" "$OUT"
rm -rf "$WORK"

echo "The install stops when a check fails or can't be read, or without root"
setup
FAKE_OS=12.7 run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 on macOS 12" "$OUT"
FAKE_OS="" run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with no macOS version" "$OUT"
FAKE_FREE_KB=1000 run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with 1 MB free" "$OUT"
FAKE_FREE_KB=unknown run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with the free space unknown" "$OUT"
FAKE_UID=501 run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 without root" "$OUT"
rm -rf "$WORK"

echo "The package replaces an installed driver, also a newer one"
setup
mkdir -p "$WORK/HAL/AES67Driver.driver"
run_script
echo "$OUT" | grep -q "Previous version will be replaced" || fail "did not say so" "$OUT"
rm -rf "$WORK"
# With BundleIsVersionChecked true, Installer keeps a newer driver.
# "upgrade" replaces the whole bundle, so no file of the newer one stays.
PLIST=$(tr -d '[:space:]' < "$ROOT/Installer/component.plist")
grep -qF "<key>BundleIsVersionChecked</key><false/>" <<<"$PLIST" ||
    fail "component.plist lets a newer driver stay"
grep -qF "<key>BundleOverwriteAction</key><string>upgrade</string>" <<<"$PLIST" ||
    fail "component.plist does not replace the whole driver"

if [ "$failures" -ne 0 ]; then
    echo "preinstall: $failures failed"
    exit 1
fi
echo "preinstall: all passed"
