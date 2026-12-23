#!/bin/bash
#
# remove.sh
# Removes everything that install.sh installed, and restarts Core Audio once
# if it has loaded the probe. It works after an install that stopped half way,
# and can be run again if it is stopped itself. See
# Docs/Spikes/S5-Control-Channel.md.
#
#   sudo Tools/ControlProbe/remove.sh [--yes]
#
# It asks before it changes anything. --yes answers for a run without a person.
#
set -u

YES=false
for arg in "$@"; do
    case "$arg" in
        --yes) YES=true ;;
        -*)
            echo "Unknown option: $arg"
            echo "Usage: sudo $0 [--yes]"
            exit 1
            ;;
    esac
done

# install.sh has the same four lines
DRIVER="/Library/Audio/Plug-Ins/HAL/AES67ControlProbe.driver"
PROBE_DIR="/Library/Application Support/AES67ControlProbe"
SERVICE_LABEL="com.aes67driver.controlprobe.service"
SERVICE_PLIST="/Library/LaunchDaemons/$SERVICE_LABEL.plist"

if [ "$(id -u)" -ne 0 ]; then
    echo "Run this with sudo: sudo $0"
    exit 1
fi

exists() { [ -e "$1" ] || [ -L "$1" ]; }
service_loaded() { launchctl print "system/$SERVICE_LABEL" >/dev/null 2>&1; }
# macOS runs each driver in a process that has the bundle's name. The driver
# can still be loaded when its files are gone.
driver_loaded() { pgrep -f 'AES67ControlProbe\.driver' >/dev/null; }

RESTART=false
if exists "$DRIVER" || driver_loaded; then RESTART=true; fi

if [ "$RESTART" = false ] && ! exists "$PROBE_DIR" && ! exists "$SERVICE_PLIST" && ! service_loaded; then
    echo "The probe isn't installed. Nothing to remove."
    exit 0
fi

echo "This removes the control channel probe:"
exists "$DRIVER" && echo "  - $DRIVER"
exists "$SERVICE_PLIST" && echo "  - $SERVICE_PLIST"
service_loaded && echo "  - the background service $SERVICE_LABEL"
exists "$PROBE_DIR" && echo "  - $PROBE_DIR, with the test key files"
if [ "$RESTART" = true ]; then
    echo "Then it restarts Core Audio once. All sound on this Mac stops for a few"
    echo "seconds, and some apps may need to be started again."
else
    echo "Core Audio hasn't loaded the probe, so it isn't restarted."
fi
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

# Each step runs even if one before it failed. What is left is listed at the end.
# The driver goes first, so that Core Audio can't load it again. rm doesn't
# follow symbolic links.
rm -rf "$DRIVER"
if service_loaded; then launchctl bootout "system/$SERVICE_LABEL"; fi
rm -f "$SERVICE_PLIST"

RESTARTED=true
if [ "$RESTART" = true ]; then
    if exists "$DRIVER"; then
        RESTARTED=false  # it would only load the driver again
    else
        echo "Restarting Core Audio..."
        killall coreaudiod || RESTARTED=false
        WAITED=0
        sleep 2
        # The process that ran the driver can take a moment to end
        while { ! pgrep -x coreaudiod >/dev/null || driver_loaded; } && [ "$WAITED" -lt 10 ]; do
            sleep 1
            WAITED=$((WAITED + 1))
        done
        pgrep -x coreaudiod >/dev/null || RESTARTED=false
    fi
fi
# After the restart, when no driver is left that could write a key file
rm -rf "$PROBE_DIR"

LEFT=false
left() { echo "Still there: $1"; LEFT=true; }
exists "$DRIVER" && left "$DRIVER"
exists "$SERVICE_PLIST" && left "$SERVICE_PLIST"
exists "$PROBE_DIR" && left "$PROBE_DIR"
service_loaded && left "the background service $SERVICE_LABEL"
driver_loaded && left "the probe in Core Audio's memory"
if [ "$RESTARTED" = false ]; then left "a Core Audio that wasn't restarted"; fi
if [ "$LEFT" = true ]; then
    echo ""
    echo "The removal isn't complete. Run remove.sh again."
    echo "If that doesn't help, restart the Mac and run it once more."
    exit 1
fi

echo ""
echo "The probe is removed. macOS keeps a few settings for each audio device it"
echo "has seen, in its own files in /Library/Preferences/Audio. An entry for the"
echo "probe stays there and does nothing."
