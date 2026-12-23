import SwiftUI

/// What the menu bar item opens
struct MenuPanel: View {
    @ObservedObject var model: ManagerModel
    /// Shows the main window
    let open: () -> Void

    private static let mostFaults = 6
    private static let mostEarlier = 3

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            if let problem = model.problem {
                Text(problem.title)
            } else if model.data != nil {
                summary
                faults
                earlier
            }
            Button("Open AES67 Manager", action: open)
        }
        .padding(16)
        .frame(width: 292, alignment: .leading)
        .background(WindowVisibility(changed: model.setVisible))
    }

    private var summary: some View {
        let groups = model.groups
        let clock = model.data?.clockState
        return VStack(spacing: 4) {
            if let clock {
                line(localized("Clock"), Figure(text: clock.menuText, isBad: clock.isBad))
            }
            line(localized("Receive"), Figure(text: localized("%lld streams", groups.receive.count)))
            line(localized("Send"), Figure(text: localized("%lld streams", groups.send.count)))
            if !model.apps.recording.isEmpty {
                line(localized("Recording"), Figure(text: model.apps.recording.joined(separator: ", ")))
            }
            if !model.apps.playing.isEmpty {
                line(localized("Playing"), Figure(text: model.apps.playing.joined(separator: ", ")))
            }
        }
    }

    private func line(_ label: String, _ value: Figure) -> some View {
        HStack(alignment: .firstTextBaseline) {
            Text(label).foregroundColor(.secondary)
            Spacer()
            FigureText(figure: value).multilineTextAlignment(.trailing).lineLimit(3)
                .fixedSize(horizontal: false, vertical: true)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(label)
        .accessibilityValue(value.text)
    }

    @ViewBuilder private var faults: some View {
        let streams = model.faultyStreams
        if !streams.isEmpty {
            VStack(alignment: .leading, spacing: 4) {
                ForEach(streams.prefix(Self.mostFaults)) { stream in
                    Button {
                        model.select(stream.id)
                        open()
                    } label: {
                        StreamRow(stream: stream).contentShape(Rectangle())
                    }
                    .buttonStyle(.plain)
                }
                if streams.count > Self.mostFaults {
                    Text(localized("%lld more", streams.count - Self.mostFaults)).foregroundColor(.secondary)
                }
            }
        }
    }

    @ViewBuilder private var earlier: some View {
        let records = model.faults.earlier.prefix(Self.mostEarlier)
        if !records.isEmpty {
            VStack(alignment: .leading, spacing: 4) {
                Text("Earlier").font(.headline).accessibilityAddTraits(.isHeader)
                Grid(alignment: .leadingFirstTextBaseline, horizontalSpacing: 16, verticalSpacing: 4) {
                    ForEach(records) { record in
                        GridRow {
                            Text(record.start.map(timeText) ?? "").foregroundColor(.secondary)
                            VStack(alignment: .leading) {
                                Text(record.name)
                                Text(record.text).foregroundColor(.secondary)
                            }
                        }
                        .monospacedDigit()
                        .lineLimit(1)
                        .accessibilityElement(children: .combine)
                    }
                }
            }
        }
    }
}

/// The symbol in the menu bar
struct MenuBarSymbol: View {
    let faultCount: Int

    var body: some View {
        Image(nsImage: menuBarImage(hasFault: faultCount > 0))
            .accessibilityLabel(faultCount == 0 ? localized("AES67 Manager")
                                    : localized("AES67 Manager, %lld faults", faultCount))
    }
}

/// The menu bar takes one image and draws it in its own colour, so a fault is
/// a second symbol in it
func menuBarImage(hasFault: Bool) -> NSImage {
    let symbols = ["waveform"] + (hasFault ? ["exclamationmark.triangle.fill"] : [])
    let images = symbols.compactMap {
        NSImage(systemSymbolName: $0, accessibilityDescription: nil)?
            .withSymbolConfiguration(.init(pointSize: 14, weight: .regular))
    }
    let gap: CGFloat = 3
    let size = NSSize(width: images.map(\.size.width).reduce(0, +) + gap * CGFloat(images.count - 1),
                      height: images.map(\.size.height).max() ?? 0)
    let image = NSImage(size: size, flipped: false) { _ in
        var left: CGFloat = 0
        for image in images {
            image.draw(in: NSRect(x: left, y: (size.height - image.size.height) / 2,
                                  width: image.size.width, height: image.size.height))
            left += image.size.width + gap
        }
        return true
    }
    image.isTemplate = true
    return image
}
