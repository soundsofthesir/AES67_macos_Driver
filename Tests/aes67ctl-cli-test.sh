#!/bin/bash
# aes67ctl add/list/remove/setup against files in a temp directory. Never
# restarts coreaudiod and never sends: streams are only written, on lo0.
set -u

# aes67ctl as root uses none of the AES67_ variables below, and would write the
# real settings (#27). CI runs this as root: then the user who called sudo does
# it, or nobody, with copies that this user can reach
if [ "$(id -u)" -eq 0 ]; then
    user="${SUDO_USER:-nobody}"
    [ "$user" != root ] || user=nobody
    COPIES="$(mktemp -d /tmp/aes67ctl-copies.XXXXXX)" || exit 1
    trap 'rm -rf "$COPIES"' EXIT
    cp "$1" "$COPIES/aes67ctl" && cp "$0" "$COPIES/test.sh" && chmod 755 "$COPIES" "$COPIES"/* && cd "$COPIES" || exit 1
    # Only reads. A file that it can't use would be named
    echo "not json" >"$COPIES/streams.json"
    if AES67_CONFIG_PATH="$COPIES/streams.json" ./aes67ctl list 2>&1 | grep -qF "$COPIES/streams.json"; then
        echo "  FAIL: as root it uses AES67_CONFIG_PATH"
        exit 1
    fi
    sudo -n -u "$user" /usr/bin/env TMPDIR=/tmp ASAN_OPTIONS="${ASAN_OPTIONS:-}" UBSAN_OPTIONS="${UBSAN_OPTIONS:-}" \
        TSAN_OPTIONS="${TSAN_OPTIONS:-}" /bin/bash "$COPIES/test.sh" "$COPIES/aes67ctl"
    exit $?
fi

CTL="$1"
DIR="$(mktemp -d)"
trap 'rm -rf "$DIR"' EXIT
export AES67_CONFIG_PATH="$DIR/streams.json"
export AES67_PTP_CONFIG_PATH="$DIR/ptp.json"
# setup's checks want the driver installed; a directory stands in for it
mkdir "$DIR/AES67Driver.driver"
export AES67_DRIVER_PATH="$DIR/AES67Driver.driver"
failures=0
check() { if eval "$2"; then :; else echo "  FAIL: $1"; failures=$((failures + 1)); fi; }

"$CTL" add send 239.69.250.2 --interface lo0 --no-restart >/dev/null
check "a send stream is added" '[ $? -eq 0 ] && [ -f "$AES67_CONFIG_PATH" ]'
"$CTL" add receive 239.69.250.1 --interface lo0 --channels 1 --no-restart >/dev/null
check "a receive stream is added" '[ $? -eq 0 ]'

out="$("$CTL" list)"
check "list shows the send stream on outputs 1-2" 'grep -q "send     239.69.250.2:5004  2 ch  outputs 1-2  lo0" <<<"$out"'
check "list shows the receive stream on input 1" 'grep -q "receive  239.69.250.1:5004  1 ch  inputs 1  lo0" <<<"$out"'

"$CTL" add send 239.69.250.3 --interface lo0 --first-channel 1 --no-restart 2>"$DIR/err" >/dev/null
check "a clashing send stream is refused" '[ $? -eq 1 ] && grep -q "device channels 1-2" "$DIR/err"'
"$CTL" add send 239.69.250.3 --interface lo0 --no-restart >/dev/null
check "without --first-channel a stream goes on the first free channels" '[ $? -eq 0 ] && "$CTL" list | grep -q "send     239.69.250.3:5004  2 ch  outputs 3-4  lo0"'

"$CTL" add send 239.69.250.2 --interface lo0 --channels 1 --no-restart >/dev/null
check "the same group replaces its stream" '[ "$("$CTL" list | grep -c 239.69.250.2)" -eq 1 ] && "$CTL" list | grep -q "239.69.250.2:5004  1 ch"'

"$CTL" add send 239.69.250.4 --interface lo0 --channels 9 --no-restart 2>/dev/null >/dev/null
check "more than 8 channels is a usage error" '[ $? -eq 2 ]'
"$CTL" add send 239.69.250.4 --interface "lo0;x" --no-restart 2>/dev/null >/dev/null
check "an odd interface name is refused" '[ $? -eq 2 ]'

"$CTL" add send -inet --interface lo0 --no-restart 2>/dev/null >/dev/null
check "a group that isn't a multicast address is a usage error" '[ $? -eq 2 ]'
"$CTL" doctor --group example.com 2>/dev/null >/dev/null
check "doctor refuses a hostname as a group" '[ $? -eq 2 ]'

# An option or argument the command doesn't have changes nothing (#515)
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
for extra in "--send-channels 8" "--channels=1" "239.69.250.6" "--seconds 5" "--channels"; do
    # shellcheck disable=SC2086  # an option and its value are two words
    "$CTL" add send 239.69.250.5 --interface lo0 --no-restart $extra >/dev/null 2>"$DIR/err"
    check "add with $extra is a usage error" '[ $? -eq 2 ] && [ -s "$DIR/err" ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
done
"$CTL" setup --interface lo0 --send 239.69.250.5 --no-restart --ptp-domian 5 >/dev/null 2>"$DIR/err"
check "a misspelled setup option is a usage error" '[ $? -eq 2 ] && grep -q "unknown option: --ptp-domian" "$DIR/err" && [ ! -e "$AES67_PTP_CONFIG_PATH" ]'
"$CTL" list extra >/dev/null 2>&1
check "list takes no arguments" '[ $? -eq 2 ]'
"$CTL" lsit >/dev/null 2>"$DIR/err"
check "an unknown command is a usage error" '[ $? -eq 2 ] && grep -q "unknown command: lsit" "$DIR/err"'

# With redirected files there is no driver to ask, so reload says why and fails
"$CTL" reload >"$DIR/out" 2>"$DIR/err"
check "reload without a driver fails and names the restart" '[ $? -eq 1 ] && grep -q "^not reloaded: .*sudo aes67ctl restart$" "$DIR/err"'
"$CTL" reload now >/dev/null 2>&1
check "reload takes no arguments" '[ $? -eq 2 ]'

# doctor reads both files, and one it can't use doesn't stop the rest (#354),
# but makes it exit with 1 (#567)
doctorRun() { "$CTL" doctor >"$DIR/out" 2>"$DIR/err"; }
doctorRun
check "doctor without a ptp.json says nothing about it" '[ $? -eq 0 ] && grep -q "driver installed" "$DIR/out" && ! grep -q "ptp.json" "$DIR/out" && [ ! -s "$DIR/err" ]'
echo "not json" >"$AES67_PTP_CONFIG_PATH"
doctorRun
check "doctor fails for a broken ptp.json and goes on" '[ $? -eq 1 ] && grep -q "^FAIL  .*ptp.json: .*leaves PTP off" "$DIR/out" && grep -q "driver installed" "$DIR/out"'
printf '{"x\033[2J": [1]}' >"$AES67_PTP_CONFIG_PATH"
doctorRun
check "doctor prints a control character in ptp.json's error as ?" 'grep -qF "x?[2J" "$DIR/out" && ! grep -q "$(printf "\033")" "$DIR/out"'
# setup checks the file as it would rewrite it: without unknown keys, and with an
# escape code written as \u001b. DEL stays as it is, so its error can quote one.
# On the group that has output 1, or setup stops at the channels first
printf '{"expectedGrandmasters": ["x\177[2J"]}' >"$AES67_PTP_CONFIG_PATH"
"$CTL" setup --interface lo0 --send 239.69.250.2 --no-restart >/dev/null 2>"$DIR/err"
check "and so does setup" '[ $? -eq 1 ] && grep -qF "x?[2J" "$DIR/err" && [ "$(LC_ALL=C tr -cd "\177" <"$DIR/err" | wc -c)" -eq 0 ]'

# The interfaces in the files reach the bridge check (#448). A script stands
# in for ifconfig, with lo0 in a bridge, then as a bridge
echo '{"enabled": false, "interface": "lo0"}' >"$AES67_PTP_CONFIG_PATH"
export AES67_IFCONFIG_PATH="$DIR/ifconfig"
printf '#!/bin/sh\nprintf "bridge100: flags=0\\n\\tmember: lo0 flags=3\\n"\n' >"$AES67_IFCONFIG_PATH"
chmod +x "$AES67_IFCONFIG_PATH"
doctorRun
check "doctor fails for an interface in the files that is in a bridge" '[ $? -eq 1 ] && grep -qF "FAIL  lo0 (ptp.json, streams.json) is a member of bridge100" "$DIR/out"'
printf '#!/bin/sh\nprintf "lo0: flags=0\\n\\tmember: en9 flags=3\\n"\n' >"$AES67_IFCONFIG_PATH"
doctorRun
check "doctor only warns for an interface in the files that is a bridge" '[ $? -eq 0 ] && grep -qF "warn  lo0 (ptp.json, streams.json) is a bridge;" "$DIR/out"'
AES67_CONFIG_PATH="$DIR/bridge.json" "$CTL" setup --interface lo0 --send 239.69.250.9 --no-ptp --no-restart >"$DIR/out" 2>/dev/null
check "setup accepts a bridge that has members" '[ $? -eq 0 ] && grep -qF "warn  lo0 is a bridge;" "$DIR/out" && grep -q "239.69.250.9" "$DIR/bridge.json"'
unset AES67_IFCONFIG_PATH
# An interface that this Mac doesn't have, for PTP that is on, then off (#576)
echo '{"enabled": true, "interface": "gone0"}' >"$AES67_PTP_CONFIG_PATH"
doctorRun
check "doctor fails for an interface in the files that isn't there" '[ $? -eq 1 ] && grep -qF "FAIL  gone0 (ptp.json) not found" "$DIR/out"'
echo '{"enabled": false, "interface": "gone0"}' >"$AES67_PTP_CONFIG_PATH"
doctorRun
check "but not if PTP is off" '[ $? -eq 0 ] && ! grep -q gone0 "$DIR/out"'
cp "$AES67_CONFIG_PATH" "$DIR/kept.json"
echo "not json" >"$AES67_PTP_CONFIG_PATH"
echo "not json" >"$AES67_CONFIG_PATH"
doctorRun
check "doctor fails for both files when both are broken" '[ $? -eq 1 ] && grep -q "^FAIL  .*ptp.json: " "$DIR/out" && grep -q "^FAIL  .*streams.json " "$DIR/out" && grep -q "driver installed" "$DIR/out"'
rm "$AES67_PTP_CONFIG_PATH"
doctorRun
check "doctor fails for a broken streams.json alone" '[ $? -eq 1 ] && grep -q "^FAIL  .*streams.json " "$DIR/out"'
mv "$DIR/kept.json" "$AES67_CONFIG_PATH"

# The driver reads through a symlink, so doctor judges the file it points to.
# The other commands refuse a symlink
ln -s "$AES67_CONFIG_PATH" "$DIR/streams-link.json"
ln -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-link.json"
linkRun() { AES67_CONFIG_PATH="$DIR/streams-link.json" AES67_PTP_CONFIG_PATH="$DIR/ptp-link.json" "$CTL" "$@" >"$DIR/out" 2>"$DIR/err"; }
echo '{"enabled": false, "interface": "lo0"}' >"$AES67_PTP_CONFIG_PATH"
linkRun doctor
check "doctor only warns for symlinks to good files" '[ $? -eq 0 ] && grep -q "^warn  .*ptp-link.json is a symlink. The driver and aes67ctl status read" "$DIR/out" && grep -q "^warn  .*streams-link.json is a symlink. The driver and aes67ctl keepalive read" "$DIR/out"'
echo "not json" >"$AES67_PTP_CONFIG_PATH"
linkRun doctor
check "doctor fails for a symlink to a broken file" '[ $? -eq 1 ] && grep -q "^FAIL  .*ptp-link.json: .*leaves PTP off" "$DIR/out"'
mkfifo "$DIR/pipe"
ln -s "$DIR/pipe" "$DIR/pipe-link.json"
AES67_CONFIG_PATH="$DIR/pipe-link.json" "$CTL" doctor >"$DIR/out" 2>"$DIR/err"
check "doctor fails for a symlink to a pipe, and doesn't wait (#629)" '[ $? -eq 1 ] && grep -q "^FAIL  .*pipe-link.json: it isn.t a regular file" "$DIR/out"'
linkRun list
check "list refuses a symlink" '[ $? -eq 1 ] && grep -q "streams-link.json is a symlink" "$DIR/err"'

# A file that can't be read without sudo may be a good one
cp "$AES67_CONFIG_PATH" "$DIR/locked-streams.json"
echo '{"enabled": false}' >"$DIR/locked-ptp.json"
chmod 000 "$DIR/locked-streams.json" "$DIR/locked-ptp.json"
AES67_CONFIG_PATH="$DIR/locked-streams.json" AES67_PTP_CONFIG_PATH="$DIR/locked-ptp.json" \
    "$CTL" doctor >"$DIR/out" 2>"$DIR/err"
code=$?
check "doctor only warns for files it can't read without sudo (got $code: $(cat "$DIR/out" "$DIR/err"))" '[ "$code" -eq 0 ] && grep -q "^warn  can.t read .*locked-ptp.json without sudo" "$DIR/out" && grep -q "^warn  can.t read .*locked-streams.json without sudo" "$DIR/out"'
rm -f "$AES67_PTP_CONFIG_PATH"

"$CTL" remove 239.69.250.3 --no-restart >/dev/null
check "a group is removed" '[ $? -eq 0 ] && ! "$CTL" list | grep -q 239.69.250.3'
"$CTL" remove 239.69.250.3 --no-restart 2>/dev/null >/dev/null
check "removing an unknown group fails" '[ $? -eq 1 ]'

# Commands that run at the same time keep each other's streams (#515)
rm -f "$AES67_CONFIG_PATH"
adds=()
for i in 1 2 3 4 5 6; do
    "$CTL" add receive "239.69.249.$i" --interface lo0 --no-restart >/dev/null 2>>"$DIR/adds" &
    adds+=("$!")
done
added=0
for pid in "${adds[@]}"; do wait "$pid" && added=$((added + 1)); done
check "six adds at once all succeed (got $added: $(cat "$DIR/adds"))" '[ "$added" -eq 6 ]'
check "and all six streams are kept" '[ "$("$CTL" list | grep -c "239\.69\.249\.")" -eq 6 ]'

# setup (#316): the receive stream is added before the send parts, and a
# refused run writes nothing and prints no stream lines
rm -f "$AES67_CONFIG_PATH"
setupRun() { "$CTL" setup --interface lo0 --no-ptp --no-restart "$@" >"$DIR/out" 2>"$DIR/err"; }
setupRun --receive 239.69.251.3 --send 239.69.251.2 --send-channels 16
check "setup refuses a send part on the receive group it adds" '[ $? -eq 1 ] && grep -q "239.69.251.3:5004 has the receive stream" "$DIR/err"'
check "a refused setup writes no streams file" '[ ! -e "$AES67_CONFIG_PATH" ]'
check "a refused setup prints no stream lines" '! grep -Eq "^(send|receive) " "$DIR/out"'

"$CTL" add send 239.69.251.21 --interface lo0 --first-channel 101 --no-restart >/dev/null
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
setupRun --receive 239.69.251.30 --send 239.69.251.20 --send-channels 16
check "setup refuses a send part on a group already in use" '[ $? -eq 1 ] && grep -q "239.69.251.21:5004 has the send stream" "$DIR/err"'
check "a refused setup leaves the streams file as it was" 'cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
check "a refused setup does not print the receive stream it didn't write" '! grep -Eq "^(send|receive) " "$DIR/out"'

setupRun --receive 239.69.251.30 --send 239.69.251.40 --send-channels 12
check "setup with a receive group and a split send succeeds" '[ $? -eq 0 ]'
printed="$(grep -E "^(send|receive) " "$DIR/out" | awk '{print $1, $2, $3}' | tr '\n' ' ')"
check "setup prints the receive stream, then each send part (got: $printed)" '[ "$printed" = "receive 239.69.251.30 2 send 239.69.251.40 8 send 239.69.251.41 4 " ]'
listed="$("$CTL" list | grep -vF 239.69.251.21 | awk '{print $1, $2}' | tr '\n' ' ')"
check "the receive stream is written before the send parts (got: $listed)" '[ "$listed" = "receive 239.69.251.30:5004 send 239.69.251.40:5004 send 239.69.251.41:5004 " ]'
"$CTL" remove 239.69.251.41 --no-restart >/dev/null
check "remove on a later part's group removes the whole split" '[ $? -eq 0 ] && ! "$CTL" list | grep -q "239.69.251.4[01]" && "$CTL" list | grep -q 239.69.251.21'

# New streams are 48 kHz, and the device runs at one rate (#515)
rm -f "$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.251.60 --interface lo0 --name 'High' --no-restart >/dev/null
sed -i.orig -e 's/"sampleRate": 48000/"sampleRate": 96000/' -e 's/"framecount": 48,/"framecount": 96,/' "$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
check "the saved stream is 96 kHz" 'grep -q "\"sampleRate\": 96000" "$AES67_CONFIG_PATH"'
"$CTL" add send 239.69.251.61 --interface lo0 --no-restart >"$DIR/out" 2>"$DIR/err"
check "add refuses to silence a saved 96 kHz stream" '[ $? -eq 1 ] && grep -q "High on 239.69.251.60:5004" "$DIR/err" && [ ! -s "$DIR/out" ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
"$CTL" setup --interface lo0 --send 239.69.251.61 --no-restart >"$DIR/out" 2>"$DIR/err"
check "and so does setup, which leaves ptp.json alone too" '[ $? -eq 1 ] && grep -q "High on 239.69.251.60:5004" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json" && [ ! -e "$AES67_PTP_CONFIG_PATH" ]'
"$CTL" add receive 239.69.251.60 --interface lo0 --no-restart >/dev/null
check "the stream itself can be replaced" '[ $? -eq 0 ] && grep -q "\"sampleRate\": 48000" "$AES67_CONFIG_PATH"'

# setup rewrites ptp.json: the optional settings in it stay (#196)
rm -f "$AES67_CONFIG_PATH"
ptpSetupRun() { "$CTL" setup --interface lo0 --send 239.69.251.50 --no-restart "$@" >"$DIR/out" 2>"$DIR/err"; }
ptpSetupRun
check "setup writes a new ptp.json without servo settings" '[ $? -eq 0 ] && grep -q "\"lo0\"" "$AES67_PTP_CONFIG_PATH" && ! grep -q servo "$AES67_PTP_CONFIG_PATH"'
echo '{"enabled": false, "dscp": 10, "kernelSendTime": true, "servo": {"windowSeconds": 40.5}}' >"$AES67_PTP_CONFIG_PATH"
ptpSetupRun --ptp-domain 7
check "setup keeps the servo settings" '[ $? -eq 0 ] && grep -q "\"windowSeconds\": 40.5" "$AES67_PTP_CONFIG_PATH" && grep -q "\"domain\": 7" "$AES67_PTP_CONFIG_PATH"'
check "setup keeps dscp and kernelSendTime" 'grep -q "\"dscp\": 10" "$AES67_PTP_CONFIG_PATH" && grep -q "\"kernelSendTime\": true" "$AES67_PTP_CONFIG_PATH"'
# The driver reads both files as another user than the one who ran setup (#347)
chmod 600 "$AES67_PTP_CONFIG_PATH" "$AES67_CONFIG_PATH"
ptpSetupRun
check "setup lets every user read files only their owner could, and adds no write permission" '[ $? -eq 0 ] && [ "$(stat -f %Lp "$AES67_PTP_CONFIG_PATH")" = 644 ] && [ "$(stat -f %Lp "$AES67_CONFIG_PATH")" = 644 ]'
: >"$AES67_PTP_CONFIG_PATH"
rm -f "$AES67_CONFIG_PATH"
ptpSetupRun
check "setup refuses an empty ptp.json" '[ $? -eq 1 ] && grep -q "fix or remove it" "$DIR/err" && [ ! -s "$AES67_PTP_CONFIG_PATH" ] && [ ! -e "$AES67_CONFIG_PATH" ]'
rm "$AES67_PTP_CONFIG_PATH"
echo '{"enabled": false}' >"$DIR/elsewhere-ptp.json"
ln -s "$DIR/elsewhere-ptp.json" "$AES67_PTP_CONFIG_PATH"
ptpSetupRun
check "setup refuses a symlinked ptp.json and says how to recover" '[ $? -eq 1 ] && grep -q "is a symlink; replace it with a regular file or remove it" "$DIR/err" && [ -L "$AES67_PTP_CONFIG_PATH" ] && [ "$(cat "$DIR/elsewhere-ptp.json")" = "{\"enabled\": false}" ] && [ ! -e "$AES67_CONFIG_PATH" ]'
rm "$AES67_PTP_CONFIG_PATH"
for bad in 'not json' '{"dscp": 64}' '{"servo": {"windowSeconds": 1}}'; do
    echo "$bad" >"$AES67_PTP_CONFIG_PATH"
    rm -f "$AES67_CONFIG_PATH"
    ptpSetupRun
    check "setup refuses to rewrite a ptp.json holding $bad" '[ $? -eq 1 ] && grep -q "fix or remove it" "$DIR/err" && [ "$(cat "$AES67_PTP_CONFIG_PATH")" = "$bad" ] && [ ! -e "$AES67_CONFIG_PATH" ]'
done
rm "$AES67_PTP_CONFIG_PATH"

# setup without a group changes only PTP (#590)
rm -f "$AES67_CONFIG_PATH"
ptpOnlyRun() { "$CTL" setup --interface lo0 --no-restart "$@" >"$DIR/out" 2>"$DIR/err"; }
ptpOnlyRun --no-ptp
check "turning PTP off without a ptp.json writes none" '[ $? -eq 0 ] && grep -q "^ptp      already off .*run: sudo aes67ctl restart$" "$DIR/out" && [ ! -e "$AES67_PTP_CONFIG_PATH" ]'
"$CTL" setup --interface lo0 --no-ptp >"$DIR/out" 2>"$DIR/err"
check "and restarts nothing" '[ $? -eq 0 ] && ! grep -q "restarting" "$DIR/out"'
ptpOnlyRun --ptp-hybrid
check "setup prints hybrid mode" '[ $? -eq 0 ] && grep -q "^ptp      lo0, domain 0, hybrid$" "$DIR/out"'
ptpOnlyRun --ptp-domain 5
check "setup without a group turns PTP on, and writes no streams" '[ $? -eq 0 ] && grep -q "\"enabled\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "\"domain\": 5" "$AES67_PTP_CONFIG_PATH" && [ ! -e "$AES67_CONFIG_PATH" ]'
check "and says nothing of the default output" '! grep -q "^output" "$DIR/out"'
cp "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-on.json"
setupRun --send 239.69.251.70
check "--no-ptp with a stream leaves ptp.json alone, and names the command that turns PTP off" '[ $? -eq 0 ] && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-on.json" && grep -q "^ptp      still on .*sudo aes67ctl setup --interface lo0 --no-ptp$" "$DIR/out"'
check "with --no-restart, setup says that the output has to be chosen" 'grep -q "^output   not changed. Once the driver has loaded the stream, choose AES67 Device" "$DIR/out"'
setupRun --send 239.69.251.70 --ptp-domain 7
check "setup says that --no-ptp makes --ptp-domain useless" '[ $? -eq 0 ] && grep -q "^ptp      --ptp-domain is ignored with --no-ptp$" "$DIR/out" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-on.json"'
ptpOnlyRun --no-ptp --ptp-domain 7
check "and refuses the two without a stream" '[ $? -eq 2 ] && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-on.json"'
setupRun --send 239.69.251.70 --no-default-output
check "with --no-default-output, setup says nothing of the output" '[ $? -eq 0 ] && ! grep -q "^output" "$DIR/out"'
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
echo "not json" >"$AES67_CONFIG_PATH"
"$CTL" setup --interface gone0 --no-ptp --no-restart >"$DIR/out" 2>"$DIR/err"
check "PTP is turned off without its interface or a good streams.json, and its other settings stay" '[ $? -eq 0 ] && grep -q "^ptp      off$" "$DIR/out" && grep -q "\"enabled\": false" "$AES67_PTP_CONFIG_PATH" && grep -q "\"domain\": 5" "$AES67_PTP_CONFIG_PATH" && grep -q "\"lo0\"" "$AES67_PTP_CONFIG_PATH" && [ "$(cat "$AES67_CONFIG_PATH")" = "not json" ]'
cp "$DIR/before.json" "$AES67_CONFIG_PATH"
setupRun --send 239.69.251.70
check "with PTP off, setup --no-ptp says nothing of it" '[ $? -eq 0 ] && ! grep -q "^ptp" "$DIR/out"'
cp "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"
ptpOnlyRun --port 5006
check "a stream's option without a stream is a usage error" '[ $? -eq 2 ] && grep -q -e "--port needs --send or --receive" "$DIR/err" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"'
ptpOnlyRun --send ""
check "so is an empty group" '[ $? -eq 2 ] && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"'

# The grandmaster setting (#591)
ptpOnlyRun --ptp-grandmaster --no-ptp
check "--ptp-grandmaster with --no-ptp is a usage error" '[ $? -eq 2 ] && grep -q "with --no-ptp" "$DIR/err" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"'
ptpOnlyRun --ptp-grandmaster
check "--ptp-grandmaster turns PTP and the grandmaster on, and keeps the domain" '[ $? -eq 0 ] && grep -q "\"enabled\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "\"grandmaster\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "\"domain\": 5" "$AES67_PTP_CONFIG_PATH" && grep -q "^ptp      lo0, domain 5$" "$DIR/out"'
ptpOnlyRun --ptp-domain 5
check "a later setup keeps it, and names the command that turns it off" '[ $? -eq 0 ] && grep -q "\"grandmaster\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "still on .*sudo aes67ctl setup --interface lo0 --no-ptp-grandmaster$" "$DIR/out"'
ptpOnlyRun --no-ptp-grandmaster
check "which it does" '[ $? -eq 0 ] && grep -q "\"grandmaster\": false" "$AES67_PTP_CONFIG_PATH" && ! grep -q "grandmaster" "$DIR/out"'
cp "$DIR/ptp-off.json" "$AES67_PTP_CONFIG_PATH"

# setup --keep, for the Settings of AES67 Manager (#27)
cp "$AES67_CONFIG_PATH" "$DIR/kept.json"
keepRun() { "$CTL" setup --keep --no-restart "$@" >"$DIR/out" 2>"$DIR/err"; }
"$CTL" list >"$DIR/list"
keepRun --latency 4.5
check "a new latency leaves every stream and ptp.json" '[ $? -eq 0 ] && grep -q "\"latencyMs\": 4.5" "$AES67_CONFIG_PATH" && "$CTL" list | cmp -s - "$DIR/list" && [ "$(grep -v latencyMs "$AES67_CONFIG_PATH")" = "$(cat "$DIR/kept.json")" ] && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"'
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
keepRun --ptp-domain 3
check "a new domain leaves the rest of ptp.json and streams.json" '[ $? -eq 0 ] && [ "$(grep -v domain "$AES67_PTP_CONFIG_PATH" | sort)" = "$(grep -v domain "$DIR/ptp-off.json" | sort)" ] && grep -q "\"domain\": 3" "$AES67_PTP_CONFIG_PATH" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
check "and says that PTP is still off" 'grep -q "^ptp      off$" "$DIR/out"'
cp "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-now.json"
keepRun --interface gone0 --no-ptp-grandmaster --latency 8
check "with an interface that has gone nothing is written, and stderr has the reason" '[ $? -eq 1 ] && grep -q "^gone0 not found$" "$DIR/err" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-now.json" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
keepRun --interface 'lo0;x' --latency 8
check "an odd interface name is a usage error" '[ $? -eq 2 ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
keepRun --ptp-domain "" --latency 8
check "an empty domain too" '[ $? -eq 2 ] && grep -q "^--ptp-domain must be 0 to 127$" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
keepRun --send 239.69.251.80 --latency 8
check "a stream too" '[ $? -eq 2 ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
keepRun --no-ptp-grandmaster
check "the clock from the network turns PTP on, on the same interface and domain" '[ $? -eq 0 ] && grep -q "\"enabled\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "\"lo0\"" "$AES67_PTP_CONFIG_PATH" && grep -q "\"domain\": 3" "$AES67_PTP_CONFIG_PATH" && grep -q "\"grandmaster\": false" "$AES67_PTP_CONFIG_PATH"'
sed 's/"latencyMs"/"clockSource": "mac", "latencyMs"/' "$DIR/before.json" >"$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/mac.json"
cp "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-now.json"
keepRun --ptp-domain 3 --interface lo0
check "a new domain or network leaves clockSource" '[ $? -eq 0 ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/mac.json" && ! grep -q "^clock " "$DIR/out"'
keepRun --latency 8
check "and so does a new latency" '[ $? -eq 0 ] && grep -q "\"clockSource\": \"mac\"" "$AES67_CONFIG_PATH" && ! grep -q "^clock " "$DIR/out"'
for source in mac 239.69.250.2:5004; do
    sed "s/\"mac\"/\"$source\"/" "$DIR/mac.json" >"$AES67_CONFIG_PATH"
    cp "$DIR/ptp-off.json" "$AES67_PTP_CONFIG_PATH"
    keepRun --ptp-grandmaster
    check "PTP that clockSource $source keeps off is turned on, and says so" '[ $? -eq 0 ] && grep -q "^clock    \"clockSource\" in streams.json kept PTP off, and is now \"auto\"$" "$DIR/out" && grep -q "\"grandmaster\": true" "$AES67_PTP_CONFIG_PATH" && grep -q "\"clockSource\": \"auto\"" "$AES67_CONFIG_PATH" && [ "$(grep -v clockSource "$AES67_CONFIG_PATH")" = "$(cat "$DIR/before.json")" ] && "$CTL" list | cmp -s - "$DIR/list"'
done
for source in ptp auto; do
    sed "s/\"mac\"/\"$source\"/" "$DIR/mac.json" >"$AES67_CONFIG_PATH"
    cp "$AES67_CONFIG_PATH" "$DIR/source.json"
    keepRun --no-ptp-grandmaster
    check "clockSource $source stays" '[ $? -eq 0 ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/source.json" && ! grep -q "^clock " "$DIR/out"'
done
# With two lists of streams the file can be read, but not written
sed 's/"clockSource": "mac"/"clockSource": "mac", "streams": []/' "$DIR/mac.json" >"$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/twice.json"
cp "$DIR/ptp-now.json" "$AES67_PTP_CONFIG_PATH"
keepRun --ptp-grandmaster
check "with a streams.json that can't be written ptp.json stays too" '[ $? -eq 1 ] && [ -s "$DIR/err" ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/twice.json" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-now.json"'
echo "not json" >"$AES67_CONFIG_PATH"
keepRun --latency 4 --ptp-domain 9
check "with a broken streams.json neither file changes" '[ $? -eq 1 ] && [ "$(cat "$AES67_CONFIG_PATH")" = "not json" ] && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-now.json"'
rm "$AES67_CONFIG_PATH" "$AES67_PTP_CONFIG_PATH"
keepRun --interface lo0 --no-ptp
check "without files, PTP off writes a ptp.json that says so" '[ $? -eq 0 ] && grep -q "\"enabled\": false" "$AES67_PTP_CONFIG_PATH" && [ ! -e "$AES67_CONFIG_PATH" ]'
cp "$DIR/kept.json" "$AES67_CONFIG_PATH"
cp "$DIR/ptp-off.json" "$AES67_PTP_CONFIG_PATH"

# 32 channels both ways, as in the README (#591)
mv "$AES67_CONFIG_PATH" "$DIR/kept.json"
setupRun --receive 239.69.248.1 --receive-channels 32
check "setup refuses 32 channels in one receive stream, and says how to go on" '[ $? -eq 2 ] && grep -q "sudo aes67ctl add receive" "$DIR/err" && [ ! -e "$AES67_CONFIG_PATH" ]'
for part in "1 1-8" "2 9-16" "3 17-24" "4 25-32"; do
    "$CTL" add receive "239.69.248.${part% *}" --interface lo0 --channels 8 --name "Desk ${part#* }" --no-restart >/dev/null
done
setupRun --send 239.69.247.1 --send-channels 32
"$CTL" list >"$DIR/out"
check "the README's commands give 32 channels each way" '[ "$(grep -c "^send .* 8 ch" "$DIR/out")" -eq 4 ] && [ "$(grep -c "^receive .* 8 ch" "$DIR/out")" -eq 4 ] && grep -q "^receive  239.69.248.4:5004  8 ch  inputs 25-32  lo0  Desk 25-32" "$DIR/out" && grep -q "^send     239.69.247.4:5004  8 ch  outputs 25-32" "$DIR/out"'
mv "$DIR/kept.json" "$AES67_CONFIG_PATH"

# setup doesn't replace a receive stream of another format (#590)
"$CTL" add receive 239.69.251.71 --interface lo0 --channels 8 --name "Desk" --no-restart >/dev/null
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
ptpOnlyRun --receive 239.69.251.71
check "setup refuses to replace an 8-channel receive stream with 2 channels" '[ $? -eq 1 ] && grep -q "has the receive stream Desk (8 ch" "$DIR/err" && grep -q "run instead: sudo aes67ctl setup --interface lo0 --no-restart$" "$DIR/err" && grep -q "first run: sudo aes67ctl remove 239.69.251.71 --no-restart$" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json" && cmp -s "$AES67_PTP_CONFIG_PATH" "$DIR/ptp-off.json"'
setupRun --receive 239.69.251.71
check "with --no-ptp nothing has to be run to keep the stream" '[ $? -eq 1 ] && grep -q "nothing has to be run" "$DIR/err" && ! grep -q "aes67ctl setup" "$DIR/err"'
"$CTL" add send 239.69.251.71 --interface lo0 --no-restart >/dev/null
setupRun --receive 239.69.251.71
check "the refusal says that remove takes another stream too" '[ $? -eq 1 ] && grep -q "also removes 1 other stream:" "$DIR/err"'
cp "$DIR/before.json" "$AES67_CONFIG_PATH"
setupRun --receive 239.69.251.71 --receive-channels 8
check "but replaces it with the same format" '[ $? -eq 0 ] && ! grep -q "^output" "$DIR/out" && [ "$("$CTL" list | grep -c 239.69.251.71)" -eq 1 ]'
"$CTL" add receive 239.69.251.72 --interface lo0 --channels 4 --no-restart >/dev/null
setupRun --receive 239.69.251.72
check "setup names the channels in use before it advises to remove a stream" '[ $? -eq 1 ] && grep -q "device channels 1-2 are used by" "$DIR/err" && ! grep -q "aes67ctl remove" "$DIR/err"'
rm -f "$AES67_PTP_CONFIG_PATH"

echo "not json" >"$AES67_CONFIG_PATH"
"$CTL" add send 239.69.250.5 --interface lo0 --no-restart 2>/dev/null >/dev/null
check "a corrupt file is left alone" '[ $? -eq 1 ] && [ "$(cat "$AES67_CONFIG_PATH")" = "not json" ]'

check "no backup is made of a corrupt file" '[ ! -e "$AES67_CONFIG_PATH.bak" ]'
rm "$AES67_CONFIG_PATH"
echo '{"version": "1.0", "streams": []}' >"$DIR/elsewhere.json"
ln -s "$DIR/elsewhere.json" "$AES67_CONFIG_PATH"
"$CTL" list 2>/dev/null >/dev/null
check "a symlinked streams file is refused" '[ $? -eq 1 ]'
rm "$AES67_CONFIG_PATH"
"$CTL" add send 239.69.250.5 --interface lo0 --no-restart --name "$(printf 'n%.0s' $(seq 1500))" 2>"$DIR/err" >/dev/null
check "a send name too long to announce is refused (#160)" '[ $? -eq 1 ] && grep -q "name is too long" "$DIR/err" && [ ! -e "$AES67_CONFIG_PATH" ]'
head -c 4194305 /dev/zero >"$AES67_CONFIG_PATH"
"$CTL" list 2>"$DIR/err" >/dev/null
check "a streams file over 4 MiB is refused, with the limit (#160)" '[ $? -eq 1 ] && grep -q "larger than the limit" "$DIR/err"'
rm "$AES67_CONFIG_PATH"

# browse and add receive --session (#376): only the option checks, which
# refuse before anything listens
"$CTL" browse 2>/dev/null >/dev/null
check "browse needs an interface" '[ $? -eq 2 ]'
"$CTL" browse --interface lo0 --seconds 0 2>/dev/null >/dev/null
check "browse refuses 0 seconds" '[ $? -eq 2 ]'
# shellcheck disable=SC2034  # used through check's eval below
OUTPUT="$("$CTL" browse --interface lo0 --seconds 0 --json 2>&1 >/dev/null)"
check "browse knows --json" '[ $? -eq 2 ] && ! echo "$OUTPUT" | grep -q -- "--json:"'
"$CTL" add send --session "Desk" --interface lo0 --no-restart 2>/dev/null >/dev/null
check "--session only adds receive streams" '[ $? -eq 2 ]'
"$CTL" add receive 239.69.254.1 --session "" --interface lo0 --no-restart 2>"$DIR/err" >/dev/null
check "an empty --session is a usage error" '[ $? -eq 2 ] && grep -q "session needs a value" "$DIR/err"'
"$CTL" add receive --session "Desk" --interface lo0 --channels 2 --no-restart 2>"$DIR/err" >/dev/null
check "--session takes the channels from the announcement" '[ $? -eq 2 ] && grep -q "added as announced" "$DIR/err"'
"$CTL" add receive --session "Desk" --interface lo0 --payload-type 98 --no-restart 2>"$DIR/err" >/dev/null
check "and the payload type" '[ $? -eq 2 ] && grep -q "added as announced" "$DIR/err"'
"$CTL" add receive example.com --session "Desk" --interface lo0 --no-restart 2>/dev/null >/dev/null
check "--session with a group that isn't multicast is a usage error" '[ $? -eq 2 ]'

# The format of a stream added by its group (#580)
rm -f "$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.254.1 --interface lo0 --no-restart >/dev/null
check "without options a receive stream is 97, L24, 48 kHz, 1 ms" '[ $? -eq 0 ] && grep -q "\"payloadType\": 97" "$AES67_CONFIG_PATH" && grep -q "\"encoding\": \"L24\"" "$AES67_CONFIG_PATH" && grep -q "\"sampleRate\": 48000" "$AES67_CONFIG_PATH" && grep -q "\"framecount\": 48" "$AES67_CONFIG_PATH"'
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
"$CTL" add receive 239.69.254.2 --interface lo0 --rate 96000 --no-restart 2>"$DIR/err" >/dev/null
check "a rate the device won't run at is refused" '[ $? -eq 1 ] && grep -q "run the device at 48 kHz" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
"$CTL" add receive 239.69.254.1 --interface lo0 --rate 96000 --channels 8 --no-restart 2>"$DIR/err" >/dev/null
check "so are packets that are too big" '[ $? -eq 1 ] && grep -q "fit in one packet" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
for bad in "--encoding AM824" "--packet-time 0" "--packet-time 20"; do
    # shellcheck disable=SC2086  # an option and its value
    "$CTL" add receive 239.69.254.1 --interface lo0 $bad --no-restart 2>"$DIR/err" >/dev/null
    check "$bad is refused, with the reason" '[ $? -eq 1 ] && [ -s "$DIR/err" ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
done
for option in --payload-type --encoding --rate --packet-time; do
    "$CTL" add receive 239.69.254.1 --interface lo0 "$option" "" --no-restart 2>"$DIR/err" >/dev/null
    check "an empty $option is a usage error" '[ $? -eq 2 ] && grep -q "needs a value" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
done
for bad in "--payload-type 95" "--payload-type 300" "--packet-time 1ms" "--rate x" "--rate 0" "--rate 32000"; do
    # shellcheck disable=SC2086  # an option and its value
    "$CTL" add receive 239.69.254.1 --interface lo0 $bad --no-restart 2>"$DIR/err" >/dev/null
    check "$bad is a usage error that names what works" '[ $? -eq 2 ] && grep -Eq "must be (96 to 127|44100 or 48000|in milliseconds)" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
done
"$CTL" add send 239.69.254.3 --interface lo0 --payload-type 98 --no-restart 2>"$DIR/err" >/dev/null
check "a send stream takes no format" '[ $? -eq 2 ] && grep -q "only for receive streams" "$DIR/err"'
"$CTL" add receive 239.69.254.1 --interface lo0 --payload-type 98 --encoding L16 --rate 96000 --packet-time 0.125 --no-restart >/dev/null
check "a receive stream gets the format it is given" '[ $? -eq 0 ] && grep -q "\"payloadType\": 98" "$AES67_CONFIG_PATH" && grep -q "\"encoding\": \"L16\"" "$AES67_CONFIG_PATH" && grep -q "\"sampleRate\": 96000" "$AES67_CONFIG_PATH" && grep -q "\"framecount\": 12" "$AES67_CONFIG_PATH"'

# A name from another device's announcement can't send escape codes to the
# terminal through list (#376)
rm -f "$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.1 --interface lo0 --name 'Desk' --no-restart >/dev/null
sed -i.orig 's/"Desk"/"Desk\\u001b[2J"/' "$AES67_CONFIG_PATH"
"$CTL" list >"$DIR/out"
check "list prints a control character in a name as ?" 'grep -qF "Desk?[2J" "$DIR/out" && ! grep -q "$(printf "\033")" "$DIR/out"'

# A receive stream's source address decides whose packets play (#107)
sed -i.orig 's/"sourceAddress": ""/"sourceAddress": "192.0.2.5"/' "$AES67_CONFIG_PATH"
check "list shows a receive stream's source address" '"$CTL" list | grep -q "  from 192.0.2.5$"'
"$CTL" add receive 239.69.252.1 --interface lo0 --no-restart >/dev/null
check "adding the stream again keeps it (#629)" '[ $? -eq 0 ] && "$CTL" list | grep -q "239.69.252.1:.*  from 192.0.2.5$"'
"$CTL" remove 239.69.252.1 --no-restart >/dev/null
"$CTL" add receive 239.69.252.1 --interface lo0 --no-restart >/dev/null
check "removing it first clears it" '[ $? -eq 0 ] && "$CTL" list | grep -q 239.69.252.1 && ! "$CTL" list | grep -q "  from "'

# sdp (#581): a reason goes to stderr, so that stdout can be pasted
check "the help has sdp" '"$CTL" help | grep -q "^  aes67ctl sdp "'
"$CTL" sdp >/dev/null 2>"$DIR/err"
check "sdp needs a stream" '[ $? -eq 2 ] && grep -q "usage: aes67ctl sdp" "$DIR/err"'
"$CTL" sdp 239.69.252.1 >"$DIR/out" 2>"$DIR/err"
check "sdp has no description of a receive stream" '[ $? -eq 1 ] && [ ! -s "$DIR/out" ] && grep -q "no send stream" "$DIR/err"'
if "$CTL" version | grep -q "^running    not loaded"; then
    "$CTL" add send 239.69.252.7 --interface lo0 --name "Desk" --no-restart >/dev/null
    "$CTL" sdp Desk >"$DIR/out" 2>"$DIR/err"
    check "sdp prints nothing while the driver isn't loaded" '[ $? -eq 1 ] && [ ! -s "$DIR/out" ] && grep -q "driver .*t loaded" "$DIR/err"'
fi

# A trim is set by hand. list shows it, and a replacement that keeps it says so (#172)
rm -f "$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.5 --interface lo0 --no-restart >"$DIR/out"
check "add and list say nothing of a trim without one" '! grep -q trim "$DIR/out" && ! "$CTL" list | grep -q trim'
sed -i.orig 's/"networkInterface": "lo0"/"networkInterface": "lo0", "trimDb": -6.5/' "$AES67_CONFIG_PATH"
check "list shows the trim" '"$CTL" list | grep -q "239.69.252.5:5004 .*  trim -6.5 dB$"'
"$CTL" add receive 239.69.252.5 --interface lo0 --no-restart >"$DIR/out"
check "add says that the replacement keeps the trim" '[ $? -eq 0 ] && grep -q "239.69.252.5 .*  lo0  trim -6.5 dB kept" "$DIR/out" && "$CTL" list | grep -q "  trim -6.5 dB$"'
setupRun --receive 239.69.252.5 --send 239.69.252.6
check "and so does setup, only for that stream" '[ $? -eq 0 ] && grep -q "^receive  239.69.252.5 .*  trim -6.5 dB kept" "$DIR/out" && grep -q "^send     239.69.252.6 .*  lo0$" "$DIR/out"'

# The same group on another interface: the stream there is replaced, which add says (#605)
sed -i.orig 's/"networkInterface": "lo0"/"networkInterface": "gone0"/' "$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.5 --interface lo0 --no-restart >"$DIR/out"
check "add names the interface of the stream it replaces" '[ $? -eq 0 ] && grep -q "^receive  239.69.252.5 .*  lo0  replaces the stream on gone0  trim -6.5 dB kept" "$DIR/out"'
setupRun --send 239.69.252.6
check "and so does setup" '[ $? -eq 0 ] && grep -q "^send     239.69.252.6 .*  lo0  replaces the stream on gone0  session ID [0-9]* kept$" "$DIR/out"'

# A stream that is set up again keeps its session ID or its source address (#629)
rm -f "$AES67_CONFIG_PATH"
setupRun --receive 239.69.252.5 --send 239.69.252.6
sessionID="$(grep "\"sessionID\"" "$AES67_CONFIG_PATH" | tail -1 | tr -dc 0-9)"
sed -i.orig 's/"sourceAddress": ""/"sourceAddress": "192.0.2.5"/' "$AES67_CONFIG_PATH"
setupRun --receive 239.69.252.5 --send 239.69.252.6
check "setup keeps and prints the session ID ($sessionID)" '[ $? -eq 0 ] && grep -q "\"sessionID\": $sessionID," "$AES67_CONFIG_PATH" && grep -q "^send .*  session ID $sessionID kept$" "$DIR/out"'
check "and the source address" '"$CTL" list | grep -q "^receive  239.69.252.5:.*  from 192.0.2.5" && grep -q "^receive .*  source address 192.0.2.5 kept; to accept another sender, remove the stream first$" "$DIR/out"'
check "the help says how to accept another sender" '"$CTL" help | grep -q "^To accept another sender, run remove G first"'

# Two send streams with one session ID, as copied by hand: the one set up again gets its own (#629)
"$CTL" add send 239.69.252.7 --interface lo0 --no-restart >/dev/null
sed -i.orig "s/\"sessionID\": [1-9][0-9]*/\"sessionID\": 4242/" "$AES67_CONFIG_PATH"
setupRun --send 239.69.252.6
check "setup says that a stream gets a new session ID" '[ $? -eq 0 ] && grep -q "^send     239.69.252.6 .*  new session ID [0-9]* instead of 4242$" "$DIR/out" && [ "$(grep -c "\"sessionID\": 4242," "$AES67_CONFIG_PATH")" -eq 1 ]'

# With two lists the driver reads the last, and a change would lose the first (#629)
echo '{"version": "1.0", "streams": [{"note": "first"}], "streams": []}' >"$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/before.json"
"$CTL" add receive 239.69.252.5 --interface lo0 --no-restart >"$DIR/out" 2>"$DIR/err"
check "add leaves a file with two streams lists alone" '[ $? -eq 1 ] && grep -q "more than one \"streams\" list" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json"'
rm -f "$AES67_PTP_CONFIG_PATH"
"$CTL" setup --interface lo0 --send 239.69.252.6 --no-restart >"$DIR/out" 2>"$DIR/err"
check "and so does setup, which leaves ptp.json alone too" '[ $? -eq 1 ] && cmp -s "$AES67_CONFIG_PATH" "$DIR/before.json" && [ ! -e "$AES67_PTP_CONFIG_PATH" ]'
"$CTL" list >"$DIR/out" 2>"$DIR/err"
check "but list reads it" '[ $? -eq 0 ] && grep -q "no streams in" "$DIR/out"'

# A Mac that receives the group it sends to is told once, and not refused (#637)
rm -f "$AES67_CONFIG_PATH"
# shellcheck disable=SC2034  # used through check's eval below
own="^own      this Mac also receives what it sends to 239.69.252.8:5004, so its inputs can have its own sound$"
setupRun --send 239.69.252.8 --receive 239.69.252.8
check "setup says that the Mac hears itself" '[ $? -eq 0 ] && [ "$(grep -c "$own" "$DIR/out")" -eq 1 ]'
"$CTL" add receive 239.69.252.8 --interface lo0 --no-restart >"$DIR/out"
check "and so does add" '[ $? -eq 0 ] && [ "$(grep -c "$own" "$DIR/out")" -eq 1 ]'
"$CTL" add receive 239.69.252.9 --interface lo0 --no-restart >"$DIR/out"
check "but not for another stream" '[ $? -eq 0 ] && ! grep -q "^own" "$DIR/out"'

# The device's latency is set by hand in the same file (#169)
echo '{"version": "1.0", "latencyMs": 4.5, "streams": []}' >"$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.2 --interface lo0 --no-restart >/dev/null
check "add keeps latencyMs" '[ $? -eq 0 ] && grep -q "\"latencyMs\": 4.5" "$AES67_CONFIG_PATH" && grep -q "239.69.252.2" "$AES67_CONFIG_PATH"'

# An empty file has nothing to lose; one without a stream list may (#157)
: >"$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.4 --interface lo0 --no-restart >/dev/null
check "add writes to an empty streams file" '[ $? -eq 0 ] && grep -q "239.69.252.4" "$AES67_CONFIG_PATH"'
echo '{"version": "2.0", "streams": [' >"$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/newer.json"
"$CTL" add receive 239.69.252.4 --interface lo0 --no-restart 2>"$DIR/err" >/dev/null
check "add refuses a broken file of a newer version" '[ $? -eq 1 ] && grep -q "valid JSON" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/newer.json"'
echo '{"latencyMs": 4, "streams": {}}' >"$AES67_CONFIG_PATH"
"$CTL" add receive 239.69.252.4 --interface lo0 --no-restart 2>"$DIR/err" >/dev/null
check "add refuses a file whose streams aren't a list" '[ $? -eq 1 ] && grep -q "has no \"streams\" array" "$DIR/err" && grep -q "{}}" "$AES67_CONFIG_PATH"'

# A file from a newer version isn't changed, or called broken (#157)
echo '{"version": "2.0", "streams": []}' >"$AES67_CONFIG_PATH"
cp "$AES67_CONFIG_PATH" "$DIR/newer.json"
"$CTL" add receive 239.69.252.3 --interface lo0 --no-restart 2>"$DIR/err" >/dev/null
check "add refuses a streams file of a newer version" '[ $? -eq 1 ] && grep -q "has version \"2.0\"" "$DIR/err" && cmp -s "$AES67_CONFIG_PATH" "$DIR/newer.json"'

# status (#515): what it says of the PTP lock, and of streams it can't probe.
# A script stands in for `log`, as for an account that isn't an administrator
export AES67_LOG_TOOL_PATH="$DIR/log"
printf '#!/bin/sh\nexit 77\n' >"$AES67_LOG_TOOL_PATH"
chmod +x "$AES67_LOG_TOOL_PATH"
rm -f "$AES67_CONFIG_PATH"
"$CTL" add send 239.69.253.1 --interface lo0 --no-restart >/dev/null
"$CTL" add receive 239.69.253.2 --interface lo0 --no-restart >/dev/null
sed -i.orig -e 's/"connectionAddress": "239.69.253.1"/"connectionAddress": "192.0.2.9"/' \
    -e 's/"networkInterface": "lo0"/"networkInterface": "127.0.0.1"/' "$AES67_CONFIG_PATH"
echo '{"enabled": true, "interface": "lo0"}' >"$AES67_PTP_CONFIG_PATH"
"$CTL" status >"$DIR/out" 2>&1
check "status doesn't fail for a unicast send stream" '[ $? -eq 0 ] && grep -q "^send     192.0.2.9 .*  127.0.0.1  unicast, not probed$" "$DIR/out"'
check "status listens on an interface set by its address" 'grep -q "^receive  239.69.253.2 .*  127.0.0.1  no packets" "$DIR/out"'
if pgrep -x coreaudiod >/dev/null; then
    check "status says that it can't read the log" 'grep -q "^ptp      lock unknown: " "$DIR/out"'
fi
rm -f "$AES67_PTP_CONFIG_PATH"
"$CTL" status >"$DIR/out" 2>&1
check "status says that there is no ptp.json (#576)" '[ $? -eq 0 ] && grep -q "^ptp      .*; no ptp.json now$" "$DIR/out"'
sed -i.orig 's/^{/{"clockSource": "mac",/' "$AES67_CONFIG_PATH"
"$CTL" status >"$DIR/out" 2>&1
check "status says that clockSource keeps PTP off" '[ $? -eq 0 ] && grep -qF "ptp      off: \"clockSource\" in streams.json is \"mac\"" "$DIR/out"'
sed -i.orig 's/"enabled": true/"enabled": false/' "$AES67_CONFIG_PATH"
"$CTL" status >"$DIR/out" 2>&1
check "status shows disabled streams, and doesn't say there are none (#575)" '[ $? -eq 0 ] && grep -q "^receive  239.69.253.2 .*  disabled$" "$DIR/out" && ! grep -q "no streams in" "$DIR/out"'
echo '{"version": "1.0", "streams": [{"enabled": true, "sdp": {"port": "not a number"}, "mapping": {}}]}' >"$AES67_CONFIG_PATH"
"$CTL" status >"$DIR/out" 2>&1
check "status says that an entry can't be read (#575)" '[ $? -eq 0 ] && grep -qF "1 entry in $AES67_CONFIG_PATH can'"'"'t be read, and the driver skips it" "$DIR/out" && ! grep -q "no streams in" "$DIR/out"'
rm -f "$AES67_CONFIG_PATH"
"$CTL" add send 239.69.252.8 --interface lo0 --no-restart >/dev/null
"$CTL" add receive 239.69.252.8 --interface lo0 --no-restart >/dev/null
"$CTL" status >"$DIR/out" 2>&1
check "status says that the Mac hears itself (#637)" '[ "$(grep -c "$own" "$DIR/out")" -eq 1 ]'
unset AES67_LOG_TOOL_PATH

# doctor looks for the keepalive service of a send stream (#620). A file from
# long ago stands in for the installed one, and $1 for the time Core Audio
# started, in seconds since 1970. A Mac that has the service runs it
touch -t 202601010000 "$DIR/keepalive.plist"
rm -f "$AES67_PTP_CONFIG_PATH"
AES67_CONFIG_PATH="$DIR/send.json" "$CTL" add send 239.69.250.2 --interface lo0 --no-restart >/dev/null
serviceDoctor() {
    AES67_CONFIG_PATH="$DIR/send.json" AES67_KEEPALIVE_PLIST="$DIR/keepalive.plist" \
        AES67_CORE_AUDIO_START="$1" "$CTL" doctor >"$DIR/out" 2>&1
}
hourAgo=$(($(date +%s) - 3600))
if ! ps -axww -o command= | grep -q 'aes67ctl keepalive$'; then
    serviceDoctor "$hourAgo"
    check "doctor only warns for a keepalive service that doesn't run" '[ $? -eq 0 ] && grep -q "^warn  the keepalive service .*Login Items" "$DIR/out"'
    serviceDoctor "$(date +%s)"
    check "doctor gives the service time to start after Core Audio" '[ $? -eq 0 ] && grep -q "driver installed" "$DIR/out" && ! grep -q "keepalive service" "$DIR/out"'
fi

# keepalive looks at the file every 5 s, and logs a problem once (#515). With
# a file it can't use, it never starts IO. It reads through a symlink, as the
# driver does, so it finds the same fault there (#629)
echo "not json" >"$AES67_CONFIG_PATH"
"$CTL" keepalive >/dev/null 2>"$DIR/err" &
keepalive=$!
ln -sf "$AES67_CONFIG_PATH" "$DIR/streams-link.json"
AES67_CONFIG_PATH="$DIR/streams-link.json" "$CTL" keepalive >/dev/null 2>"$DIR/link-err" &
linked=$!
AES67_CONFIG_PATH="$DIR/pipe-link.json" "$CTL" keepalive >/dev/null 2>"$DIR/pipe-err" &
piped=$!
sleep 1
serviceDoctor "$hourAgo"
check "doctor doesn't warn while keepalive runs" '[ $? -eq 0 ] && grep -q "driver installed" "$DIR/out" && ! grep -q "keepalive service" "$DIR/out"'
sleep 11
# One that has ended would also have logged its problem once (#641)
# shellcheck disable=SC2034  # used through check's eval
for process in "$keepalive" "$linked" "$piped"; do
    check "keepalive still runs after 12 s" 'kill "$process"'
done
wait "$keepalive" "$linked" "$piped" 2>/dev/null
check "keepalive reads a streams file through a symlink" 'grep -q "valid JSON" "$DIR/link-err" && ! grep -q "is a symlink" "$DIR/link-err"'
check "keepalive says once that a pipe isn't a regular file" '[ "$(grep -c "it isn.t a regular file" "$DIR/pipe-err")" -eq 1 ]'
check "keepalive logs a broken streams file once" '[ "$(grep -c "valid JSON" "$DIR/err")" -eq 1 ]'
# The service has no file for its messages, so they must reach the unified log
# (#648). Only administrators can read that
if /usr/bin/log show --last 2m --style compact --predicate \
    "subsystem == \"com.aes67driver\" AND category == \"keepalive\" AND processID == $keepalive" >"$DIR/out" 2>&1; then
    check "keepalive writes to the unified log" '[ "$(grep -c "keepalive: .*valid JSON" "$DIR/out")" -eq 1 ]'
else
    echo "Not checked: this account can't read the unified log"
fi

# shellcheck disable=SC2034  # used through check's eval below
out="$("$CTL" version)"
check "version prints its own version, build and commit" '[ $? -eq 0 ] && grep -Eq "^aes67ctl   [0-9]+\.[0-9]+\.[0-9]+ build [0-9]+ \([0-9a-z-]+(, v[0-9A-Za-z._+-]+)?\)$" <<<"$out"'
check "version reports the installed and running driver" 'grep -q "^installed  " <<<"$out" && grep -q "^running    " <<<"$out"'
# shellcheck disable=SC2034  # used through check's eval below
receipt="$(/usr/sbin/pkgutil --pkg-info com.aes67.driver 2>/dev/null | sed -n "s/^version: //p")"
check "version reports the installed package" 'grep -qxF "package    ${receipt:-none}" <<<"$out"'
check "--version is the same command" '[ "$("$CTL" --version | head -1)" = "$(head -1 <<<"$out")" ]'

if [ "$failures" -ne 0 ]; then
    echo "aes67ctl CLI: $failures failed"
    exit 1
fi
echo "aes67ctl CLI: all passed"
