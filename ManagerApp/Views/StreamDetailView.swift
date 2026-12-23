//
// StreamDetailView.swift
// AES67 Manager - Build #15
// Detailed view of a stream's information with audio level meters
//

import SwiftUI

struct StreamDetailView: View {
    let stream: StreamInfo
    /// Passed on its own, as in StreamMappingRow
    let mapping: ChannelMappingInfo?
    @State private var showExpandedMeters = false
    @AppStorage("showDetailedStats") private var showDetailedStats = true
    @AppStorage("showChannelViz") private var showChannelViz = true

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                // Header with signal indicator
                HStack {
                    VStack(alignment: .leading, spacing: 8) {
                        HStack(spacing: 12) {
                            Text(stream.name)
                                .font(.largeTitle)
                                .fontWeight(.bold)

                            // Compact signal indicator in header
                            StreamSignalIndicator(stream: stream)
                        }

                        if let description = stream.description, !description.isEmpty {
                            Text(description)
                                .font(.subheadline)
                                .foregroundColor(.secondary)
                        }
                    }

                    Spacer()

                    StatusBadge(isConnected: stream.isConnected)
                }

                Divider()

                // Audio Levels Section - NEW
                StreamAudioStatusPanel(stream: stream)

                // Network Information
                GroupBox("Network") {
                    InfoRow(label: localized("Multicast IP"), value: stream.multicastIP)
                    InfoRow(label: localized("Port"), value: "\(stream.port)")
                    if let sourceIP = stream.sourceIP {
                        InfoRow(label: localized("Source IP"), value: sourceIP)
                    }
                    InfoRow(label: localized("TTL"), value: "\(stream.ttl)")
                }

                // Audio Format
                GroupBox("Audio Format") {
                    InfoRow(label: localized("Encoding"), value: stream.encoding)
                    InfoRow(label: localized("Sample Rate"), value: localized("%@ Hz", "\(stream.sampleRate)"))
                    InfoRow(label: localized("Channels"), value: "\(stream.numChannels)")
                    InfoRow(label: localized("Payload Type"), value: "\(stream.payloadType)")
                    if let bitrate = stream.bitrate {
                        InfoRow(label: localized("Bitrate"), value: formatBitrate(bitrate))
                    }
                }

                // Channel Mapping
                if let mapping {
                    GroupBox("Channel Mapping") {
                        InfoRow(label: localized("Device Channels"),
                               value: directedRangeText(mapping, direction: stream.direction)
                                   ?? channelRangeText(start: mapping.deviceChannelStart,
                                                       count: mapping.deviceChannelCount),
                               spokenValue: spokenDirectedRange(mapping, direction: stream.direction)
                                   ?? spokenChannelRange(start: mapping.deviceChannelStart,
                                                         count: mapping.deviceChannelCount))
                        InfoRow(label: localized("Stream Channels"), value: channelRangeText(start: 0, count: mapping.streamChannelCount),
                               spokenValue: spokenChannelRange(start: 0, count: mapping.streamChannelCount))

                        // Visual channel map (controlled by Settings toggle)
                        if showChannelViz {
                            ChannelMapVisualization(mapping: mapping)
                                .padding(.top, 8)
                                .accessibilityHidden(true)  // the Device Channels row says the same
                        }
                    }
                }

                // Statistics (controlled by Settings toggle)
                if showDetailedStats, let stats = stream.statistics {
                    GroupBox("Statistics") {
                        InfoRow(label: localized("Packets Received"), value: formatNumber(stats.packetsReceived))
                        InfoRow(label: localized("Packets Lost"), value: formatNumber(stats.packetsLost))
                        InfoRow(label: localized("Loss Rate"), value: String(format: "%.2f%%", stats.lossPercentage))
                        InfoRow(label: localized("Bytes Received"), value: formatBytes(stats.bytesReceived))

                        if stats.underruns > 0 {
                            InfoRow(label: localized("Underruns"), value: "\(stats.underruns)")
                                .foregroundColor(.orange)
                        }
                        if stats.overruns > 0 {
                            InfoRow(label: localized("Overruns"), value: "\(stats.overruns)")
                                .foregroundColor(.orange)
                        }
                    }
                }

                // PTP Sync
                if stream.ptpDomain >= 0 {
                    GroupBox("PTP Synchronization") {
                        InfoRow(label: localized("Domain"), value: "\(stream.ptpDomain)")
                    }
                }

                Spacer()
            }
            .padding(24)
        }
        .background(Color(nsColor: .controlBackgroundColor))
    }

    private func formatBitrate(_ bitrate: UInt64) -> String {
        if bitrate >= 1_000_000 {
            return localized("%@ Mbps", String(format: "%.1f", Double(bitrate) / 1_000_000.0))
        } else {
            return localized("%@ kbps", String(format: "%.0f", Double(bitrate) / 1_000.0))
        }
    }

    private func formatNumber(_ num: UInt64) -> String {
        let formatter = NumberFormatter()
        formatter.numberStyle = .decimal
        return formatter.string(from: NSNumber(value: num)) ?? "\(num)"
    }

    private func formatBytes(_ bytes: UInt64) -> String {
        let formatter = ByteCountFormatter()
        formatter.countStyle = .binary
        return formatter.string(fromByteCount: Int64(bytes))
    }
}

struct StatusBadge: View {
    let isConnected: Bool

    var body: some View {
        HStack(spacing: 6) {
            Circle()
                .fill(isConnected ? Color.green : Color.orange)
                .frame(width: 10, height: 10)
            Text(isConnected ? localized("Connected") : localized("Waiting"))
                .font(.callout)
                .fontWeight(.medium)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
        .background(
            RoundedRectangle(cornerRadius: 12)
                .fill(isConnected ? Color.green.opacity(0.1) : Color.orange.opacity(0.1))
        )
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Status")
        .accessibilityValue(isConnected ? localized("Connected") : localized("Waiting"))
    }
}

// MARK: - Stream Signal Indicator

/// Compact signal indicator for stream headers showing signal presence
/// Displays stable state based on connection status.
/// Real driver integration would query actual audio levels.
struct StreamSignalIndicator: View {
    let stream: StreamInfo

    private var hasSignal: Bool {
        stream.isConnected
    }

    var body: some View {
        HStack(spacing: 4) {
            Circle()
                .fill(hasSignal ? Color.green : Color.gray.opacity(0.4))
                .frame(width: 8, height: 8)
                .shadow(color: hasSignal ? Color.green.opacity(0.6) : .clear, radius: 3)

            Text(hasSignal ? localized("Signal") : localized("No Signal"))
                .font(.caption2)
                .foregroundColor(hasSignal ? .green : .secondary)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .background(
            RoundedRectangle(cornerRadius: 6)
                .fill(hasSignal ? Color.green.opacity(0.1) : Color.gray.opacity(0.1))
        )
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Signal")
        .accessibilityValue(hasSignal ? localized("Present") : localized("None"))
    }
}

struct InfoRow: View {
    let label: String
    let value: String
    var spokenValue: String?

    var body: some View {
        HStack {
            Text(label)
                .foregroundColor(.secondary)
            Spacer()
            Text(value)
                .fontWeight(.medium)
        }
        .padding(.vertical, 2)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(label)
        .accessibilityValue(spokenValue ?? value)
    }
}

struct ChannelMapVisualization: View {
    let mapping: ChannelMappingInfo

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("Device Channel Allocation")
                .font(.caption)
                .foregroundColor(.secondary)

            HStack(spacing: 2) {
                // Show 16 blocks representing channels 0-15, 16-31, etc.
                ForEach(0..<8) { block in
                    let blockStart = block * 16
                    let blockEnd = blockStart + 16
                    let mappingEnd = channelRangeEnd(start: mapping.deviceChannelStart,
                                                     count: mapping.deviceChannelCount)
                    let isUsed = blockStart < mappingEnd && blockEnd > Int(mapping.deviceChannelStart)

                    RoundedRectangle(cornerRadius: 2)
                        .fill(isUsed ? Color.blue : Color.gray.opacity(0.2))
                        .frame(height: 20)
                        .overlay(
                            Text("\(blockStart)")
                                .font(.system(size: 8))
                                .foregroundColor(isUsed ? .white : .secondary)
                        )
                }
            }
        }
    }
}

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview {
    StreamDetailView(stream: StreamInfo.example, mapping: StreamInfo.example.mapping)
}
#endif
