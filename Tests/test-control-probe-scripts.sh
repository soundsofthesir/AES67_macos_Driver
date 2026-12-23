#!/bin/bash
#
# Tests Tools/ControlProbe/install.sh and remove.sh without touching this Mac.
# Copies of them run with every system path moved into a temp directory, and
# with stand-ins for the commands that change the system. The test stops
# before it runs a copy that still names a system path.
#
# Cases:
#   - the names in the scripts, the driver and Info.plist agree, and none is
#     the real driver's
#   - "no" changes nothing, for both scripts, and neither does no answer
#   - with --yes, before or after the build directory, both scripts run
#     without an answer
#   - an unknown option changes nothing, also next to --yes
#   - install, then remove: one Core Audio restart each, nothing left behind,
#     and files that aren't the probe's stay
#   - install stopped at each command that can fail: remove cleans up, and
#     restarts Core Audio only if the driver was there
#   - install over an existing file: refused
#   - the driver's files are gone but Core Audio still runs it: one restart
#   - remove can't stop Core Audio: says so, and finishes when run again
#   - nothing installed: remove does nothing
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC="$ROOT/Tools/ControlProbe"
LABEL="com.aes67driver.controlprobe.service"
failures=0
fail() { echo "  FAIL: $1"; failures=$((failures + 1)); }

fake() { printf '#!/bin/bash\n%s\n' "$2" > "$WORK/bin/$1"; chmod +x "$WORK/bin/$1"; }

setup() {
    WORK=$(mktemp -d)
    export WORK
    mkdir -p "$WORK/bin" "$WORK/HAL/AES67Driver.driver" "$WORK/Support/AES67Driver" "$WORK/Daemons" \
        "$WORK/build/Tools/AES67ControlProbe.driver/Contents"
    touch "$WORK/HAL/AES67Driver.driver/keep" "$WORK/Support/AES67Driver/streams.json" \
        "$WORK/Daemons/com.aes67driver.keepalive.plist" "$WORK/build/Tools/AES67ControlProbeClient" \
        "$WORK/build/Tools/AES67ControlProbe.driver/Contents/Info.plist"
    find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort > "$WORK/before"

    # Each stand-in fails if its call matches $FAIL_AT.
    # $WORK/loaded: Core Audio runs the probe. $WORK/service: launchd has it.
    # shellcheck disable=SC2016  # expanded by the stand-ins
    {
        check='[ -z "${FAIL_AT:-}" ] || [[ "$(basename "$0") $*" != *$FAIL_AT* ]] || exit 1; '
        fake id 'echo 0'
        fake sleep 'exit 0'
        fake chown "$check"'exit 0'
        fake cp "$check"'exec /bin/cp "$@"'
        fake mkdir "$check"'exec /bin/mkdir "$@"'
        fake chmod "$check"'exec /bin/chmod "$@"'
        fake killall "$check"'echo "$*" >> "$WORK/killall.log"; rm -f "$WORK/loaded"
[ ! -d "$WORK/HAL/AES67ControlProbe.driver" ] || touch "$WORK/loaded"'
        fake pgrep '[ "$1" != -f ] || [ -f "$WORK/loaded" ]'
        fake launchctl "$check"'case "$1" in
    bootstrap) touch "$WORK/service" ;;
    bootout) rm "$WORK/service" ;;
    print) [ -f "$WORK/service" ] ;;
esac'
    }
    for script in install remove; do
        sed -e "s|^DRIVER=.*|DRIVER=\"$WORK/HAL/AES67ControlProbe.driver\"|" \
            -e "s|^PROBE_DIR=.*|PROBE_DIR=\"$WORK/Support/AES67ControlProbe\"|" \
            -e "s|^SERVICE_PLIST=.*|SERVICE_PLIST=\"$WORK/Daemons/$LABEL.plist\"|" \
            "$SRC/$script.sh" > "$WORK/$script.sh"
        # Comments and messages may name a system path, commands may not
        if grep -vE '^ *(#|echo )' "$WORK/$script.sh" | grep -v "$WORK" | grep -nE '[" =]/(Library|usr|var|System|etc)/'; then
            echo "ABORT: the copy of $script.sh still uses the system paths above."
            rm -rf "$WORK"
            exit 1
        fi
    done
}

# run <script> <answer> <expected exit status> [arguments, else the build directory]
run() {
    local args=("${@:4}")
    [ "${#args[@]}" -gt 0 ] || args=("$WORK/build")
    printf '%s' "$2" | PATH="$WORK/bin:$PATH" bash "$WORK/$1.sh" "${args[@]}" > "$WORK/output.txt" 2>&1
    local status=$?
    if [ "$status" -ne "$3" ]; then
        fail "$1.sh exited with $status, not $3"
        sed 's/^/    | /' "$WORK/output.txt"
    fi
}

restarts() { if [ -f "$WORK/killall.log" ]; then wc -l < "$WORK/killall.log" | tr -d ' '; else echo 0; fi; }
expect_restarts() { [ "$(restarts)" = "$1" ] || fail "$(restarts) Core Audio restarts, not $1"; }
expect_clean() {
    find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort | diff "$WORK/before" - || fail "files differ from before the install"
    [ ! -f "$WORK/service" ] || fail "the service is still loaded"
    [ ! -f "$WORK/loaded" ] || fail "Core Audio still runs the probe"
}
teardown() { rm -rf "$WORK"; }

echo "Case: names"
for name in DRIVER PROBE_DIR SERVICE_LABEL SERVICE_PLIST; do
    [ "$(grep "^$name=" "$SRC/install.sh")" = "$(grep "^$name=" "$SRC/remove.sh")" ] ||
        fail "$name differs between the scripts"
done
grep -q "^SERVICE_LABEL=\"$LABEL\"" "$SRC/install.sh" || fail "the scripts have another service name"
grep -q "kServiceName = \"$LABEL\"" "$SRC/ControlProbe.h" || fail "ControlProbe.h has another service name"
grep -q "<string>$LABEL</string>" "$SRC/Info.plist.in" || fail "Info.plist doesn't list the service"
for key in root-only admins; do
    grep -q "mkdir -m 7[05]0 \"\$PROBE_DIR/$key\"" "$SRC/install.sh" || fail "install.sh doesn't make $key"
    grep -q "/Library/Application Support/AES67ControlProbe/$key/key" "$SRC/ControlProbe.h" ||
        fail "ControlProbe.h has another path for $key"
done
real_id=$(sed -nE 's/.*MACOSX_BUNDLE_GUI_IDENTIFIER "(.*)"/\1/p' "$ROOT/CMakeLists.txt")
[ -n "$real_id" ] || fail "no bundle ID found in CMakeLists.txt"
if grep -q "<string>$real_id</string>" "$SRC/Info.plist.in"; then fail "the probe has the real driver's bundle ID"; fi
# #430 moves the UID to DeviceIdentity.h, and adds ".<name>" to it for a device with a name
uid_file="$ROOT/Shared/DeviceIdentity.h"
uid_name=kDefaultDeviceUID
if [ ! -f "$uid_file" ]; then
    uid_file="$ROOT/Driver/AES67Device.cpp"
    uid_name='\.DeviceUID'
fi
real_uid=$(sed -nE "s/.*$uid_name = \"([^\"]+)\".*/\1/p" "$uid_file")
[ -n "$real_uid" ] || fail "no device UID found in $uid_file"
if grep -qE "kDeviceUID = \"${real_uid}[.\"]" "$SRC/ControlProbe.h"; then fail "the probe has the real driver's device UID"; fi

echo "Case: answering no"
setup
run install n 0
expect_clean
run install "" 0
expect_clean
run install y 0
find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort > "$WORK/installed"
run remove n 0
run remove "" 0
find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort | diff "$WORK/installed" - || fail "remove.sh changed files after a no"
expect_restarts 1
teardown

for order in "--yes build-dir" "build-dir --yes"; do
    echo "Case: $order, without an answer"
    setup
    if [ "$order" = "--yes build-dir" ]; then args=(--yes "$WORK/build"); else args=("$WORK/build" --yes); fi
    run install "" 0 "${args[@]}"
    expect_restarts 1
    [ -f "$WORK/HAL/AES67ControlProbe.driver/Contents/Info.plist" ] || fail "driver not installed"
    [ -f "$WORK/service" ] || fail "service not started"
    run remove "" 0 "${args[@]}"
    expect_restarts 2
    expect_clean
    teardown
done

echo "Case: unknown option"
setup
run install y 1 --yes "$WORK/build" --force
grep -q "Unknown option: --force" "$WORK/output.txt" || fail "install.sh doesn't name the unknown option"
expect_restarts 0
expect_clean
run install y 0
find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort > "$WORK/installed"
run remove y 1 --yes --force
grep -q "Unknown option: --force" "$WORK/output.txt" || fail "remove.sh doesn't name the unknown option"
find "$WORK/HAL" "$WORK/Support" "$WORK/Daemons" | sort | diff "$WORK/installed" - || fail "remove.sh changed files after an unknown option"
expect_restarts 1
teardown

echo "Case: install, then remove"
setup
run install y 0
expect_restarts 1
[ -f "$WORK/HAL/AES67ControlProbe.driver/Contents/Info.plist" ] || fail "driver not installed"
[ -x "$WORK/Support/AES67ControlProbe/AES67ControlProbeClient" ] || fail "the service's program not installed"
plutil -lint "$WORK/Daemons/$LABEL.plist" > /dev/null || fail "the service's plist is not valid"
[ -f "$WORK/service" ] || fail "service not started"
touch "$WORK/Support/AES67ControlProbe/root-only/key" "$WORK/Support/AES67ControlProbe/admins/key"
run remove y 0
expect_restarts 2
expect_clean
teardown

for step in "mkdir -m 755" "cp " "mkdir -m 700" "chown _coreaudiod:admin" "launchctl bootstrap" "cp -R" \
    "chmod -R" "killall"; do
    echo "Case: install stops at '$step'"
    setup
    FAIL_AT="$step" run install y 1
    grep -q "Run remove.sh" "$WORK/output.txt" || fail "install.sh doesn't say to run remove.sh"
    expected=0
    [ ! -d "$WORK/HAL/AES67ControlProbe.driver" ] || expected=1
    run remove y 0
    expect_restarts "$expected"
    expect_clean
    teardown
done

echo "Case: install over an existing file"
setup
run install y 0
run install y 1
expect_restarts 1
run remove y 0
expect_clean
teardown

echo "Case: driver files gone, still loaded"
setup
touch "$WORK/loaded"
run remove y 0
expect_restarts 1
expect_clean
teardown

echo "Case: Core Audio can't be stopped"
setup
run install y 0
FAIL_AT=killall run remove y 1
grep -q "isn't complete" "$WORK/output.txt" || fail "remove.sh doesn't say that it isn't complete"
run remove y 0
expect_restarts 2
expect_clean
teardown

echo "Case: nothing installed"
setup
run remove "" 0
expect_restarts 0
expect_clean
teardown

if [ "$failures" -gt 0 ]; then
    echo "$failures check(s) failed"
    exit 1
fi
echo "All control probe script tests passed"
