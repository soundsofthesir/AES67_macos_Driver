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
                "AES67ManagerApp.swift",
                "Views/ContentView.swift",
                "Views/StreamListView.swift",
                "Views/StreamDetailView.swift",
                "Views/AddStreamView.swift",
                "Views/SettingsView.swift",
                "Views/AudioStatusView.swift",
                "Views/QuickStartView.swift",
                "Views/PTPDiagnosticView.swift",
                "Views/ChannelMappingView.swift",
                "Views/ChannelMapDiagnosticView.swift",
                "Models/Localization.swift",
                "Models/AppSettings.swift",
                "Models/StreamInfo.swift",
                "Models/SystemChecks.swift",
                "Models/ChannelRange.swift",
                "Models/StreamValidation.swift",
                "Models/SDPImport.swift",
                "Models/ConfigurationStore.swift",
                "Models/DriverMessages.swift",
                "Models/StreamReading.swift",
                "Models/DriverSession.swift",
                "Models/CoreAudioDriverSource.swift",
                "Models/DriverMonitor.swift",
                "Models/DriverManager.swift",
                "Models/SpokenText.swift",
                "Models/MenuBarManager.swift"
            ]
        )
    ]
)
