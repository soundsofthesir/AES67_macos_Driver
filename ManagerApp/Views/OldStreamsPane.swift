import SwiftUI

/// The streams that an earlier version kept, offered once
struct OldStreamsPane: View {
    @ObservedObject var changes: StreamChanges
    let isAdvanced: Bool

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                PaneTitle(title: localized("From an earlier version"), changes: changes)
                VStack(alignment: .leading, spacing: 0) {
                    ForEach(changes.oldStreams) { stream in
                        Divider()
                        OldStreamRow(stream: stream, changes: changes, isAdvanced: isAdvanced)
                    }
                    Divider()
                }
                Button("Done") { changes.closeOldStreams() }.focusPlace(.done, changes)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }
}

private struct OldStreamRow: View {
    let stream: OldStream
    @ObservedObject var changes: StreamChanges
    let isAdvanced: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 16) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(alignment: .firstTextBaseline, spacing: 6) {
                        Text(stream.name).fontWeight(.medium).lineLimit(1).help(stream.name)
                        if let channels = stream.entry.channels {
                            Text(localized("%lld ch", channels)).foregroundColor(.secondary).fixedSize()
                        }
                    }
                    if isAdvanced, let address = stream.entry.address, let port = stream.entry.port {
                        Text(verbatim: "\(address):\(port)")
                            .font(.callout).foregroundColor(.secondary).monospacedDigit()
                    }
                }
                Spacer(minLength: 0)
                state
            }
            if let warning = changes.warning(ofSending: stream) {
                Text(warning).font(.callout).foregroundColor(.secondary)
            }
            if let reason = changes.reason(at: .old(stream.id)) { ReasonText(reason: reason) }
        }
        .padding(.vertical, 8)
        .frame(minHeight: 44)
    }

    @ViewBuilder private var state: some View {
        switch changes.state(of: stream) {
        case .current(let channels, let direction):
            Text(channels?.text(direction) ?? "")
                .monospacedDigit()
                .accessibilityLabel(channels?.spokenText(direction) ?? "")
        case .unusable(let reason):
            Text(reason).foregroundColor(.secondary)
        case .canBeAdded(let directions):
            HStack(spacing: 8) {
                ForEach(directions, id: \.self) { direction in
                    Button(direction == .receive ? localized("Receive") : localized("Send")) {
                        changes.add(stream, direction)
                    }
                    .accessibilityLabel(direction == .receive ? localized("Receive %@", stream.name)
                                            : localized("Send %@", stream.name))
                    .focusPlace(.old(stream.id, direction), changes)
                }
            }
            .disabled(changes.isChanging)
        }
    }
}
