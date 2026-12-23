//
// StreamListView.swift
// AES67 Manager - Build #15
// Sidebar list of active streams with SDP drag-and-drop support and audio level indicators
//

import SwiftUI
import UniformTypeIdentifiers

struct StreamListView: View {
    @EnvironmentObject var driverManager: DriverManager
    @Binding var selectedStreamID: UUID?

    // Confirmation dialog for removal
    @State private var streamToRemove: StreamInfo?
    @State private var showingRemoveConfirmation = false
    /// Whether a sheet covers a window. The question can't show then
    @State private var hasSheet = false

    var body: some View {
        List(selection: $selectedStreamID) {
            Section(localized("Streams (%lld)", driverManager.streams.count)) {
                ForEach(driverManager.streams) { stream in
                    StreamRowView(stream: stream, mapping: stream.mapping)
                        .tag(stream.id)
                        .contextMenu {
                            Button("Remove Stream", role: .destructive) {
                                confirmRemoval(of: stream)
                            }

                            Button("Export SDP...") {
                                driverManager.exportSDP(for: stream)
                            }

                            Divider()

                            Button("View Details") {
                                selectedStreamID = stream.id
                            }
                        }
                }
            }

            Section("Statistics") {
                HStack {
                    Text("Inputs")
                    Spacer()
                    Text("\(driverManager.usedInputCount)/\(deviceChannelLimit)")
                        .foregroundColor(.secondary)
                }
                .voiceOver(label: localized("Inputs"), value: localized("%1$lld of %2$lld", driverManager.usedInputCount, deviceChannelLimit))

                HStack {
                    Text("Outputs")
                    Spacer()
                    Text("\(driverManager.usedOutputCount)/\(deviceChannelLimit)")
                        .foregroundColor(.secondary)
                }
                .voiceOver(label: localized("Outputs"), value: localized("%1$lld of %2$lld", driverManager.usedOutputCount, deviceChannelLimit))
            }
        }
        .listStyle(.sidebar)
        .focusedSceneValue(\.selectedStreamActions, SelectedStreamActions(
            hasStream: selectedStream != nil,
            canRemove: selectedStream != nil && !hasSheet,
            exportSDP: { if let stream = selectedStream { driverManager.exportSDP(for: stream) } },
            remove: { if let stream = selectedStream { confirmRemoval(of: stream) } }
        ))
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.willBeginSheetNotification)) { _ in
            hasSheet = true
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didEndSheetNotification)) { _ in
            // Later, once the window has let go of the sheet. There can be another
            DispatchQueue.main.async { hasSheet = isAnySheetOpen() }
        }
        .onDrop(of: [.plainText, .fileURL], isTargeted: nil) { providers in
            driverManager.importDroppedSDP(providers)
        }
        .toolbar {
            ToolbarItem {
                PTPDiagnosticButton()
            }
        }
        .confirmationDialog(
            "Remove Stream",
            isPresented: $showingRemoveConfirmation,
            presenting: streamToRemove
        ) { stream in
            Button(localized("Remove \"%@\"", stream.name), role: .destructive) {
                if driverManager.removeStream(stream), selectedStreamID == stream.id {
                    selectedStreamID = nil
                }
            }
            Button("Cancel", role: .cancel) { }
        } message: { _ in
            Text("The stream will be removed from the app.")
        }
    }

    private var selectedStream: StreamInfo? {
        driverManager.streams.first { $0.id == selectedStreamID }
    }

    private func confirmRemoval(of stream: StreamInfo) {
        streamToRemove = stream
        showingRemoveConfirmation = true
    }
}

private func isAnySheetOpen() -> Bool {
    NSApp.windows.contains { $0.attachedSheet != nil }
}

// MARK: - Menu

/// What the File menu can do with the stream selected in the sidebar
struct SelectedStreamActions {
    let hasStream: Bool
    let canRemove: Bool
    let exportSDP: () -> Void
    let remove: () -> Void
}

private struct SelectedStreamActionsKey: FocusedValueKey {
    typealias Value = SelectedStreamActions
}

extension FocusedValues {
    /// Nil unless the main window is the active one
    var selectedStreamActions: SelectedStreamActions? {
        get { self[SelectedStreamActionsKey.self] }
        set { self[SelectedStreamActionsKey.self] = newValue }
    }
}

struct SelectedStreamCommands: Commands {
    @FocusedValue(\.selectedStreamActions) private var actions

    var body: some Commands {
        CommandGroup(after: .importExport) {
            Button("Export SDP...") {
                actions?.exportSDP()
            }
            .disabled(actions?.hasStream != true)

            Button("Remove Stream") {
                // In case the menu item isn't disabled yet
                if isAnySheetOpen() {
                    NSSound.beep()
                } else {
                    actions?.remove()
                }
            }
            .disabled(actions?.canRemove != true)
        }
    }
}

struct PTPDiagnosticButton: View {
    @EnvironmentObject var driverManager: DriverManager
    @State private var showingDiagnostic = false

    var body: some View {
        Button("PTP Diagnostics") {
            showingDiagnostic = true
        }
        .sheet(isPresented: $showingDiagnostic) {
            PTPDiagnosticView()
                .environmentObject(driverManager)
        }
    }
}

struct StreamRowView: View {
    let stream: StreamInfo
    /// Passed on its own, as in StreamMappingRow
    let mapping: ChannelMappingInfo?
    @State private var hasSignal = false

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Image(systemName: stream.isConnected ? "antenna.radiowaves.left.and.right" : "antenna.radiowaves.left.and.right.slash")
                    .foregroundColor(stream.isConnected ? .green : .orange)
                    .font(.caption)

                Text(stream.name)
                    .font(.headline)

                Spacer()

                // Signal present indicator (green dot)
                if stream.isConnected {
                    Circle()
                        .fill(hasSignal ? Color.green : Color.gray.opacity(0.3))
                        .frame(width: 6, height: 6)
                        .shadow(color: hasSignal ? Color.green.opacity(0.5) : .clear, radius: 2)
                        .help(hasSignal ? localized("Audio signal detected") : localized("No audio signal"))
                }
            }

            HStack(spacing: 4) {
                Text(localized("%lldch", Int(stream.numChannels)))
                Text("\u{00B7}")
                Text(localized("%@kHz", kilohertzText(stream.sampleRate)))
                Text("\u{00B7}")
                Text(stream.encoding)

                Spacer()

                // Mini level indicator for first 2 channels
                if stream.isConnected && hasSignal {
                    MiniLevelIndicator()
                }
            }
            .font(.caption)
            .foregroundColor(.secondary)

            if let mapping {
                Text(directedRangeText(mapping, direction: stream.direction)
                     ?? localized("Channels %@", channelRangeText(start: mapping.deviceChannelStart,
                                                                  count: mapping.deviceChannelCount)))
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }
        }
        .padding(.vertical, 4)
        .voiceOver(label: stream.name, value: spokenStreamStatus(stream))
        .onAppear {
            startSignalUpdates()
        }
    }

    private func startSignalUpdates() {
        // Show signal based on connection state
        // Real implementation would query driver for actual audio levels
        hasSignal = stream.isConnected
    }

}

/// Mini level indicator for sidebar stream rows
/// Shows a static green bar when connected (real data would come from driver)
struct MiniLevelIndicator: View {
    var body: some View {
        HStack(spacing: 1) {
            ForEach(0..<2, id: \.self) { _ in
                RoundedRectangle(cornerRadius: 1)
                    .fill(Color.green.opacity(0.6))
                    .frame(width: 12, height: 4)
            }
        }
    }
}

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    StreamListView(selectedStreamID: .constant(nil))
        .environmentObject(DriverManager())
}
#endif
