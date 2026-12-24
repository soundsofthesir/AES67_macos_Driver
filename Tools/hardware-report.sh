#!/bin/bash
#
# hardware-report.sh
# Collects what a hardware test report or a bug report needs into a new folder
# on the Desktop. The package installs it as aes67driver-report, and it can be
# run from any folder. Docs/HardwareTesting.md in the repository says when to
# run it.
#
#   aes67driver-report --interface en7
#   aes67driver-report --interface en7 --minutes 120
#   aes67driver-report --interface en7 --capture 60 --group 239.69.1.2
#
# It only reads: no setting changes and nothing is uploaded. Only --capture
# needs an administrator password, because tcpdump does. It then also runs
# aes67ctl browse, which sends mDNS queries and asks the devices it finds for
# their streams. Every run makes its own folder.
set -u

usage() {
    cat <<'TEXT'
usage: aes67driver-report --interface IF [options]

  --interface IF   the network interface the AES67 network is on, such as en7
  --minutes N      how far back to read all of the driver's log, 1 to 1440
                   (default 60). Its notices go back to the start of Core
                   Audio, but at most 24 hours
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

# has COMMAND: 0.1.0-alpha.5 and older have no browse and no sdp
has() { aes67ctl help 2>/dev/null | grep "aes67ctl $1" >/dev/null; }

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

# aes67ctl status and aes67ctl sdp search the log from the start of Core Audio,
# which can be slow. How long each may take, sdp for all streams together, and
# each of the script's own two searches:
status_seconds=120
sdp_seconds=60
log_seconds=300

# How long a command that is stopped has to end by itself
kill_seconds=3

# stop_command PID: ends the command and what it runs
stop_command() {
    local children ticks=$((kill_seconds * 5))
    children=$(pgrep -P "$1")
    kill "$1" $children 2>/dev/null
    while kill -0 "$1" $children 2>/dev/null; do
        if [ "$ticks" -le 0 ]; then
            kill -KILL "$1" $children 2>/dev/null
            return
        fi
        sleep 0.2
        ticks=$((ticks - 1))
    done
}

# limited SECONDS COMMAND...: stops the command after that time, and returns 124
# When a signal ends the command, bash says so on its own stderr, with the path
# of this script. So only the command keeps the stderr that limited was given.
limited() { run_limited "$@" 3>&2 2>/dev/null; }

# run_limited SECONDS COMMAND...: the command's stderr goes to descriptor 3
run_limited() {
    local ticks=$(($1 * 5)) pid
    shift
    "$@" 2>&3 3>&- &
    pid=$!
    # A command in the background doesn't get Ctrl-C itself
    trap 'stop_command "$pid"; exit 130' INT
    while kill -0 "$pid" 2>/dev/null; do
        if [ "$ticks" -le 0 ]; then
            stop_command "$pid"
            wait "$pid" 2>/dev/null
            trap - INT
            echo "stopped, because it took too long"
            return 124
        fi
        sleep 0.2
        ticks=$((ticks - 1))
    done
    trap - INT
    wait "$pid" 2>/dev/null
}

# without_private_fields FILE: prints a JSON file with the user names,
# descriptions and attributes of its streams left out, and all else as it is
# written. Fails, printing nothing, if the file isn't UTF-8 text or valid JSON.
without_private_fields() {
    # osascript is on every Mac. Its reason for a failure can quote the file
    osascript -l JavaScript - "$1" 2>/dev/null <<'JS'
const PRIVATE = ["originUsername", "sessionInfo", "description", "customAttributes"];
function run(argv) {
    const file = $.NSString.stringWithContentsOfFileEncodingError(argv[0], $.NSUTF8StringEncoding, null);
    if (file.isNil()) throw new Error("not UTF-8 text");
    const text = file.js.replace(/^\uFEFF/, "");
    JSON.parse(text);
    // It is valid, so these are all its parts, in order
    const parts = text.match(/"[^"\\]*(?:\\.[^"\\]*)*"|[{}\[\],:]|\s+|[^\s{}\[\],:"]+/g);
    const afterSpace = (at) => (/^\s/.test(parts[at] || "") ? at + 1 : at);
    const out = [];
    for (let at = 0; at < parts.length;) {
        const colon = afterSpace(at + 1);
        const isKey = parts[at][0] === "\"" && parts[colon] === ":";
        if (!isKey || !PRIVATE.includes(JSON.parse(parts[at]))) {
            out.push(parts[at++]);
            continue;
        }
        const start = afterSpace(colon + 1);
        let end = start;
        let depth = 0;
        do {
            if ("{[".includes(parts[end])) depth++;
            if ("}]".includes(parts[end])) depth--;
            end++;
        } while (depth > 0);
        const value = parts.slice(start, end).join("");
        const isUnset = value === "\"\"" || value === "\"-\"";
        out.push(...parts.slice(at, start), isUnset ? value : "\"(left out)\"");
        at = end;
    }
    return out.join("").trimEnd();
}
JS
}

# settings FILE: one of the driver's files, never as it is
settings() {
    [ -e "$1" ] || { echo "There is no such file."; return; }
    [ -s "$1" ] || { echo "The file is empty."; return; }
    [ -r "$1" ] || { echo "Left out, because this account can't read the file."; return 1; }
    without_private_fields "$1" && return
    echo "Left out, because it can't be read as JSON, so the private parts can't be found in it."
    return 1
}

# Leaves the user name, the description and the attributes that the driver
# doesn't use out of a stream's description (SDP). The driver reads a user name
# with a space in it from streams.json, so the o= line is taken from its end.
without_private_lines() {
    LC_ALL=C awk '
        /^i=/ { print "i=(left out)"; next }
        /^o=/ && !($1 == "o=-" && NF == 6) {
            if (NF >= 6 && $(NF - 4) ~ /^[0-9]+$/ && $(NF - 3) ~ /^[0-9]+$/)
                print "o=(left out)", $(NF - 4), $(NF - 3), $(NF - 2), $(NF - 1), $NF
            else
                print "o=(left out)"
            next
        }
        /^a=/ && !/^a=(rtpmap|ptime|framecount|source-filter|ts-refclk|mediaclk):/ &&
            !/^a=(sendonly|recvonly|sendrecv|inactive)$/ { print "a=(left out)"; next }
        { print }'
}

# aes67ctl browse quotes the line of a description that it can't read
without_quoted_origin() { LC_ALL=C sed -l "s/\(can't be read: its line o=\).*/\1(left out)/"; }

# The description of each send stream, without the Mac's hardware address.
descriptions() {
    local end=$((SECONDS + sdp_seconds)) address
    aes67ctl list 2>/dev/null | awk '$1 == "send" && !seen[$2]++ { print $2 }' |
        while read -r address; do
            echo "-- $address"
            if [ "$SECONDS" -ge "$end" ]; then
                echo "left out, because the ones before took too long"
                continue
            fi
            limited $((end - SECONDS)) aes67ctl sdp "$address" 2>&1 || echo "(exit code $?)"
        done | tr -d '\r' | without_private_lines | sed 's/localmac=.*/localmac=(left out)/'
}

# mentions_driver FILE: other makers' drivers run in processes with the same
# name, so the name alone doesn't show whose crash it was
mentions_driver() {
    LC_ALL=C grep -qF AES67Driver "$1" 2>/dev/null
    case $? in
        0) echo "yes" ;;
        1) echo "no" ;;
        *) echo "can't be read" ;;
    esac
}

app="/Applications/AES67Manager.app"

app_version() {
    local info="$app/Contents/Info.plist" version
    [ -d "$app" ] || { echo "not in /Applications"; return; }
    version=$(plutil -extract CFBundleShortVersionString raw "$info" 2>/dev/null) || { echo "can't be read"; return 1; }
    echo "$version build $(plutil -extract CFBundleVersion raw "$info" 2>/dev/null)"
}

# report_name FILE: some names end with the Mac's name, which can have dots in
# it and is cut off
report_name() {
    sed -E -e 's#.*/##' -e 's/([0-9]{6})_.*(\.[a-z]+_resource\.[a-z]+)$/\1\2/' \
        -e 's/([0-9]{6})_.*(\.[^.]*)$/\1\2/' <<<"$1"
}

# The names of the app's reports, but no contents, because they can be private.
# macOS keeps crashes in the user's folder, and hangs in the one for all users.
app_crash_reports() {
    local folder file found=""
    for folder in "$HOME/Library/Logs/DiagnosticReports" "/Library/Logs/DiagnosticReports"; do
        [ -d "$folder" ] || continue
        [ -r "$folder" ] || { echo "a folder with reports can't be read with this account"; found=1; continue; }
        while IFS= read -r file; do
            report_name "$file"
            found=1
        done < <(find "$folder" -maxdepth 2 -type f -iname 'AES67Manager*' 2>/dev/null)
    done
    [ -n "$found" ] || echo "none"
}

# Names, and whether each file mentions the driver, but no contents, because
# they can be private. macOS moves older files to Retired.
crash_reports() {
    local reports="/Library/Logs/DiagnosticReports" folder file name found=""
    [ -r "$reports" ] || { echo "$reports can't be read with this account"; return 1; }
    for folder in "$reports" "$reports/Retired"; do
        [ -d "$folder" ] || continue
        [ -r "$folder" ] || { echo "$folder can't be read with this account"; continue; }
        while IFS= read -r file; do
            name=$(report_name "$file")
            [ "$folder" = "$reports" ] || name="Retired/$name"
            echo "$name  mentions AES67Driver: $(mentions_driver "$file")"
            found=1
        done < <(find "$folder" -maxdepth 1 -type f \( -iname '*coreaudiod*' -o \
            -iname '*core*audio*driver*' -o -iname '*audio*driverhelper*' \))
    done
    [ -n "$found" ] || echo "none"
}

echo "Collecting. This can take a few minutes if Core Audio has run for days."
{
    echo "AES67 hardware report, $(date '+%Y-%m-%d %H:%M:%S %z')"
    section "Mac" mac
    section "Interface $interface" link
    section "aes67ctl version" aes67ctl version
    section "AES67 Manager" app_version
    has browse || echo "This version has no aes67ctl browse and writes no Stream counters lines."
    section "aes67ctl doctor" aes67ctl doctor --interface "$interface"
    section "aes67ctl list" aes67ctl list
    section "aes67ctl status" limited "$status_seconds" aes67ctl status
    if has sdp; then
        section "aes67ctl sdp" descriptions
    else
        echo "This version has no aes67ctl sdp."
    fi
    section "streams.json" settings "/Library/Application Support/AES67Driver/streams.json"
    section "ptp.json" settings "/Library/Application Support/AES67Driver/ptp.json"
    # Versions up to 0.1.0 alpha 5 write this file. Newer ones write to the
    # unified log, so driver.log has the service's messages (#648)
    keepalive_log=/var/log/aes67driver-keepalive.log
    [ ! -f "$keepalive_log" ] ||
        section "Keepalive log file of versions up to 0.1.0 alpha 5, last 50 lines" tail -n 50 "$keepalive_log"
    section "Crash reports of Core Audio, without their contents" crash_reports
    section "Crash reports of AES67 Manager, without their contents" app_crash_reports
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

# The captures are kept as recorded, so what report.txt leaves out is in them
capture_warning() {
    [ -e "$folder/ptp-sap.pcap" ] || return 0
    echo
    echo "Don't post ptp-sap.pcap. It holds the full description of each stream that was"
    echo "announced, with the user name, the description and the attributes. Don't post"
    echo "other .pcap files either."
}

stop() {
    trap - INT
    end_background
    echo
    echo "Stopped. $folder has only what was saved so far."
    capture_warning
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
        if has browse; then
            # It joins the announcement group: a switch may not send it otherwise
            aes67ctl browse --interface "$interface" --seconds "$seconds" \
                > >(without_quoted_origin >"$folder/browse.txt") 2>&1 &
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

# When Core Audio, and so the driver, started, in seconds since 1970
core_audio_start() {
    local pid started
    pid=$(pgrep -x coreaudiod | head -n 1)
    [ -n "$pid" ] || return 1
    read -r started <<<"$(LC_ALL=C ps -o lstart= -p "$pid")"
    LC_ALL=C date -j -f '%a %b %d %T %Y' "$started" +%s 2>/dev/null
}

stamp() { date -r "$1" '+%Y-%m-%d %H:%M:%S'; }

# read_log WHAT FROM TO OPTIONS...: adds the driver's lines since FROM to
# driver.log, and says so
log_failed=""
log_stopped=""
read_log() {
    local what="$1" from to
    log_stopped=""
    from=$(stamp "$2") to=$(stamp "$3")
    shift 3
    limited "$log_seconds" /usr/bin/log show --start "$from" "$@" --style compact \
        --predicate 'subsystem == "com.aes67driver"' >>"$folder/driver.log" 2>&1
    case $? in
        0) echo "driver.log has $what from $from to $to" ;;
        124)
            echo "driver.log can lack ${what#only } from $from to $to: the search was stopped after $log_seconds s"
            log_stopped=1 ;;
        *)
            echo "driver.log lacks ${what#only } from $from to $to: the log could not be read"
            log_failed=1 ;;
    esac
}

# Last, so it covers the capture too. The driver says why a stream doesn't run
# only once, often when Core Audio starts, so its notices are read from there.
# A search over weeks would be slow: it goes back 24 hours at most.
echo "Reading the driver's log. This can take up to 10 minutes."
now=$(date +%s)
recent=$((now - minutes * 60))
oldest=$((now - 24 * 60 * 60))
{
    echo
    echo "== Log"
    if start=$(core_audio_start); then
        echo "Core Audio started $(stamp "$start")"
    else
        echo "Core Audio isn't running, or its start isn't known"
        start=0
    fi
    [ "$start" -ge "$oldest" ] || start=$oldest
    if [ "$start" -lt "$recent" ]; then
        read_log "only the driver's notices" "$start" "$recent" --end "$(stamp "$recent")"
    fi
    read_log "all lines that macOS kept" "$recent" "$(date +%s)" --info
} >>"$folder/report.txt"
[ -z "$log_failed" ] || echo "The driver's log could not be read. Use an administrator account." >&2
# The search goes from old to new, so the newest lines are the ones that are lost
[ -z "$log_stopped" ] ||
    echo "driver.log can lack the newest lines. Run this again with a smaller --minutes than $minutes." >&2

echo
echo "Saved in $folder"
ls "$folder"
echo
# GitHub takes about 65,000 characters for all of an issue
if [ "$(wc -c <"$folder/report.txt")" -gt 50000 ]; then
    echo "report.txt is too long to paste into the form. Drag the file into the form's"
    echo "driver.log field, and write \"attached\" in the field for report.txt."
    echo
fi
echo "Nothing was uploaded. report.txt and browse.txt leave out the user names,"
echo "descriptions and attributes of streams. The files still hold network addresses,"
echo "device and stream names, and PTP clock names, which contain hardware addresses."
echo "Read the files before you post them."
capture_warning
