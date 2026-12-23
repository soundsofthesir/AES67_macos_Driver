#!/bin/bash
# Build script for AES67 Manager App

set -e

cd "$(dirname "$0")"

FORCE=0
if [ "$1" = "--force" ]; then
    FORCE=1
fi

# Incremental build: skip if binary is newer than all Swift sources, the texts
# and the version. The app bundle has copies of the texts, so leave it out.
BINARY="AES67Manager.app/Contents/MacOS/AES67Manager"
if [ "$FORCE" -eq 0 ] && [ -f "$BINARY" ]; then
    CHANGED=$(find . ../VERSION.txt -name AES67Manager.app -prune -o \
        \( -name '*.swift' -o -name '*.strings' -o -name '*.stringsdict' -o -name VERSION.txt \) \
        -newer "$BINARY" -print 2>/dev/null)
    if [ -z "$CHANGED" ]; then
        echo "AES67 Manager: Up to date"
        exit 0
    fi
fi

echo "Building AES67 Manager..."

# Compile Swift files - include all Views and Models
SOURCES=(
  Models/Localization.swift
  Models/AppSettings.swift
  Models/StreamInfo.swift
  Models/SystemChecks.swift
  Models/ChannelRange.swift
  Models/StreamValidation.swift
  Models/SDPImport.swift
  Models/ConfigurationStore.swift
  Models/DriverManager.swift
  Models/SpokenText.swift
  Models/MenuBarManager.swift
  Views/ContentView.swift
  Views/StreamListView.swift
  Views/StreamDetailView.swift
  Views/AddStreamView.swift
  Views/SettingsView.swift
  Views/ChannelMappingView.swift
  Views/ChannelMapDiagnosticView.swift
  Views/QuickStartView.swift
  Views/PTPDiagnosticView.swift
  Views/AudioStatusView.swift
  AES67ManagerApp.swift
)

# Universal binary, like the driver
SDK="$(xcrun --show-sdk-path --sdk macosx)"
for ARCH in arm64 x86_64; do
  swiftc -o "AES67Manager-$ARCH" \
    -target "$ARCH-apple-macos13.0" \
    -sdk "$SDK" \
    -framework SwiftUI \
    -framework Foundation \
    -framework AppKit \
    -framework CoreAudio \
    -framework UniformTypeIdentifiers \
    "${SOURCES[@]}"
done
lipo -create -output AES67Manager AES67Manager-arm64 AES67Manager-x86_64
rm AES67Manager-arm64 AES67Manager-x86_64

# Create app bundle structure
echo "Creating app bundle..."
mkdir -p AES67Manager.app/Contents/MacOS
mkdir -p AES67Manager.app/Contents/Resources

# Move executable
mv AES67Manager AES67Manager.app/Contents/MacOS/

# Copy Info.plist
cp Resources/Info.plist AES67Manager.app/Contents/

# Copy the texts, one .lproj folder for each language. Remove the old copies
# first, so that a language taken out of Resources also leaves the app.
rm -rf AES67Manager.app/Contents/Resources/*.lproj
plutil -lint -s Resources/*.lproj/*.strings Resources/*.lproj/*.stringsdict
cp -R Resources/*.lproj AES67Manager.app/Contents/Resources/

# The version is VERSION.txt's, as in the driver: "0.1.0-build.23" is version
# 0.1.0, build 23
VERSION="$(tr -d '[:space:]' < ../VERSION.txt)"
plutil -insert CFBundleShortVersionString -string "${VERSION%-build.*}" AES67Manager.app/Contents/Info.plist
plutil -insert CFBundleVersion -string "${VERSION##*-build.}" AES67Manager.app/Contents/Info.plist

# Sign the app
echo "Signing app..."
codesign --force --deep --sign - --options runtime AES67Manager.app

echo "Build complete: AES67Manager.app"
