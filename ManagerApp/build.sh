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
  Models/DeviceChannels.swift
  Models/DriverMessages.swift
  Models/StreamReading.swift
  Models/StreamText.swift
  Models/DriverSession.swift
  Models/CoreAudioDriverSource.swift
  Models/DriverMonitor.swift
  Models/ClockText.swift
  Models/FaultHistory.swift
  Models/ClockHistory.swift
  Models/Stats.swift
  Models/DriverProblem.swift
  Models/DeviceUsers.swift
  Models/AppNames.swift
  Models/ManagerModel.swift
  Models/SystemChecks.swift
  Models/DriverRequests.swift
  Models/DriverChanger.swift
  Models/ReceiveChoices.swift
  Models/DriverSettings.swift
  Models/SettingsChange.swift
  Models/SetupCommand.swift
  Models/Networks.swift
  Models/DriverSetup.swift
  Models/FoundStream.swift
  Models/NetworkSearch.swift
  Models/StreamChanges.swift
  Models/DeviceControl.swift
  Models/LaunchAtLogin.swift
  Models/MacSound.swift
  Models/OldStreams.swift
  Models/SendChoices.swift
  Views/Parts.swift
  Views/Sidebar.swift
  Views/StreamPane.swift
  Views/NetworkPane.swift
  Views/OtherStreamPane.swift
  Views/ChannelsView.swift
  Views/ClockGraph.swift
  Views/StatsTables.swift
  Views/StatsView.swift
  Views/MainWindow.swift
  Views/MenuPanel.swift
  Views/SettingsView.swift
  Views/DriverSettingsRows.swift
  Views/FirstStartView.swift
  Views/SystemChecksView.swift
  Views/ManagerCommands.swift
  Views/MovePart.swift
  Views/NewStreamPane.swift
  Views/OldStreamsPane.swift
  AES67ManagerApp.swift
)

# In the macOS 27 SDK @State is a macro, and its plugin comes only with Xcode.
# Asked only after swiftc failed, so a wrong guess here can't stop a build.
compile_failed() {
  local sdk_version platform
  sdk_version="$(xcrun --show-sdk-version --sdk macosx)"
  # The Command Line Tools have no platform folder
  platform="$(xcrun --show-sdk-platform-path --sdk macosx 2>/dev/null)" || platform=""
  if [ "${sdk_version%%.*}" -ge 27 ] &&
     [ ! -e "$platform/Developer/usr/lib/swift/host/plugins/libSwiftUIMacros.dylib" ]; then
    echo "The Manager app needs Xcode with this SDK. If you have it, select it:" >&2
    echo "  sudo xcode-select -s /Applications/Xcode.app" >&2
    echo "Without Xcode, leave the app out: run cmake again with -DBUILD_MANAGER_APP=OFF" >&2
  fi
  exit 1
}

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
    -framework Charts \
    -framework ServiceManagement \
    "${SOURCES[@]}" || compile_failed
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
