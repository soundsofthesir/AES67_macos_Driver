#!/bin/bash
# Draws the window of AES67 Manager to PNG files, without opening the app:
#   ManagerApp/Tests/pictures.sh <folder for the pictures>
set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: $0 <folder for the pictures>" >&2
    exit 2
fi
mkdir -p "$1"
PICTURES="$(cd "$1" && pwd)"
cd "$(dirname "$0")/.."

BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT

# SwiftUI can keep the size of a window or a column: not in this user's settings
export CFFIXED_USER_HOME="$BUILD/home"
mkdir -p "$CFFIXED_USER_HOME/Library/Preferences"

VIEWS=()
for file in Views/*.swift; do
    # The commands belong to the app itself
    [ "$file" = Views/ManagerCommands.swift ] || VIEWS+=("$file")
done
swiftc -swift-version 5 -target "$(uname -m)-apple-macos13.0" -module-cache-path "$BUILD/modules" -o "$BUILD/Pictures" \
    Models/*.swift "${VIEWS[@]}" Tests/Situations.swift Tests/Pictures/main.swift
"$BUILD/Pictures" Resources "$PICTURES"
# With scroll bars that always show, as with a mouse
"$BUILD/Pictures" Resources "$PICTURES" -AppleShowScrollBars Always
