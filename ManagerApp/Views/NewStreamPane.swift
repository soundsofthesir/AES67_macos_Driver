import SwiftUI

/// The form for a new send stream
struct NewStreamPane: View {
    @ObservedObject var changes: StreamChanges
    @ObservedObject var search: NetworkSearch

    var body: some View {
        let plan = changes.newStreamPlan
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                PaneTitle(title: localized("New stream"), changes: changes)
                VStack(alignment: .leading, spacing: 16) {
                    Grid(alignment: .leadingFirstTextBaseline, horizontalSpacing: 16, verticalSpacing: 12) {
                        nameRow
                        channelsRow
                        if plan.offersMacSound { soundRow } else { outputsRow(plan) }
                        addressRow(plan)
                    }
                    if !plan.warnings.isEmpty { Text(plan.warnings.joined(separator: " ")) }
                    Button("Start sending") { changes.startSending() }
                        .buttonStyle(.borderedProminent)
                        .disabled(!plan.canStart || changes.isChanging)
                    if let reason = changes.reason(at: .newStream) { ReasonText(reason: reason) }
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }

    private var nameRow: some View {
        GridRow {
            Text("Name").accessibilityHidden(true)
            TextField("Name", text: $changes.form.name)
                .labelsHidden()
                .accessibilityLabel("Name")
                .frame(width: 260)
        }
    }

    private var channelsRow: some View {
        GridRow {
            Text("Channels").accessibilityHidden(true)
            HStack(spacing: 8) {
                Picker("Channels", selection: $changes.form.channels) {
                    ForEach(NewStreamForm.channelChoices, id: \.self) { Text(verbatim: "\($0)").tag($0) }
                }
                .labelsHidden()
                .fixedSize()
                if sendStreamCount(changes.form.channels) > 1 {
                    Text(localized("Sent as %lld streams", sendStreamCount(changes.form.channels)))
                }
            }
        }
    }

    private var soundRow: some View {
        GridRow {
            Text("Sound").accessibilityHidden(true)
            Picker("Sound", selection: $changes.form.sound) {
                Text("All Mac sound").tag(NewStreamForm.Sound.mac)
                Text("Only apps that use AES67 Device").tag(NewStreamForm.Sound.apps)
            }
            .pickerStyle(.radioGroup)
            .labelsHidden()
        }
    }

    private func outputsRow(_ plan: NewStreamPlan) -> some View {
        GridRow {
            Text("Outputs")
            if let outputs = plan.outputs {
                Text(outputs.text).monospacedDigit().accessibilityLabel(outputs.spokenText)
            } else {
                FaultText(text: localized("Not enough free outputs"))
            }
        }
    }

    private func addressRow(_ plan: NewStreamPlan) -> some View {
        GridRow {
            Text("Address").accessibilityHidden(changes.form.typedAddress != nil)
            if changes.form.typedAddress != nil {
                VStack(alignment: .leading, spacing: 4) {
                    TextField("Address", text: typedAddress)
                        .labelsHidden()
                        .accessibilityLabel("Address")
                        .frame(width: 180)
                        .focusPlace(.address, changes)
                    if let problem = plan.addressProblem { FaultText(text: problem) }
                }
            } else {
                HStack(spacing: 8) {
                    if let address = plan.address {
                        Text(address.address).monospacedDigit().textSelection(.enabled)
                    } else {
                        FaultText(text: localized("No free address"))
                    }
                    Button("Change") { changes.typeAddress() }
                        .buttonStyle(.link)
                        .accessibilityLabel("Change address")
                }
            }
        }
    }

    private var typedAddress: Binding<String> {
        Binding(get: { changes.form.typedAddress ?? "" }, set: { changes.form.typedAddress = $0 })
    }
}
