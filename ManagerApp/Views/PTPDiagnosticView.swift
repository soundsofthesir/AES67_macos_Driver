import SwiftUI
import AppKit

// MARK: - PTP Health Status

enum PTPHealth {
    case excellent  // Locked, offset < 100ns
    case good       // Locked, offset < 1000ns
    case degraded   // Locked but high offset/jitter
    case notLocked  // Not synchronized
    case noMaster   // No PTP master found

    var label: String {
        switch self {
        case .excellent: return localized("Excellent")
        case .good: return localized("Good")
        case .degraded: return localized("Degraded")
        case .notLocked: return localized("Not Locked")
        case .noMaster: return localized("No Master")
        }
    }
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

            Text(localized("PTP Status: %@", ptpHealth.label))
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
            return localized("Sub-microsecond sync")
        case .good:
            return localized("Synchronized")
        case .degraded:
            return localized("High offset detected")
        case .notLocked:
            return localized("Awaiting lock")
        case .noMaster:
            return localized("No clock source")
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
                        GuidanceRow(icon: "network", text: localized("Check network connection and cable"))
                        GuidanceRow(icon: "switch.2", text: localized("Ensure PTP-capable switch is configured correctly"))
                        GuidanceRow(icon: "arrow.triangle.branch", text: localized("Verify multicast routing is enabled (IGMP snooping)"))
                        GuidanceRow(icon: "flame", text: localized("Check firewall settings for PTP ports (319, 320)"))
                        GuidanceRow(icon: "clock", text: localized("Confirm a PTP grandmaster is running on the network"))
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
                        GuidanceRow(icon: "timer", text: localized("Wait 30-60 seconds for initial synchronization"))
                        GuidanceRow(icon: "waveform.path.ecg", text: localized("Check for network congestion or packet loss"))
                        GuidanceRow(icon: "number", text: localized("Verify PTP domain matches your network (currently: %@)", "\(currentDomain)"))
                        GuidanceRow(icon: "chart.line.uptrend.xyaxis", text: localized("Monitor Sync/Follow-Up message counts increasing"))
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

                    Text(localized("Current offset: %lld ns (target: < 1000 ns)", Int(currentOffset)))
                        .font(.caption.weight(.medium))
                        .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 6) {
                        GuidanceRow(icon: "network.badge.shield.half.filled", text: localized("Check for network asymmetry or congestion"))
                        GuidanceRow(icon: "switch.2", text: localized("Ensure boundary clocks are properly configured"))
                        GuidanceRow(icon: "cable.connector", text: localized("Verify cable quality and connection integrity"))
                        GuidanceRow(icon: "cpu", text: localized("Reduce system load if CPU usage is high"))
                    }

                    if offsetStdDev > 100 {
                        Text(localized("High jitter detected (%lld ns) - indicates network instability.", Int(offsetStdDev)))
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
                            Text(localized("%lld ns", Int(currentOffset)))
                                .font(.system(.body, design: .monospaced))
                        }

                        VStack(alignment: .leading) {
                            Text("Jitter")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text(localized("%lld ns", Int(offsetStdDev)))
                                .font(.system(.body, design: .monospaced))
                        }

                        VStack(alignment: .leading) {
                            Text("Freq Offset")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Text(localized("%@ ppm", String(format: "%.3f", frequencyOffset)))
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
                portRow(localized("PTP event"), 319)
                portRow(localized("PTP general"), 320)
                portRow(localized("RTP audio"), 5004)
                portRow(localized("SAP discovery"), 9875)

                HStack {
                    Button("Test Ports", action: testPorts)
                        .disabled(isTestingPorts)
                    Button("Open Firewall Settings", action: openFirewallSettings)
                }
            }
        }
    }

    private func portRow(_ name: String, _ port: UInt16) -> some View {
        StatusRow(title: localized("%1$@ (UDP %2$@):", name, "\(port)"), status: portStates[port]?.text ?? "")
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
                if ptpDiagnostics != nil {
                    healthIndicator
                    healthGuidance
                }

                // Connection Status
                GroupBox("Connection Status") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: localized("Connected to PTP Master:"), status: text(ptpDiagnostics?.isConnected) { $0 ? localized("Yes") : localized("No") })
                        StatusRow(title: localized("Locked:"), status: text(ptpDiagnostics?.isLocked) { $0 ? localized("Yes") : localized("No") })
                        StatusRow(title: localized("Master Clock ID:"), status: text(ptpDiagnostics?.masterClockID))
                        StatusRow(title: localized("PTP Domain:"), status: text(ptpDiagnostics?.currentDomain))
                        StatusRow(title: localized("Clock Class:"), status: text(ptpDiagnostics?.clockClass))
                    }
                }

                // Network Diagnostics
                GroupBox("Network Diagnostics") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: localized("Last Message Type:"), status: text(ptpDiagnostics?.lastMessageReceived))
                        StatusRow(title: localized("Last Message Time:"), status: text(ptpDiagnostics?.lastMessageTime, formatTime))
                    }
                }

                portsSection

                // Quality Metrics
                GroupBox("Quality Metrics") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: localized("Current Offset (ns):"), status: text(ptpDiagnostics?.currentOffset) { "\(Int($0))" })
                        StatusRow(title: localized("Mean Offset (ns):"), status: text(ptpDiagnostics?.meanOffset) { "\(Int($0))" })
                        StatusRow(title: localized("Offset Std Dev (ns):"), status: text(ptpDiagnostics?.offsetStdDev) { "\(Int($0))" })
                        StatusRow(title: localized("Frequency Offset (PPM):"), status: text(ptpDiagnostics?.frequencyOffset) { String(format: "%.3f", $0) })
                    }
                }

                // Message Counts
                GroupBox("Message Counts") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: localized("Sync Messages Received:"), status: text(ptpDiagnostics?.syncMessagesReceived))
                        StatusRow(title: localized("Follow-Up Messages Received:"), status: text(ptpDiagnostics?.followUpMessagesReceived))
                        StatusRow(title: localized("Delay Requests Sent:"), status: text(ptpDiagnostics?.delayReqMessagesSent))
                        StatusRow(title: localized("Delay Responses Received:"), status: text(ptpDiagnostics?.delayRespMessagesReceived))
                        StatusRow(title: localized("Announce Messages Received:"), status: text(ptpDiagnostics?.announceMessagesReceived))
                    }
                }

                // Error Counters
                GroupBox("Error Counters") {
                    VStack(alignment: .leading, spacing: 8) {
                        StatusRow(title: localized("State Transitions:"), status: text(ptpDiagnostics?.stateTransitions))
                        StatusRow(title: localized("Ignored Announces:"), status: text(ptpDiagnostics?.ignoredAnnounce))
                        StatusRow(title: localized("Domain Mismatch Errors:"), status: text(ptpDiagnostics?.domainMismatchErrors))
                    }
                }
            }
            .padding()
        }
        .safeAreaInset(edge: .top, spacing: 0) {
            VStack(spacing: 0) {
                HStack {
                    Text("PTP Diagnostic Information")
                        .font(.title2)
                        .fontWeight(.bold)
                    Spacer()
                    DoneButton()
                }
                .padding()

                Divider()
            }
            .background(.bar)
        }
        .frame(minWidth: 550, minHeight: 700)
    }
    
    private var isConnected: Bool {
        return ptpDiagnostics?.isConnected ?? false
    }
    
    private var isLocked: Bool {
        return ptpDiagnostics?.isLocked ?? false
    }
    
    private var currentDomain: Int {
        return ptpDiagnostics?.currentDomain ?? 0
    }
    
    private var currentOffset: Double {
        return ptpDiagnostics?.currentOffset ?? 0.0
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
    
    private func text<Value>(_ value: Value?, _ format: (Value) -> String = { "\($0)" }) -> String {
        value.map(format) ?? localized("Unknown")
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
        .voiceOver(label: spokenTitle(title), value: spokenSign(status))
    }

    private var statusColor: Color {
        if status == localized("Yes") { return .green }
        if status == localized("No") { return .red }
        if status == localized("Unknown") { return .orange }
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
                .accessibilityHidden(true)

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
