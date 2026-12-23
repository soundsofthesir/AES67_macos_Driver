import SwiftUI

/// Under a stream's channels: gives it other inputs or outputs
struct MovePart: View {
    let stream: StreamReading
    let direction: StreamDirection
    @ObservedObject var changes: StreamChanges
    @State private var first: String

    init(stream: StreamReading, direction: StreamDirection, changes: StreamChanges) {
        self.stream = stream
        self.direction = direction
        self.changes = changes
        _first = State(initialValue: Self.text(stream))
    }

    var body: some View {
        if changes.movedStream == stream.id {
            VStack(alignment: .leading, spacing: 8) {
                form
                if let warning = changes.warningOfMove(stream) { Text(warning) }
            }
        } else {
            Button(changeTitle) {
                first = Self.text(stream)
                changes.askWhere(toMove: stream)
            }
            .disabled(changes.isChanging)
            .focusPlace(.change, changes)
        }
    }

    private var form: some View {
        let state = changes.moveState(of: stream, first: Int(first.trimmingCharacters(in: .whitespaces)))
        return HStack(spacing: 8) {
            Text(fieldTitle).accessibilityHidden(true)
            TextField(fieldTitle, text: $first)
                .labelsHidden()
                .frame(width: 56)
                .focusPlace(.firstChannel, changes)
                .onSubmit { move(state) }
            Button("Move") { move(state) }
                .buttonStyle(.borderedProminent)
                .disabled(!state.canMove || changes.isChanging)
            Button("Cancel") { changes.cancelMove() }.keyboardShortcut(.cancelAction)
            Group {
                if state.isProblem {
                    FaultText(text: state.text(direction))
                } else {
                    Text(state.text(direction)).foregroundColor(.secondary)
                }
            }
            .monospacedDigit()
            .lineLimit(2)
        }
    }

    private static func text(_ stream: StreamReading) -> String { stream.channels.map { "\($0.first)" } ?? "" }

    private func move(_ state: MoveState) {
        if case .free(let channels) = state { changes.move(stream, to: channels.first) }
    }

    private var changeTitle: String {
        let isOne = stream.channels?.count == 1
        switch direction {
        case .receive: return isOne ? localized("Change input") : localized("Change inputs")
        case .send: return isOne ? localized("Change output") : localized("Change outputs")
        }
    }

    private var fieldTitle: String {
        direction == .receive ? localized("First input") : localized("First output")
    }
}
