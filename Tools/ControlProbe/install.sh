#!/bin/bash
#
# install.sh
# Installs the control channel probe (#27) and restarts Core Audio once.
# remove.sh takes it all away again. See Docs/Spikes/S5-Control-Channel.md.
#
#   sudo Tools/ControlProbe/install.sh [--yes] [build-dir]
#
# It asks before it changes anything. --yes answers for a run without a person.
# It installs only the paths below, and stops if any of them exists.
#
set -u

YES=false
BUILD=""
for arg in "$@"; do
    case "$arg" in
        --yes) YES=true ;;
        -*)
            echo "Unknown option: $arg"
            echo "Usage: sudo $0 [--yes] [build-dir]"
            exit 1
            ;;
        *) BUILD="$arg" ;;
    esac
done

HERE="$(cd "$(dirname "$0")" && pwd)"
BUILD="${BUILD:-$HERE/../../build-probe}"
BUILT_DRIVER="$BUILD/Tools/AES67ControlProbe.driver"
BUILT_CLIENT="$BUILD/Tools/AES67ControlProbeClient"

# remove.sh has the same four lines
DRIVER="/Library/Audio/Plug-Ins/HAL/AES67ControlProbe.driver"
PROBE_DIR="/Library/Application Support/AES67ControlProbe"
SERVICE_LABEL="com.aes67driver.controlprobe.service"
SERVICE_PLIST="/Library/LaunchDaemons/$SERVICE_LABEL.plist"

if [ "$(id -u)" -ne 0 ]; then
    echo "Run this with sudo: sudo $0"
    exit 1
fi
if [ ! -d "$BUILT_DRIVER" ] || [ ! -f "$BUILT_CLIENT" ]; then
    echo "The probe isn't built in $BUILD. Build it first; the guide says how."
    exit 1
fi
for path in "$DRIVER" "$PROBE_DIR" "$SERVICE_PLIST"; do
    if [ -e "$path" ] || [ -L "$path" ]; then
        echo "$path exists already. Run remove.sh first."
        exit 1
    fi
done

echo "This installs the control channel probe:"
echo "  - a hidden audio device that makes no sound: $DRIVER"
echo "  - a small background service: $SERVICE_PLIST"
echo "  - the service's program and two test key files: $PROBE_DIR"
echo "Then it restarts Core Audio once. All sound on this Mac stops for a few"
echo "seconds, and some apps may need to be started again."
echo ""
if [ "$YES" = true ]; then
    REPLY=y
else
    read -p "Continue? (y/N): " -n 1 -r
    echo
fi
if [[ ! $REPLY =~ ^[Yy]$ ]]; then
    echo "Nothing was changed."
    exit 0
fi

stopped() {
    echo ""
    echo "The installation stopped: $1"
    echo "Run remove.sh to take away what was installed."
    exit 1
}
trap 'stopped "interrupted"' INT TERM HUP

# mkdir without -p: it fails if someone made the directory meanwhile
mkdir -m 755 "$PROBE_DIR" || stopped "can't make $PROBE_DIR"
cp "$BUILT_CLIENT" "$PROBE_DIR/AES67ControlProbeClient" || stopped "can't copy the service's program"
chown -R root:wheel "$PROBE_DIR" || stopped "can't set the owner of $PROBE_DIR"
chmod 755 "$PROBE_DIR" "$PROBE_DIR/AES67ControlProbeClient" || stopped "can't set the mode of $PROBE_DIR"

# The two layouts of the key directory that the plan has
mkdir -m 700 "$PROBE_DIR/root-only" || stopped "can't make the key directory for root"
chown _coreaudiod:wheel "$PROBE_DIR/root-only" || stopped "can't set the owner of the key directory for root"
mkdir -m 750 "$PROBE_DIR/admins" || stopped "can't make the key directory for administrators"
chown _coreaudiod:admin "$PROBE_DIR/admins" || stopped "can't set the owner of the key directory for administrators"

# launchd starts the service when someone calls it. It needs no rights, so it
# runs as nobody.
cat > "$SERVICE_PLIST" <<PLIST || stopped "can't write $SERVICE_PLIST"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$SERVICE_LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$PROBE_DIR/AES67ControlProbeClient</string>
        <string>--service</string>
    </array>
    <key>UserName</key>
    <string>nobody</string>
    <key>MachServices</key>
    <dict>
        <key>$SERVICE_LABEL</key>
        <true/>
    </dict>
</dict>
</plist>
PLIST
chown root:wheel "$SERVICE_PLIST" || stopped "can't set the owner of $SERVICE_PLIST"
chmod 644 "$SERVICE_PLIST" || stopped "can't set the mode of $SERVICE_PLIST"
launchctl bootstrap system "$SERVICE_PLIST" || stopped "launchd didn't take the service"

# The driver goes in last, so Core Audio never loads it without the rest
cp -R "$BUILT_DRIVER" "$DRIVER" || stopped "can't copy the driver"
chown -R root:wheel "$DRIVER" || stopped "can't set the owner of the driver"
chmod -R u=rwX,go=rX "$DRIVER" || stopped "can't set the mode of the driver"

echo "Restarting Core Audio..."
# launchd starts it again (launchctl kickstart can't with SIP on)
killall coreaudiod || stopped "can't restart Core Audio"
WAITED=0
sleep 2
while ! pgrep -x coreaudiod >/dev/null && [ "$WAITED" -lt 10 ]; do
    sleep 1
    WAITED=$((WAITED + 1))
done
pgrep -x coreaudiod >/dev/null || stopped "Core Audio hasn't started again"

echo ""
echo "The probe is installed. Run the test next, then remove.sh."
