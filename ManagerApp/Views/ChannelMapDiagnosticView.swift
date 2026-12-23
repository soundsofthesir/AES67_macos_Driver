//
// ChannelMapDiagnosticView.swift
// AES67 Manager - Build #18
// Channel Mapping Diagnostic and Visualization Tool
//

import SwiftUI
import AppKit
import UniformTypeIdentifiers

struct ChannelMapDiagnosticView: View {
    @EnvironmentObject var driverManager: DriverManager
    @State private var selectedChannel: Int? = nil
    @State private var gridDirection: StreamDirection = .receive

    // Visual grid configuration
    private let columns = 16  // 16 columns × 8 rows = 128 channels
    private let channelSize: CGFloat = 40

    var body: some View {
        VStack(alignment: .leading, spacing: 20) {
            // Header
            HStack {
                VStack(alignment: .leading) {
                    Text("Channel Mapping Diagnostic")
                        .font(.title)
                        .fontWeight(.semibold)

                    Text("128-channel device visualization")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Spacer()

                // Statistics
                VStack(alignment: .trailing, spacing: 4) {
                    Text(localized("Inputs: %lld/128", driverManager.usedInputCount))
                        .font(.callout)
                        .accessibilityLabel(localized("Inputs: %lld of 128", driverManager.usedInputCount))
                    Text(localized("Outputs: %lld/128", driverManager.usedOutputCount))
                        .font(.callout)
                        .accessibilityLabel(localized("Outputs: %lld of 128", driverManager.usedOutputCount))
                }
                .padding(.horizontal)

                Button("Export Map") {
                    exportChannelMap()
                }
                .buttonStyle(.bordered)

                DoneButton()
            }
            .padding()

            Divider()

            ScrollView {
                VStack(alignment: .leading, spacing: 20) {
                    // Channel grid
                    channelGridView

                    Divider()

                    // Stream assignments
                    streamAssignmentsView

                    // Selected channel info
                    if let channel = selectedChannel {
                        Divider()
                        selectedChannelInfoView(channel: channel)
                    }
                }
                .padding()
            }
        }
        .frame(minWidth: 900, idealWidth: 900, minHeight: 600, idealHeight: 600)
    }

    // MARK: - Channel Grid View

    private var channelGridView: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Device Channel Map (0-127)")
                .font(.headline)

            Text("Click a channel to see details")
                .font(.caption)
                .foregroundColor(.secondary)

            DirectionPicker(direction: $gridDirection)

            LazyVGrid(columns: Array(repeating: GridItem(.fixed(channelSize), spacing: 2), count: columns), spacing: 2) {
                ForEach(0..<128, id: \.self) { channel in
                    channelBox(for: channel)
                        .selectable(isSelected: selectedChannel == channel) {
                            selectedChannel = channel
                        }
                }
            }
            .accessibilityElement(children: .contain)
            .accessibilityLabel("Device Channel Map")
            .arrowKeySelection(selected: selectedChannel, count: deviceChannelLimit, columns: columns) {
                selectedChannel = $0
            }

            // Legend
            HStack(spacing: 20) {
                legendItem(color: .gray, label: localized("Unassigned"))
                legendItem(color: streamColor(.receive), label: localized("Input Stream"))
                legendItem(color: streamColor(.send), label: localized("Output Stream"))
                if hasUnknownDirection {
                    legendItem(color: streamColor(nil), label: localized("Direction Unknown"))
                }
                legendItem(color: .yellow, label: localized("Selected"))
            }
            .padding(.top, 10)
            .accessibilityHidden(true)  // each channel says its stream and direction
        }
    }

    private func channelBox(for channel: Int) -> some View {
        let streamInfo = getStreamForChannel(channel)
        let isSelected = selectedChannel == channel
        let color: Color = {
            if isSelected {
                return .yellow
            } else if let info = streamInfo {
                return streamColor(info.direction)
            } else {
                return .gray
            }
        }()

        return ZStack {
            RoundedRectangle(cornerRadius: 4)
                .fill(color.opacity(0.3))
                .overlay(
                    RoundedRectangle(cornerRadius: 4)
                        .stroke(color, lineWidth: isSelected ? 2 : 1)
                )

            Text("\(channel)")
                .font(.system(size: 10, weight: isSelected ? .bold : .regular))
                .foregroundColor(.primary)
        }
        .frame(width: channelSize, height: channelSize)
        .help(streamInfo?.name ?? localized("Unassigned"))
        .voiceOver(label: localized("Channel %lld", channel), value: spokenDiagnosticChannel(streamInfo))
    }

    private func legendItem(color: Color, label: String) -> some View {
        HStack(spacing: 4) {
            RoundedRectangle(cornerRadius: 2)
                .fill(color.opacity(0.3))
                .frame(width: 16, height: 16)
                .overlay(
                    RoundedRectangle(cornerRadius: 2)
                        .stroke(color, lineWidth: 1)
                )
            Text(label)
                .font(.caption)
        }
    }

    // MARK: - Stream Assignments View

    private var streamAssignmentsView: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Stream Channel Assignments")
                .font(.headline)

            if driverManager.streams.isEmpty {
                Text("No streams configured")
                    .foregroundColor(.secondary)
                    .italic()
            } else {
                ForEach(driverManager.streams) { stream in
                    streamAssignmentRow(for: stream)
                }
            }
        }
    }

    private func streamAssignmentRow(for stream: StreamInfo) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text(stream.name)
                    .font(.subheadline)
                    .fontWeight(.medium)

                Spacer()

                Text(localized("%lld channels", Int(stream.numChannels)))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if let mapping = stream.mapping {
                HStack {
                    Text("Device Channels:")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Text(directedRangeText(mapping, direction: stream.direction)
                         ?? channelRangeText(start: mapping.deviceChannelStart, count: mapping.deviceChannelCount))
                        .font(.caption)
                        .fontWeight(.medium)
                        .accessibilityLabel(spokenDirectedRange(mapping, direction: stream.direction)
                                            ?? spokenChannelRange(start: mapping.deviceChannelStart,
                                                                  count: mapping.deviceChannelCount))

                    Spacer()

                    Text("Stream Channels:")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Text(channelRangeText(start: 0, count: mapping.streamChannelCount))
                        .font(.caption)
                        .fontWeight(.medium)
                        .accessibilityLabel(spokenChannelRange(start: 0, count: mapping.streamChannelCount))
                }
            } else {
                Text("No mapping configured")
                    .font(.caption)
                    .foregroundColor(.orange)
            }
        }
        .padding()
        .background(Color.secondary.opacity(0.1))
        .cornerRadius(8)
    }

    // MARK: - Selected Channel Info

    private func selectedChannelInfoView(channel: Int) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            Text(localized("Channel %lld Details", channel))
                .font(.headline)

            if let streamInfo = getStreamForChannel(channel) {
                VStack(alignment: .leading, spacing: 6) {
                    infoRow(label: localized("Stream"), value: streamInfo.name)
                    if let direction = streamInfo.direction {
                        infoRow(label: localized("Direction"), value: direction == .receive ? localized("Input (Receive)") : localized("Output (Transmit)"))
                    }
                    infoRow(label: localized("Stream Address"), value: "\(streamInfo.multicastIP):\(streamInfo.port)")

                    if let mapping = streamInfo.mapping {
                        let streamCh = channel - Int(mapping.deviceChannelStart)
                        infoRow(label: localized("Stream Channel"), value: "\(streamCh)")
                        infoRow(label: localized("Total Channels"), value: "\(mapping.streamChannelCount)")
                    }
                }
                .padding()
                .background(streamColor(streamInfo.direction).opacity(0.1))
                .cornerRadius(8)
            } else {
                Text("This channel is unassigned")
                    .foregroundColor(.secondary)
                    .italic()
                    .padding()
            }
        }
    }

    private func infoRow(label: String, value: String) -> some View {
        HStack {
            Text("\(label):")
                .font(.caption)
                .foregroundColor(.secondary)
                .frame(width: 120, alignment: .leading)

            Text(value)
                .font(.caption)
                .fontWeight(.medium)
        }
        .voiceOver(label: label, value: value)
    }

    // MARK: - Helper Functions

    private func getStreamForChannel(_ channel: Int) -> StreamInfo? {
        streamOnChannel(channel, direction: gridDirection, streams: driverManager.streams)
    }

    /// The colour of a stream's channels, in the grid and in the legend
    private func streamColor(_ direction: StreamDirection?) -> Color {
        switch direction {
        case .receive: return .blue
        case .send: return .green
        case nil: return .primary
        }
    }

    private var hasUnknownDirection: Bool {
        driverManager.streams.contains { $0.mapping != nil && $0.direction == nil }
    }

    private func exportChannelMap() {
        var mappingData: [String: Any] = [:]
        mappingData["totalInputs"] = deviceChannelLimit
        mappingData["totalOutputs"] = deviceChannelLimit
        mappingData["usedInputs"] = driverManager.usedInputCount
        mappingData["usedOutputs"] = driverManager.usedOutputCount

        var streams: [[String: Any]] = []
        for stream in driverManager.streams {
            if let mapping = stream.mapping {
                streams.append([
                    "name": stream.name,
                    "direction": stream.direction?.rawValue ?? "unknown",
                    "deviceChannelStart": mapping.deviceChannelStart,
                    "deviceChannelCount": mapping.deviceChannelCount,
                    "streamChannelCount": mapping.streamChannelCount
                ])
            }
        }
        mappingData["streams"] = streams

        guard let data = try? JSONSerialization.data(withJSONObject: mappingData, options: .prettyPrinted) else {
            return
        }

        let panel = NSSavePanel()
        panel.allowedContentTypes = [UTType.json]
        panel.nameFieldStringValue = "AES67_ChannelMap.json"
        panel.message = localized("Export channel mapping")

        panel.begin { response in
            if response == .OK, let url = panel.url {
                do {
                    try data.write(to: url, options: .atomic)
                } catch {
                    driverManager.showAlert(title: localized("Channel Map Not Exported"),
                                            message: error.localizedDescription)
                }
            }
        }
    }
}

// MARK: - Preview

struct ChannelMapDiagnosticView_Previews: PreviewProvider {
    static var previews: some View {
        ChannelMapDiagnosticView()
            .environmentObject(DriverManager())
    }
}
