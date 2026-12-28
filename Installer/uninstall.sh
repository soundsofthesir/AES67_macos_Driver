#!/bin/bash
#
# uninstall.sh
# AES67 macOS Driver Uninstaller
# Removes the AES67 audio driver from the system
#
#   aes67driver-uninstall                          asks before it removes anything
#   aes67driver-uninstall --yes                    asks nothing, keeps the settings
#                                                  and the Manager app
#   aes67driver-uninstall --yes --remove-settings  removes the settings too
#
# Exit codes: 0 done, cancelled or nothing installed, 1 not complete or not run
# as root, 2 an option it doesn't have.

set -e

usage() {
    cat <<'TEXT'
usage: aes67driver-uninstall [--yes [--remove-settings]]

  --yes              ask nothing. The configuration, the Manager app and its
                     settings stay
  --remove-settings  with --yes: also remove the configuration, and the Manager
                     app's settings and config backups of the user who runs sudo
TEXT
}

# Before anything else, so a mistyped option changes nothing
ASSUME_YES=false
SETTINGS_ANSWER=n  # with --yes, to the questions about settings
for option in "$@"; do
    case "$option" in
        --yes) ASSUME_YES=true ;;
        --remove-settings) SETTINGS_ANSWER=y ;;
        *) echo "unknown option: $option" >&2; usage >&2; exit 2 ;;
    esac
done
if [ "$SETTINGS_ANSWER" = y ] && [ "$ASSUME_YES" = false ]; then
    echo "--remove-settings needs --yes" >&2
    exit 2
fi

echo "===================================="
echo "AES67 Driver Uninstaller"
echo "===================================="
echo ""

# Check if running as root
if [ "$EUID" -ne 0 ]; then
    echo "ERROR: This script must be run with administrator privileges"
    echo "Please run: sudo $0"
    exit 1
fi

# Paths
DRIVER_NAME="AES67Driver.driver"
INSTALL_DIR="/Library/Audio/Plug-Ins/HAL"
DRIVER_PATH="${INSTALL_DIR}/${DRIVER_NAME}"
CONFIG_DIR="/Library/Application Support/AES67Driver"
CONTROL_DIR="$CONFIG_DIR/control"  # the driver's key, no setting: it goes too when the settings stay
MANAGER_APP="/Applications/AES67Manager.app"
KEEPALIVE_PLIST="/Library/LaunchDaemons/com.aes67driver.keepalive.plist"
KEEPALIVE_LOG="/var/log/aes67driver-keepalive.log"  # from versions up to 0.1.0 alpha 5
CTL_PATH="/usr/local/bin/aes67ctl"
REPORT_PATH="/usr/local/bin/aes67driver-report"
UNINSTALLER_PATH="/usr/local/bin/aes67driver-uninstall"
INSTALL_LOG="/var/log/aes67driver_install.log"
DOC_DIR="/usr/local/share/doc/AES67Driver"  # from cmake --install
PKG_ID="com.aes67.driver"

# The Manager app keeps its settings in the home folder of the user who runs
# it. That user controls the folder and could have put a link in it, so look
# there and delete there as that user, never as root.
MANAGER_ID="com.aes67driver.manager"
as_user() { sudo -H -u "$SUDO_USER" "$@" </dev/null; }  # stdin has the answers
USER_HOME=""
if [ -n "${SUDO_USER:-}" ]; then
    # shellcheck disable=SC2016  # the user's shell expands $HOME
    USER_HOME=$(as_user sh -c 'printf %s "$HOME"') || USER_HOME=""
fi
USER_CONFIG_DIR="$USER_HOME/Library/Application Support/AES67Driver"
USER_PREFS="$USER_HOME/Library/Preferences/$MANAGER_ID.plist"

# Find what is installed. Any one piece left over from an earlier install is
# enough to run the uninstall, not only the driver (#128).
HAS_DRIVER=false; [ -d "$DRIVER_PATH" ] && HAS_DRIVER=true
HAS_CONFIG=false; [ -d "$CONFIG_DIR" ] && HAS_CONFIG=true
HAS_CONTROL=false; { [ -e "$CONTROL_DIR" ] || [ -L "$CONTROL_DIR" ]; } && HAS_CONTROL=true
HAS_MANAGER=false; [ -d "$MANAGER_APP" ] && HAS_MANAGER=true
HAS_KEEPALIVE=false; [ -f "$KEEPALIVE_PLIST" ] && HAS_KEEPALIVE=true
HAS_CTL=false; [ -f "$CTL_PATH" ] && HAS_CTL=true
HAS_REPORT=false; [ -f "$REPORT_PATH" ] && HAS_REPORT=true
HAS_UNINSTALLER=false; [ -f "$UNINSTALLER_PATH" ] && HAS_UNINSTALLER=true
HAS_DOCS=false; [ -d "$DOC_DIR" ] && HAS_DOCS=true
HAS_LOGS=false; { [ -f "$KEEPALIVE_LOG" ] || [ -f "$INSTALL_LOG" ]; } && HAS_LOGS=true
HAS_SETTINGS=false
if [ -n "$USER_HOME" ]; then
    as_user test -f "$USER_CONFIG_DIR/config.json" && HAS_SETTINGS=true
    # The backups that the Manager app wrote before #666 can be all that is left
    # (#449). find does not follow a link.
    [ -n "$(as_user find "$USER_CONFIG_DIR" -maxdepth 1 -type f \
        \( -name config.json.bak -o -name 'config.json.unreadable-*' \) 2>/dev/null)" ] && HAS_SETTINGS=true
    as_user test -f "$USER_PREFS" && HAS_SETTINGS=true
fi
HAS_RECEIPT=false; pkgutil --pkg-info "$PKG_ID" >/dev/null 2>&1 && HAS_RECEIPT=true

case "$HAS_DRIVER$HAS_CONFIG$HAS_MANAGER$HAS_KEEPALIVE$HAS_CTL$HAS_REPORT$HAS_UNINSTALLER$HAS_DOCS$HAS_LOGS$HAS_SETTINGS$HAS_RECEIPT" in
*true*) ;;
*)
    echo "AES67 Driver is not installed."
    echo ""
    echo "Nothing to uninstall."
    exit 0
    ;;
esac

# ask <question> <answer with --yes>: sets REPLY
ask() {
    if [ "$ASSUME_YES" = true ]; then
        REPLY="$2"
        echo "$1 $2 (--yes)"
        return
    fi
    read -p "$1 (y/N): " -n 1 -r
    echo
}

# listed <answer with --yes>: whether to name a piece that has its own question
ASKS=" (asks first)"
[ "$ASSUME_YES" = false ] || ASKS=""
listed() { [ "$ASSUME_YES" = false ] || [ "$1" = y ]; }

echo "This will remove:"
[ "$HAS_DRIVER" = true ] && echo "  - Audio driver: $DRIVER_PATH"
[ "$HAS_KEEPALIVE" = true ] && echo "  - Keepalive service: $KEEPALIVE_PLIST"
[ "$HAS_CTL" = true ] && echo "  - Command-line tool: $CTL_PATH"
[ "$HAS_REPORT" = true ] && echo "  - Report command: $REPORT_PATH"
[ "$HAS_UNINSTALLER" = true ] && echo "  - Uninstaller: $UNINSTALLER_PATH"
[ "$HAS_DOCS" = true ] && echo "  - Documentation: $DOC_DIR"
[ -f "$KEEPALIVE_LOG" ] && echo "  - Log: $KEEPALIVE_LOG"
[ -f "$INSTALL_LOG" ] && echo "  - Log: $INSTALL_LOG"
[ "$HAS_CONTROL" = true ] && echo "  - The driver's key: $CONTROL_DIR"
[ "$HAS_CONFIG" = true ] && listed "$SETTINGS_ANSWER" && echo "  - Configuration$ASKS: $CONFIG_DIR"
[ "$HAS_MANAGER" = true ] && listed n && echo "  - Manager App$ASKS: $MANAGER_APP"
[ "$HAS_SETTINGS" = true ] && listed "$SETTINGS_ANSWER" &&
    echo "  - Manager App settings and config backups of $SUDO_USER$ASKS"
[ "$HAS_RECEIPT" = true ] && echo "  - Installer receipt: $PKG_ID"

echo ""
ask "Continue with uninstallation?" y
if [[ ! $REPLY =~ ^[Yy]$ ]]; then
    echo "Uninstallation cancelled."
    exit 0
fi

# remove <name> <rm option> <path>...: a failure is reported and the rest of
# the uninstall still runs (#403)
FAILED=false
warn() { echo "WARNING: $1"; FAILED=true; }
remove() {
    local name="$1"
    shift
    if rm "$@"; then
        echo "✓ $name removed"
    else
        warn "Failed to remove: $name"
    fi
}

echo ""
echo "Removing AES67 Driver..."

# Remove the driver
if [ "$HAS_DRIVER" = true ]; then
    echo "Removing driver bundle..."
    remove "Driver" -rf "$DRIVER_PATH"
fi

# Stop and remove the keepalive service (#201). It can still be running when
# its plist is gone.
launchctl bootout system/com.aes67driver.keepalive 2>/dev/null || true
if [ "$HAS_KEEPALIVE" = true ]; then
    remove "Keepalive service" -f "$KEEPALIVE_PLIST"
fi

# Remove the command-line tool
if [ "$HAS_CTL" = true ]; then
    remove "aes67ctl" -f "$CTL_PATH"
fi

if [ "$HAS_REPORT" = true ]; then
    remove "aes67driver-report" -f "$REPORT_PATH"
fi

if [ "$HAS_DOCS" = true ]; then
    remove "Documentation" -rf "$DOC_DIR"
fi

if [ "$HAS_LOGS" = true ]; then
    remove "Logs" -f "$KEEPALIVE_LOG" "$INSTALL_LOG"
fi

if [ "$HAS_CONTROL" = true ]; then
    remove "The driver's key" -rf "$CONTROL_DIR"
fi

# Remove configuration (ask first)
if [ "$HAS_CONFIG" = true ]; then
    echo ""
    ask "Remove configuration files?" "$SETTINGS_ANSWER"
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        remove "Configuration" -rf "$CONFIG_DIR"
    else
        echo "Configuration files kept"
    fi
fi

# Remove Manager app (ask first)
if [ "$HAS_MANAGER" = true ]; then
    echo ""
    ask "Remove AES67 Manager application?" n
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        remove "Manager application" -rf "$MANAGER_APP"
    else
        echo "Manager application kept"
    fi
fi

# Remove the Manager app's settings (ask first). Only what the app wrote: the
# folder goes only if that leaves it empty.
if [ "$HAS_SETTINGS" = true ]; then
    echo ""
    ask "Remove the AES67 Manager settings and config backups of $SUDO_USER?" "$SETTINGS_ANSWER"
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        if as_user rm -f "$USER_CONFIG_DIR/config.json" "$USER_CONFIG_DIR/config.json.bak" \
               "$USER_CONFIG_DIR"/config.json.unreadable-* &&
           { ! as_user test -f "$USER_PREFS" || as_user defaults delete "$MANAGER_ID"; }; then
            echo "Manager settings removed"
        else
            warn "Failed to remove all Manager settings"
        fi
        as_user rmdir "$USER_CONFIG_DIR" 2>/dev/null || true
    else
        echo "Manager settings kept"
    fi
fi

# Forget the installer receipt so macOS no longer lists the package as installed.
if [ "$HAS_RECEIPT" = true ]; then
    if pkgutil --forget "$PKG_ID" >/dev/null 2>&1; then
        echo "Installer receipt removed"
    else
        warn "Failed to remove: Installer receipt"
    fi
fi

# Restart Core Audio
echo ""
echo "Restarting Core Audio..."
killall coreaudiod 2>/dev/null || true
sleep 2

# The installed uninstaller goes last, and only when everything else worked, so
# that an uninstall that stopped or failed can be run again (#403). bash keeps
# this file open while it runs, so it can remove itself.
if [ "$HAS_UNINSTALLER" = true ] && [ "$FAILED" = false ]; then
    remove "Uninstaller" -f "$UNINSTALLER_PATH"
fi

if [ "$FAILED" = true ]; then
    echo ""
    echo "Uninstallation is not complete. See the warnings above, then run it again."
    exit 1
fi

echo ""
echo "===================================="
echo "Uninstallation Complete"
echo "===================================="
echo ""
echo "The AES67 Driver has been removed from your system."
echo "Core Audio has been restarted."
echo ""
echo "You may need to restart your audio applications."
echo ""

exit 0
