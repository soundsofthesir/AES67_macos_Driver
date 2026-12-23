//
// ChannelMappingView.swift
// AES67 Manager - Build #17
// Full 128-channel interactive mapping visualizer with simple/advanced modes
//

import SwiftUI

// MARK: - View Mode

enum ChannelViewMode: String, CaseIterable {
    case simple    // Only show used channels + next available
    case advanced  // Show all 128 channels (current behavior)

    var label: String {
        switch self {
        case .simple: return localized("Simple")
        case .advanced: return localized("Advanced")
        }
    }
}

struct ChannelMappingView: View {
    @ObservedObject var driverManager: DriverManager
    @State private var selectedChannel: Int? = nil
    @State private var selectedStreamID: UUID? = nil
    @State private var hoveredChannel: Int? = nil
    @State private var viewMode: ChannelViewMode = .simple
    @State private var gridDirection: StreamDirection = .receive
    @State private var showingClearConfirmation = false

    private let channelsPerRow = 16
    private let rows = 8

    var body: some View {
        VStack(spacing: 0) {
            // Header with view mode toggle
            headerView

            Divider()

            if !driverManager.overlaps.isEmpty {
                overlapWarning
                Divider()
            }

            // Content based on view mode
            Group {
                switch viewMode {
                case .simple:
                    simpleView
                case .advanced:
                    advancedGridView
                }
            }
            .frame(maxHeight: .infinity)
        }
        .background(Color(nsColor: .controlBackgroundColor))
        .confirmationDialog("Clear All Mappings", isPresented: $showingClearConfirmation) {
            Button("Clear All Mappings", role: .destructive) {
                driverManager.clearMappings(streamIDs: driverManager.streams.map(\.id))
            }
            Button("Cancel", role: .cancel) { }
        } message: {
            Text("All mappings will be removed from the app.")
        }
    }

    // MARK: - Header View

    private var headerView: some View {
        HStack {
            VStack(alignment: .leading, spacing: 4) {
                Text("Channel Mapping")
                    .font(.title2)
                    .fontWeight(.bold)

                // The Simple view has these counts in its summary
                if viewMode == .advanced {
                    Text(localized("Inputs: %1$lld/128, outputs: %2$lld/128",
                                   driverManager.usedInputCount, driverManager.usedOutputCount))
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                        .accessibilityLabel(localized("Inputs: %1$lld of 128, outputs: %2$lld of 128",
                                                      driverManager.usedInputCount, driverManager.usedOutputCount))
                }
            }

            Spacer()

            // View mode toggle
            Picker("View", selection: $viewMode) {
                ForEach(ChannelViewMode.allCases, id: \.self) { mode in
                    Text(mode.label).tag(mode)
                }
            }
            .pickerStyle(.segmented)
            .frame(width: 180)

            Spacer()
                .frame(width: 20)

            // Legend (only shown in advanced mode)
            if viewMode == .advanced {
                HStack(spacing: 16) {
                    LegendItem(color: .gray.opacity(0.2), label: localized("Available"))
                    LegendItem(color: .blue, label: localized("Assigned"))
                    LegendItem(color: .green, label: localized("Selected"))
                }
                .accessibilityHidden(true)  // each channel says what its colour means
            }

            DoneButton()
        }
        .padding()
    }

    private var overlapWarning: some View {
        HStack(alignment: .top, spacing: 8) {
            Image(systemName: "exclamationmark.triangle.fill")
                .foregroundColor(.orange)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                // About five lines, so that the mapping stays on screen
                if driverManager.overlaps.count > 5 {
                    ScrollView { overlapList }
                        .frame(height: 100)
                } else {
                    overlapList
                }
                Text(mappingOverlapFix)
                    .foregroundColor(.secondary)
            }
        }
        .font(.callout)
        .padding()
    }

    private var overlapList: some View {
        VStack(alignment: .leading, spacing: 4) {
            ForEach(driverManager.overlaps, id: \.key) { overlap in
                Text(overlap.text)
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    // MARK: - Simple View

    @ViewBuilder
    private var simpleView: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                // Summary Card
                summaryCard

                // Stream Assignments Section
                streamAssignmentsSection

                // Quick Actions Section
                quickActionsSection
            }
            .padding()
        }
    }

    private var summaryCard: some View {
        HStack(spacing: 24) {
            usedChannelsView(localized("Inputs"), count: driverManager.usedInputCount)

            Divider()
                .frame(height: 50)

            usedChannelsView(localized("Outputs"), count: driverManager.usedOutputCount)

            Divider()
                .frame(height: 50)

            // Streams Mapped
            VStack(alignment: .leading, spacing: 4) {
                Text("Streams Mapped")
                    .font(.caption)
                    .foregroundColor(.secondary)
                HStack(alignment: .firstTextBaseline, spacing: 4) {
                    Text("\(mappedStreamCount)")
                        .font(.system(size: 32, weight: .bold, design: .rounded))
                        .foregroundColor(.green)
                    Text("/ \(driverManager.streams.count)")
                        .font(.headline)
                        .foregroundColor(.secondary)
                }
            }
            .voiceOver(label: localized("Streams Mapped"), value: localized("%1$lld of %2$lld", mappedStreamCount, driverManager.streams.count))

            Spacer()
        }
        .padding()
        .background(Color(nsColor: .textBackgroundColor))
        .cornerRadius(12)
    }

    private func usedChannelsView(_ title: String, count: Int) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            Text(title)
                .font(.caption)
                .foregroundColor(.secondary)
            HStack(alignment: .firstTextBaseline, spacing: 4) {
                Text("\(count)")
                    .font(.system(size: 32, weight: .bold, design: .rounded))
                    .foregroundColor(.blue)
                Text("/ 128")
                    .font(.headline)
                    .foregroundColor(.secondary)
            }
        }
        .voiceOver(label: title, value: localized("%1$lld of %2$lld", count, deviceChannelLimit))
    }

    private var streamAssignmentsSection: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Stream Assignments")
                .font(.headline)

            if driverManager.streams.isEmpty {
                emptyStateView
            } else {
                ForEach(driverManager.streams) { stream in
                    SimpleStreamRow(
                        stream: stream,
                        mapping: stream.mapping,
                        color: colorForStream(stream),
                        onAutoMap: { autoMapStream(stream) },
                        onClearMapping: { clearMapping(for: stream) }
                    )
                }
            }
        }
    }

    private var emptyStateView: some View {
        VStack(spacing: 12) {
            Image(systemName: "waveform.path")
                .font(.system(size: 48))
                .foregroundColor(.secondary.opacity(0.5))
                .accessibilityHidden(true)

            Text("No Streams Added")
                .font(.headline)
                .foregroundColor(.secondary)

            Text("Add streams from the Stream List to begin mapping channels.")
                .font(.subheadline)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.center)
        }
        .frame(maxWidth: .infinity)
        .padding(40)
        .background(Color(nsColor: .textBackgroundColor))
        .cornerRadius(12)
    }

    private var quickActionsSection: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Quick Actions")
                .font(.headline)

            HStack(spacing: 12) {
                Button(action: autoMapAllStreams) {
                    HStack {
                        Image(systemName: "wand.and.stars")
                            .accessibilityHidden(true)
                        Text("Auto-Map All Streams")
                    }
                    .frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent)
                .disabled(unmappedStreamCount == 0)

                Button(action: { showingClearConfirmation = true }) {
                    HStack {
                        Image(systemName: "trash")
                            .accessibilityHidden(true)
                        Text("Clear All Mappings")
                    }
                    .frame(maxWidth: .infinity)
                }
                .buttonStyle(.bordered)
                .foregroundColor(.red)
                .disabled(mappedStreamCount == 0)

                Button(action: { viewMode = .advanced }) {
                    HStack {
                        Image(systemName: "square.grid.3x3")
                            .accessibilityHidden(true)
                        Text("Advanced View")
                    }
                    .frame(maxWidth: .infinity)
                }
                .buttonStyle(.bordered)
            }

            // Info text
            if unmappedStreamCount > 0 {
                HStack {
                    Image(systemName: "info.circle")
                        .foregroundColor(.blue)
                        .accessibilityHidden(true)
                    Text(localized("%lld streams not yet mapped. Click 'Auto-Map All' to assign channels automatically.",
                                   unmappedStreamCount))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
                .padding(.top, 4)
            }
        }
    }

    // MARK: - Advanced Grid View (Original Implementation)

    private var advancedGridView: some View {
        HStack(alignment: .top, spacing: 20) {
            // Channel Grid
            ScrollViewReader { proxy in
                ScrollView {
                    VStack(alignment: .leading, spacing: 12) {
                        HStack {
                            Text("128-Channel Device Layout")
                                .font(.headline)
                            Spacer()
                            DirectionPicker(direction: $gridDirection)
                        }

                        channelGridView(proxy)

                        channelInfoBar
                    }
                    .padding(.horizontal)
                }
            }
            .frame(maxWidth: .infinity)

            Divider()

            // Stream List & Controls
            VStack(alignment: .leading, spacing: 12) {
                Text("Streams")
                    .font(.headline)

                streamListView  // takes the height that the controls leave

                if let stream = selectedStream {
                    mappingControlsView(for: stream)
                }
            }
            .frame(width: 280)
            .padding()
        }
    }

    // MARK: - Channel Grid View

    /// `proxy` scrolls to the channel that the arrow keys choose
    private func channelGridView(_ proxy: ScrollViewProxy) -> some View {
        VStack(spacing: 2) {
            ForEach(0..<rows, id: \.self) { row in
                HStack(spacing: 2) {
                    // Row label
                    Text("\(row * channelsPerRow)")
                        .font(.system(size: 10, design: .monospaced))
                        .foregroundColor(.secondary)
                        .frame(width: 30, alignment: .trailing)
                        .accessibilityHidden(true)

                    // Channel cells
                    ForEach(0..<channelsPerRow, id: \.self) { col in
                        let channelNum = row * channelsPerRow + col
                        ChannelCell(
                            channelNumber: channelNum,
                            mapping: mappingForChannel(channelNum),
                            isSelected: selectedChannel == channelNum,
                            isHovered: hoveredChannel == channelNum,
                            selectedStreamName: isChannelInSelectedStream(channelNum) ? selectedStream?.name : nil
                        )
                        .selectable(isSelected: selectedChannel == channelNum) {
                            handleChannelTap(channelNum)
                        }
                        .onHover { hovering in
                            hoveredChannel = hovering ? channelNum : nil
                        }
                    }
                }
                .id(gridRowID(row))
            }

            // Column labels
            HStack(spacing: 2) {
                Spacer()
                    .frame(width: 30)

                ForEach(0..<channelsPerRow, id: \.self) { col in
                    Text("\(col)")
                        .font(.system(size: 9, design: .monospaced))
                        .foregroundColor(.secondary)
                        .frame(maxWidth: .infinity)
                }
            }
            .accessibilityHidden(true)
        }
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Device Channels")
        .padding(8)
        .background(Color(nsColor: .textBackgroundColor))
        .cornerRadius(8)
        .arrowKeySelection(selected: selectedChannel, count: deviceChannelLimit, columns: channelsPerRow) {
            hoveredChannel = nil  // the info bar shows the selected channel
            handleChannelTap($0)
            proxy.scrollTo(gridRowID($0 / channelsPerRow))
        }
    }

    /// Not the number alone: the channel cells have those as their IDs
    private func gridRowID(_ row: Int) -> String { "row \(row)" }

    // MARK: - Channel Info Bar

    private var channelInfoBar: some View {
        HStack {
            if let channel = hoveredChannel ?? selectedChannel {
                Text(localized("Channel %lld", channel))
                    .font(.system(.body, design: .monospaced))
                    .fontWeight(.semibold)

                if let mapping = mappingForChannel(channel) {
                    Text("*")
                        .foregroundColor(.secondary)
                        .accessibilityHidden(true)
                    Text(mapping.streamName)
                        .foregroundColor(.blue)
                    Text(localized("(Stream Ch %lld)", channel - Int(mapping.deviceChannelStart)))
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .accessibilityLabel(localized("Stream channel %lld", channel - Int(mapping.deviceChannelStart)))
                } else {
                    Text("*")
                        .foregroundColor(.secondary)
                        .accessibilityHidden(true)
                    Text("Available")
                        .foregroundColor(.secondary)
                }
            } else {
                Text("Hover over a channel for details")
                    .foregroundColor(.secondary)
                    .accessibilityLabel("Select a channel for details")
            }

            Spacer()
        }
        .padding(8)
        .background(Color(nsColor: .controlBackgroundColor))
        .cornerRadius(6)
    }

    // MARK: - Stream List View

    private var streamListView: some View {
        ScrollViewReader { proxy in
            ScrollView {
                VStack(spacing: 8) {
                    ForEach(driverManager.streams) { stream in
                        StreamMappingRow(
                            stream: stream,
                            mapping: stream.mapping,
                            isSelected: selectedStreamID == stream.id,
                            color: colorForStream(stream)
                        )
                        .selectable(isSelected: selectedStreamID == stream.id) {
                            selectStream(stream)
                        }
                    }
                }
            }
            .arrowKeySelection(selected: driverManager.streams.firstIndex { $0.id == selectedStreamID },
                               count: driverManager.streams.count) { index in
                let stream = driverManager.streams[index]
                selectStream(stream)
                proxy.scrollTo(stream.id)
            }
        }
    }

    private func selectStream(_ stream: StreamInfo) {
        selectedStreamID = stream.id
        gridDirection = stream.direction ?? gridDirection
    }

    // MARK: - Mapping Controls

    private func mappingControlsView(for stream: StreamInfo) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            Divider()

            Text("Map Stream")
                .font(.headline)

            VStack(alignment: .leading, spacing: 8) {
                Text(stream.name)
                    .font(.subheadline)
                    .fontWeight(.medium)
                    .lineLimit(2)

                Text(localized("%lld channels", Int(stream.numChannels)))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if let mapping = stream.mapping {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Current Mapping:")
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Text(directedRangeText(mapping, direction: stream.direction)
                         ?? localized("Device Ch %@", channelRangeText(start: mapping.deviceChannelStart,
                                                                       count: mapping.deviceChannelCount)))
                        .font(.system(.body, design: .monospaced))
                        .accessibilityLabel(spokenMapping(mapping, direction: stream.direction))
                }
                .padding(8)
                .background(Color.blue.opacity(0.1))
                .cornerRadius(6)

                Button("Clear Mapping") {
                    clearMapping(for: stream)
                }
                .buttonStyle(.bordered)
            } else {
                Button("Auto-Assign Channels") {
                    autoAssignChannels(for: stream)
                }
                .buttonStyle(.borderedProminent)
            }
        }
        .padding(12)
        .background(Color(nsColor: .controlBackgroundColor))
        .cornerRadius(8)
    }

    // MARK: - Computed Properties

    /// The selected stream as it is now, so that a new or cleared mapping shows
    private var selectedStream: StreamInfo? {
        driverManager.streams.first { $0.id == selectedStreamID }
    }

    private var mappedStreamCount: Int {
        driverManager.streams.filter { $0.mapping != nil }.count
    }

    private var unmappedStreamCount: Int {
        driverManager.streams.filter { $0.mapping == nil }.count
    }

    // MARK: - Helper Functions

    private func mappingForChannel(_ channel: Int) -> ChannelMappingInfo? {
        streamOnChannel(channel, direction: gridDirection, streams: driverManager.streams)?.mapping
    }

    private func isChannelInSelectedStream(_ channel: Int) -> Bool {
        guard let stream = selectedStream else { return false }
        return streamOnChannel(channel, direction: gridDirection, streams: [stream]) != nil
    }

    private func colorForStream(_ stream: StreamInfo) -> Color {
        // Generate consistent color based on stream ID
        let hash = stream.id.hashValue
        let hue = Double(abs(hash) % 360) / 360.0
        return Color(hue: hue, saturation: 0.6, brightness: 0.8)
    }

    private func handleChannelTap(_ channel: Int) {
        selectedChannel = channel
    }

    private func autoAssignChannels(for stream: StreamInfo) {
        driverManager.autoAssignMappings(streamIDs: [stream.id])
    }

    private func autoMapStream(_ stream: StreamInfo) {
        // Same as autoAssignChannels but called from simple view
        autoAssignChannels(for: stream)
    }

    private func clearMapping(for stream: StreamInfo) {
        driverManager.clearMappings(streamIDs: [stream.id])
    }

    private func autoMapAllStreams() {
        // Auto-map all unmapped streams in order
        let unmapped = driverManager.streams.filter { $0.mapping == nil }
        driverManager.autoAssignMappings(streamIDs: unmapped.map(\.id))
    }
}

// MARK: - Direction Picker

/// Whether a channel grid shows the device's inputs or its outputs
struct DirectionPicker: View {
    @Binding var direction: StreamDirection

    var body: some View {
        Picker("Direction", selection: $direction) {
            Text("Inputs").tag(StreamDirection.receive)
            Text("Outputs").tag(StreamDirection.send)
        }
        .pickerStyle(.segmented)
        .labelsHidden()
        .frame(width: 180)
    }
}

// MARK: - Simple Stream Row

struct SimpleStreamRow: View {
    let stream: StreamInfo
    /// Passed on its own, as in StreamMappingRow
    let mapping: ChannelMappingInfo?
    let color: Color
    let onAutoMap: () -> Void
    let onClearMapping: () -> Void

    var body: some View {
        HStack(spacing: 12) {
            // Color indicator
            Circle()
                .fill(color)
                .frame(width: 12, height: 12)

            // Stream info
            VStack(alignment: .leading, spacing: 4) {
                Text(stream.name)
                    .font(.subheadline)
                    .fontWeight(.medium)
                    .lineLimit(1)

                HStack(spacing: 8) {
                    // Channel count
                    Label(localized("%lld ch", Int(stream.numChannels)), systemImage: "waveform")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    // Mapping status
                    if let mapping {
                        let range = channelRangeText(start: mapping.deviceChannelStart,
                                                     count: mapping.deviceChannelCount)
                        Label(directedRangeText(mapping, direction: stream.direction) ?? localized("Ch %@", range),
                              systemImage: "checkmark.circle.fill")
                            .font(.caption)
                            .foregroundColor(.green)
                    } else {
                        Label("Not mapped", systemImage: "exclamationmark.circle")
                            .font(.caption)
                            .foregroundColor(.orange)
                    }
                }
            }
            .voiceOver(label: stream.name, value: spokenMappingRow(channels: stream.numChannels, mapping: mapping,
                                                                      direction: stream.direction))

            Spacer()

            // Actions
            if mapping != nil {
                Button(action: onClearMapping) {
                    Image(systemName: "xmark.circle")
                        .foregroundColor(.secondary)
                }
                .buttonStyle(.plain)
                .help("Clear mapping")
                .accessibilityLabel("Clear mapping")
            } else {
                Button("Auto-Map", action: onAutoMap)
                    .buttonStyle(.bordered)
                    .controlSize(.small)
            }
        }
        .padding(12)
        .background(Color(nsColor: .textBackgroundColor))
        .cornerRadius(8)
        .overlay(
            RoundedRectangle(cornerRadius: 8)
                .strokeBorder(mapping != nil ? Color.green.opacity(0.3) : Color.orange.opacity(0.3), lineWidth: 1)
        )
    }
}

// MARK: - Channel Cell

struct ChannelCell: View {
    let channelNumber: Int
    let mapping: ChannelMappingInfo?
    let isSelected: Bool
    let isHovered: Bool
    /// Nil when the selected stream does not use this channel
    let selectedStreamName: String?

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 3)
                .fill(backgroundColor)
                .overlay(
                    RoundedRectangle(cornerRadius: 3)
                        .strokeBorder(borderColor, lineWidth: borderWidth)
                )

            if isHovered || isSelected {
                Text("\(channelNumber)")
                    .font(.system(size: 8, design: .monospaced))
                    .foregroundColor(.white)
            }
        }
        .frame(height: 28)
        .help(localized("Channel %lld", channelNumber) + (mapping.map { " - \($0.streamName)" } ?? ""))
        .voiceOver(label: localized("Channel %lld", channelNumber),
                   value: spokenDeviceChannel(streamName: mapping?.streamName, selectedStreamName: selectedStreamName))
    }

    private var backgroundColor: Color {
        if isSelected {
            return .green.opacity(0.8)
        } else if selectedStreamName != nil {
            return .green.opacity(0.4)
        } else if mapping != nil {
            return .blue.opacity(0.6)
        } else if isHovered {
            return .gray.opacity(0.3)
        } else {
            return .gray.opacity(0.15)
        }
    }

    private var borderColor: Color {
        if isSelected || isHovered {
            return .white.opacity(0.5)
        } else {
            return .clear
        }
    }

    private var borderWidth: CGFloat {
        isSelected ? 2 : (isHovered ? 1 : 0)
    }
}

// MARK: - Stream Mapping Row

struct StreamMappingRow: View {
    let stream: StreamInfo
    /// Passed on its own: two StreamInfo values with the same id are equal, so
    /// SwiftUI may not redraw the row when only the mapping in it changes
    let mapping: ChannelMappingInfo?
    let isSelected: Bool
    let color: Color

    var body: some View {
        HStack(spacing: 8) {
            Circle()
                .fill(color)
                .frame(width: 12, height: 12)

            VStack(alignment: .leading, spacing: 2) {
                Text(stream.name)
                    .font(.subheadline)
                    .fontWeight(isSelected ? .semibold : .regular)
                    .lineLimit(1)

                if let mapping {
                    Text(directedRangeText(mapping, direction: stream.direction)
                         ?? localized("Ch %@", channelRangeText(start: mapping.deviceChannelStart,
                                                                count: mapping.deviceChannelCount)))
                        .font(.caption)
                        .foregroundColor(.secondary)
                } else {
                    Text("Not mapped")
                        .font(.caption)
                        .foregroundColor(.orange)
                }
            }

            Spacer()

            Text("\(stream.numChannels)")
                .font(.caption)
                .foregroundColor(.secondary)
        }
        .padding(8)
        .background(isSelected ? Color.blue.opacity(0.15) : Color.clear)
        .cornerRadius(6)
        .overlay(
            RoundedRectangle(cornerRadius: 6)
                .strokeBorder(isSelected ? Color.blue : Color.clear, lineWidth: 1)
        )
        .voiceOver(label: stream.name, value: spokenMappingRow(channels: stream.numChannels, mapping: mapping,
                                                                  direction: stream.direction))
    }
}

// MARK: - Legend Item

struct LegendItem: View {
    let color: Color
    let label: String

    var body: some View {
        HStack(spacing: 4) {
            RoundedRectangle(cornerRadius: 2)
                .fill(color)
                .frame(width: 12, height: 12)
            Text(label)
                .font(.caption)
                .foregroundColor(.secondary)
        }
    }
}

// MARK: - Preview

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    ChannelMappingView(driverManager: DriverManager())
        .frame(width: 900, height: 600)
}
#endif
