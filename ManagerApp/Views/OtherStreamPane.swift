import SwiftUI
import UniformTypeIdentifiers

/// Adds a stream that isn't announced
struct OtherStreamPane: View {
    @ObservedObject var changes: StreamChanges
    @State private var way: Way
    @State private var sdp: String
    @State private var isChoosingFile = false
    @State private var isFileUnusable = false
    @State private var address = ""
    @State private var channels = 2

    enum Way { case sdp, address }

    /// The pictures begin with something in the form
    init(changes: StreamChanges, way: Way = .sdp, sdp: String = "") {
        self.changes = changes
        _way = State(initialValue: way)
        _sdp = State(initialValue: sdp)
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                PaneTitle(title: localized("Other stream"), changes: changes)
                VStack(alignment: .leading, spacing: 16) {
                    Picker("Add by", selection: $way) {
                        Text(verbatim: "SDP").tag(Way.sdp)
                        Text("Address").tag(Way.address)
                    }
                    .pickerStyle(.segmented)
                    .labelsHidden()
                    .fixedSize()
                    switch way {
                    case .sdp: sdpForm
                    case .address: addressForm
                    }
                    if let reason = changes.reason(at: .other) { ReasonText(reason: reason) }
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 24)
            .padding(.vertical, 16)
        }
    }

    // MARK: - SDP

    @ViewBuilder private var sdpForm: some View {
        let preview = SDPPreview(sdp)
        VStack(alignment: .leading, spacing: 4) {
            TextEditor(text: $sdp)
                .font(.body.monospaced())
                .frame(height: 180)
                .overlay(Rectangle().stroke(Color(nsColor: .separatorColor)))
                .accessibilityLabel(Text(verbatim: "SDP"))
                .onChange(of: sdp) { _ in isFileUnusable = false }
            if isFileUnusable {
                ReasonText(reason: localized("No audio stream in this file"))
            } else if let preview {
                Text(preview.text)
            } else if !sdp.isEmpty {
                FaultText(text: localized("No audio stream in this text"))
            }
        }
        HStack(spacing: 8) {
            Button("Add") { changes.add(sdp: sdp) }
                .buttonStyle(.borderedProminent)
                .disabled(preview == nil || changes.isChanging)
            Button("Choose file") { isChoosingFile = true }
        }
        .fileImporter(isPresented: $isChoosingFile, allowedContentTypes: [.data]) { result in
            guard case .success(let file) = result else { return }
            let text = readSDPFile(file)
            if let text { sdp = text }
            // After the text's own change
            DispatchQueue.main.async { isFileUnusable = text == nil }
        }
    }

    // MARK: - Address

    @ViewBuilder private var addressForm: some View {
        let parsed = StreamAddress(address)
        Grid(alignment: .leadingFirstTextBaseline, horizontalSpacing: 16, verticalSpacing: 12) {
            GridRow {
                Text("Address").accessibilityHidden(true)
                TextField("Address", text: $address, prompt: Text(verbatim: "239.69.20.1"))
                    .labelsHidden()
                    .accessibilityLabel("Address")
                    .frame(width: 180)
            }
            GridRow {
                Text("Channels").accessibilityHidden(true)
                HStack(spacing: 4) {
                    TextField("Channels", value: $channels, format: .number)
                        .labelsHidden()
                        .accessibilityLabel("Channels")
                        .frame(width: 56)
                    Stepper("Channels", value: $channels, in: Self.channelLimits).labelsHidden()
                }
            }
        }
        Button("Add") { parsed.map { changes.add($0, channels: channels) } }
            .buttonStyle(.borderedProminent)
            .disabled(parsed == nil || !Self.channelLimits.contains(channels) || changes.isChanging)
    }

    private static let channelLimits = 1...64
}
