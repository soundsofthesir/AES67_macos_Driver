//
// AddStreamView.swift
// AES67 Manager
// Sheet for adding new streams manually with sample rate mismatch handling
//

import SwiftUI

// MARK: - Sample Rate Mismatch Alert View

struct SampleRateMismatchAlert: View {
    let streamRate: UInt32
    let deviceRate: Double
    let onChangeDevice: () -> Void
    let onCancel: () -> Void

    var body: some View {
        VStack(spacing: 16) {
            // Warning icon
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.system(size: 48))
                .foregroundColor(.orange)
                .accessibilityHidden(true)

            // Title
            Text("Sample Rate Mismatch")
                .font(.headline)

            // Description
            // A LocalizedStringKey, because Text shows the ** of a String as they are
            Text(LocalizedStringKey(localized("The stream uses **%1$@** but the device is set to **%2$@**.",
                                              formatRate(Double(streamRate)), formatRate(deviceRate))))
                .multilineTextAlignment(.center)
                .foregroundColor(.secondary)

            // Additional info
            Text("Streams must match the device sample rate for proper audio playback.")
                .font(.caption)
                .multilineTextAlignment(.center)
                .foregroundColor(.secondary)
                .padding(.horizontal)

            Divider()
                .padding(.vertical, 8)

            // Action buttons
            VStack(spacing: 12) {
                Button(action: onChangeDevice) {
                    HStack {
                        Image(systemName: "arrow.triangle.2.circlepath")
                            .accessibilityHidden(true)
                        Text(localized("Change Device to %@", formatRate(Double(streamRate))))
                    }
                    .frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)

                Button(action: onCancel) {
                    Text("Cancel")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.bordered)
                .controlSize(.regular)
            }
        }
        .padding(24)
        .frame(width: 320)
        .background(Color(nsColor: .windowBackgroundColor))
        .cornerRadius(12)
    }

    private func formatRate(_ rate: Double) -> String {
        if rate >= 1000 {
            let khz = rate / 1000.0
            if khz.truncatingRemainder(dividingBy: 1) == 0 {
                return localized("%@ kHz", "\(Int(khz))")
            } else {
                return localized("%@ kHz", String(format: "%.1f", khz))
            }
        }
        return localized("%@ Hz", "\(Int(rate))")
    }
}

// MARK: - Add Stream View

struct AddStreamView: View {
    @EnvironmentObject var driverManager: DriverManager
    @Environment(\.dismiss) var dismiss

    @State private var streamName = ""
    @State private var streamDescription = ""
    @State private var multicastIP = "239.0.0.1"
    @State private var port = String(AppSettings().defaultPort)
    @State private var numChannels = 8
    @State private var sampleRate = 48000
    @State private var encoding = "L24"
    @State private var ttl = Int(AppSettings().defaultTTL)
    @State private var ptpDomain = 0
    @State private var showMismatchAlert = false
    @State private var pendingAddition = false

    let sampleRates = [44100, 48000, 88200, 96000, 176400, 192000]
    let encodings = ["L16", "L24"]

    var body: some View {
        ZStack {
            // Main content
            VStack(spacing: 0) {
                // Header
                HStack {
                    Text("Add Send Stream")
                        .font(.title2)
                        .fontWeight(.bold)
                    Spacer()
                    Button("Cancel") {
                        dismiss()
                    }
                }
                .padding()

                Divider()

                // Form
                Form {
                    Section("Stream Information") {
                        TextField("Stream Name", text: $streamName)
                            .textFieldStyle(.roundedBorder)

                        TextField("Description (optional)", text: $streamDescription)
                            .textFieldStyle(.roundedBorder)
                    }

                    Section("Network") {
                        TextField("Multicast IP", text: $multicastIP)
                            .textFieldStyle(.roundedBorder)

                        if let ipError = multicastIPError {
                            Text(ipError)
                                .font(.caption)
                                .foregroundColor(.red)
                        }

                        TextField("Port", text: $port)
                            .textFieldStyle(.roundedBorder)
                            .frame(width: 100)

                        if let portError = portError {
                            Text(portError)
                                .font(.caption)
                                .foregroundColor(.red)
                        }

                        HStack {
                            Text("TTL")
                            Spacer()
                            Stepper("\(ttl)", value: $ttl, in: 1...255)
                                .accessibilityLabel("TTL")
                                .accessibilityValue("\(ttl)")
                                .frame(width: 120)
                        }
                    }

                    Section("Audio Format") {
                        HStack {
                            Text("Channels")
                            Spacer()
                            Stepper("\(numChannels)", value: $numChannels, in: 1...deviceChannelLimit)
                                .accessibilityLabel("Channels")
                                .accessibilityValue("\(numChannels)")
                                .frame(width: 120)
                        }

                        HStack {
                            Text("Sample Rate")
                            Spacer()
                            Picker("", selection: $sampleRate) {
                                ForEach(sampleRates, id: \.self) { rate in
                                    HStack {
                                        Text(localized("%lld Hz", rate))
                                        if let deviceRate, rate != Int(deviceRate) {
                                            Image(systemName: "exclamationmark.circle")
                                                .foregroundColor(.orange)
                                                .accessibilityLabel("Differs from device")
                                        }
                                    }
                                    .tag(rate)
                                }
                            }
                            .pickerStyle(.menu)
                            .accessibilityLabel("Sample Rate")
                            .frame(width: 150)
                        }

                        // Sample rate warning indicator
                        if let deviceRate, sampleRate != Int(deviceRate) {
                            HStack(spacing: 8) {
                                Image(systemName: "exclamationmark.triangle.fill")
                                    .foregroundColor(.orange)
                                    .accessibilityHidden(true)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("Sample rate differs from device")
                                        .font(.caption)
                                        .foregroundColor(.orange)
                                    Text(localized("Device is set to %@",
                                                   DriverManager.formatSampleRate(deviceRate)))
                                        .font(.caption2)
                                        .foregroundColor(.secondary)
                                }
                            }
                            .padding(.vertical, 4)
                        }

                        HStack {
                            Text("Encoding")
                            Spacer()
                            Picker("", selection: $encoding) {
                                ForEach(encodings, id: \.self) { enc in
                                    Text(enc).tag(enc)
                                }
                            }
                            .pickerStyle(.segmented)
                            .accessibilityLabel("Encoding")
                            .frame(width: 150)
                        }
                    }

                    Section("Synchronisation") {
                        HStack {
                            Text("PTP Domain")
                            Spacer()
                            Stepper("\(ptpDomain)", value: $ptpDomain, in: 0...127)
                                .accessibilityLabel("PTP Domain")
                                .accessibilityValue("\(ptpDomain)")
                                .frame(width: 120)
                        }
                    }

                    Section("Channel Mapping") {
                        if let deviceRate {
                            HStack {
                                Text("Current device sample rate:")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                                Spacer()
                                Text(DriverManager.formatSampleRate(deviceRate))
                                    .font(.caption)
                                    .fontWeight(.medium)
                            }
                        }

                        Text("Stream will be mapped to first available device channels")
                            .font(.caption)
                            .foregroundColor(.secondary)

                        if let problem = freeChannelProblem {
                            Label(problem, systemImage: "exclamationmark.triangle.fill")
                                .foregroundColor(.orange)
                                .font(.caption)
                        }
                    }
                }
                .formStyle(.grouped)
                .scrollContentBackground(.hidden)

                Divider()

                // Footer
                HStack {
                    if let reason = validationFailureReason {
                        Text(reason)
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    Spacer()
                    Button("Cancel") {
                        dismiss()
                    }
                    .keyboardShortcut(.cancelAction)

                    Button("Add Stream") {
                        addStream()
                    }
                    .buttonStyle(.borderedProminent)
                    .keyboardShortcut(.defaultAction)
                    .disabled(!isValid)
                }
                .padding()
            }
            .frame(width: 500, height: 600)
            .blur(radius: mismatchedDeviceRate != nil ? 2 : 0)
            .disabled(mismatchedDeviceRate != nil)

            // Sample rate mismatch overlay
            if let mismatchedDeviceRate {
                Color.black.opacity(0.3)
                    .ignoresSafeArea()

                SampleRateMismatchAlert(
                    streamRate: UInt32(sampleRate),
                    deviceRate: mismatchedDeviceRate,
                    onChangeDevice: {
                        addStream(changesDeviceRate: true)
                    },
                    onCancel: {
                        showMismatchAlert = false
                    }
                )
                .shadow(radius: 20)
                .transition(.scale.combined(with: .opacity))
            }
        }
        .animation(.easeInOut(duration: 0.2), value: mismatchedDeviceRate != nil)
        .onChange(of: mismatchedDeviceRate != nil) { isShown in
            // Otherwise it would come back with the driver, without a click
            if !isShown { showMismatchAlert = false }
        }
    }

    /// Nil when no driver is loaded
    private var deviceRate: Double? { driverManager.currentDeviceSampleRate }

    /// The device's rate while the mismatch overlay shows. The overlay goes
    /// away when the driver does, or when the device gets the stream's rate.
    private var mismatchedDeviceRate: Double? {
        guard showMismatchAlert, let deviceRate, sampleRate != Int(deviceRate) else { return nil }
        return deviceRate
    }

    // MARK: - Validation

    /// The typed address, without the spaces that a paste can add
    private var address: String {
        multicastIP.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private var isPortEmpty: Bool {
        port.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    private var multicastIPError: String? {
        address.isEmpty ? nil : streamAddressProblem(address, direction: .send)
    }

    private var portError: String? {
        isPortEmpty ? nil : streamPortProblem(portNumber(port), direction: .send)
    }

    private var duplicateError: String? {
        portNumber(port).flatMap {
            duplicateStreamProblem(address: address, port: $0, direction: .send, streams: driverManager.streams)
        }
    }

    private var isValid: Bool {
        !streamName.isEmpty &&
        !address.isEmpty &&
        !isPortEmpty &&
        multicastIPError == nil &&
        portError == nil &&
        duplicateError == nil &&
        packetError == nil &&
        freeChannelProblem == nil
    }

    private var freeChannelProblem: String? {
        driverManager.freeChannelProblem(count: UInt16(numChannels), direction: .send)
    }

    private var packetError: String? {
        packetSizeProblem(channels: UInt16(numChannels), sampleRate: UInt32(sampleRate), encoding: encoding,
                          packetTimeMs: standardPacketTimeMs(sampleRate: UInt32(sampleRate)), direction: .send)
            ?? sendChannelProblem(channels: UInt16(numChannels), direction: .send)
    }

    private var validationFailureReason: String? {
        if streamName.isEmpty { return localized("Stream name is required") }
        if address.isEmpty { return localized("Multicast IP is required") }
        if isPortEmpty { return localized("Port is required") }
        if let err = multicastIPError { return err }
        if let err = portError { return err }
        if let err = duplicateError { return err }
        if let err = packetError { return err }
        return freeChannelProblem
    }

    private func addStream(changesDeviceRate: Bool = false) {
        guard let portNum = portNumber(port) else { return }

        let stream = StreamInfo(
            id: UUID(),
            name: streamName,
            description: streamDescription.isEmpty ? nil : streamDescription,
            multicastIP: address,
            port: portNum,
            ttl: UInt8(ttl),
            encoding: encoding,
            sampleRate: UInt32(sampleRate),
            numChannels: UInt16(numChannels),
            packetTimeMs: standardPacketTimeMs(sampleRate: UInt32(sampleRate)),
            ptpDomain: ptpDomain
        )

        switch driverManager.addStream(stream, direction: .send, changesDeviceRate: changesDeviceRate) {
        case nil:
            dismiss()
        case .sampleRateMismatch:
            showMismatchAlert = true
        case .refused(let problem) where changesDeviceRate:
            driverManager.showAlert(title: problem, message: "")
        case .refused, .notSaved:
            showMismatchAlert = false
        }
    }
}

// MARK: - Preview

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview("Add Stream View") {
    AddStreamView()
        .environmentObject(DriverManager())
}
#endif

#if DEBUG  // previews need Xcode: plain swiftc (build.sh) has no PreviewsMacros plugin
#Preview("Sample Rate Mismatch Alert") {
    SampleRateMismatchAlert(
        streamRate: 96000,
        deviceRate: 48000,
        onChangeDevice: { print("Change device") },
        onCancel: { print("Cancel") }
    )
    .padding()
    .background(Color.gray.opacity(0.3))
}
#endif
