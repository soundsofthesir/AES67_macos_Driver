import AppKit
import SwiftUI

/// The rows of the Settings window that need Apply
struct DriverSettingsRows: View {
    @ObservedObject var setup: DriverSetup
    let isAdvanced: Bool

    var body: some View {
        Group {
            Picker("Network", selection: $setup.draft.networkInterface) {
                if setup.draft.networkInterface == nil { Text("No network").tag(String?.none) }
                ForEach(setup.networkMenu, id: \.id) { Text($0.name).tag(Optional($0.id)) }
            }
            if let streams = setup.stayingStreams { Text(streams).foregroundColor(.secondary) }
            ClockPicker(clock: $setup.draft.clock)
            Picker("Receive latency", selection: $setup.draft.latencyMs) {
                ForEach(setup.latencies, id: \.self) { Text(localized("%@ ms", latencyText($0))).tag($0) }
            }
            if isAdvanced {
                LabeledContent("PTP domain") {
                    // With a title too, VoiceOver would read the name twice
                    TextField(text: $setup.draft.typedDomain) { EmptyView() }
                        .labelsHidden()
                        .accessibilityLabel("PTP domain")
                        .textFieldStyle(.roundedBorder)
                        .monospacedDigit()
                        .multilineTextAlignment(.trailing)
                        .frame(width: 56)
                }
                if setup.draft.domain == nil { ReasonText(reason: localized("0 to 127")) }
                Toggle("Unicast delay requests", isOn: $setup.draft.isHybrid)
            }
        }
        .disabled(!setup.canChange)
    }
}

struct ClockPicker: View {
    @Binding var clock: ClockChoice

    var body: some View {
        Picker("Clock", selection: $clock) {
            ForEach(ClockChoice.allCases, id: \.self) { Text($0.text).tag($0) }
        }
    }
}

/// The end of the Settings window: Done, or Apply once something has changed
struct SettingsEnd: View {
    @ObservedObject var setup: DriverSetup
    let close: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            if let reason = setup.reason(at: .settings) { ReasonText(reason: reason) }
            if setup.hasChanges { ApplyLine(isRestarting: setup.isRestarting) }
            HStack {
                Spacer()
                Button(setup.hasChanges ? "Cancel" : "Done", action: close)
                    .keyboardShortcut(.cancelAction)
                    .disabled(setup.applying == .settings)
                if setup.hasChanges {
                    Button("Apply") { setup.apply(done: close) }
                        .keyboardShortcut(.defaultAction)
                        .disabled(!setup.canApply)
                }
            }
        }
    }
}

/// What a Save needs, and what goes on after it
struct ApplyLine: View {
    let isRestarting: Bool

    var body: some View {
        if isRestarting {
            RestartingText()
        } else {
            Text("Needs your password. Sound stops for a moment.")
        }
    }
}

struct RestartingText: View {
    private static let text = localized("Restarting Core Audio")

    var body: some View {
        Text(Self.text).onAppear { announce(Self.text) }
    }
}

/// Says when its window opens and closes, and closes it. The Settings window
/// keeps its views after it was closed.
struct WindowLife: NSViewRepresentable {
    /// The window, for the button that closes it
    final class Window {
        fileprivate weak var window: NSWindow?
        func close() { window?.close() }
    }

    let window: Window
    let opened: () -> Void
    let closed: () -> Void

    func makeNSView(context: Context) -> LifeView { LifeView(self) }
    func updateNSView(_ view: LifeView, context: Context) {}

    final class LifeView: NSView {
        private let life: WindowLife
        private var observers: [NSObjectProtocol] = []

        init(_ life: WindowLife) {
            self.life = life
            super.init(frame: .zero)
        }

        @available(*, unavailable)
        required init?(coder: NSCoder) { nil }

        deinit { observers.forEach(NotificationCenter.default.removeObserver) }

        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            observers.forEach(NotificationCenter.default.removeObserver)
            observers = []
            life.window.window = window
            guard let window else { return }
            for (name, action) in [(NSWindow.didBecomeKeyNotification, life.opened),
                                   (NSWindow.willCloseNotification, life.closed)] {
                observers.append(NotificationCenter.default.addObserver(
                    forName: name, object: window, queue: .main
                ) { _ in action() })
            }
            // Not while SwiftUI is updating the views
            DispatchQueue.main.async { [life] in life.opened() }
        }
    }
}
