#!/bin/bash
#
# Tests Tools/hardware-report.sh with stand-ins for every command that looks
# at this Mac or its network, so nothing is captured and sudo is never run.
# The script names tcpdump and log by their full paths, so a copy without the
# paths is what runs. The copy also reads the driver's files from here, and
# gives slow commands less time.
# Needs a Mac: the script and this test use options that only its date has.
# shellcheck disable=SC2034  # check evaluates the variables it is given in quotes
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
failures=0
check() { if eval "$2"; then :; else echo "  FAIL: $1"; failures=$((failures + 1)); fi; }

mkdir -p "$WORK/bin" "$WORK/home/Desktop"
SCRIPT="$WORK/hardware-report.sh"
sed -e 's#/usr/sbin/tcpdump#tcpdump#' -e 's#/usr/bin/log#log#' \
    -e "s#/Library/Application Support/AES67Driver#$WORK/driver#" \
    -e "s#/var/log/aes67driver-keepalive.log#$WORK/keepalive.log#" \
    -e "s#\"/Library/Logs/DiagnosticReports#\"$WORK/crashes#" \
    -e "s#/Applications/AES67Manager.app#$WORK/AES67Manager.app#" \
    -e 's#^\([a-z]*_seconds\)=.*#\1=3#' "$ROOT/Tools/hardware-report.sh" >"$SCRIPT"
if grep -Eq '/(usr/)?s?bin/(tcpdump|log)' "$SCRIPT"; then echo "  FAIL: a real tcpdump or log is left in the copy"; exit 1; fi
fake() { printf '#!/bin/bash\n%s\n' "$2" >"$WORK/bin/$1"; chmod +x "$WORK/bin/$1"; }
export CALLS="$WORK/calls"
mkdir -p "$WORK/driver" "$WORK/crashes/Retired"
cat >"$WORK/driver/streams.json" <<'JSON'
{
  "version": "1.0",
  "streams": [
    {
      "description": "Private \"note\", with } and ] in it",
      "networkInterface": "en7",
      "sdp": {
        "sessionName": "Stage Box 1-8",
        "sessionInfo": "Private info",
        "sessionID": 18446744073709551615,
        "origin\u0055sername" : "Private Person",
        "originAddress": "10.0.0.5",
        "connectionAddress": "239.69.1.1",
        "payloadType": 98,
        "customAttributes": {"tool": "Private {tool}", "keywds": ["Private", {"a": 1}]},
        "direction": "recvonly"
      }
    },
    {"description": "", "sdp": {"originUsername": "-", "customAttributes": {}, "sessionName": "Private is fine as a name"}}
  ]
}
JSON
echo '{"domain": 0}' >"$WORK/driver/ptp.json"
seq -f "keepalive line %g." 1 60 >"$WORK/keepalive.log"
echo "private contents" | tee "$WORK/crashes/coreaudiod-2026-12-20-101112.ips" \
    "$WORK/crashes/com.apple.audio.Core-Audio-Driver-Service_2026-12-21-101112_Toms-Mac.home.example.cpu_resource.diag" \
    "$WORK/crashes/coreaudiod_2026-12-19-101112_Toms-Mac.home.diag" \
    "$WORK/crashes/com.apple.audio.DriverHelper-2026-12-18-101112.ips" \
    "$WORK/crashes/Safari-2026-12-22-101112.ips" >/dev/null
echo "private contents /Library/Audio/Plug-Ins/HAL/AES67Driver.driver" |
    tee "$WORK/crashes/Core Audio Driver (AES67Driver.driver)-2026-12-22-101112.ips" \
        "$WORK/crashes/Retired/com.apple.audio.Core-Audio-Driver-Service.helper_2026-12-17-101112_Toms-Mac.home.ips" >/dev/null
user_reports="$WORK/home/Library/Logs/DiagnosticReports"
mkdir -p "$user_reports/Retired" "$WORK/AES67Manager.app/Contents"
echo "private contents" | tee "$user_reports/AES67Manager-2026-12-16-101112.ips" \
    "$user_reports/Retired/AES67Manager_2026-12-15-101112_Toms-Mac.home.ips" "$user_reports/Mail-2026-12-16-101112.ips" \
    "$WORK/crashes/AES67Manager_2026-12-14-101112_Toms-Mac.home.cpu_resource.diag" >/dev/null
plutil -create xml1 "$WORK/AES67Manager.app/Contents/Info.plist"
plutil -insert CFBundleShortVersionString -string 0.1.0 "$WORK/AES67Manager.app/Contents/Info.plist"
plutil -insert CFBundleVersion -string 25 "$WORK/AES67Manager.app/Contents/Info.plist"
hour=3600
STARTED=$(($(date +%s) - 3 * hour))
export STARTED
# shellcheck disable=SC2016  # expanded by the stand-ins
{
    fake aes67ctl 'echo "aes67ctl $*" >>"$CALLS"; echo "ctl $1"
case "$1" in
    help) [ -n "${OLD_VERSION:-}" ] || printf "  aes67ctl browse  --interface IF\\n  aes67ctl sdp     NAME\\n" ;;
    doctor) exit 1 ;;
    list) echo "send     239.69.1.2:5004  2 ch  outputs 1-2  en7  Mac out"
        echo "receive  239.69.1.1:5004  2 ch  inputs 1-2  en7  send me"
        echo "send     239.69.1.3:5004  2 ch  outputs 3-4  en7  Mac out 2" ;;
    sdp) printf "o=Private Person 7 1 IN IP4 10.0.0.9\\r\\ns=Mac out\\r\\ni=Private info\\r\\n"
        printf "a=ts-refclk:localmac=02-00-00-00-00-01\\r\\na=recvonly\\r\\na=tool:Private tool\\r\\na=private\\r\\n"
        [ -z "${SLOW:-}" ] || sleep 60
        exit 3 ;;
    status) [ -z "${STUBBORN:-}" ] || { trap "" TERM; sleep 60; }
        [ -z "${SLOW:-}" ] || sleep 60 ;;
    browse) echo "    its description can'"'"'t be read: its line o=Private Person 1"; echo "    its description can'"'"'t be read: its line c=IN IP4"
        exit "${BROWSE_FAILS:-0}" ;;
esac'
    fake sudo 'echo "sudo $1" >>"$CALLS"; [ "$1" = -v ] && exit "${SUDO_FAILS:-0}"; exec "$@"'
    fake tcpdump 'echo "tcpdump $*" >>"$CALLS"; [ -z "${TCPDUMP_FAILS:-}" ] || exit 1
[ -z "${CTRL_C:-}" ] || kill -INT "$PPID"
trap "echo packets; exit 0" TERM; while :; do sleep 0.1; done'
    fake log 'echo "log $*" >>"$CALLS"; echo "driver line"; [ -z "${SLOW:-}" ] || sleep 60; exit "${LOG_FAILS:-0}"'
    fake pgrep '[ "$1" = -x ] || exec /usr/bin/pgrep "$@"; [ -z "${NO_CORE_AUDIO:-}" ] && echo 612'
    fake ps '[ "$*" = "-o lstart= -p 612" ] && date -r "$STARTED" "+%a %b %e %T %Y    "'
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
# ago OPTION: how many seconds before now the log is read from, in the call with OPTION
ago() {
    local from
    from=$(sed -n "/^log .*$1/s/.*--start \([-0-9]* [:0-9]*\) .*/\1/p" "$CALLS")
    [ -n "$from" ] && echo $(($(date +%s) - $(date -j -f '%Y-%m-%d %H:%M:%S' "$from" +%s)))
}
# about SECONDS EXPECTED: it can be more by the time the test took
about() { [ -n "$1" ] && [ "$1" -ge "$2" ] && [ "$1" -lt $(($2 + 120)) ]; }
# no_job_line: bash didn't write into the report that a signal ended a command
no_job_line() { [ -s "$folder/driver.log" ] && ! grep -Eq "hardware-report\.sh|Terminated|Killed" "$folder/report.txt" "$folder/driver.log"; }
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
check "the report leaves out the hardware address" '! grep -q 02:00:00:00 "$first/report.txt"'
check "the driver log is saved" 'grep -q "driver line" "$first/driver.log" && about "$(ago --info)" $hour'
check "with the driver's notices since Core Audio started" 'about "$(ago --end)" $((3 * hour)) && ! grep -q -- "--end.*--info" "$CALLS"'
check "the report says when Core Audio started" 'grep -q "^Core Audio started $(date -r "$STARTED" "+%Y-%m-%d %H:%M:%S")$" "$first/report.txt"'
check "the report says what the log covers" 'grep -Eq "^driver.log has only the driver.s notices from [-0-9]+ [:0-9]+ to [-0-9]+ [:0-9]+$" "$first/report.txt" && grep -Eq "^driver.log has all lines that macOS kept from [-0-9]+ [:0-9]+ to [-0-9]+ [:0-9]+$" "$first/report.txt"'
check "both settings files are in the report" 'grep -q "payloadType.*98" "$first/report.txt" && grep -q "domain" "$first/report.txt"'
left_out() { grep -Eq "^ *\"$1\" ?: \"\(left out\)\",?$" "$first/report.txt"; }
check "the user name, descriptions and attributes in streams.json are left out" 'left_out description && left_out sessionInfo && left_out customAttributes && left_out "origin.u0055sername"'
check "they are nowhere in the report" '! grep -i private "$first/report.txt" | grep -qv "Private is fine as a name"'
check "the names, addresses and numbers stay as they are" 'grep -q "\"sessionName\": \"Stage Box 1-8\"" "$first/report.txt" && grep -q "\"connectionAddress\": \"239.69.1.1\"" "$first/report.txt" && grep -q "\"originAddress\": \"10.0.0.5\"" "$first/report.txt" && grep -q "\"sessionID\": 18446744073709551615," "$first/report.txt" && grep -q "\"originUsername\": \"-\"" "$first/report.txt"'
check "the file itself is not changed" 'grep -q "Private Person" "$WORK/driver/streams.json"'
check "a description (SDP) leaves out the same, and keeps the name and address" 'grep -q "^o=(left out) 7 1 IN IP4 10.0.0.9$" "$first/report.txt" && grep -q "^i=(left out)$" "$first/report.txt" && [ "$(grep -c "^a=(left out)$" "$first/report.txt")" = 4 ] && grep -q "^s=Mac out$" "$first/report.txt"'
check "each send stream is described, and no receive stream" '[ "$(grep -c "^aes67ctl sdp" "$CALLS")" = 2 ] && grep -q "^aes67ctl sdp 239.69.1.2:5004$" "$CALLS" && grep -q "^aes67ctl sdp 239.69.1.3:5004$" "$CALLS"'
check "with the reason if there is no description" 'grep -q "^a=recvonly$" "$first/report.txt" && grep -q "(exit code 3)" "$first/report.txt"'
check "a description leaves out the hardware address" 'grep -q "localmac=(left out)" "$first/report.txt" && ! grep -q 02-00-00 "$first/report.txt"'
check "the last 50 lines of the keepalive log are in the report" 'grep -q "keepalive line 11\." "$first/report.txt" && grep -q "keepalive line 60\." "$first/report.txt" && ! grep -q "keepalive line 10\." "$first/report.txt"'
check "crash reports of Core Audio are named" 'grep -q "^coreaudiod-2026-12-20-101112.ips  " "$first/report.txt" && grep -q "Core-Audio-Driver-Service_2026-12-21-101112.cpu_resource.diag  " "$first/report.txt" && grep -q "^coreaudiod_2026-12-19-101112.diag  " "$first/report.txt"'
check "also those of the other helper, and in Retired" 'grep -q "^com.apple.audio.DriverHelper-2026-12-18-101112.ips  " "$first/report.txt" && grep -q "^Retired/com.apple.audio.Core-Audio-Driver-Service.helper_2026-12-17-101112.ips  " "$first/report.txt"'
check "each says whether it mentions the driver" '[ "$(grep -c "  mentions AES67Driver: yes$" "$first/report.txt")" = 2 ] && [ "$(grep -c "  mentions AES67Driver: no$" "$first/report.txt")" = 4 ] && grep -q "^Core Audio Driver (AES67Driver.driver)-2026-12-22-101112.ips  mentions AES67Driver: yes$" "$first/report.txt" && grep -q "^Retired/.*: yes$" "$first/report.txt"'
check "without their contents, the Mac's name or other apps" '! grep -Eq "private contents|Toms-Mac|home|Safari|Mail" "$first/report.txt"'
check "the app's version is in the report" 'grep -A1 "^== AES67 Manager" "$first/report.txt" | grep -q "^0.1.0 build 25$"'
check "the app's crash reports are named, from both folders" '[ "$(grep -c "^AES67Manager" "$first/report.txt")" = 3 ] && grep -q "^AES67Manager-2026-12-16-101112.ips$" "$first/report.txt" && grep -q "^AES67Manager_2026-12-15-101112.ips$" "$first/report.txt" && grep -q "^AES67Manager_2026-12-14-101112.cpu_resource.diag$" "$first/report.txt"'
check "the last lines name the hardware addresses" 'grep -q "hardware addresses" "$WORK/out"'
check "they say which files leave out the private parts" 'grep -q "report.txt and browse.txt leave out the user names" "$WORK/out"'
check "without a capture they don't mention one" '! grep -q pcap "$WORK/out"'
check "a short report can be pasted" '! grep -q "too long" "$WORK/out"'
check "without --capture there is no sudo, tcpdump or browse" '! grep -Eq "sudo|tcpdump|browse" "$CALLS"'
check "only the user can read the folder" '[ "$(ls -ld "$first" | cut -c1-10)" = drwx------ ]'

before=$(cat "$first/"*)
run --interface en7 --minutes 5 --capture 1 --group 239.69.1.2 --port 5006
check "a second run makes its own folder" '[ $status -eq 0 ] && [ "$folder" != "$first" ] && [ "$(folders)" = 2 ]'
check "and leaves the first as it was" '[ "$(cat "$first/"*)" = "$before" ]'
check "the last lines say not to post ptp-sap.pcap, and why" 'grep -q "^Don.t post ptp-sap.pcap. It holds the full description" "$WORK/out"'
check "both captures are kept" 'grep -q packets "$folder/ptp-sap.pcap" && grep -q packets "$folder/rtp-headers.pcap"'
check "PTP and SAP are captured whole" 'grep -q "tcpdump -i en7 -n -s 0 -w - udp port 319 or udp port 320 or udp port 9875" "$CALLS"'
check "a stream is captured without its audio" 'grep -q "tcpdump -i en7 -n -s 54 -w - udp and dst host 239.69.1.2 and dst port 5006" "$CALLS"'
check "browse listens during the capture" 'grep -q "browse --interface en7 --seconds 1" "$CALLS" && [ -s "$folder/browse.txt" ]'
check "browse.txt has no user name from a line that can't be read" 'grep -q "its line o=(left out)$" "$folder/browse.txt" && grep -q "its line c=IN IP4$" "$folder/browse.txt" && ! grep -q Private "$folder/browse.txt"'
check "--minutes sets how much log is read" 'about "$(ago --info)" 300'

mv "$WORK/crashes" "$WORK/crashes.kept"
mkdir "$WORK/crashes"
run --interface en7
check "no crash reports and no Retired folder is \"none\"" 'grep -A1 "^== Crash reports" "$folder/report.txt" | grep -q "^none$"'
echo "AES67Driver" >"$WORK/crashes/coreaudiod-2026-12-20-101112.ips"
chmod 000 "$WORK/crashes/coreaudiod-2026-12-20-101112.ips"
run --interface en7
check "a crash report that can't be read is not a no" 'grep -q "^coreaudiod-.*  mentions AES67Driver: can.t be read$" "$folder/report.txt"'
rm -rf "$WORK/crashes"
mv "$WORK/crashes.kept" "$WORK/crashes"

STARTED=$(($(date +%s) - 72 * hour)) run --interface en7
check "the log is searched for at most 24 hours" 'about "$(ago --end)" $((24 * hour))'
STARTED=$(($(date +%s) - 600)) run --interface en7
check "after a recent start one search is enough" '[ "$(grep -c "^log" "$CALLS")" = 1 ] && about "$(ago --info)" $hour'
NO_CORE_AUDIO=1 run --interface en7
check "without Core Audio the notices of 24 hours are read" 'grep -q "^Core Audio isn.t running" "$folder/report.txt" && about "$(ago --end)" $((24 * hour))'
LOG_FAILS=1 run --interface en7
check "a log that can't be read is reported" '[ $status -eq 0 ] && grep -q "could not be read" "$WORK/err" && grep -q "^driver.log lacks all lines" "$folder/report.txt" && ! grep -q "^driver.log has" "$folder/report.txt"'
SECONDS=0
SLOW=1 run --interface en7
check "slow commands are stopped, and the rest is still saved" '[ $status -eq 0 ] && [ $SECONDS -lt 45 ] && grep -q "keepalive line 60" "$folder/report.txt" && [ -s "$folder/driver.log" ]'
check "the report says so for status and sdp" '[ "$(grep -c "^stopped, because it took too long" "$folder/report.txt")" = 2 ] && grep -q "^left out, because" "$folder/report.txt"'
check "and for both searches of the log" '[ "$(grep -c "^driver.log can lack .* stopped after 3 s$" "$folder/report.txt")" = 2 ] && ! grep -q "could not be read" "$WORK/err"'
check "without \"only\" where lines are missing" '! grep -q "^driver.log can lack only" "$folder/report.txt" && grep -q "^driver.log can lack the driver.s notices" "$folder/report.txt"'
check "a smaller --minutes is suggested when the last search was stopped" 'grep -q "smaller --minutes than 60" "$WORK/err"'
check "bash doesn't report the stopped commands, with the script's path" no_job_line
SECONDS=0
STUBBORN=1 run --interface en7
check "a command that ignores the first signal is killed" '[ $status -eq 0 ] && [ $SECONDS -lt 45 ] && [ "$(grep -c "^stopped, because it took too long" "$folder/report.txt")" = 1 ] && [ -s "$folder/driver.log" ]'
check "bash doesn't report the killed command either" no_job_line
check "without a stopped search no smaller --minutes is suggested" '! grep -q "smaller --minutes" "$WORK/err"'
cp "$WORK/driver/streams.json" "$WORK/short.json"
{ echo '{"long": ['; seq -f "%g," 1 12000; echo '0]}'; } >"$WORK/driver/streams.json"
run --interface en7
check "a report too long to paste is to be attached" 'grep -q "^report.txt is too long" "$WORK/out"'
for damaged in '{"description": "Private", }' '{"description": "Private"' '"Private" {}' "$(printf '{"description": "Private \377"}')"; do
    printf '%s\n' "$damaged" >"$WORK/driver/streams.json"
    run --interface en7
    check "a damaged file is left out, and the report says why: $damaged" '[ $status -eq 0 ] && ! grep -q Private "$folder/report.txt" && grep -A1 "^== streams.json" "$folder/report.txt" | grep -q "^Left out, because it can.t be read as JSON" && grep -q "domain" "$folder/report.txt"'
done
: >"$WORK/driver/streams.json"
run --interface en7
check "an empty file is called empty" 'grep -A1 "^== streams.json" "$folder/report.txt" | grep -q "^The file is empty"'
mv "$WORK/short.json" "$WORK/driver/streams.json"
chmod 000 "$WORK/driver/streams.json"
run --interface en7
check "a file this account can't read is said to be left out" 'grep -A1 "^== streams.json" "$folder/report.txt" | grep -q "^Left out, because this account"'
chmod 644 "$WORK/driver/streams.json"
mv "$WORK/driver" "$WORK/crashes" "$WORK/keepalive.log" "$WORK/AES67Manager.app" "$WORK/home"
mv "$WORK/home/Library" "$WORK/home/Library.kept"
run --interface en7
check "a Mac without the app says so" '[ "$(grep -A1 "AES67 Manager" "$folder/report.txt" | grep -Ec "^(not in .*|none)$")" = 2 ]'
check "missing files don't stop the rest" '[ $status -eq 0 ] && grep -q "crashes can.t be read" "$folder/report.txt" && ! grep -qi keepalive "$folder/report.txt" && [ -s "$folder/driver.log" ]'
mv "$WORK/home/driver" "$WORK/home/crashes" "$WORK/home/keepalive.log" "$WORK/home/AES67Manager.app" "$WORK"
mv "$WORK/home/Library.kept" "$WORK/home/Library"

SUDO_FAILS=1 run --interface en7 --capture 1
check "without the password the rest is still saved" '[ $status -eq 0 ] && [ -s "$folder/driver.log" ] && ! grep -q tcpdump "$CALLS"'
TCPDUMP_FAILS=1 run --interface en7 --capture 30
check "a failed capture is reported" 'grep -q "ptp-sap.pcap failed" "$WORK/err" && [ -s "$folder/driver.log" ]'
BROWSE_FAILS=1 run --interface en7 --capture 1
check "a failed browse is in the report" 'grep -q "browse failed (exit code 1)" "$folder/report.txt" && [ -s "$folder/driver.log" ]'
OLD_VERSION=1 run --interface en7 --capture 1
check "a version without browse still makes a capture" '[ $status -eq 0 ] && grep -q packets "$folder/ptp-sap.pcap" && ! grep -Eq "aes67ctl (browse|sdp)" "$CALLS"'
check "and the report says what it lacks" 'grep -q "no aes67ctl browse" "$folder/report.txt"'
CTRL_C=1 run --interface en7 --capture 30 --group 239.69.1.2
check "Ctrl-C in the first capture stops the run" '[ $status -eq 130 ] && grep -q "^Stopped" "$WORK/out" && grep -q "^Don.t post ptp-sap.pcap" "$WORK/out" && ! grep -Eq "tcpdump.*-s 54|^log" "$CALLS"'

[ "$failures" -eq 0 ] && echo "hardware-report.sh tests passed"
exit "$((failures > 0))"
