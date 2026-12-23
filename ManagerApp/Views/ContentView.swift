//
// ContentView.swift
// AES67 Manager - Build #18
// Main window interface
//

import SwiftUI

struct ContentView: View {
    @EnvironmentObject var driverManager: DriverManager
    @State private var selectedStreamID: UUID?
    @State private var showChannelMapping = false
    @State private var showChannelDiagnostic = false

    var body: some View {
        NavigationSplitView {
            // Sidebar - Stream List
            StreamListView(selectedStreamID: $selectedStreamID)
                .frame(minWidth: 250)
        } detail: {
            // Main content area
            if let stream = driverManager.streams.first(where: { $0.id == selectedStreamID }) {
                StreamDetailView(stream: stream, mapping: stream.mapping)
                    .id(stream.id)  // the level meters are set up again for each stream
            } else {
                EmptyStateView()
            }
        }
        .navigationTitle("AES67 Audio Driver")
        .toolbar {
            ToolbarItemGroup {
                Button(action: { driverManager.showAddStreamSheet = true }) {
                    Label("Add Send Stream", systemImage: "plus")
                }

                Button(action: { driverManager.importSDPFile() }) {
                    Label("Import SDP", systemImage: "doc.badge.plus")
                }

                Divider()

                Button(action: { showChannelMapping = true }) {
                    Label("Channel Mapping", systemImage: "grid")
                }
                .help("Configure stream channel mappings")

                Button(action: { showChannelDiagnostic = true }) {
                    Label("Diagnostic", systemImage: "chart.bar.doc.horizontal")
                }
                .help("View 128-channel device map and diagnostics")

                Button(action: { driverManager.refreshStatus() }) {
                    Label("Refresh", systemImage: "arrow.clockwise")
                }

                Spacer()

                // Status indicator
                HStack(spacing: 4) {
                    Circle()
                        .fill(driverManager.isDriverLoaded ? Color.green : Color.red)
                        .frame(width: 8, height: 8)
                    Text(driverManager.isDriverLoaded ? localized("Driver Loaded") : localized("Driver Not Loaded"))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }
        }
        .sheet(isPresented: $driverManager.showAddStreamSheet) {
            AddStreamView()
                .environmentObject(driverManager)
        }
        .sheet(isPresented: $showChannelMapping) {
            ChannelMappingView(driverManager: driverManager)
                .frame(minWidth: 900, idealWidth: 900, minHeight: 600, idealHeight: 600)
        }
        .sheet(isPresented: $showChannelDiagnostic) {
            ChannelMapDiagnosticView()
                .environmentObject(driverManager)
        }
    }
}

/// Closes the sheet it is in. A sheet has no close button of its own.
struct DoneButton: View {
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        Button("Done") {
            dismiss()
        }
        .keyboardShortcut(.cancelAction)
    }
}

struct EmptyStateView: View {
    @EnvironmentObject var driverManager: DriverManager

    var body: some View {
        VStack(spacing: 20) {
            Image(systemName: "waveform.circle")
                .font(.system(size: 80))
                .foregroundColor(.secondary)
                .accessibilityHidden(true)

            Text(driverManager.streams.isEmpty ? localized("No Streams Added") : localized("No Stream Selected"))
                .font(.title2)
                .fontWeight(.medium)

            if driverManager.streams.isEmpty {
                Text("Add an AES67 stream to get started")
                    .foregroundColor(.secondary)
            }

            HStack(spacing: 16) {
                Button("Import SDP File") {
                    driverManager.importSDPFile()
                }
                .buttonStyle(.borderedProminent)

                Button("Add Send Stream") {
                    driverManager.showAddStreamSheet = true
                }
            }
            .padding(.top)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color(nsColor: .controlBackgroundColor))
    }
}

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    ContentView()
        .environmentObject(DriverManager())
}
#endif
