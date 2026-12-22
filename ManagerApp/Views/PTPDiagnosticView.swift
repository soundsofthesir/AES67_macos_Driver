import SwiftUI
import AppKit

// MARK: - PTP Health Status

enum PTPHealth: String {
    case excellent = "Excellent"  // Locked, offset < 100ns
    case good = "Good"            // Locked, offset < 1000ns
    case degraded = "Degraded"    // Locked but high offset/jitter
    case notLocked = "Not Locked" // Not synchronized
    case noMaster = "No Master"   // No PTP master found
}

struct PTPDiagnosticView: View {
    @EnvironmentObject var driverManager: DriverManager
    @State private var ptpDiagnostics: PTPDiagnostics?
    @State private var isTestingPorts = false
    @State private var portStates: [UInt16: PortState] = [:]

    // MARK: - PTP Health Computed Property

    private var ptpHealth: PTPHealth {
        guard isConnected else { return .noMaster }
        guard isLocked else { return .notLocked }
        if abs(currentOffset) < 100 { return .excellent }
        if abs(currentOffset) < 1000 { return .good }
        return .degraded
    }

    private var healthColor: Color {
        switch ptpHealth {
        case .excellent, .good:
            return .green
        case .degraded:
            return .yellow
        case .notLocked, .noMaster:
            return .red
        }
    }

    // MARK: - Health Indicator View

    @ViewBuilder
    private var healthIndicator: some View {
        HStack(spacing: 10) {
            Circle()
                .fill(healthColor)
                .frame(width: 12, height: 12)
                .shadow(color: healthColor.opacity(0.5), radius: 4)

            Text("PTP Status: \(ptpHealth.rawValue)")
                .font(.headline)

            Spacer()

            // Additional status badge
            Text(healthStatusDescription)
                .font(.caption)
                .foregroundColor(.secondary)
                .padding(.horizontal, 8)
                .padding(.vertical, 4)
                .background(healthColor.opacity(0.15))
                .cornerRadius(8)
        }
        .padding()
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(10)
    }

    private var healthStatusDescription: String {
        switch ptpHealth {
        case .excellent:
            return "Sub-microsecond sync"
        case .good:
            return "Synchronized"
        case .degraded:
            return "High offset detected"
        case .notLocked:
            return "Awaiting lock"
        case .noMaster:
            return "No clock source"
        }
    }

    // MARK: - Health Guidance View

    @ViewBuilder
    private var healthGuidance: some View {
        switch ptpHealth {
        case .noMaster:
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    Label("No PTP master clock detected on the network.", systemImage: "exclamationmark.triangle.fill")
                        .foregroundColor(.red)
                        .font(.subheadline.weight(.semibold))

                    Divider()

                    Text("Troubleshooting steps:")
                        .font(.caption.weight(.medium))
                        .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 6) {
                        GuidanceRow(icon: "network", text: "Check network connection and cable")
                        GuidanceRow(icon: "switch.2", text: "Ensure PTP-capable switch is configured correctly")
                        GuidanceRow(icon: "arrow.triangle.branch", text: "Verify multicast routing is enabled (IGMP snooping)")
                        GuidanceRow(icon: "flame", text: "Check firewall settings for PTP ports (319, 320)")
                        GuidanceRow(icon: "clock", text: "Confirm a PTP grandmaster is running on the network")
                    }
                }
                .padding(.vertical, 4)
            } label: {
                Label("Troubleshooting", systemImage: "wrench.and.screwdriver")
            }

        case .notLocked:
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    Label("PTP master found but clock not yet locked.", systemImage: "clock.badge.questionmark")
                        .foregroundColor(.orange)
                        .font(.subheadline.weight(.semibold))

                    Divider()

                    Text("What to check:")
                        .font(.caption.weight(.medium))
                        .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 6) {
                        GuidanceRow(icon: "timer", text: "Wait 30-60 seconds for initial synchronization")
                        GuidanceRow(icon: "waveform.path.ecg", text: "Check for network congestion or packet loss")
                        GuidanceRow(icon: "number", text: "Verify PTP domain matches your network (currently: \(currentDomain))")
                        GuidanceRow(icon: "chart.line.uptrend.xyaxis", text: "Monitor Sync/Follow-Up message counts increasing")
                    }

                    if syncMessagesReceived == 0 {
                        Text("No Sync messages received yet - check network path to master.")
                            .font(.caption)
                            .foregroundColor(.red)
                            .padding(.top, 4)
                    }
                }
                .padding(.vertical, 4)
            } label: {
                Label("Synchronization Status", systemImage: "arrow.triangle.2.circlepath")
            }

        case .degraded:
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    Label("Clock is locked but offset is higher than expected.", systemImage: "exclamationmark.circle")
                        .foregroundColor(.yellow)
                        .font(.subheadline.weight(.semibold))

                    Divider()

                    Text("Current offset: \(Int(currentOffset)) ns (target: < 1000 ns)")
                        .font(.caption.weight(.medium))
                        .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 6) {
                        GuidanceRow(icon: "network.badge.shield.half.filled", text: "Check for network asymmetry or congestion")
                        GuidanceRow(icon: "switch.2", text: "Ensure boundary clocks are properly configured")
                        GuidanceRow(icon: "cable.connector", text: "Verify cable quality and connection integrity")
                        GuidanceRow(icon: "cpu", text: "Reduce system load if CPU usage is high")
                    }

                    if offsetStdDev > 100 {
                        Text("High jitter detected (\(Int(offsetStdDev)) ns) - indicates network instability.")
                            .font(.caption)
                            .foregroundColor(.orange)
                            .padding(.top, 4)
                    }
                }
                .padding(.vertical, 4)
            } label: {
                Label("Performance Advisory", systemImage: "gauge.with.dots.needle.33percent")
            }

        case .excellent, .good:
            // Show positive feedback for good states
            GroupBox {
                VStack(alignment: .leading, spacing: 8) {
                    Label("PTP synchronization is healthy.", systemImage: "checkmark.seal.fill")
                        .foregroundColor(.green)
                        .font(.subheadline.weight(.semibold))

                    Divider()

                    HStack(spacing: 20) {
                        VStack(alignment: .leading) {
                            Text("Offset")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text("\(Int(currentOffset)) ns")
                                .font(.system(.body, design: .monospaced))
                        }

                        VStack(alignment: .leading) {
                            Text("Jitter")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text("\(Int(offsetStdDev)) ns")
                                .font(.system(.body, design: .monospaced))
                        }

                        VStack(alignment: .leading) {
                            Text("Freq Offset")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text(String(format: "%.3f ppm", frequencyOffset))
                                .font(.system(.body, design: .monospaced))
                        }
                    }

                    if ptpHealth == .excellent {
                        Text("Excellent sub-microsecond synchronization achieved.")
                            .font(.caption)
                            .foregroundColor(.green)
                            .padding(.top, 4)
                    }
                }
                .padding(.vertical, 4)
            } label: {
                Label("Sync Quality", systemImage: "waveform.path.ecg")
            }
        }
    }

    // MARK: - Network Ports

    private var portsSection: some View {
        GroupBox("Network Ports") {
            VStack(alignment: .leading, spacing: 8) {
                portRow("PTP event", 319)
                portRow("PTP general", 320)
                portRow("RTP audio", 5004)
                portRow("SAP discovery", 9875)

                HStack {
                    Button("Test Ports", action: testPorts)
                        .disabled(isTestingPorts)
                    Button("Open Firewall Settings", action: openFirewallSettings)
                }
            }
        }
    }

    private func portRow(_ name: String, _ port: UInt16) -> some View {
        StatusRow(title: "\(name) (UDP \(port)):", status: portStates[port]?.text ?? "")
    }

    private func openFirewallSettings() {
        // Try the modern System Settings URL first (macOS 13+)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Firewall") {
            NSWorkspace.shared.open(url)
        } else if let url = URL(string: "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension") {
            // Fallback for newer macOS versions
            NSWorkspace.shared.open(url)
        }
    }

    private func testPorts() {
        isTestingPorts = true

        DispatchQueue.global(qos: .userInitiated).async {
            let ports: [UInt16] = [319, 320, 5004, 9875]
            let states = Dictionary(uniqueKeysWithValues: ports.map { ($0, checkUDPPort($0)) })

            DispatchQueue.main.async {
                portStates = states
                isTestingPorts = false
            }
        }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 12) {
                Text("PTP Diagnostic Information")
                    .font(.title2)
                    .fontWeight(.bold)

                // Health Indicator at the top
                healthIndicator

                // Contextual Guidance
                healthGuidance

                // Connection Status
                GroupBox("Connection Status") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: "Connected to PTP Master:", status: isConnected ? "Yes" : "No")
                        StatusRow(title: "Locked:", status: isLocked ? "Yes" : "No")
                        StatusRow(title: "Master Clock ID:", status: masterClockID ?? "Unknown")
                        StatusRow(title: "PTP Domain:", status: "\(currentDomain)")
                        StatusRow(title: "Clock Class:", status: "\(clockClass)")
                    }
                }

                // Network Diagnostics
                GroupBox("Network Diagnostics") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: "Last Message Type:", status: "\(lastMessageReceived)")
                        StatusRow(title: "Last Message Time:", status: formatTime(lastMessageTime))
                    }
                }

                portsSection

                // Quality Metrics
                GroupBox("Quality Metrics") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: "Current Offset (ns):", status: "\(Int(currentOffset))")
                        StatusRow(title: "Mean Offset (ns):", status: "\(Int(meanOffset))")
                        StatusRow(title: "Offset Std Dev (ns):", status: "\(Int(offsetStdDev))")
                        StatusRow(title: "Frequency Offset (PPM):", status: String(format: "%.3f", frequencyOffset))
                    }
                }

                // Message Counts
                GroupBox("Message Counts") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: "Sync Messages Received:", status: "\(syncMessagesReceived)")
                        StatusRow(title: "Follow-Up Messages Received:", status: "\(followUpMessagesReceived)")
                        StatusRow(title: "Delay Requests Sent:", status: "\(delayReqMessagesSent)")
                        StatusRow(title: "Delay Responses Received:", status: "\(delayRespMessagesReceived)")
                        StatusRow(title: "Announce Messages Received:", status: "\(announceMessagesReceived)")
                    }
                }

                // Error Counters
                GroupBox("Error Counters") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: "State Transitions:", status: "\(stateTransitions)")
                        StatusRow(title: "Ignored Announces:", status: "\(ignoredAnnounce)")
                        StatusRow(title: "Domain Mismatch Errors:", status: "\(domainMismatchErrors)")
                    }
                }

                // Action Buttons
                HStack {
                    Button("Refresh Diagnostics") {
                        refreshDiagnostics()
                    }
                    .buttonStyle(.borderedProminent)

                    Button("Reset Counters") {
                        resetCounters()
                    }
                    .buttonStyle(.bordered)

                    Spacer()
                }
            }
            .padding()
        }
        .frame(minWidth: 550, minHeight: 700)
    }
    
    private var isConnected: Bool {
        return ptpDiagnostics?.isConnected ?? false
    }
    
    private var isLocked: Bool {
        return ptpDiagnostics?.isLocked ?? false
    }
    
    private var masterClockID: String? {
        return ptpDiagnostics?.masterClockID
    }
    
    private var currentDomain: Int {
        return ptpDiagnostics?.currentDomain ?? 0
    }
    
    private var clockClass: Int {
        return ptpDiagnostics?.clockClass ?? 0
    }
    
    private var lastMessageReceived: Int {
        return ptpDiagnostics?.lastMessageReceived ?? 0
    }
    
    private var lastMessageTime: Date {
        return ptpDiagnostics?.lastMessageTime ?? Date()
    }
    
    private var currentOffset: Double {
        return ptpDiagnostics?.currentOffset ?? 0.0
    }
    
    private var meanOffset: Double {
        return ptpDiagnostics?.meanOffset ?? 0.0
    }
    
    private var offsetStdDev: Double {
        return ptpDiagnostics?.offsetStdDev ?? 0.0
    }
    
    private var frequencyOffset: Double {
        return ptpDiagnostics?.frequencyOffset ?? 0.0
    }
    
    private var syncMessagesReceived: Int {
        return ptpDiagnostics?.syncMessagesReceived ?? 0
    }
    
    private var followUpMessagesReceived: Int {
        return ptpDiagnostics?.followUpMessagesReceived ?? 0
    }
    
    private var delayReqMessagesSent: Int {
        return ptpDiagnostics?.delayReqMessagesSent ?? 0
    }
    
    private var delayRespMessagesReceived: Int {
        return ptpDiagnostics?.delayRespMessagesReceived ?? 0
    }
    
    private var announceMessagesReceived: Int {
        return ptpDiagnostics?.announceMessagesReceived ?? 0
    }
    
    private var stateTransitions: Int {
        return ptpDiagnostics?.stateTransitions ?? 0
    }
    
    private var ignoredAnnounce: Int {
        return ptpDiagnostics?.ignoredAnnounce ?? 0
    }
    
    private var domainMismatchErrors: Int {
        return ptpDiagnostics?.domainMismatchErrors ?? 0
    }
    
    private func refreshDiagnostics() {
        // In a real implementation, this would fetch updated diagnostics from the driver
        // For now, we'll simulate with mock data
        ptpDiagnostics = PTPDiagnostics(
            isConnected: true,
            isLocked: true,
            masterClockID: "00-11-22-FF-FE-33-44-55",
            clockClass: 6,
            clockAccuracy: 32,
            offsetNs: 450,
            lastMessageReceived: 12,
            lastMessageTime: Date(),
            currentOffset: 450.0,
            meanOffset: 445.0,
            offsetStdDev: 15.0,
            frequencyOffset: 0.5,
            syncMessagesReceived: 1250,
            followUpMessagesReceived: 1248,
            delayReqMessagesSent: 890,
            delayRespMessagesReceived: 888,
            announceMessagesReceived: 120,
            stateTransitions: 2,
            ignoredAnnounce: 0,
            domainMismatchErrors: 0,
            currentDomain: 0,
            preferredDomain: 0
        )
    }
    
    private func resetCounters() {
        // In a real implementation, this would send a command to reset counters in the driver
        print("Resetting PTP counters...")
    }
    
    private func formatTime(_ date: Date) -> String {
        let formatter = DateFormatter()
        formatter.dateStyle = .none
        formatter.timeStyle = .medium
        return formatter.string(from: date)
    }
}

struct StatusRow: View {
    let title: String
    let status: String

    var body: some View {
        HStack {
            Text(title)
                .fontWeight(.medium)
            Spacer()
            Text(status)
                .foregroundColor(statusColor)
                .fontWeight(.semibold)
        }
    }

    private var statusColor: Color {
        if status == "Yes" { return .green }
        if status == "No" { return .red }
        if status == "Unknown" { return .orange }
        return .primary
    }
}

// MARK: - Guidance Row Helper

struct GuidanceRow: View {
    let icon: String
    let text: String

    var body: some View {
        HStack(alignment: .top, spacing: 8) {
            Image(systemName: icon)
                .font(.caption)
                .foregroundColor(.secondary)
                .frame(width: 16)

            Text(text)
                .font(.caption)
                .foregroundColor(.primary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview("Healthy State") {
    PTPDiagnosticView()
        .environmentObject(DriverManager())
}
#endif

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview("No Master") {
    let view = PTPDiagnosticView()
    return view
        .environmentObject(DriverManager())
}
#endif
