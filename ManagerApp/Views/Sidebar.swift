import SwiftUI

struct Sidebar: View {
    let groups: StreamGroups
    let apps: AppsInUse
    @Binding var selection: String?
    /// To add a stream. Nil if this user or the driver can't.
    let add: ((StreamDirection) -> Void)?
    let needsAdministrator: Bool

    var body: some View {
        List(selection: $selection) {
            section(localized("Receive"), groups.receive, note: receiveNote, direction: .receive)
            section(localized("Send"), groups.send,
                    note: apps.playing.isEmpty ? nil : localized("Playing: %@", apps.playing.joined(separator: ", ")),
                    direction: .send)
            section(localized("Other"), groups.other)
            if needsAdministrator { AdministratorsLine().padding(.top, 12) }
        }
        .listStyle(.sidebar)
    }

    private var receiveNote: String? {
        guard apps.recording.isEmpty else {
            return localized("Recording: %@", apps.recording.joined(separator: ", "))
        }
        return groups.isWaitingForApp ? localized("Waiting for an app to use AES67 Device") : nil
    }

    @ViewBuilder
    private func section(_ title: String, _ streams: [StreamReading], note: String? = nil,
                         direction: StreamDirection? = nil) -> some View {
        if !streams.isEmpty || add != nil && direction != nil {
            Section {
                if let note, !streams.isEmpty {
                    Text(note)
                        .font(.callout)
                        .foregroundColor(.secondary)
                        .lineLimit(nil)  // a sidebar has one line
                        .fixedSize(horizontal: false, vertical: true)
                }
                ForEach(streams) { StreamRow(stream: $0).tag($0.id) }
            } header: {
                HStack {
                    Text(title).font(.headline).foregroundColor(.primary)
                    if let add, let direction {
                        Spacer()
                        Button("Add") { add(direction) }
                            .foregroundColor(.primary)
                            .accessibilityLabel(direction == .receive ? localized("Add a receive stream")
                                                    : localized("Add a send stream"))
                            .padding(.trailing, 8)
                    }
                }
            }
        }
    }
}

struct AdministratorsLine: View {
    var body: some View {
        Text("Only administrators can change streams")
            .font(.callout)
            .foregroundColor(.secondary)
            .lineLimit(nil)  // a sidebar has one line
            .fixedSize(horizontal: false, vertical: true)
    }
}

/// A stream with its channels, or its fault in place of them
struct StreamRow: View {
    let stream: StreamReading

    var body: some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(stream.name).fontWeight(.medium)
            Group {
                if let fault = stream.fault {
                    FaultText(text: fault.text)
                } else {
                    Text(stream.rowText).foregroundColor(.secondary)
                }
            }
            .font(.callout)
            .monospacedDigit()
        }
        .lineLimit(1)
        .padding(.vertical, 3)
        .help(stream.name)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(stream.name)
        .accessibilityValue(stream.spokenRowText)
    }
}
