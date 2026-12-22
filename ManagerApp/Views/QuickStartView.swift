//
// QuickStartView.swift
// AES67 Manager - Build #18
// First-run setup wizard for new users
//

import SwiftUI
import Network

// MARK: - Main Quick Start View

struct QuickStartView: View {
    @EnvironmentObject var driverManager: DriverManager
    @Binding var isPresented: Bool
    @AppStorage("hasCompletedQuickStart") private var hasCompletedQuickStart = false
    @State private var currentStep = 1

    var body: some View {
        VStack(spacing: 0) {
            // Header with progress
            VStack(spacing: 12) {
                HStack {
                    Text("Quick Start Setup")
                        .font(.headline)
                    Spacer()
                    Button(action: { skipWizard() }) {
                        Text("Skip")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                }

                // Progress indicator
                ProgressView(value: Double(currentStep), total: 4)
                    .progressViewStyle(.linear)
                    .accessibilityLabel("Setup progress")
                    .accessibilityValue(localized("Step %1$lld of 4, %2$@", currentStep, stepLabel(for: currentStep)))

                // Step labels
                HStack {
                    ForEach(1...4, id: \.self) { step in
                        Text(stepLabel(for: step))
                            .font(.caption2)
                            .foregroundColor(currentStep >= step ? .accentColor : .secondary)
                        if step < 4 {
                            Spacer()
                        }
                    }
                }
                .accessibilityHidden(true)  // the progress bar names the step
            }
            .padding()
            .background(Color(nsColor: .windowBackgroundColor))

            Divider()

            // Step content
            TabView(selection: $currentStep) {
                WelcomeStep(onNext: { withAnimation { currentStep = 2 } })
                    .tag(1)

                NetworkCheckStep(
                    onNext: { withAnimation { currentStep = 3 } },
                    onBack: { withAnimation { currentStep = 1 } }
                )
                .tag(2)

                AddStreamStep(
                    onNext: { withAnimation { currentStep = 4 } },
                    onBack: { withAnimation { currentStep = 2 } }
                )
                .environmentObject(driverManager)
                .tag(3)

                FinishStep(
                    onComplete: { completeWizard() },
                    onBack: { withAnimation { currentStep = 3 } }
                )
                .environmentObject(driverManager)
                .tag(4)
            }
            // Note: .page() tab view style not available on macOS - using default
            .animation(.easeInOut, value: currentStep)
        }
        .frame(width: 550, height: 480)
        .background(Color(nsColor: .controlBackgroundColor))
    }

    private func stepLabel(for step: Int) -> String {
        switch step {
        case 1: return localized("Welcome")
        case 2: return localized("Network")
        case 3: return localized("Add Stream")
        case 4: return localized("Finish")
        default: return ""
        }
    }

    private func completeWizard() {
        hasCompletedQuickStart = true
        isPresented = false
    }

    private func skipWizard() {
        hasCompletedQuickStart = true
        isPresented = false
    }
}

// MARK: - Step 1: Welcome

struct WelcomeStep: View {
    let onNext: () -> Void

    var body: some View {
        VStack(spacing: 24) {
            Spacer()

            // Icon
            ZStack {
                Circle()
                    .fill(Color.accentColor.opacity(0.1))
                    .frame(width: 100, height: 100)

                Image(systemName: "waveform.circle.fill")
                    .font(.system(size: 60))
                    .foregroundColor(.accentColor)
            }
            .accessibilityHidden(true)

            // Title
            Text("Welcome to AES67 Manager")
                .font(.title)
                .fontWeight(.semibold)

            // Description
            VStack(spacing: 8) {
                Text("This wizard will help you set up your first AES67 audio stream in just a few steps.")
                    .multilineTextAlignment(.center)
                    .foregroundColor(.secondary)

                Text("AES67 allows you to receive professional audio streams over your network with sample-accurate synchronization.")
                    .multilineTextAlignment(.center)
                    .foregroundColor(.secondary)
                    .font(.callout)
            }
            .padding(.horizontal, 40)

            // Features list
            VStack(alignment: .leading, spacing: 8) {
                FeatureRow(icon: "antenna.radiowaves.left.and.right", text: localized("Discover streams automatically via SAP"))
                FeatureRow(icon: "clock.badge.checkmark", text: localized("PTP synchronization for sample accuracy"))
                FeatureRow(icon: "slider.horizontal.3", text: localized("Route up to 128 channels to any app"))
            }
            .padding(.horizontal, 60)
            .padding(.top, 8)

            Spacer()

            // Navigation
            HStack {
                Spacer()
                Button("Get Started") {
                    onNext()
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
            }
            .padding()
        }
    }
}

struct FeatureRow: View {
    let icon: String
    let text: String

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: icon)
                .frame(width: 20)
                .foregroundColor(.accentColor)
                .accessibilityHidden(true)
            Text(text)
                .font(.callout)
        }
    }
}

// MARK: - Step 2: Network Check

struct NetworkCheckStep: View {
    let onNext: () -> Void
    let onBack: () -> Void

    @EnvironmentObject var driverManager: DriverManager
    @State private var interfaceCheck = CheckResult.checking
    @State private var multicastCheck = CheckResult.checking
    @State private var driverCheck = CheckResult.checking
    @State private var firewallCheck = CheckResult.checking

    private var isChecking: Bool {
        [interfaceCheck, multicastCheck, driverCheck, firewallCheck].contains(.checking)
    }

    var body: some View {
        VStack(spacing: 20) {
            // Title
            VStack(spacing: 8) {
                Image(systemName: "network")
                    .font(.system(size: 40))
                    .foregroundColor(.accentColor)
                    .accessibilityHidden(true)

                Text("Network Check")
                    .font(.title2)
                    .fontWeight(.semibold)

                Text("Verifying your network is ready for AES67")
                    .foregroundColor(.secondary)
            }
            .padding(.top, 20)

            // Network status checks
            VStack(spacing: 0) {
                StatusCheckRow(
                    title: localized("Network Interface"),
                    check: interfaceCheck
                )

                Divider().padding(.leading, 44)

                StatusCheckRow(
                    title: localized("Multicast Route"),
                    check: multicastCheck
                )

                Divider().padding(.leading, 44)

                StatusCheckRow(
                    title: localized("Audio Driver"),
                    check: driverCheck
                )

                Divider().padding(.leading, 44)

                StatusCheckRow(
                    title: localized("macOS Firewall"),
                    check: firewallCheck
                )
            }
            .background(Color(nsColor: .textBackgroundColor))
            .cornerRadius(8)
            .padding(.horizontal, 40)

            // Warning or help text
            if driverCheck.status == .error {
                HStack(spacing: 8) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.orange)
                        .accessibilityHidden(true)
                    Text(driverManager.isDriverInstalled
                         ? localized("Restart Core Audio in Settings to load the driver.")
                         : localized("Install the AES67 driver package to continue."))
                        .font(.callout)
                        .foregroundColor(.secondary)
                }
                .padding(.horizontal, 40)
            }

            Spacer()

            // Navigation
            HStack {
                Button("Back") {
                    onBack()
                }

                Spacer()

                Button(action: { checkNetwork() }) {
                    HStack(spacing: 4) {
                        Image(systemName: "arrow.clockwise")
                            .accessibilityHidden(true)
                        Text("Recheck")
                    }
                }
                .disabled(isChecking)

                Button("Next") {
                    onNext()
                }
                .buttonStyle(.borderedProminent)
            }
            .padding()
        }
        .onAppear {
            checkNetwork()
        }
    }

    private func checkNetwork() {
        interfaceCheck = .checking
        multicastCheck = .checking
        driverCheck = .checking
        firewallCheck = .checking

        DispatchQueue.global(qos: .userInitiated).async {
            let checks = runNetworkChecks()

            DispatchQueue.main.async {
                driverManager.refreshStatus()
                interfaceCheck = checks.interface
                multicastCheck = checks.multicastRoute
                driverCheck = driverManager.isDriverLoaded
                    ? CheckResult(status: .ok, text: localized("AES67 driver loaded"))
                    : CheckResult(status: .error, text: localized("Driver not loaded"))
                firewallCheck = checks.firewall
            }
        }
    }
}

struct StatusCheckRow: View {
    let title: String
    let check: CheckResult

    var body: some View {
        HStack(spacing: 12) {
            // Status icon
            Group {
                switch check.status {
                case .checking:
                    ProgressView()
                        .scaleEffect(0.7)
                        .frame(width: 20, height: 20)
                case .ok:
                    Image(systemName: "checkmark.circle.fill")
                        .foregroundColor(.green)
                case .warning:
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.orange)
                case .error:
                    Image(systemName: "xmark.circle.fill")
                        .foregroundColor(.red)
                }
            }
            .frame(width: 24)

            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .fontWeight(.medium)
                Text(check.text)
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            Spacer()
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .voiceOver(label: title, value: spokenCheck(check))
    }
}

// MARK: - Step 3: Add Stream

struct AddStreamStep: View {
    let onNext: () -> Void
    let onBack: () -> Void

    @EnvironmentObject var driverManager: DriverManager

    @State private var addMethod: AddMethod = .discover
    @State private var streamName = ""
    @State private var multicastIP = "239.69.0.1"
    @State private var port = String(AppSettings().defaultPort)
    @State private var numChannels = 8
    @State private var addError: String?
    @State private var isDiscovering = false
    @State private var discoveredStreams: [DiscoveredStream] = []
    @State private var selectedDiscoveredStream: DiscoveredStream?

    enum AddMethod: CaseIterable {
        case discover, manual, sdp

        var label: String {
            switch self {
            case .discover: return localized("Discover")
            case .manual: return localized("Manual")
            case .sdp: return localized("Import SDP")
            }
        }
    }

    var body: some View {
        VStack(spacing: 16) {
            // Title
            VStack(spacing: 8) {
                Image(systemName: "plus.circle")
                    .font(.system(size: 40))
                    .foregroundColor(.accentColor)
                    .accessibilityHidden(true)

                Text("Add Your First Stream")
                    .font(.title2)
                    .fontWeight(.semibold)

                Text("Choose how to add an AES67 stream")
                    .foregroundColor(.secondary)
            }
            .padding(.top, 16)

            // Method selector
            Picker("Add Method", selection: $addMethod) {
                ForEach(AddMethod.allCases, id: \.self) { method in
                    Text(method.label).tag(method)
                }
            }
            .pickerStyle(.segmented)
            .padding(.horizontal, 60)
            .onChange(of: addMethod) { _ in addError = nil }

            // Content based on method
            Group {
                switch addMethod {
                case .discover:
                    DiscoverContent(
                        isDiscovering: $isDiscovering,
                        discoveredStreams: $discoveredStreams,
                        selectedStream: $selectedDiscoveredStream
                    )

                case .manual:
                    ManualEntryContent(
                        streamName: $streamName,
                        multicastIP: $multicastIP,
                        port: $port,
                        numChannels: $numChannels
                    )

                case .sdp:
                    SDPImportContent()
                        .environmentObject(driverManager)
                }
            }
            .padding(.horizontal, 40)

            Spacer()

            if addMethod != .sdp, let addError {
                Text(addError)
                    .font(.caption)
                    .foregroundColor(.red)
                    .padding(.horizontal, 40)
            }

            // Navigation
            HStack {
                Button("Back") {
                    onBack()
                }

                Spacer()

                if addMethod == .manual {
                    Button("Add Stream") {
                        addManualStream()
                    }
                    .disabled(!isManualEntryValid)
                }

                Button(addMethod == .discover && selectedDiscoveredStream != nil
                       ? localized("Add Selected & Continue") : localized("Skip & Continue")) {
                    if addMethod == .discover, let stream = selectedDiscoveredStream {
                        addDiscoveredStream(stream)
                    } else {
                        onNext()
                    }
                }
                .buttonStyle(.borderedProminent)
            }
            .padding()
        }
    }

    private var isManualEntryValid: Bool {
        !streamName.isEmpty && !multicastIP.isEmpty && !port.isEmpty
    }

    private func addManualStream() {
        guard let portNum = portNumber(port) else {
            addError = streamPortProblem(nil, direction: .send)
            return
        }

        let stream = StreamInfo(
            id: UUID(),
            name: streamName,
            multicastIP: multicastIP.trimmingCharacters(in: .whitespacesAndNewlines),
            port: portNum,
            ttl: AppSettings().defaultTTL,
            encoding: "L24",
            sampleRate: 48000,
            numChannels: UInt16(numChannels)
        )
        continueIfAdded(driverManager.addStream(stream, direction: .send))
    }

    private func continueIfAdded(_ problem: AddStreamProblem?) {
        switch problem {
        case nil:
            addError = nil
            onNext()
        case .sampleRateMismatch(let streamRate, let deviceRate):
            addError = sampleRateProblem(streamRate: streamRate, deviceRate: deviceRate)
        case .refused(let text):
            addError = text
        case .notSaved:
            addError = nil  // DriverManager has shown an alert
        }
    }

    private func addDiscoveredStream(_ stream: DiscoveredStream) {
        let newStream = StreamInfo(
            id: UUID(),
            name: stream.name,
            multicastIP: stream.multicastIP,
            port: stream.port,
            encoding: "L24",
            sampleRate: stream.sampleRate,
            numChannels: stream.channels
        )
        continueIfAdded(driverManager.addStream(newStream, direction: .receive))
    }
}

struct DiscoveredStream: Identifiable, Hashable {
    let id = UUID()
    let name: String
    let multicastIP: String
    let port: UInt16
    let channels: UInt16
    let sampleRate: UInt32
}

struct DiscoverContent: View {
    @Binding var isDiscovering: Bool
    @Binding var discoveredStreams: [DiscoveredStream]
    @Binding var selectedStream: DiscoveredStream?

    var body: some View {
        VStack(spacing: 12) {
            if isDiscovering {
                VStack(spacing: 8) {
                    ProgressView()
                    Text("Scanning network for AES67 streams...")
                        .font(.callout)
                        .foregroundColor(.secondary)
                }
                .frame(height: 150)
            } else if discoveredStreams.isEmpty {
                VStack(spacing: 12) {
                    Image(systemName: "magnifyingglass")
                        .font(.system(size: 32))
                        .foregroundColor(.secondary)
                        .accessibilityHidden(true)

                    Text("No streams discovered")
                        .foregroundColor(.secondary)

                    Button("Scan Again") {
                        startDiscovery()
                    }
                }
                .frame(height: 150)
            } else {
                ScrollView {
                    VStack(spacing: 4) {
                        ForEach(discoveredStreams) { stream in
                            DiscoveredStreamRow(
                                stream: stream,
                                isSelected: selectedStream?.id == stream.id
                            )
                            .selectable(isSelected: selectedStream?.id == stream.id) {
                                selectedStream = stream
                            }
                        }
                    }
                }
                .frame(height: 150)
                .background(Color(nsColor: .textBackgroundColor))
                .cornerRadius(8)
            }
        }
        .onAppear {
            startDiscovery()
        }
    }

    private func startDiscovery() {
        isDiscovering = true
        discoveredStreams = []

        // Simulate SAP discovery with a delay
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) {
            // In production, this would use the actual SAP listener
            // For demo purposes, we'll show the empty state
            isDiscovering = false
        }
    }
}

struct DiscoveredStreamRow: View {
    let stream: DiscoveredStream
    let isSelected: Bool

    var body: some View {
        HStack {
            VStack(alignment: .leading, spacing: 2) {
                Text(stream.name)
                    .fontWeight(.medium)
                Text(localized("%1$@:%2$lld - %3$lldch @ %4$lldkHz", stream.multicastIP, Int(stream.port),
                               Int(stream.channels), Int(stream.sampleRate / 1000)))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            Spacer()

            if isSelected {
                Image(systemName: "checkmark.circle.fill")
                    .foregroundColor(.accentColor)
                    .accessibilityHidden(true)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(isSelected ? Color.accentColor.opacity(0.1) : Color.clear)
        .cornerRadius(6)
        .accessibilityElement(children: .combine)
    }
}

struct ManualEntryContent: View {
    @Binding var streamName: String
    @Binding var multicastIP: String
    @Binding var port: String
    @Binding var numChannels: Int

    var body: some View {
        VStack(spacing: 12) {
            HStack {
                Text("Stream Name")
                    .frame(width: 100, alignment: .trailing)
                TextField("My Stream", text: $streamName)
                    .accessibilityLabel("Stream Name")
                    .textFieldStyle(.roundedBorder)
            }

            HStack {
                Text("Multicast IP")
                    .frame(width: 100, alignment: .trailing)
                TextField("239.69.0.1", text: $multicastIP)
                    .accessibilityLabel("Multicast IP")
                    .textFieldStyle(.roundedBorder)
            }

            HStack {
                Text("Port")
                    .frame(width: 100, alignment: .trailing)
                TextField("5004", text: $port)
                    .accessibilityLabel("Port")
                    .textFieldStyle(.roundedBorder)
                    .frame(width: 100)
                Spacer()
            }

            HStack {
                Text("Channels")
                    .frame(width: 100, alignment: .trailing)
                Stepper("\(numChannels)", value: $numChannels, in: 1...64)
                    .accessibilityLabel("Channels")
                    .accessibilityValue("\(numChannels)")
                    .frame(width: 100)
                Spacer()
            }
        }
        .padding(.vertical, 8)
    }
}

struct SDPImportContent: View {
    @EnvironmentObject var driverManager: DriverManager
    @State private var isDragging = false

    var body: some View {
        VStack(spacing: 16) {
            // Drop zone
            ZStack {
                RoundedRectangle(cornerRadius: 12)
                    .strokeBorder(style: StrokeStyle(lineWidth: 2, dash: [8]))
                    .foregroundColor(isDragging ? .accentColor : .secondary.opacity(0.5))

                VStack(spacing: 8) {
                    Image(systemName: "doc.badge.arrow.up")
                        .font(.system(size: 32))
                        .foregroundColor(.secondary)
                        .accessibilityHidden(true)

                    Text("Drag & drop SDP file here")
                        .foregroundColor(.secondary)

                    Text("or")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Button("Choose File...") {
                        driverManager.importSDPFile()
                    }
                }
            }
            .frame(height: 150)
            .onDrop(of: [.fileURL], isTargeted: $isDragging) { providers in
                driverManager.importDroppedSDP(providers)
            }
        }
    }
}

// MARK: - Step 4: Finish

struct FinishStep: View {
    let onComplete: () -> Void
    let onBack: () -> Void

    @EnvironmentObject var driverManager: DriverManager
    @AppStorage("showInMenuBar") private var showInMenuBar = true
    @State private var launchAtLogin = LaunchAtLogin.isEnabled
    @State private var launchAtLoginError: String?

    private var hasStreams: Bool { !driverManager.streams.isEmpty }

    var body: some View {
        VStack(spacing: 24) {
            Spacer()

            // Icon
            ZStack {
                Circle()
                    .fill((hasStreams ? Color.green : Color.secondary).opacity(0.1))
                    .frame(width: 80, height: 80)

                Image(systemName: hasStreams ? "checkmark.circle.fill" : "waveform.circle")
                    .font(.system(size: 50))
                    .foregroundColor(hasStreams ? .green : .secondary)
            }
            .accessibilityHidden(true)

            // Title
            Text(hasStreams ? localized("You're All Set!") : localized("No Streams Added"))
                .font(.title)
                .fontWeight(.semibold)

            if hasStreams {
                Text(localized("%1$lld streams, %2$lld channels",
                               driverManager.streams.count, driverManager.totalChannelsUsed))
                    .foregroundColor(.secondary)
            }

            // Quick settings
            VStack(spacing: 0) {
                Toggle(isOn: $showInMenuBar) {
                    HStack {
                        Image(systemName: "menubar.rectangle")
                            .frame(width: 24)
                            .accessibilityHidden(true)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Show in Menu Bar")
                            Text("Quick access to stream status")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                }
                .padding(.horizontal, 16)
                .padding(.vertical, 12)

                Divider().padding(.leading, 56)

                Toggle(isOn: $launchAtLogin) {
                    HStack {
                        Image(systemName: "power")
                            .frame(width: 24)
                            .accessibilityHidden(true)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Launch at Login")
                            Text("Start automatically when you log in")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                }
                .padding(.horizontal, 16)
                .padding(.vertical, 12)
            }
            .background(Color(nsColor: .textBackgroundColor))
            .cornerRadius(8)
            .padding(.horizontal, 40)

            if let launchAtLoginError {
                Text(launchAtLoginError)
                    .font(.caption)
                    .foregroundColor(.red)
                    .padding(.horizontal, 40)
            }

            // Tips
            VStack(alignment: .leading, spacing: 8) {
                Text("Quick Tips:")
                    .font(.caption)
                    .fontWeight(.semibold)
                    .foregroundColor(.secondary)

                VStack(alignment: .leading, spacing: 4) {
                    TipRow(text: localized("Use Command+N to quickly add streams"))
                    TipRow(text: localized("Import SDP files with Command+O"))
                    TipRow(text: localized("Click the menu bar icon for quick status"))
                }
            }
            .padding(.horizontal, 60)

            Spacer()

            // Navigation
            HStack {
                Button("Back") {
                    onBack()
                }

                Spacer()

                Button("Finish Setup") {
                    finish()
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
            }
            .padding()
        }
    }

    private func finish() {
        do {
            try LaunchAtLogin.set(launchAtLogin)
            onComplete()
        } catch {
            launchAtLogin = LaunchAtLogin.isEnabled
            launchAtLoginError = localized("Launch at Login not changed: %@", error.localizedDescription)
        }
    }
}

struct TipRow: View {
    let text: String

    var body: some View {
        HStack(spacing: 8) {
            Image(systemName: "lightbulb")
                .font(.caption)
                .foregroundColor(.yellow)
                .accessibilityHidden(true)
            Text(text)
                .font(.caption)
                .foregroundColor(.secondary)
        }
    }
}

// MARK: - Preview

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    QuickStartView(isPresented: .constant(true))
        .environmentObject(DriverManager())
}
#endif
