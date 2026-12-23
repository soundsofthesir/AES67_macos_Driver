import SwiftUI

struct StreamPane: View {
    let stream: StreamReading
    let streams: [StreamReading]
    let lastFault: FaultRecord?
    let isAdvanced: Bool
    /// To copy. Nil without one.
    let sdp: String?

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                HStack(alignment: .firstTextBaseline, spacing: 16) {
                    Text(stream.name)
                        .font(.title)
                        .fontWeight(.semibold)
                        .textSelection(.enabled)
                        .accessibilityAddTraits(.isHeader)
                    if let sdp {
                        Spacer(minLength: 0)
                        CopyButton(title: localized("Copy SDP")) { sdp }.fixedSize()
                    }
                }
                if let fault = stream.fault { faultPart(fault) }
                if let channels = stream.channels, let direction = stream.entry.direction {
                    ChannelTable(channels: channels, direction: direction)
                }
                if !facts.isEmpty { FactList(facts: facts) }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }

    private func faultPart(_ fault: StreamFault) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            FaultText(text: fault.text)
                .font(.title3.weight(.semibold))
                .monospacedDigit()
            FactList(facts: stream.faultFacts(among: streams))
        }
    }

    private var facts: [Fact] {
        let last = lastFault.map { [Fact(label: localized("Last fault"), value: $0.lastFaultText)] } ?? []
        return last + (isAdvanced ? stream.networkFacts : [])
    }
}

/// The stream's channels over the device's, eight to a line
struct ChannelTable: View {
    let channels: DeviceChannels
    let direction: StreamDirection

    private static let lineLength = 8
    @ScaledMetric private var width: CGFloat = 38
    @ScaledMetric private var height: CGFloat = 32

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            ForEach(Array(stride(from: 0, to: channels.count, by: Self.lineLength)), id: \.self) { start in
                line(start..<min(start + Self.lineLength, channels.count))
            }
        }
    }

    private func line(_ indices: Range<Int>) -> some View {
        Grid(alignment: .leading, horizontalSpacing: 0, verticalSpacing: 0) {
            GridRow {
                title(localized("Channel"))
                ForEach(indices, id: \.self) { Text(verbatim: "\($0 + 1)").frame(width: width, height: height * 0.8) }
            }
            GridRow {
                title(direction == .receive ? localized("Input") : localized("Output"))
                ForEach(indices, id: \.self) { index in
                    Text(verbatim: "\(channels.first + index)")
                        .fontWeight(.semibold)
                        .frame(width: width, height: height)
                        .overlay(Rectangle().stroke(Color(nsColor: .separatorColor)))
                }
            }
        }
        .monospacedDigit()
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(spokenChannels(indices))
        .accessibilityValue(DeviceChannels(first: channels.first + indices.lowerBound,
                                           count: indices.count)?.spokenText(direction) ?? "")
    }

    private func title(_ text: String) -> some View {
        Text(text).foregroundColor(.secondary).padding(.trailing, 16)
    }

    private func spokenChannels(_ indices: Range<Int>) -> String {
        guard let part = DeviceChannels(first: indices.lowerBound + 1, count: indices.count) else { return "" }
        return part.count > 1 ? localized("Channels %@", part.spokenText) : localized("Channel %@", part.spokenText)
    }
}
