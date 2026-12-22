#!/bin/bash
#
# Tests Installer/uninstall.sh without touching the machine.
# A copy of the script runs with every system path it uses moved into a temp
# directory, with no-op stand-ins for launchctl, killall and sleep, a fake
# pkgutil and defaults that log their calls, a fake sudo whose user's home is in
# the temp directory, and the root check removed so it can run
# unprivileged. The test stops before running the copy if any system path is
# left in it, so it is safe to run on a Mac with the driver installed, even
# with sudo.
#
# Cases:
#   - driver missing, configuration and Manager app present: both removed (#128)
#   - everything present: all of it removed
#   - only the keepalive service and aes67ctl left: both removed
#   - Manager app settings: removed as the user, other files there kept (#128)
#   - run as root without sudo: no home folder is looked at
#   - only the package receipt left: the receipt is forgotten
#   - nothing installed: nothing to do, receipt not touched
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC="$ROOT/Installer/uninstall.sh"
failures=0

fail() {
    echo "  FAIL: $1"
    failures=$((failures + 1))
}

# Sets up $WORK with a copy of the script whose paths point inside $WORK.
# Nothing is installed yet; each case creates what it needs.
setup() {
    WORK=$(mktemp -d)
    mkdir -p "$WORK/bin" "$WORK/HAL" "$WORK/Support" "$WORK/Apps" \
        "$WORK/LaunchDaemons" "$WORK/log" "$WORK/usrbin" "$WORK/doc" "$WORK/home"
    for c in killall sleep; do
        printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/$c"
        chmod +x "$WORK/bin/$c"
    done
    printf '#!/bin/sh\necho "$@" >> "%s/launchctl.log"\nexit 0\n' "$WORK" > "$WORK/bin/launchctl"
    # pkgutil: --pkg-info succeeds only while $WORK/receipt exists.
    cat > "$WORK/bin/pkgutil" <<EOF
#!/bin/sh
echo "\$@" >> "$WORK/pkgutil.log"
case "\$1" in
    --pkg-info) [ -f "$WORK/receipt" ] ;;
    --forget) rm -f "$WORK/receipt" ;;
esac
EOF
    # sudo: expects "-H -u <user>" and runs the rest with a home in $WORK
    cat > "$WORK/bin/sudo" <<EOF
#!/bin/sh
echo "\$@" >> "$WORK/sudo.log"
[ "\$1 \$2 \$3" = "-H -u tester" ] || exit 1
shift 3
HOME="$WORK/home" exec "\$@"
EOF
    printf '#!/bin/sh\necho "$@" >> "%s/defaults.log"\nexit 0\n' "$WORK" > "$WORK/bin/defaults"
    chmod +x "$WORK/bin/launchctl" "$WORK/bin/pkgutil" "$WORK/bin/sudo" "$WORK/bin/defaults"
    sed -e 's|"\$EUID" -ne 0|0 -ne 0|' \
        -e "s|^INSTALL_DIR=.*|INSTALL_DIR=\"$WORK/HAL\"|" \
        -e "s|^CONFIG_DIR=.*|CONFIG_DIR=\"$WORK/Support/AES67Driver\"|" \
        -e "s|^MANAGER_APP=.*|MANAGER_APP=\"$WORK/Apps/AES67Manager.app\"|" \
        -e "s|^KEEPALIVE_PLIST=.*|KEEPALIVE_PLIST=\"$WORK/LaunchDaemons/com.aes67driver.keepalive.plist\"|" \
        -e "s|^KEEPALIVE_LOG=.*|KEEPALIVE_LOG=\"$WORK/log/aes67driver-keepalive.log\"|" \
        -e "s|^CTL_PATH=.*|CTL_PATH=\"$WORK/usrbin/aes67ctl\"|" \
        -e "s|^UNINSTALLER_PATH=.*|UNINSTALLER_PATH=\"$WORK/usrbin/aes67driver-uninstall\"|" \
        -e "s|^INSTALL_LOG=.*|INSTALL_LOG=\"$WORK/log/aes67driver_install.log\"|" \
        -e "s|^DOC_DIR=.*|DOC_DIR=\"$WORK/doc/AES67Driver\"|" \
        "$SRC" | tr -d '\r' > "$WORK/uninstall.sh"

    # Safety: the copy must not name any system location. Abort the whole
    # test rather than risk removing real files.
    if grep -nE '(^|[" =])/(Library|Applications|usr|var|System)/' "$WORK/uninstall.sh" \
            | grep -v "$WORK"; then
        echo "ABORT: the uninstaller copy still uses the system paths above."
        echo "Give each path its own variable in uninstall.sh and redirect it here."
        rm -rf "$WORK"
        exit 1
    fi
}

install_driver()    { mkdir -p "$WORK/HAL/AES67Driver.driver"; }
install_config()    { mkdir -p "$WORK/Support/AES67Driver"; }
install_manager()   { mkdir -p "$WORK/Apps/AES67Manager.app"; }
install_keepalive() { touch "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" "$WORK/log/aes67driver-keepalive.log"; }
install_ctl()       { touch "$WORK/usrbin/aes67ctl"; }
install_receipt()   { touch "$WORK/receipt"; }
install_uninstaller() { touch "$WORK/usrbin/aes67driver-uninstall" "$WORK/log/aes67driver_install.log"; }
install_docs()      { mkdir -p "$WORK/doc/AES67Driver/examples"; }
USER_CONFIG="home/Library/Application Support/AES67Driver"
install_settings() {
    mkdir -p "$WORK/$USER_CONFIG" "$WORK/home/Library/Preferences"
    touch "$WORK/$USER_CONFIG/config.json" "$WORK/$USER_CONFIG/config.json.bak" \
        "$WORK/$USER_CONFIG/config.json.unreadable-1" "$WORK/home/Library/Preferences/com.aes67driver.manager.plist"
}

# Runs the copy and answers "y" to each of its prompts. $AS is the user who
# runs sudo; empty is a root shell.
run_uninstall() {
    printf 'yyyy' | SUDO_USER="${AS-tester}" PATH="$WORK/bin:$PATH" bash "$WORK/uninstall.sh" > "$WORK/output.txt" 2>&1
    status=$?
    if [ "$status" -ne 0 ]; then
        fail "uninstall.sh exited with $status"
        sed 's/^/    | /' "$WORK/output.txt"
    fi
}

forgot_receipt() { grep -qx -e "--forget com.aes67.driver" "$WORK/pkgutil.log" 2>/dev/null; }

teardown() { rm -rf "$WORK"; }

echo "Case: driver missing, configuration and Manager app present"
setup
install_config; install_manager; install_receipt
run_uninstall
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed when the driver is missing"
[ ! -d "$WORK/Apps/AES67Manager.app" ] || fail "Manager app not removed when the driver is missing"
forgot_receipt || fail "pkgutil --forget com.aes67.driver not run"
teardown

echo "Case: everything present"
setup
install_driver; install_config; install_manager; install_keepalive; install_ctl; install_receipt
install_uninstaller; install_docs; install_settings
run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed"
[ ! -d "$WORK/Apps/AES67Manager.app" ] || fail "Manager app not removed"
[ ! -e "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" ] || fail "keepalive service not removed"
[ ! -e "$WORK/usrbin/aes67ctl" ] || fail "aes67ctl not removed"
[ ! -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the installed uninstaller not removed"
[ ! -e "$WORK/log/aes67driver_install.log" ] || fail "install log not removed"
[ ! -e "$WORK/doc/AES67Driver" ] || fail "documentation not removed"
[ ! -e "$WORK/$USER_CONFIG" ] || fail "Manager app settings folder not removed"
forgot_receipt || fail "pkgutil --forget com.aes67.driver not run"
teardown

echo "Case: only the keepalive service and aes67ctl left"
setup
install_keepalive; install_ctl
run_uninstall
[ ! -e "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" ] || fail "keepalive plist not removed"
[ ! -e "$WORK/log/aes67driver-keepalive.log" ] || fail "keepalive log not removed"
[ ! -e "$WORK/usrbin/aes67ctl" ] || fail "aes67ctl not removed"
grep -q "bootout system/com.aes67driver.keepalive" "$WORK/launchctl.log" 2>/dev/null \
    || fail "keepalive service not stopped"
teardown

echo "Case: driver and Manager app missing, the app's settings left beside another file"
setup
install_settings
touch "$WORK/$USER_CONFIG/streams.json"
run_uninstall
[ ! -e "$WORK/$USER_CONFIG/config.json" ] || fail "config.json not removed"
[ -e "$WORK/$USER_CONFIG/streams.json" ] || fail "a file the app didn't write was removed"
grep -qx "delete com.aes67driver.manager" "$WORK/defaults.log" 2>/dev/null || fail "defaults not deleted"
grep -q -- "-H -u tester rm -f .*config.json" "$WORK/sudo.log" 2>/dev/null ||
    fail "config.json not removed as the user"
teardown

echo "Case: run as root without sudo"
setup
install_driver; install_settings
AS="" run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ -e "$WORK/$USER_CONFIG/config.json" ] || fail "removed settings without knowing the user"
[ ! -e "$WORK/sudo.log" ] || fail "sudo run without a user"
teardown

echo "Case: only the package receipt left"
setup
install_receipt
run_uninstall
forgot_receipt || fail "receipt not forgotten when it is all that is left"
teardown

echo "Case: nothing installed"
setup
run_uninstall
grep -q "Nothing to uninstall" "$WORK/output.txt" || fail "did not report nothing to uninstall"
! forgot_receipt || fail "pkgutil --forget run with nothing installed"
teardown

if [ "$failures" -gt 0 ]; then
    echo "uninstall tests: $failures failure(s)"
    exit 1
fi
echo "uninstall tests: all passed"
