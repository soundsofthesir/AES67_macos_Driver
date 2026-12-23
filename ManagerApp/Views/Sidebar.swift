import SwiftUI

struct Sidebar: View {
    let groups: StreamGroups
    let apps: [String]
    @Binding var selection: String?

    var body: some View {
        VStack(spacing: 0) {
            List(selection: $selection) {
                section(localized("Receive"), groups.receive,
                        note: groups.isWaitingForApp ? localized("Waiting for an app to use AES67 Device") : nil)
                section(localized("Send"), groups.send)
                section(localized("Other"), groups.other)
            }
            .listStyle(.sidebar)
            if !apps.isEmpty { AppsRow(apps: apps) }
        }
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

/// The apps that use the device, at the foot of the sidebar
private struct AppsRow: View {
    let apps: [String]

    var body: some View {
        let names = apps.joined(separator: ", ")
        VStack(spacing: 0) {
            Divider()
            HStack(alignment: .firstTextBaseline, spacing: 8) {
                Text("Apps").foregroundColor(.secondary)
                Text(names).lineLimit(3)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 16)
            .padding(.vertical, 10)
            .help(names)
        }
        .background(SidebarMaterial())
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Apps")
        .accessibilityValue(names)
    }
}

/// As behind the list
private struct SidebarMaterial: NSViewRepresentable {
    func makeNSView(context: Context) -> NSVisualEffectView {
        let view = NSVisualEffectView()
        view.material = .sidebar
        return view
    }

    func updateNSView(_ view: NSVisualEffectView, context: Context) {}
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
