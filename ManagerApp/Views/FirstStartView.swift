import SwiftUI

/// The window before anything is set up: the network and the clock
struct FirstStartView: View {
    @ObservedObject var setup: DriverSetup
    @ObservedObject var networks: NetworkList
    @State var isChoosingClock = false
    @FocusState private var isClockFocused: Bool

    private static let width: CGFloat = 360

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                VStack(alignment: .leading, spacing: 12) {
                    Text("Network").font(.title).fontWeight(.semibold).accessibilityAddTraits(.isHeader)
                    if let choices = networks.reading?.choices {
                        if choices.isEmpty {
                            ReasonText(reason: localized("No network"))
                        } else {
                            NetworkCards(choices: choices, selection: $setup.firstNetwork)
                        }
                    }
                }
                clock
                VStack(alignment: .leading, spacing: 8) {
                    if let reason = setup.reason(at: .firstStart) { ReasonText(reason: reason) }
                    ApplyLine(isRestarting: setup.isRestarting)
                    Button("Set up", action: setup.setUp)
                        .keyboardShortcut(.defaultAction)
                        .disabled(!setup.canSetUp)
                }
            }
            .disabled(setup.applying != nil)
            .frame(width: Self.width, alignment: .leading)
            .padding(.vertical, 32)
            .frame(maxWidth: .infinity)
        }
        .onAppear { networks.follow(true) }
        .onDisappear { networks.follow(false) }
    }

    private var clock: some View {
        HStack(spacing: 8) {
            Text("Clock").accessibilityHidden(isChoosingClock)
            Spacer(minLength: 0)
            if isChoosingClock {
                ClockPicker(clock: $setup.firstClock)
                    .labelsHidden()
                    .fixedSize()
                    .focused($isClockFocused)
                    .onAppear { DispatchQueue.main.async { isClockFocused = true } }
            } else {
                Text(setup.firstClock.text)
                Button("Change") { isChoosingClock = true }
                    .accessibilityLabel(localized("Change clock"))
            }
        }
    }
}

/// Radio buttons, each with the state of its network on the right. The arrow
/// keys move the choice, and VoiceOver has them as one group.
private struct NetworkCards: View {
    let choices: [NetworkChoice]
    @Binding var selection: String?
    @FocusState private var hasKeyboard: Bool

    var body: some View {
        VStack(spacing: 8) {
            ForEach(choices) { choice in
                NetworkCard(choice: choice, isSelected: choice.id == selection, hasKeyboard: hasKeyboard)
                    .onTapGesture { selection = choice.id }
            }
        }
        .focusable()
        .focused($hasKeyboard)
        .onMoveCommand { direction in
            switch direction {
            case .up, .left: selection = choices.next(to: selection, by: -1)
            case .down, .right: selection = choices.next(to: selection, by: 1)
            @unknown default: break
            }
        }
        .accessibilityRepresentation {
            Picker("Network", selection: $selection) {
                ForEach(choices) { Text(verbatim: "\($0.name), \($0.stateText)").tag(Optional($0.id)) }
            }
            .pickerStyle(.radioGroup)
        }
    }
}

private struct NetworkCard: View {
    let choice: NetworkChoice
    let isSelected: Bool
    let hasKeyboard: Bool
    @Environment(\.isEnabled) private var isEnabled

    var body: some View {
        HStack(spacing: 8) {
            Image(systemName: isSelected ? "largecircle.fill.circle" : "circle")
                .foregroundColor(isSelected && isEnabled ? .accentColor : .secondary)
            Text(choice.name).lineLimit(1).help(choice.name)
            Spacer(minLength: 8)
            Text(choice.stateText).foregroundColor(.secondary).fixedSize()
        }
        .padding(.horizontal, 12)
        .frame(minHeight: 36)
        .overlay {
            RoundedRectangle(cornerRadius: 6)
                .strokeBorder(isSelected && isEnabled ? Color.accentColor : Color(nsColor: .tertiaryLabelColor),
                              lineWidth: isSelected && hasKeyboard ? 3 : 1)
        }
        .contentShape(Rectangle())
    }
}
