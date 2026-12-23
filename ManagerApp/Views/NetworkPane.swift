import SwiftUI

/// The streams that other devices announce, each with a button to add it
struct NetworkPane: View {
    @ObservedObject var changes: StreamChanges
    @ObservedObject var search: NetworkSearch
    let isAdvanced: Bool

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                HStack(alignment: .firstTextBaseline, spacing: 16) {
                    PaneTitle(title: localized("On the network"), changes: changes)
                    if search.isSearching && search.problem == nil {
                        Text("Searching, up to 40 s").foregroundColor(.secondary)
                    }
                }
                if let reason = changes.reasonOfGoneStream { ReasonText(reason: reason) }
                problem
                if !changes.foundStreams.isEmpty { list }
                Button("Other stream") { changes.show(.other) }.focusPlace(.otherStream, changes)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }

    @ViewBuilder private var problem: some View {
        if changes.hasNoNetwork {
            ReasonText(reason: localized("No network"))
        } else if search.isDenied {
            HStack(spacing: 12) {
                ReasonText(reason: localized("No access to the local network"))
                if let settings = URL(string: localNetworkSettingsAddress) {
                    Button("Open System Settings") { NSWorkspace.shared.open(settings) }
                }
            }
        } else if let problem = search.problem {
            VStack(alignment: .leading, spacing: 4) {
                ReasonText(reason: localized("The search failed"))
                if !problem.isEmpty { Text(problem).textSelection(.enabled) }
            }
        }
    }

    private var list: some View {
        VStack(alignment: .leading, spacing: 0) {
            ForEach(changes.foundStreams) { stream in
                Divider()
                FoundStreamRow(stream: stream, state: changes.state(of: stream), changes: changes,
                               isAdvanced: isAdvanced)
            }
            Divider()
        }
    }
}

private struct FoundStreamRow: View {
    let stream: FoundStream
    let state: FoundState
    @ObservedObject var changes: StreamChanges
    let isAdvanced: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 16) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(alignment: .firstTextBaseline, spacing: 6) {
                        Text(stream.name).fontWeight(.medium).lineLimit(1).help(stream.name)
                        if let channels = stream.channels {
                            Text(localized("%lld ch", channels)).foregroundColor(.secondary).fixedSize()
                        }
                    }
                    if isAdvanced, let details = stream.details {
                        Text(details).font(.callout).foregroundColor(.secondary).monospacedDigit()
                    }
                }
                Spacer(minLength: 0)
                stateView
            }
            if let reason = changes.reason(at: .found(stream.id)) { ReasonText(reason: reason) }
        }
        .padding(.vertical, 8)
        .frame(minHeight: 44)
    }

    @ViewBuilder private var stateView: some View {
        switch state {
        case .canBeAdded:
            Button("Add") { changes.add(stream) }
                .disabled(changes.isChanging)
                .accessibilityLabel(localized("Add %@", stream.name))
                .focusPlace(.add(stream.id), changes)
        case .received(let channels):
            Text(channels?.text(.receive) ?? "")
                .monospacedDigit()
                .accessibilityLabel(channels?.spokenText(.receive) ?? "")
        case .unusable(let reason):
            Text(reason)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.trailing)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}
