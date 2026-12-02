#!/bin/bash
#
# uninstall.sh
# AES67 macOS Driver Uninstaller
# Removes the AES67 audio driver from the system
#

set -e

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
MANAGER_APP="/Applications/AES67Manager.app"
KEEPALIVE_PLIST="/Library/LaunchDaemons/com.aes67driver.keepalive.plist"
KEEPALIVE_LOG="/var/log/aes67driver-keepalive.log"
CTL_PATH="/usr/local/bin/aes67ctl"
PKG_ID="com.aes67.driver"

# Find what is installed. Any one piece left over from an earlier install is
# enough to run the uninstall, not only the driver (#128).
HAS_DRIVER=false; [ -d "$DRIVER_PATH" ] && HAS_DRIVER=true
HAS_CONFIG=false; [ -d "$CONFIG_DIR" ] && HAS_CONFIG=true
HAS_MANAGER=false; [ -d "$MANAGER_APP" ] && HAS_MANAGER=true
HAS_KEEPALIVE=false; [ -f "$KEEPALIVE_PLIST" ] && HAS_KEEPALIVE=true
HAS_CTL=false; [ -f "$CTL_PATH" ] && HAS_CTL=true
HAS_RECEIPT=false; pkgutil --pkg-info "$PKG_ID" >/dev/null 2>&1 && HAS_RECEIPT=true

if [ "$HAS_DRIVER$HAS_CONFIG$HAS_MANAGER$HAS_KEEPALIVE$HAS_CTL$HAS_RECEIPT" = \
     "falsefalsefalsefalsefalsefalse" ]; then
    echo "AES67 Driver is not installed."
    echo ""
    echo "Nothing to uninstall."
    exit 0
fi

echo "This will remove:"
[ "$HAS_DRIVER" = true ] && echo "  - Audio driver: $DRIVER_PATH"
[ "$HAS_KEEPALIVE" = true ] && echo "  - Keepalive service: $KEEPALIVE_PLIST"
[ "$HAS_CTL" = true ] && echo "  - Command-line tool: $CTL_PATH"
[ "$HAS_CONFIG" = true ] && echo "  - Configuration (asks first): $CONFIG_DIR"
[ "$HAS_MANAGER" = true ] && echo "  - Manager App (asks first): $MANAGER_APP"
[ "$HAS_RECEIPT" = true ] && echo "  - Installer receipt: $PKG_ID"

echo ""
read -p "Continue with uninstallation? (y/N): " -n 1 -r
echo
if [[ ! $REPLY =~ ^[Yy]$ ]]; then
    echo "Uninstallation cancelled."
    exit 0
fi

echo ""
echo "Removing AES67 Driver..."

# Remove the driver
if [ "$HAS_DRIVER" = true ]; then
    echo "Removing driver bundle..."
    rm -rf "$DRIVER_PATH"
    echo "✓ Driver removed"
fi

# Stop and remove the keepalive service (#201)
if [ "$HAS_KEEPALIVE" = true ]; then
    launchctl bootout system/com.aes67driver.keepalive 2>/dev/null || true
    rm -f "$KEEPALIVE_PLIST" "$KEEPALIVE_LOG"
    echo "Keepalive service removed"
fi

# Remove the command-line tool
if [ "$HAS_CTL" = true ]; then
    rm -f "$CTL_PATH"
    echo "✓ aes67ctl removed"
fi

# Remove configuration (ask first)
if [ "$HAS_CONFIG" = true ]; then
    echo ""
    read -p "Remove configuration files? (y/N): " -n 1 -r
    echo
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        rm -rf "$CONFIG_DIR"
        echo "✓ Configuration removed"
    else
        echo "Configuration files kept"
    fi
fi

# Remove Manager app (ask first)
if [ "$HAS_MANAGER" = true ]; then
    echo ""
    read -p "Remove AES67 Manager application? (y/N): " -n 1 -r
    echo
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        rm -rf "$MANAGER_APP"
        echo "✓ Manager application removed"
    else
        echo "Manager application kept"
    fi
fi

# Forget the installer receipt so macOS no longer lists the package as installed.
if [ "$HAS_RECEIPT" = true ]; then
    pkgutil --forget "$PKG_ID" >/dev/null 2>&1 || true
    echo "Installer receipt removed"
fi

# Restart Core Audio
echo ""
echo "Restarting Core Audio..."
killall coreaudiod 2>/dev/null || true
sleep 2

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
