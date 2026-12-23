//
// SettingsView.swift
// AES67 Manager
// Application settings and preferences
//

import SwiftUI

struct SettingsView: View {
    @EnvironmentObject var driverManager: DriverManager

    var body: some View {
        TabView {
            GeneralSettings()
                .environmentObject(driverManager)
                .tabItem {
                    Label("General", systemImage: "gear")
                }

            AudioSettings()
                .environmentObject(driverManager)
                .tabItem {
                    Label("Audio", systemImage: "speaker.wave.2")
                }

            NetworkSettings()
                .tabItem {
                    Label("Network", systemImage: "network")
                }

            DriverSettings()
                .environmentObject(driverManager)
                .tabItem {
                    Label("Driver", systemImage: "waveform")
                }

            AboutSettings()
                .tabItem {
                    Label("About", systemImage: "info.circle")
                }
        }
        .frame(width: 550, height: 450)
    }
}

struct GeneralSettings: View {
    @EnvironmentObject var driverManager: DriverManager
    @AppStorage("autoRefresh") private var autoRefresh = true
    @AppStorage("refreshInterval") private var refreshInterval = 1.0
    @AppStorage("showDetailedStats") private var showDetailedStats = true
    @AppStorage("showChannelViz") private var showChannelViz = true

    var body: some View {
        Form {
            Section("Status Updates") {
                Toggle("Auto-refresh stream status", isOn: $autoRefresh)
                    .onChange(of: autoRefresh) { _ in
                        driverManager.startAutoRefresh()
                    }

                if autoRefresh {
                    HStack {
                        Text("Refresh interval")
                        Spacer()
                        Slider(value: $refreshInterval, in: 0.5...5.0, step: 0.5)
                            .frame(width: 200)
                            .accessibilityLabel("Refresh interval")
                            .accessibilityValue(spokenSeconds(refreshInterval))
                            .onChange(of: refreshInterval) { newValue in
                                driverManager.updateRefreshInterval(newValue)
                            }
                        Text(localized("%.1fs", refreshInterval))
                            .frame(width: 40)
                            .accessibilityHidden(true)  // the slider has this value
                    }
                }
            }

            Section("Appearance") {
                Toggle("Show detailed statistics", isOn: $showDetailedStats)
                Toggle("Show channel visualization", isOn: $showChannelViz)
            }
        }
        .formStyle(.grouped)
        .padding()
    }
}

// MARK: - Audio Settings

struct AudioSettings: View {
    @EnvironmentObject var driverManager: DriverManager
    /// The rate picked by the user, until the device has taken or refused it
    @State private var requestedRate: Double?

    var body: some View {
        Form {
            Section("Device Sample Rate") {
                Picker("Sample Rate", selection: Binding(
                    get: { requestedRate ?? driverManager.currentDeviceSampleRate },
                    set: { requestedRate = $0 }
                )) {
                    ForEach(DriverManager.supportedSampleRates, id: \.self) { rate in
                        Text(DriverManager.formatSampleRate(rate)).tag(rate)
                    }
                }
                .pickerStyle(.menu)
                .onChange(of: requestedRate) { rate in
                    guard let rate else { return }
                    // After this update has drawn the picked rate, so that
                    // going back to the device's rate is a change to draw
                    DispatchQueue.main.async {
                        driverManager.changeDeviceSampleRate(to: rate)
                        requestedRate = nil
                    }
                }

                HStack {
                    Text("Current device rate")
                    Spacer()
                    Text(DriverManager.formatSampleRate(driverManager.currentDeviceSampleRate))
                        .foregroundColor(.secondary)
                }
            }

            Section("Buffer") {
                HStack {
                    Text("Buffer size")
                    Spacer()
                    Text("Managed by driver")
                        .foregroundColor(.secondary)
                }
            }

            Section("Format Info") {
                HStack {
                    Text("Supported encodings")
                    Spacer()
                    Text(verbatim: "L16, L24")
                        .foregroundColor(.secondary)
                }

                HStack {
                    Text("Max channels")
                    Spacer()
                    Text("\(deviceChannelLimit)")
                        .foregroundColor(.secondary)
                }

                HStack {
                    Text("Inputs in use")
                    Spacer()
                    Text("\(driverManager.usedInputCount)")
                        .foregroundColor(.secondary)
                }

                HStack {
                    Text("Outputs in use")
                    Spacer()
                    Text("\(driverManager.usedOutputCount)")
                        .foregroundColor(.secondary)
                }
            }
        }
        .formStyle(.grouped)
        .padding()
    }
}

// MARK: - Network Settings

struct NetworkSettings: View {
    @AppStorage("defaultMulticastTTL") private var defaultMulticastTTL = 32
    @AppStorage("defaultPort") private var defaultPort = 5004

    var body: some View {
        Form {
            Section("Multicast Defaults") {
                HStack {
                    Text("Default TTL")
                    Spacer()
                    Stepper("\(defaultMulticastTTL)", value: $defaultMulticastTTL, in: 1...255)
                        .accessibilityLabel("Default TTL")
                        .accessibilityValue("\(defaultMulticastTTL)")
                        .frame(width: 120)
                }

                HStack {
                    Text("Default port")
                    Spacer()
                    TextField("", value: portInRange, format: .number.grouping(.never))
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 80)
                        .accessibilityLabel("Default port")
                }
            }
        }
        .formStyle(.grouped)
        .padding()
    }

    /// Keeps a typed port in the range that the Add Stream window accepts
    private var portInRange: Binding<Int> {
        Binding(
            get: { defaultPort },
            set: { defaultPort = min(max($0, AppSettings.portRange.lowerBound), AppSettings.portRange.upperBound) }
        )
    }
}

// MARK: - Driver Settings

struct DriverSettings: View {
    @EnvironmentObject var driverManager: DriverManager

    private var appVersion: String {
        Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? localized("Unknown")
    }

    private var buildNumber: String {
        Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? localized("Unknown")
    }

    var body: some View {
        Form {
            Section("Driver Status") {
                HStack {
                    Text("Status")
                    Spacer()
                    Text(driverManager.isDriverLoaded ? localized("Driver Loaded") : localized("Driver Not Loaded"))
                        .foregroundColor(.secondary)
                }

                HStack {
                    Text("Version")
                    Spacer()
                    Text(appVersion)
                        .foregroundColor(.secondary)
                }

                HStack {
                    Text("Location")
                    Spacer()
                    Text(verbatim: "/Library/Audio/Plug-Ins/HAL/")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }

            Section("Actions") {
                Button("Restart Core Audio") {
                    driverManager.restartCoreAudio()
                }
                .disabled(driverManager.isRestartingCoreAudio)

                Button("Check Driver Installation") {
                    driverManager.checkDriverInstallation()
                }
            }
        }
        .formStyle(.grouped)
        .padding()
    }
}

// MARK: - About Settings

struct AboutSettings: View {
    private var appVersion: String {
        Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? localized("Unknown")
    }

    private var buildNumber: String {
        Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? localized("Unknown")
    }

    private var copyrightYear: String {
        let formatter = DateFormatter()
        formatter.dateFormat = "yyyy"
        return formatter.string(from: Date())
    }

    var body: some View {
        VStack(spacing: 20) {
            Image(systemName: "waveform.circle.fill")
                .font(.system(size: 64))
                .foregroundColor(.blue)
                .accessibilityHidden(true)

            Text("AES67 Audio Driver")
                .font(.title)
                .fontWeight(.bold)

            Text(localized("Version %1$@ (Build #%2$@)", appVersion, buildNumber))
                .foregroundColor(.secondary)

            Divider()
                .padding(.horizontal, 60)

            VStack(alignment: .leading, spacing: 12) {
                Text("Professional AES67/RAVENNA/Dante audio driver for macOS")
                    .multilineTextAlignment(.center)

                Text("Features:")
                    .fontWeight(.semibold)

                VStack(alignment: .leading, spacing: 4) {
                    Label("128 audio channels", systemImage: "speaker.wave.3")
                    Label("L16 and L24 encoding", systemImage: "waveform")
                    Label("PTP synchronization", systemImage: "clock")
                    Label("Multiple simultaneous streams", systemImage: "network")
                }
                .font(.caption)
            }
            .padding()

            Spacer()

            Text(localized("\u{00A9} %@ AES67 Driver Project", copyrightYear))
                .font(.caption)
                .foregroundColor(.secondary)
        }
        .padding()
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    SettingsView()
        .environmentObject(DriverManager())
}
#endif
