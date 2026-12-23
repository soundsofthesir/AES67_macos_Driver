import SwiftUI

struct Sidebar: View {
    let groups: StreamGroups
    let apps: AppsInUse
    @Binding var selection: String?

    var body: some View {
        List(selection: $selection) {
            section(localized("Receive"), groups.receive, note: receiveNote)
            section(localized("Send"), groups.send,
                    note: apps.playing.isEmpty ? nil : localized("Playing: %@", apps.playing.joined(separator: ", ")))
            section(localized("Other"), groups.other)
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
    private func section(_ title: String, _ streams: [StreamReading], note: String? = nil) -> some View {
        if !streams.isEmpty {
            Section {
                if let note {
                    Text(note)
                        .font(.callout)
                        .foregroundColor(.secondary)
                        .lineLimit(nil)  // a sidebar has one line
                        .fixedSize(horizontal: false, vertical: true)
                }
                ForEach(streams) { StreamRow(stream: $0).tag($0.id) }
            } header: {
                Text(title).font(.headline).foregroundColor(.primary)
            }
        }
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
