#!/bin/bash
#
# Tests Installer/uninstall.sh without touching the machine.
# A copy of the script runs with its system paths moved into a temp
# directory, with no-op stand-ins for launchctl, killall and sleep, and with
# the root check removed from the copy so it can run unprivileged.
#
# Cases:
#   - with the driver missing, the configuration and Manager app are still
#     offered for removal and removed (#128)
#   - with the driver present, the driver, configuration and Manager app are
#     all removed
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC="$ROOT/Installer/uninstall.sh"
failures=0

fail() {
    echo "  FAIL: $1"
    failures=$((failures + 1))
}

# Sets up $WORK with the redirected system paths and a copy of the script.
setup() {
    WORK=$(mktemp -d)
    mkdir -p "$WORK/bin" "$WORK/HAL" "$WORK/Support/AES67Driver" "$WORK/Apps/AES67Manager.app"
    for c in launchctl killall sleep; do
        printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/$c"
        chmod +x "$WORK/bin/$c"
    done
    printf '#!/bin/sh\necho "$@" >> "%s/pkgutil.log"\nexit 0\n' "$WORK" > "$WORK/bin/pkgutil"
    chmod +x "$WORK/bin/pkgutil"
    sed -e 's|"\$EUID" -ne 0|0 -ne 0|' \
        -e "s|^INSTALL_DIR=.*|INSTALL_DIR=\"$WORK/HAL\"|" \
        -e "s|^CONFIG_DIR=.*|CONFIG_DIR=\"$WORK/Support/AES67Driver\"|" \
        -e "s|^MANAGER_APP=.*|MANAGER_APP=\"$WORK/Apps/AES67Manager.app\"|" \
        "$SRC" | tr -d '\r' > "$WORK/uninstall.sh"
}

# Runs the copy and answers "y" to each of its three prompts.
run_uninstall() {
    printf 'yyy' | PATH="$WORK/bin:$PATH" bash "$WORK/uninstall.sh" > "$WORK/output.txt" 2>&1
}

echo "Case: driver missing, configuration and Manager app present"
setup
run_uninstall
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed when the driver is missing"
[ ! -d "$WORK/Apps/AES67Manager.app" ] || fail "Manager app not removed when the driver is missing"
grep -qx -e "--forget com.aes67.driver" "$WORK/pkgutil.log" 2>/dev/null || fail "pkgutil --forget com.aes67.driver not run"
rm -rf "$WORK"

echo "Case: driver present"
setup
mkdir -p "$WORK/HAL/AES67Driver.driver"
run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed"
[ ! -d "$WORK/Apps/AES67Manager.app" ] || fail "Manager app not removed"
grep -qx -e "--forget com.aes67.driver" "$WORK/pkgutil.log" 2>/dev/null || fail "pkgutil --forget com.aes67.driver not run"
rm -rf "$WORK"

if [ "$failures" -gt 0 ]; then
    echo "uninstall tests: $failures failure(s)"
    exit 1
fi
echo "uninstall tests: all passed"
