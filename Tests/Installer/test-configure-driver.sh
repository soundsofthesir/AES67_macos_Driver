#!/bin/bash
#
# Tests Installer/scripts/configure-driver without touching the machine.
# A copy of the script runs with every system path moved into a temp
# directory, and with stand-ins for the commands that change the system or
# need root (id, chown, stat, launchctl, killall, pgrep, sleep). chmod, ls and mv
# are stand-ins only for the options Linux doesn't have. Before it
# runs, the copy is checked for any system path left, so a new path in the
# script fails here instead of being written to as root.
#
# Cases:
#   - a symlink at the config directory is replaced by a real directory and
#     its target is left alone (#161)
#   - the install fails when the directory doesn't end up owned by
#     _coreaudiod:wheel with mode 755 (#161)
#   - the install fails when the owner of the driver or the keepalive service
#     can't be set, or the service can't be written (#127)
#   - the driver's control directory is new after each install, with its own
#     owner, group and mode and no access control list, also over a link and
#     over the directory of another build, or the install fails (#27)
#   - a link put in its place during the install isn't followed, and what a
#     stopped installer left goes (#27)
#   - a normal install succeeds and writes the keepalive service
#   - an update replaces the service file of alpha 5 and starts the new one,
#     which runs as nobody and needs no output file (#648)
#   - only programs and folders in the driver are executable (#128)
#   - no warning when Core Audio takes a few seconds to come back (#128)
#
# Runs on macOS (ctest) and Linux (Tests/Linux/run-portable-tests.sh).
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SCRIPT="$ROOT/Installer/scripts/configure-driver"
failures=0

fail() {
    echo "  FAIL: $1"
    [ -n "${2:-}" ] && echo "$2" | sed 's/^/    /'
    failures=$((failures + 1))
}

# Sets up $WORK with stand-ins and a redirected copy of the script.
# stat reports $STAT_RESULT, the owner and mode after chown and chmod, and
# $CONTROL_STAT for the control directory. With $ACL_STAYS, chmod can't remove
# an access control list. With $LINK_TO, a link to that directory is at the
# control directory's place just before the new one is moved there.
setup() {
    WORK=$(mktemp -d)
    mkdir -p "$WORK/bin" "$WORK/driver.driver" "$WORK/LaunchDaemons" "$WORK/log"
    printf '#!/bin/sh\necho 0\n' > "$WORK/bin/id"
    # chown records its operands, so a case can see which paths it was given.
    # It fails for the path in $CHOWN_FAILS, which can be a pattern.
    cat > "$WORK/bin/chown" <<EOF
#!/bin/sh
echo "\$*" >> "$WORK/chown.log"
for path; do :; done
case "\$path" in \${CHOWN_FAILS:-}) exit 1 ;; esac
EOF
    cat > "$WORK/bin/stat" <<'EOF'
#!/bin/sh
for path; do :; done
case "$path" in
    */control) echo "${CONTROL_STAT:-_coreaudiod:admin 750}" ;;
    *) echo "${STAT_RESULT:-_coreaudiod:wheel 755}" ;;
esac
EOF
    cat > "$WORK/bin/chmod" <<EOF
#!/bin/sh
echo "\$*" >> "$WORK/chmod.log"
[ "\$(uname)" != Darwin ] || exec /bin/chmod "\$@"
[ "\$1" != -N ] || exit 0
[ "\$1" != -h ] || shift
exec /bin/chmod "\$@"
EOF
    cat > "$WORK/bin/ls" <<'EOF'
#!/bin/sh
[ "$1" = -lde ] || exec /bin/ls "$@"
shift
if [ "$(uname)" = Darwin ]; then /bin/ls -lde "$@"; else /bin/ls -ld "$@"; fi
[ -z "${ACL_STAYS:-}" ] || echo " 0: group:everyone allow list"
EOF
    cat > "$WORK/bin/mv" <<'EOF'
#!/bin/sh
for path; do :; done
[ -z "${LINK_TO:-}" ] || ln -s "$LINK_TO" "$path"
if [ "$1" = -h ] && [ "$(uname)" != Darwin ]; then shift; set -- -T "$@"; fi
exec /bin/mv "$@"
EOF
    printf '#!/bin/sh\necho "$*" >> "%s/launchctl.log"\nexit 0\n' "$WORK" > "$WORK/bin/launchctl"
    printf '#!/bin/sh\necho "$*" >> "%s/killall.log"\nexit 0\n' "$WORK" > "$WORK/bin/killall"
    # Core Audio is back after $PGREP_FAILS checks
    cat > "$WORK/bin/pgrep" <<EOF
#!/bin/sh
echo >> "$WORK/pgrep.log"
[ "\$(wc -l < "$WORK/pgrep.log")" -gt "\${PGREP_FAILS:-0}" ]
EOF
    printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/sleep"
    printf '#!/bin/sh\nexit 0\n' > "$WORK/bin/aes67ctl"
    chmod +x "$WORK"/bin/*

    # The checkout may use CRLF line endings; strip CRs so bash can parse the copy
    tr -d '\r' < "$SCRIPT" | sed \
        -e "s|^LOG_FILE=.*|LOG_FILE=\"$WORK/log/install.log\"|" \
        -e "s|^DRIVER_PATH=.*|DRIVER_PATH=\"$WORK/driver.driver\"|" \
        -e "s|^CONFIG_DIR=.*|CONFIG_DIR=\"$WORK/cfg\"|" \
        -e "s|^KEEPALIVE_PLIST=.*|KEEPALIVE_PLIST=\"$WORK/LaunchDaemons/\$KEEPALIVE_LABEL.plist\"|" \
        -e "s|/usr/local/bin/aes67ctl|$WORK/bin/aes67ctl|g" \
        > "$WORK/configure-driver"

    # Any system path left outside comments, the plist's DTD and the temp
    # directory (under /var on macOS) would be used for real: stop first
    local left
    left=$(grep -v '^[[:space:]]*#' "$WORK/configure-driver" | grep -vF "$WORK" | grep -v 'DOCTYPE\|apple.com' |
           grep -nE '"/(Library|var|usr|etc|System)/|[[:space:]]/(Library|var|usr|etc|System)/' || true)
    if [ -n "$left" ]; then
        echo "ABORT: configure-driver uses a path this test doesn't redirect:"
        echo "$left"
        rm -rf "$WORK"
        exit 1
    fi
}

run_script() {
    OUT=$(PATH="$WORK/bin:$PATH" bash "$WORK/configure-driver" 2>&1)
    STATUS=$?
}

echo "A symlinked config directory is replaced and its target left alone"
setup
mkdir -p "$WORK/victim"
ln -s "$WORK/victim" "$WORK/cfg"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
[ -d "$WORK/cfg" ] && [ ! -L "$WORK/cfg" ] || fail "config path is not a real directory" "$OUT"
[ -d "$WORK/victim" ] || fail "the symlink's target was removed" "$OUT"
grep -F -q "$WORK/victim" "$WORK/chown.log" 2>/dev/null && fail "chown was given the symlink's target" "$OUT"
rm -rf "$WORK"

echo "The install fails when the config directory has the wrong owner or mode"
setup
STAT_RESULT="root:wheel 755" run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with the directory owned by root" "$OUT"
STAT_RESULT="_coreaudiod:wheel 700" run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with the directory mode 700" "$OUT"
rm -rf "$WORK"

check_nothing_left() {
    [ -z "$(find "$WORK" -maxdepth 1 -name '.aes67-control*')" ] || fail "$1: the new directory is left where it was made"
}

# The directory is there, new, only for its owner and group and without a list
check_control() {
    local listing
    if [ -L "$WORK/cfg/control" ] || [ ! -d "$WORK/cfg/control" ]; then
        fail "$1: no control directory" "$OUT"
        return
    fi
    # shellcheck disable=SC2012  # stat's options differ between macOS and Linux
    listing=$(PATH="$WORK/bin:$PATH" ls -lde "$WORK/cfg/control")
    [ "$(echo "$listing" | wc -l)" -eq 1 ] || fail "$1: an access control list is left" "$listing"
    [ "$(echo "$listing" | cut -c1-10)" = "drwxr-x---" ] || fail "$1: the wrong mode" "$listing"
    [ -z "$(/bin/ls -A "$WORK/cfg/control")" ] || fail "$1: an old file is left in it"
    grep -Eqx -- "_coreaudiod:admin $WORK/\.aes67-control\.[A-Za-z0-9]{6}" "$WORK/chown.log" || fail "$1: owner and group not set"
    grep -Eqx -- "-N $WORK/\.aes67-control\.[A-Za-z0-9]{6}" "$WORK/chmod.log" || fail "$1: chmod -N not run"
    # The driver's user could swap what these are given
    grep -F -q "$WORK/cfg/" "$WORK/chown.log" "$WORK/chmod.log" && fail "$1: changed inside the driver's own folder"
    check_nothing_left "$1"
}

echo "Each install makes the control directory new"
setup
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
check_control "a new install"
rm -rf "$WORK"

setup
mkdir -p "$WORK/cfg/control"
touch "$WORK/cfg/streams.json" "$WORK/cfg/control/key"
chmod 700 "$WORK/cfg/control"  # as the build has it that lets only root in
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
check_control "another build's directory"
[ -e "$WORK/cfg/streams.json" ] || fail "the streams are gone" "$OUT"
rm -rf "$WORK"

setup
mkdir -p "$WORK/cfg" "$WORK/victim"
touch "$WORK/victim/file"
ln -s "$WORK/victim" "$WORK/cfg/control"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
check_control "a link"
[ -e "$WORK/victim/file" ] || fail "what the link pointed to is gone" "$OUT"
grep -F -q "$WORK/victim" "$WORK/chown.log" "$WORK/chmod.log" && fail "the link's target was changed" "$OUT"
rm -rf "$WORK"

setup
mkdir "$WORK/.aes67-control.a1B2c3"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
check_control "what a stopped installer left"
rm -rf "$WORK"

if [ "$(uname)" = Darwin ]; then
    setup
    mkdir -p "$WORK/cfg/control"
    # On both, as a new directory takes the entries of the one above
    /bin/chmod +a "everyone allow list,search,file_inherit,directory_inherit" "$WORK/cfg" "$WORK/cfg/control"
    run_script
    [ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
    check_control "an access control list"
    rm -rf "$WORK"
fi

echo "The install fails when the control directory isn't as it should be"
for wrong in "root:admin 750" "_coreaudiod:wheel 750" "_coreaudiod:staff 750" "_coreaudiod:admin 700" \
    "_coreaudiod:admin 755"; do
    setup
    CONTROL_STAT="$wrong" run_script
    [ "$STATUS" -ne 0 ] || fail "exited 0 with $wrong" "$OUT"
    echo "$OUT" | grep -q "^ERROR: .*/control" || fail "no error for $wrong" "$OUT"
    [ ! -e "$WORK/killall.log" ] || fail "Core Audio restarted with $wrong" "$OUT"
    rm -rf "$WORK"
done
setup
ACL_STAYS=1 run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with an access control list" "$OUT"
rm -rf "$WORK"
setup
CHOWN_FAILS="$WORK/.aes67-control.*" run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 when chown failed for the control directory" "$OUT"
check_nothing_left "a failed chown"
rm -rf "$WORK"
setup
mkdir "$WORK/victim"
LINK_TO="$WORK/victim" run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 with a link in the control directory's place" "$OUT"
[ -z "$(/bin/ls -A "$WORK/victim")" ] || fail "the new directory was moved to where the link points" "$OUT"
check_nothing_left "a link during the install"
rm -rf "$WORK"

echo "The install fails when an owner can't be set or the keepalive service can't be written"
for path in driver.driver LaunchDaemons/com.aes67driver.keepalive.plist; do
    setup
    CHOWN_FAILS="$WORK/$path" run_script
    [ "$STATUS" -ne 0 ] || fail "exited 0 when chown failed for $path" "$OUT"
    echo "$OUT" | grep -q "^ERROR: .*$path" || fail "no error names $path" "$OUT"
    [ ! -e "$WORK/killall.log" ] || fail "Core Audio restarted after chown failed for $path" "$OUT"
    rm -rf "$WORK"
done
setup
rmdir "$WORK/LaunchDaemons"
run_script
[ "$STATUS" -ne 0 ] || fail "exited 0 without writing the keepalive service" "$OUT"
rm -rf "$WORK"

echo "A normal install succeeds, owns the config directory and starts the keepalive"
setup
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
grep -q "^_coreaudiod:wheel $WORK/cfg\$" "$WORK/chown.log" 2>/dev/null ||
    fail "chown wasn't given the config directory" "$(cat "$WORK/chown.log" 2>/dev/null)"
[ -f "$WORK/LaunchDaemons/com.aes67driver.keepalive.plist" ] || fail "keepalive plist not written" "$OUT"
grep -q "bootstrap system" "$WORK/launchctl.log" 2>/dev/null || fail "keepalive not started" "$OUT"
grep -q "coreaudiod" "$WORK/killall.log" 2>/dev/null || fail "Core Audio not restarted" "$OUT"
rm -rf "$WORK"

echo "An update replaces the keepalive service, and the new one needs no output file"
setup
plist="$WORK/LaunchDaemons/com.aes67driver.keepalive.plist"
echo "<key>StandardOutPath</key><string>/var/log/aes67driver-keepalive.log</string>" > "$plist"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
[ "$(cut -d' ' -f1 "$WORK/launchctl.log" | tr '\n' ' ')" = "bootout bootstrap " ] ||
    fail "the old service wasn't stopped and the new one started" "$(cat "$WORK/launchctl.log")"
grep -A1 '<key>UserName</key>' "$plist" | grep -q '<string>nobody</string>' ||
    fail "the service doesn't run as nobody" "$(cat "$plist")"
# launchd opens these as nobody, and doesn't start the service if it can't
grep -Eq 'Standard(Out|Error)Path|/var/log' "$plist" && fail "the service names an output file" "$(cat "$plist")"
if command -v plutil >/dev/null; then
    plutil -lint "$plist" >/dev/null || fail "the service file isn't a valid plist" "$(cat "$plist")"
fi
rm -rf "$WORK"

echo "Only programs and folders in the driver are executable, and all can read it"
setup
mkdir -m 700 "$WORK/driver.driver/MacOS"
touch "$WORK/driver.driver/Info.plist" "$WORK/driver.driver/MacOS/AES67Driver"
chmod 600 "$WORK/driver.driver/Info.plist"
chmod 700 "$WORK/driver.driver/MacOS/AES67Driver"
run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
for want in "-rw-r--r-- Info.plist" "drwxr-xr-x MacOS" "-rwxr-xr-x MacOS/AES67Driver"; do
    # shellcheck disable=SC2012  # stat's options differ between macOS and Linux
    mode=$(ls -ld "$WORK/driver.driver/${want#* }" | cut -c1-10)
    [ "$mode" = "${want%% *}" ] || fail "${want#* } is $mode, not ${want%% *}"
done
rm -rf "$WORK"

echo "Core Audio gets 10 seconds to come back"
setup
PGREP_FAILS=5 run_script
echo "$OUT" | grep -q "Core Audio restarted" || fail "gave up on a slow restart" "$OUT"
echo "$OUT" | grep -q "WARNING: Core Audio" && fail "warned about a slow restart" "$OUT"
rm -rf "$WORK"
setup
PGREP_FAILS=100 run_script
[ "$STATUS" -eq 0 ] || fail "exited $STATUS" "$OUT"
echo "$OUT" | grep -q "WARNING: Core Audio" || fail "no warning when Core Audio stays away" "$OUT"
rm -rf "$WORK"

if [ "$failures" -ne 0 ]; then
    echo "configure-driver: $failures failed"
    exit 1
fi
echo "configure-driver: all passed"
