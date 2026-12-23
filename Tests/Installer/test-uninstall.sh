#!/bin/bash
#
# Tests Installer/uninstall.sh without touching the machine.
# A copy of the script runs with every system path it uses moved into a temp
# directory, a no-op stand-in for sleep, fake launchctl, killall, pkgutil and
# defaults that log their calls, an rm that can be told to fail, a fake sudo whose user's home is in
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
#   - only a config backup left: removed after a yes, kept without one (#449)
#   - a config backup that is a link: the file it points to is kept (#449)
#   - run as root without sudo: no home folder is looked at
#   - stopped at a later question: can be run again and then finishes (#403)
#   - one removal fails: the rest is done, the uninstaller stays (#403)
#   - keepalive log left without its plist: removed (#403)
#   - only the package receipt left: the receipt is forgotten
#   - nothing installed: nothing to do, receipt not touched
#   - --yes without input: removes what the answers y, n, n, n remove (#175)
#   - --yes --remove-settings: the settings go too, the Manager app stays
#   - an unknown option, or --remove-settings alone: nothing changes
#   - the settings are kept: the driver's key goes all the same, and a link in
#     its place without what it points to (#27)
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
    printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/sleep"
    printf '#!/bin/sh\necho "$@" >> "%s/killall.log"\nexit 0\n' "$WORK" > "$WORK/bin/killall"
    # rm: fails, removing nothing, when an argument is the path in $WORK/rm-fails
    cat > "$WORK/bin/rm" <<EOF
#!/bin/sh
for arg; do
    [ ! -f "$WORK/rm-fails" ] || [ "\$arg" != "\$(cat "$WORK/rm-fails")" ] || exit 1
done
exec /bin/rm "\$@"
EOF
    chmod +x "$WORK/bin/sleep" "$WORK/bin/killall" "$WORK/bin/rm"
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
        -e "s|^REPORT_PATH=.*|REPORT_PATH=\"$WORK/usrbin/aes67driver-report\"|" \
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
install_control()   { mkdir -p "$WORK/Support/AES67Driver/control"; touch "$WORK/Support/AES67Driver/control/key"; }
install_manager()   { mkdir -p "$WORK/Apps/AES67Manager.app"; }
install_keepalive() { touch "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" "$WORK/log/aes67driver-keepalive.log"; }
install_ctl()       { touch "$WORK/usrbin/aes67ctl"; }
install_report()    { touch "$WORK/usrbin/aes67driver-report"; }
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
# runs sudo; empty is a root shell. $ANSWERS replaces the answers; the script
# stops at the first question without one. $WANT is the expected exit status.
# The arguments are passed on.
run_uninstall() {
    printf '%s' "${ANSWERS-yyyy}" | SUDO_USER="${AS-tester}" PATH="$WORK/bin:$PATH" bash "$WORK/uninstall.sh" "$@" > "$WORK/output.txt" 2>&1
    status=$?
    if [ "$status" -ne "${WANT-0}" ]; then
        fail "uninstall.sh exited with $status, not ${WANT-0}"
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
install_uninstaller; install_docs; install_settings; install_report
run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed"
[ ! -d "$WORK/Apps/AES67Manager.app" ] || fail "Manager app not removed"
[ ! -e "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" ] || fail "keepalive service not removed"
[ ! -e "$WORK/usrbin/aes67ctl" ] || fail "aes67ctl not removed"
[ ! -e "$WORK/usrbin/aes67driver-report" ] || fail "the report command not removed"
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

# Both names the app gives a backup
for backup in config.json.bak config.json.unreadable-2; do
    echo "Case: only $backup left"
    setup
    mkdir -p "$WORK/$USER_CONFIG"
    echo streams > "$WORK/$USER_CONFIG/$backup"
    ANSWERS=yn run_uninstall
    grep -q "Manager settings kept" "$WORK/output.txt" || fail "$backup not offered"
    [ -e "$WORK/$USER_CONFIG/$backup" ] || fail "$backup removed after a no"
    # No terminal: the input ends at the first question, then at the one about
    # the settings
    ANSWERS="" WANT=1 run_uninstall
    [ -e "$WORK/$USER_CONFIG/$backup" ] || fail "$backup removed without any answer"
    ANSWERS=y WANT=1 run_uninstall
    [ -e "$WORK/$USER_CONFIG/$backup" ] || fail "$backup removed without its own yes"
    ANSWERS=yy run_uninstall
    [ ! -e "$WORK/$USER_CONFIG" ] || fail "$backup or its folder not removed after a yes"
    run_uninstall
    grep -q "Nothing to uninstall" "$WORK/output.txt" || fail "something still offered after $backup was removed"
    teardown
done

echo "Case: a config backup that is a link"
setup
mkdir -p "$WORK/$USER_CONFIG"
echo streams > "$WORK/home/other.json"
ln -s "$WORK/home/other.json" "$WORK/$USER_CONFIG/config.json.bak"
run_uninstall
grep -q "Nothing to uninstall" "$WORK/output.txt" || fail "a link offered as a backup"
touch "$WORK/$USER_CONFIG/config.json"
ANSWERS=yy run_uninstall
[ ! -e "$WORK/$USER_CONFIG" ] || fail "settings folder with a link not removed"
[ -e "$WORK/home/other.json" ] || fail "the file a link points to was removed"
teardown

echo "Case: run as root without sudo"
setup
install_driver; install_settings
AS="" run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ -e "$WORK/$USER_CONFIG/config.json" ] || fail "removed settings without knowing the user"
[ ! -e "$WORK/sudo.log" ] || fail "sudo run without a user"
teardown

echo "Case: stopped at the configuration question, then run again"
setup
install_driver; install_config; install_uninstaller; install_receipt
ANSWERS=y WANT=1 run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed"
[ -d "$WORK/Support/AES67Driver" ] || fail "configuration removed without an answer"
[ -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the uninstaller is gone, so it can't be run again"
run_uninstall
[ ! -d "$WORK/Support/AES67Driver" ] || fail "configuration not removed by the second run"
[ ! -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the uninstaller not removed by the second run"
grep -qx "coreaudiod" "$WORK/killall.log" 2>/dev/null || fail "Core Audio not restarted"
forgot_receipt || fail "receipt not forgotten by the second run"
teardown

echo "Case: the driver can't be removed, then it can"
setup
install_driver; install_config; install_manager; install_keepalive; install_ctl; install_receipt
install_uninstaller; install_docs
echo "$WORK/HAL/AES67Driver.driver" > "$WORK/rm-fails"
WANT=1 run_uninstall
grep -q "WARNING: Failed to remove: Driver" "$WORK/output.txt" || fail "no warning about the driver"
! grep -q "Uninstallation Complete" "$WORK/output.txt" || fail "reported a complete uninstall"
for left in Support/AES67Driver Apps/AES67Manager.app LaunchDaemons/com.aes67driver.keepalive.plist \
    usrbin/aes67ctl doc/AES67Driver log/aes67driver-keepalive.log log/aes67driver_install.log; do
    [ ! -e "$WORK/$left" ] || fail "$left not removed after the driver failed"
done
forgot_receipt || fail "receipt not forgotten after the driver failed"
grep -qx "coreaudiod" "$WORK/killall.log" 2>/dev/null || fail "Core Audio not restarted"
[ -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the uninstaller is gone, so it can't be run again"
rm "$WORK/rm-fails"
run_uninstall
[ ! -d "$WORK/HAL/AES67Driver.driver" ] || fail "driver not removed by the second run"
[ ! -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the uninstaller not removed by the second run"
teardown

echo "Case: only the report command left"
setup
install_report
run_uninstall
[ ! -e "$WORK/usrbin/aes67driver-report" ] || fail "the report command not removed when it is all that is left"
teardown

echo "Case: only the keepalive log left"
setup
install_keepalive
rm "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist"
run_uninstall
[ ! -e "$WORK/log/aes67driver-keepalive.log" ] || fail "keepalive log not removed without its plist"
grep -q "bootout system/com.aes67driver.keepalive" "$WORK/launchctl.log" 2>/dev/null \
    || fail "keepalive service not stopped without its plist"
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

install_everything() {
    install_driver; install_config; install_manager; install_keepalive; install_ctl; install_receipt
    install_uninstaller; install_docs; install_settings; install_report; install_control
    touch "$WORK/Support/AES67Driver/streams.json"
}
# What is there of all that the uninstaller can remove
left() { (cd "$WORK" && find HAL Support Apps LaunchDaemons log usrbin doc home receipt 2>/dev/null | sort); }

echo "Case: the settings are kept, and the driver's key goes"
setup
install_driver; install_control
touch "$WORK/Support/AES67Driver/streams.json"
ANSWERS=yn run_uninstall
[ ! -e "$WORK/Support/AES67Driver/control" ] || fail "the key not removed"
[ -e "$WORK/Support/AES67Driver/streams.json" ] || fail "the configuration removed after a no"
teardown
setup
install_config
mkdir "$WORK/victim"; touch "$WORK/victim/file"
ln -s "$WORK/victim" "$WORK/Support/AES67Driver/control"
ANSWERS=yn run_uninstall
[ ! -L "$WORK/Support/AES67Driver/control" ] || fail "a link in place of the key's directory not removed"
[ -e "$WORK/victim/file" ] || fail "what the link pointed to was removed"
teardown

echo "Case: --yes without any input"
setup
install_everything
ANSWERS=ynnn run_uninstall
after_answers=$(left)
teardown
setup
install_everything
ANSWERS="" run_uninstall --yes
[ "$(left)" = "$after_answers" ] || fail "--yes left something else than the answers y, n, n, n"
[ -e "$WORK/Support/AES67Driver/streams.json" ] || fail "--yes removed the configuration"
[ -e "$WORK/$USER_CONFIG/config.json" ] || fail "--yes removed the Manager settings"
[ -d "$WORK/Apps/AES67Manager.app" ] || fail "--yes removed the Manager app"
[ ! -e "$WORK/HAL/AES67Driver.driver" ] || fail "--yes kept the driver"
[ ! -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "--yes kept the uninstaller"
! grep -Eq "asks first|y/N|  - (Configuration|Manager)" "$WORK/output.txt" || fail "--yes lists or asks about what it keeps"
teardown

echo "Case: --yes --remove-settings"
for options in "--yes --remove-settings" "--remove-settings --yes"; do
    setup
    install_everything
    # shellcheck disable=SC2086  # split into arguments
    ANSWERS="" run_uninstall $options
    [ ! -e "$WORK/Support/AES67Driver" ] || fail "$options kept the configuration"
    [ ! -e "$WORK/$USER_CONFIG" ] || fail "$options kept the Manager settings"
    [ -d "$WORK/Apps/AES67Manager.app" ] || fail "$options removed the Manager app"
    grep -q "  - Configuration: " "$WORK/output.txt" || fail "$options doesn't list the configuration"
    teardown
done

echo "Case: --yes when something can't be removed"
setup
install_everything
echo "$WORK/HAL/AES67Driver.driver" > "$WORK/rm-fails"
ANSWERS="" WANT=1 run_uninstall --yes
[ -e "$WORK/usrbin/aes67driver-uninstall" ] || fail "the uninstaller is gone, so it can't be run again"
teardown

echo "Case: options it doesn't take"
for options in "--Yes" "--yes --remove-setting" "--yes extra" "-y" "--help" "--remove-settings"; do
    setup
    install_everything
    before=$(left)
    # shellcheck disable=SC2086  # split into arguments
    WANT=2 run_uninstall $options
    [ "$(left)" = "$before" ] || fail "'$options' removed something"
    for log in launchctl killall pkgutil sudo defaults; do
        [ ! -e "$WORK/$log.log" ] || fail "'$options' ran $log"
    done
    teardown
done

if [ "$failures" -gt 0 ]; then
    echo "uninstall tests: $failures failure(s)"
    exit 1
fi
echo "uninstall tests: all passed"
