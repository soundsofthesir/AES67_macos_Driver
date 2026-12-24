// swift-tools-version: 5.9
// AES67 Manager App Package

import PackageDescription

let package = Package(
    name: "AES67Manager",
    platforms: [
        .macOS(.v13)
    ],
    products: [
        .executable(
            name: "AES67Manager",
            targets: ["AES67Manager"]
        )
    ],
    targets: [
        .executableTarget(
            name: "AES67Manager",
            path: ".",
            // build.sh puts the .lproj folders in the app bundle. A build of
            // this package has no bundle, and shows the keys, which are English.
            exclude: ["Resources"],
            sources: [
                "Models/Localization.swift",
                "Models/AppSettings.swift",
                "Models/DeviceChannels.swift",
                "Models/DriverMessages.swift",
                "Models/StreamReading.swift",
                "Models/StreamText.swift",
                "Models/DriverSession.swift",
                "Models/CoreAudioDriverSource.swift",
                "Models/DriverMonitor.swift",
                "Models/ClockText.swift",
                "Models/FaultHistory.swift",
                "Models/ClockHistory.swift",
                "Models/Stats.swift",
                "Models/DriverProblem.swift",
                "Models/DeviceUsers.swift",
                "Models/AppNames.swift",
                "Models/ManagerModel.swift",
                "Models/SystemChecks.swift",
                "Models/DriverRequests.swift",
                "Models/DriverChanger.swift",
                "Models/ReceiveChoices.swift",
                "Models/DriverSettings.swift",
                "Models/SettingsChange.swift",
                "Models/SetupCommand.swift",
                "Models/Networks.swift",
                "Models/DriverSetup.swift",
                "Models/FoundStream.swift",
                "Models/NetworkSearch.swift",
                "Models/StreamChanges.swift",
                "Models/DeviceControl.swift",
                "Models/LaunchAtLogin.swift",
                "Models/MacSound.swift",
                "Models/OldStreams.swift",
                "Models/SendChoices.swift",
                "Views/Parts.swift",
                "Views/Sidebar.swift",
                "Views/StreamPane.swift",
                "Views/NetworkPane.swift",
                "Views/OtherStreamPane.swift",
                "Views/ChannelsView.swift",
                "Views/ClockGraph.swift",
                "Views/StatsTables.swift",
                "Views/StatsView.swift",
                "Views/MainWindow.swift",
                "Views/MenuPanel.swift",
                "Views/SettingsView.swift",
                "Views/DriverSettingsRows.swift",
                "Views/FirstStartView.swift",
                "Views/SystemChecksView.swift",
                "Views/ManagerCommands.swift",
                "Views/MovePart.swift",
                "Views/NewStreamPane.swift",
                "Views/OldStreamsPane.swift",
                "AES67ManagerApp.swift"
            ]
        )
    ]
)
