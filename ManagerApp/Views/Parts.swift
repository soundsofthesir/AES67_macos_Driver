import AppKit
import SwiftUI

extension Color {
    /// System red, a little closer to the text's colour, so that small text
    /// has enough contrast in light and dark
    static let fault = Color(nsColor: NSColor(name: nil) { appearance in
        var color = NSColor.systemRed
        appearance.performAsCurrentDrawingAppearance {
            color = NSColor.systemRed.blended(withFraction: 0.25, of: .textColor) ?? .systemRed
        }
        return color
    })
}

/// A fault: always with the symbol, so that its colour is never alone
struct FaultText: View {
    let text: String

    var body: some View {
        // In one text, so that they wrap and shrink together
        (Text(Image(systemName: "exclamationmark.triangle.fill")) + Text(verbatim: " ") + Text(text))
            .modifier(FaultColor())
            .accessibilityLabel(text)
    }
}

/// White, as the other text, on the accent colour of a selected row
private struct FaultColor: ViewModifier {
    func body(content: Content) -> some View {
        if #available(macOS 14, *) {
            content.modifier(ProminentFaultColor())
        } else {
            content.foregroundColor(.fault)
        }
    }
}

@available(macOS 14, *)
private struct ProminentFaultColor: ViewModifier {
    @Environment(\.backgroundProminence) private var prominence

    func body(content: Content) -> some View {
        content.foregroundStyle(prominence == .increased ? Color.primary : Color.fault)
    }
}

/// A figure, with the symbol and the colour while it is bad
struct FigureText: View {
    let figure: Figure

    var body: some View {
        if figure.isBad {
            FaultText(text: figure.text)
        } else {
            Text(figure.text)
        }
    }
}

/// Facts under each other, with the labels in a column
struct FactList: View {
    let facts: [Fact]

    var body: some View {
        Grid(alignment: .leadingFirstTextBaseline, horizontalSpacing: 16, verticalSpacing: 4) {
            ForEach(facts) { fact in
                GridRow {
                    Text(fact.label)
                        .foregroundColor(.secondary)
                        .fixedSize()
                        .accessibilityHidden(true)
                    Text(fact.value)
                        .monospacedDigit()
                        .textSelection(.enabled)
                        .accessibilityLabel(fact.label)
                        .accessibilityValue(fact.value)
                }
            }
        }
    }
}

/// Copies a text, and says so for a moment
struct CopyButton: View {
    let title: String
    let text: () -> String
    @State private var isCopied = false

    var body: some View {
        Button {
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(text(), forType: .string)
            isCopied = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { isCopied = false }
        } label: {
            // Keeps its width
            ZStack {
                Text(title).opacity(isCopied ? 0 : 1)
                Text("Copied").opacity(isCopied ? 1 : 0)
            }
        }
        .accessibilityLabel(isCopied ? localized("Copied") : title)
    }
}

/// Says when its window can be seen: not while it is closed, in the Dock, or
/// covered by others
struct WindowVisibility: NSViewRepresentable {
    /// Gets an ID that each view has of its own: SwiftUI can make the next one
    /// before the last one goes
    let changed: (UUID, Bool) -> Void

    func makeNSView(context: Context) -> VisibilityView { VisibilityView(changed: changed) }
    func updateNSView(_ view: VisibilityView, context: Context) {}

    final class VisibilityView: NSView {
        private let id = UUID()
        private let changed: (UUID, Bool) -> Void
        private var observer: NSObjectProtocol?

        init(changed: @escaping (UUID, Bool) -> Void) {
            self.changed = changed
            super.init(frame: .zero)
        }

        @available(*, unavailable)
        required init?(coder: NSCoder) { nil }

        deinit {
            stop()
            reportGone()
        }

        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            stop()
            guard let window else {
                reportGone()
                return
            }
            observer = NotificationCenter.default.addObserver(
                forName: NSWindow.didChangeOcclusionStateNotification, object: window, queue: .main
            ) { [weak self] _ in self?.report() }
            // Not while SwiftUI is updating the views
            DispatchQueue.main.async { [weak self] in self?.report() }
        }

        private func report() { changed(id, window?.occlusionState.contains(.visible) ?? false) }

        /// Without self, which may be freed before this runs
        private func reportGone() {
            DispatchQueue.main.async { [changed, id] in changed(id, false) }
        }

        private func stop() {
            if let observer { NotificationCenter.default.removeObserver(observer) }
            observer = nil
        }
    }
}
