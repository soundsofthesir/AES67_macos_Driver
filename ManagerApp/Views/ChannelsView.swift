import SwiftUI

/// The device's inputs and outputs, each with its stream
struct ChannelsView: View {
    let streams: [StreamReading]
    let select: (String) -> Void

    var body: some View {
        ScrollView {
            HStack(alignment: .top, spacing: 32) {
                side(localized("Inputs"), .receive)
                side(localized("Outputs"), .send)
            }
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }

    private func side(_ title: String, _ direction: StreamDirection) -> some View {
        LazyVStack(alignment: .leading, spacing: 0) {
            Text(title)
                .font(.headline)
                .accessibilityAddTraits(.isHeader)
                .padding(.bottom, 8)
            ForEach(channelBlocks(streams, direction: direction)) { block in
                Divider()
                ChannelBlockRow(block: block, select: select)
            }
        }
        .frame(maxWidth: .infinity)
    }
}

private struct ChannelBlockRow: View {
    let block: ChannelBlock
    let select: (String) -> Void
    @ScaledMetric private var rangeWidth: CGFloat = 72

    var body: some View {
        HStack(spacing: 12) {
            Text(block.channels.text)
                .monospacedDigit()
                .frame(width: rangeWidth, alignment: .leading)
                .accessibilityLabel(block.channels.spokenText)
            if let id = block.streamID, let name = block.name {
                // Not the link style, which wraps a long name
                Button(name) { select(id) }
                    .buttonStyle(.plain)
                    .foregroundColor(Color(nsColor: .linkColor))
                    .help(name)
            } else {
                Text("Free").foregroundColor(.secondary)
            }
            Spacer(minLength: 0)
        }
        .lineLimit(1)
        .padding(.vertical, 7)
        .accessibilityElement(children: .combine)
    }
}
