#!/bin/bash
#
# hardware-report.sh
# Collects what a hardware test report needs into a new folder on the Desktop.
# Docs/HardwareTesting.md says when to run it.
#
#   hardware-report.sh --interface en7
#   hardware-report.sh --interface en7 --minutes 120
#   hardware-report.sh --interface en7 --capture 60 --group 239.69.1.2
#
# It only reads: no setting changes and nothing is uploaded. Only --capture
# needs an administrator password, because tcpdump does. It then also runs
# aes67ctl browse, which sends mDNS queries and asks the devices it finds for
# their streams. Every run makes its own folder.
set -u

usage() {
    cat <<'TEXT'
usage: hardware-report.sh --interface IF [options]

  --interface IF   the network interface the AES67 network is on, such as en7
  --minutes N      how far back to read the driver's log, 1 to 1440 (default 60)
  --capture SEC    also record network packets, 1 to 600 seconds for each file
  --group G        with --capture: also record the packet headers of the stream
                   on this address, without its audio
  --port P         the stream's port (default 5004)
TEXT
}

fail() { echo "$1" >&2; exit "${2:-1}"; }

# number OPTION VALUE MIN MAX
number() {
    case "$2" in
        '' | *[!0-9]* | 0* | ??????*) fail "$1 must be $3 to $4" 2 ;;
    esac
    if [ "$2" -lt "$3" ] || [ "$2" -gt "$4" ]; then fail "$1 must be $3 to $4" 2; fi
}

interface="" minutes=60 seconds="" group="" port=5004
while [ $# -gt 0 ]; do
    case "$1" in
        -h | --help) usage; exit 0 ;;
        --interface | --minutes | --capture | --group | --port)
            [ $# -ge 2 ] || fail "$1 needs a value" 2
            case "$1" in
                --interface) interface="$2" ;;
                --minutes) minutes="$2" ;;
                --capture) seconds="$2" ;;
                --group) group="$2" ;;
                --port) port="$2" ;;
            esac
            shift 2 ;;
        *) usage >&2; exit 2 ;;
    esac
done
case "$interface" in
    '') usage >&2; exit 2 ;;
    *[!A-Za-z0-9]*) fail "not an interface name: $interface" 2 ;;
esac
number --minutes "$minutes" 1 1440
number --port "$port" 1 65535
[ -z "$seconds" ] || number --capture "$seconds" 1 600
if [ -n "$group" ]; then
    [ -n "$seconds" ] || fail "--group needs --capture" 2
    octet='(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])'
    [[ "$group" =~ ^(22[4-9]|23[0-9])(\.$octet){3}$ ]] || fail "not an IPv4 multicast address: $group" 2
fi

[ "$(id -u)" -ne 0 ] || fail "run this without sudo; it asks for the password when it needs it"
command -v aes67ctl >/dev/null || fail "aes67ctl not found: install the driver first"
ifconfig "$interface" >/dev/null 2>&1 || fail "$interface not found; networksetup -listallhardwareports lists the names"

umask 077
folder="$(mktemp -d "$HOME/Desktop/aes67-report-$(date +%Y%m%d-%H%M%S).XXXX")" || fail "can't make a folder on the Desktop"

# 0.1.0-alpha.5 and older have no browse
has_browse() { aes67ctl help 2>/dev/null | grep "aes67ctl browse" >/dev/null; }

# section TITLE COMMAND...: the command's output under a heading
section() {
    echo
    echo "== $1"
    shift
    "$@" 2>&1 || echo "(exit code $?)"
}

mac() {
    sw_vers
    sysctl -n hw.model machdep.cpu.brand_string
}

# The adapter's name and link, without the Mac's hardware address
link() {
    networksetup -listallhardwareports | grep -B1 "^Device: $interface\$"
    ifconfig "$interface" | grep -E '^[[:space:]]*(media|status):'
}

echo "Collecting. This takes a few seconds."
{
    echo "AES67 hardware report, $(date '+%Y-%m-%d %H:%M:%S %z')"
    section "Mac" mac
    section "Interface $interface" link
    section "aes67ctl version" aes67ctl version
    has_browse || echo "This version has no aes67ctl browse and writes no Stream counters lines."
    section "aes67ctl doctor" aes67ctl doctor --interface "$interface"
    section "aes67ctl list" aes67ctl list
    section "aes67ctl status" aes67ctl status
    section "ptp.json" cat "/Library/Application Support/AES67Driver/ptp.json"
} >"$folder/report.txt"

# capture FILE SNAPLEN FILTER: packets for $seconds. Root only runs tcpdump:
# this shell opens the file, so it belongs to the user. tcpdump has no time
# limit that works on a quiet network, so it is stopped from here. With
# Ctrl-C the inner shell exits with 130: sudo may keep the key press from us.
capture() {
    # shellcheck disable=SC2016,SC2024  # expanded by the inner sh, file opened by this one
    sudo /bin/sh -c '
        left=$1 stopped=
        trap "left=0 stopped=1" INT TERM
        /usr/sbin/tcpdump -i "$2" -n -s "$3" -w - "$4" &
        pid=$!
        while [ "$left" -gt 0 ] && kill -0 "$pid" 2>/dev/null; do
            sleep 1
            left=$((left - 1))
        done
        kill "$pid" 2>/dev/null
        wait "$pid"
        status=$?
        [ -z "$stopped" ] || exit 130
        exit "$status"
    ' sh "$seconds" "$interface" "$2" "$3" >"$folder/$1"
    case $? in
        0) ;;
        130) stop ;;
        *) echo "The capture for $1 failed." >&2 ;;
    esac
}

browse="" refresh=""
end_background() { kill $browse $refresh 2>/dev/null; }

stop() {
    trap - INT
    end_background
    echo
    echo "Stopped. $folder has only what was saved so far."
    exit 130
}

if [ -n "$seconds" ]; then
    trap stop INT
    echo "Recording PTP and stream announcements for $seconds s. macOS may ask for your password."
    # Asked first, so the time browse listens is the time tcpdump records
    if sudo -v; then
        if [ -n "$group" ]; then
            # Keeps sudo from asking again before the second capture
            (while sleep 60 && kill -0 $$; do sudo -n -v; done) >/dev/null 2>&1 &
            refresh=$!
        fi
        if has_browse; then
            # It joins the announcement group: a switch may not send it otherwise
            aes67ctl browse --interface "$interface" --seconds "$seconds" >"$folder/browse.txt" 2>&1 &
            browse=$!
        else
            echo "This version has no aes67ctl browse, so stream announcements may be missing."
        fi
        capture ptp-sap.pcap 0 "udp port 319 or udp port 320 or udp port 9875"
        if [ -n "$group" ]; then
            echo "Recording the packet headers of $group:$port for $seconds s."
            # 54 bytes: Ethernet, IPv4, UDP and RTP headers, and no audio
            capture rtp-headers.pcap 54 "udp and dst host $group and dst port $port"
        fi
        if [ -n "$browse" ]; then
            wait "$browse" || printf '\naes67ctl browse failed (exit code %s), see browse.txt\n' $? >>"$folder/report.txt"
            browse=""
        fi
        end_background
    else
        echo "No capture: tcpdump needs an administrator password." >&2
    fi
    trap - INT
fi

# Last, so it covers the capture too
/usr/bin/log show --last "${minutes}m" --info --style compact \
    --predicate 'subsystem == "com.aes67driver"' >"$folder/driver.log" 2>&1 ||
    echo "The driver's log could not be read. Use an administrator account." >&2

echo
echo "Saved in $folder"
ls "$folder"
echo
echo "Nothing was uploaded. The files hold network addresses, device and"
echo "stream names. Read them before you post them, and don't post .pcap files."
