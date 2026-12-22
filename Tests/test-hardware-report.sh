#!/bin/bash
#
# Tests Tools/hardware-report.sh with stand-ins for every command that looks
# at this Mac or its network, so nothing is captured and sudo is never run.
# The script names tcpdump and log by their full paths, so a copy without the
# paths is what runs.
# shellcheck disable=SC2034  # check evaluates the variables it is given in quotes
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
failures=0
check() { if eval "$2"; then :; else echo "  FAIL: $1"; failures=$((failures + 1)); fi; }

mkdir -p "$WORK/bin" "$WORK/home/Desktop"
SCRIPT="$WORK/hardware-report.sh"
sed -e 's#/usr/sbin/tcpdump#tcpdump#' -e 's#/usr/bin/log#log#' "$ROOT/Tools/hardware-report.sh" >"$SCRIPT"
if grep -Eq '/(usr/)?s?bin/(tcpdump|log)' "$SCRIPT"; then echo "  FAIL: a real tcpdump or log is left in the copy"; exit 1; fi
fake() { printf '#!/bin/bash\n%s\n' "$2" >"$WORK/bin/$1"; chmod +x "$WORK/bin/$1"; }
export CALLS="$WORK/calls"
# shellcheck disable=SC2016  # expanded by the stand-ins
{
    fake aes67ctl 'echo "aes67ctl $*" >>"$CALLS"; echo "ctl $1"
case "$1" in
    help) [ -n "${OLD_VERSION:-}" ] || echo "  aes67ctl browse  --interface IF" ;;
    doctor) exit 1 ;;
    browse) exit "${BROWSE_FAILS:-0}" ;;
esac'
    fake sudo 'echo "sudo $1" >>"$CALLS"; [ "$1" = -v ] && exit "${SUDO_FAILS:-0}"; exec "$@"'
    fake tcpdump 'echo "tcpdump $*" >>"$CALLS"; [ -z "${TCPDUMP_FAILS:-}" ] || exit 1
[ -z "${CTRL_C:-}" ] || kill -INT "$PPID"
trap "echo packets; exit 0" TERM; while :; do sleep 0.1; done'
    fake log 'echo "log $*" >>"$CALLS"; echo "driver line"'
    fake ifconfig '[ "$1" = en7 ] || exit 1; printf "\tether 02:00:00:00:00:01\n\tmedia: autoselect (1000baseT <full-duplex,energy-efficient-ethernet>)\n\tstatus: active\n"'
    fake networksetup 'printf "Hardware Port: USB LAN\nDevice: en7\nEthernet Address: 02:00:00:00:00:01\n"'
    fake sw_vers 'echo "ProductVersion: 26.0"'
    fake sysctl 'echo Mac1,1'
    fake id 'echo "${FAKE_UID:-501}"'
}

run() {
    : >"$CALLS"
    HOME="$WORK/home" PATH="$WORK/bin:/usr/bin:/bin" /bin/bash "$SCRIPT" "$@" \
        >"$WORK/out" 2>"$WORK/err"
    status=$?
    folder=$(sed -n 's/^Saved in //p' "$WORK/out")
}
folders() { find "$WORK/home/Desktop" -mindepth 1 -maxdepth 1 | wc -l | tr -d ' '; }

for bad in "" "--interface" "--interface en7;x" "--interface en7 --minutes 0" "--interface en7 --minutes x" \
    "--interface en7 --capture 601" "--interface en7 --capture 1 --group host" \
    "--interface en7 --capture 1 --group 192.168.1.2" "--interface en7 --capture 1 --group 239.69.1.256" \
    "--interface en7 --group 239.69.1.2" "--interface en7 --port 65536" "--interface en7 --upload"; do
    # shellcheck disable=SC2086  # split into arguments
    run $bad
    check "'$bad' is a usage error" '[ $status -eq 2 ]'
done
run --interface en9
check "an unknown interface is refused" '[ $status -eq 1 ] && grep -q "en9 not found" "$WORK/err"'
FAKE_UID=0 run --interface en7
check "running it with sudo is refused" '[ $status -eq 1 ] && grep -q "without sudo" "$WORK/err"'
check "a refused run makes no folder" '[ "$(folders)" = 0 ]'

run --interface en7
first=$folder
check "a report is made" '[ $status -eq 0 ] && grep -q "ctl version" "$first/report.txt"'
check "a failed doctor check stays in the report" 'grep -q "ctl doctor" "$first/report.txt" && grep -q "(exit code 1)" "$first/report.txt"'
check "the report shows Energy Efficient Ethernet" 'grep -q energy-efficient "$first/report.txt"'
check "the report leaves out the hardware address" '! grep -q 02:00 "$first/report.txt"'
check "the driver log is saved" 'grep -q "driver line" "$first/driver.log" && grep -q "last 60m --info" "$CALLS"'
check "without --capture there is no sudo, tcpdump or browse" '! grep -Eq "sudo|tcpdump|browse" "$CALLS"'
check "only the user can read the folder" '[ "$(ls -ld "$first" | cut -c1-10)" = drwx------ ]'

before=$(cat "$first/"*)
run --interface en7 --minutes 5 --capture 1 --group 239.69.1.2 --port 5006
check "a second run makes its own folder" '[ $status -eq 0 ] && [ "$folder" != "$first" ] && [ "$(folders)" = 2 ]'
check "and leaves the first as it was" '[ "$(cat "$first/"*)" = "$before" ]'
check "both captures are kept" 'grep -q packets "$folder/ptp-sap.pcap" && grep -q packets "$folder/rtp-headers.pcap"'
check "PTP and SAP are captured whole" 'grep -q "tcpdump -i en7 -n -s 0 -w - udp port 319 or udp port 320 or udp port 9875" "$CALLS"'
check "a stream is captured without its audio" 'grep -q "tcpdump -i en7 -n -s 54 -w - udp and dst host 239.69.1.2 and dst port 5006" "$CALLS"'
check "browse listens during the capture" 'grep -q "browse --interface en7 --seconds 1" "$CALLS" && [ -s "$folder/browse.txt" ]'
check "--minutes sets how much log is read" 'grep -q "last 5m" "$CALLS"'

SUDO_FAILS=1 run --interface en7 --capture 1
check "without the password the rest is still saved" '[ $status -eq 0 ] && [ -s "$folder/driver.log" ] && ! grep -q tcpdump "$CALLS"'
TCPDUMP_FAILS=1 run --interface en7 --capture 30
check "a failed capture is reported" 'grep -q "ptp-sap.pcap failed" "$WORK/err" && [ -s "$folder/driver.log" ]'
BROWSE_FAILS=1 run --interface en7 --capture 1
check "a failed browse is in the report" 'grep -q "browse failed (exit code 1)" "$folder/report.txt" && [ -s "$folder/driver.log" ]'
OLD_VERSION=1 run --interface en7 --capture 1
check "a version without browse still makes a capture" '[ $status -eq 0 ] && grep -q packets "$folder/ptp-sap.pcap" && ! grep -q "aes67ctl browse" "$CALLS"'
check "and the report says what it lacks" 'grep -q "no aes67ctl browse" "$folder/report.txt"'
CTRL_C=1 run --interface en7 --capture 30 --group 239.69.1.2
check "Ctrl-C in the first capture stops the run" '[ $status -eq 130 ] && grep -q "^Stopped" "$WORK/out" && ! grep -Eq "tcpdump.*-s 54|^log" "$CALLS"'

[ "$failures" -eq 0 ] && echo "hardware-report.sh tests passed"
exit "$((failures > 0))"
