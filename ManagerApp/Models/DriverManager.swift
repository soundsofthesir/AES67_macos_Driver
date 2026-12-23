//
// DriverManager.swift
// AES67 Manager - Build #12
// Main interface for managing the AES67 driver
//

import Foundation
import SwiftUI
import CoreAudio
import UniformTypeIdentifiers

// MARK: - PTP Diagnostics

/// Swift representation of PTP diagnostic information
/// Not yet connected to the driver, so the view has no values to show
struct PTPDiagnostics {
    // Connection status
    var isConnected: Bool = false
    var isLocked: Bool = false
    var masterClockID: String? = nil
    var clockClass: Int = 248
    var clockAccuracy: Int = 254
    var offsetNs: Int64 = 0

    // Network diagnostics
    var lastMessageReceived: Int = -1
    var lastMessageTime: Date = Date()

    // Quality metrics
    var currentOffset: Double = 0.0
    var meanOffset: Double = 0.0
    var offsetStdDev: Double = 0.0
    var frequencyOffset: Double = 0.0

    // Timing quality
    var syncMessagesReceived: Int = 0
    var followUpMessagesReceived: Int = 0
    var delayReqMessagesSent: Int = 0
    var delayRespMessagesReceived: Int = 0
    var announceMessagesReceived: Int = 0

    // Error counters
    var stateTransitions: Int = 0
    var ignoredAnnounce: Int = 0
    var domainMismatchErrors: Int = 0

    // PTP domain info
    var currentDomain: Int = 0
    var preferredDomain: Int = 0
}

class DriverManager: ObservableObject {
    @Published var streams: [StreamInfo] = []
    @Published var isDriverLoaded: Bool = false
    /// What the driver in Core Audio reports, "0.1.0 build 19 (abc1234)". Nil if none is loaded
    @Published private(set) var driverVersion: String?
    @Published private(set) var isRestartingCoreAudio = false
    @Published var showAddStreamSheet: Bool = false

    // Sample rate management
    /// Nil when no driver is loaded
    @Published private(set) var currentDeviceSampleRate: Double?

    // Supported sample rates for the device
    static let supportedSampleRates: [Double] = [44100, 48000, 88200, 96000, 176400, 192000]

    private var configStore = ConfigurationStore(
        url: FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/AES67Driver/config.json"))
    private var isConfigurationAlertPending = false

    private var refreshTimer: Timer?
    private var currentRefreshInterval: Double = 1.0

    init() {
        currentRefreshInterval = UserDefaults.standard.double(forKey: "refreshInterval")
        if currentRefreshInterval < 0.5 { currentRefreshInterval = 1.0 }
        refreshStatus()
        loadConfiguration()
        startAutoRefresh()
    }

    // MARK: - Driver Status

    /// Whether the driver is on disk. Core Audio may still not have loaded it.
    var isDriverInstalled: Bool {
        FileManager.default.fileExists(atPath: "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver")
    }

    func checkDriverInstallation() {
        refreshStatus()

        if !isDriverInstalled {
            showAlert(title: localized("Driver Not Found"),
                     message: localized("Please install the AES67 driver package first."))
        } else if isDriverLoaded {
            showAlert(title: localized("Driver Installed"),
                     message: localized("AES67 driver is properly installed at /Library/Audio/Plug-Ins/HAL/"))
        } else {
            showAlert(title: localized("Driver Not Loaded"), message: localized("Restart Core Audio to load it."))
        }
    }

    func restartCoreAudio() {
        guard !isRestartingCoreAudio else { return }
        isRestartingCoreAudio = true

        DispatchQueue.global(qos: .userInitiated).async {
            let outcome = restartCoreAudioDaemon()

            // Give launchd time to start coreaudiod again
            DispatchQueue.main.asyncAfter(deadline: .now() + (outcome == .restarted ? 1.0 : 0)) {
                self.isRestartingCoreAudio = false
                self.refreshStatus()
                if case .failed(let message) = outcome {
                    self.showAlert(title: localized("Core Audio Not Restarted"), message: message)
                }
            }
        }
    }

    // MARK: - Stream Management

    /// Maps `stream` to the first free block of device channels (#165), and
    /// adds and saves it. Returns why it was not added, or nil when it was.
    /// With `changesDeviceRate`, the device changes to the stream's rate if it
    /// has another one.
    func addStream(_ stream: StreamInfo, direction: StreamDirection,
                   changesDeviceRate: Bool = false) -> AddStreamProblem? {
        addWithAlert(stream, direction: direction, changesDeviceRate: changesDeviceRate).problem
    }

    /// addStream(), which also returns whether an alert already says that the
    /// stream was added
    private func addWithAlert(_ stream: StreamInfo, direction: StreamDirection,
                              changesDeviceRate: Bool = false) -> (problem: AddStreamProblem?, saysAdded: Bool) {
        // The driver may have loaded since the last refresh, or refresh is off
        if currentDeviceSampleRate == nil { refreshStatus() }

        let needsNewRate: Bool
        switch addStreamProblem(stream, direction: direction, streams: streams,
                                deviceRate: currentDeviceSampleRate) {
        case nil:
            needsNewRate = false
        case .sampleRateMismatch where changesDeviceRate:
            needsNewRate = true
        case let problem:
            return (problem, false)
        }

        var newStream = stream
        newStream.direction = direction
        newStream.mapping = firstFreeChannelBlock(count: stream.numChannels, direction: direction,
                                                  streams: streams).map { ChannelMappingInfo(stream, start: $0) }

        do {
            // Saved before the rate changes: Core Audio changes it a little
            // later, and until then the device ignores a change back
            let result = try configStore.add(newStream, to: &streams, changeRate: {
                !needsNewRate || setDeviceSampleRate(Double(stream.sampleRate))
            })
            switch result {
            case .added:
                return (nil, false)
            case .rateRefused:
                return (.refused(rateChangeProblem(stream.sampleRate)), false)
            case .addedWithoutRate:
                showAlert(title: rateChangeProblem(stream.sampleRate), message: localized("The stream was added."))
                return (nil, true)
            }
        } catch {
            showConfigurationAlert(for: error)
            return (.notSaved, false)
        }
    }

    /// Returns false when the change can't be saved. The stream then stays.
    func removeStream(_ stream: StreamInfo) -> Bool {
        changeStreams(to: streams.filter { $0.id != stream.id })
    }

    func refreshStatus() {
        // Core Audio calls can hang while coreaudiod restarts
        guard !isRestartingCoreAudio else { return }

        // Assign only changes: each assignment redraws every view
        let deviceID = findAES67DeviceID()
        if isDriverLoaded != (deviceID != nil) { isDriverLoaded = deviceID != nil }

        let version = deviceID.flatMap { reportedVersion(of: $0) }
        if driverVersion != version { driverVersion = version }

        let sampleRate = deviceID.flatMap { nominalSampleRate(of: $0) }
        if currentDeviceSampleRate != sampleRate { currentDeviceSampleRate = sampleRate }
    }

    // MARK: - Channel Mapping

    var usedInputCount: Int { usedChannelCount(streams, direction: .receive) }
    var usedOutputCount: Int { usedChannelCount(streams, direction: .send) }

    /// Why a new stream of `count` channels cannot be mapped, or nil when it can
    func freeChannelProblem(count: UInt16, direction: StreamDirection) -> String? {
        noFreeBlockProblem(count: count, direction: direction, streams: streams)
    }

    /// Maps each stream to the first block that no other stream uses, with one
    /// save, and says which streams found no block. Those keep the mapping they had.
    func autoAssignMappings(streamIDs: [UUID]) {
        let result = autoMapped(streams, streamIDs: streamIDs)
        if result.mappedCount > 0 { changeStreams(to: result.streams) }
        if !result.problems.isEmpty {
            showAlert(title: localized("Mapping Not Applied"), message: result.problems.joined(separator: "\n"))
        }
    }

    var overlaps: [MappingOverlap] { mappingOverlaps(streams) }

    /// Saved overlaps are left as they are, because moving a mapping would
    /// change which channels an app has to use
    private func warnAboutOverlappingMappings() {
        let overlaps = overlapsToShowAtLaunch(streams)
        if !overlaps.isEmpty {
            showAlert(title: localized("Overlapping Channel Mappings"),
                      message: overlaps.map(\.text).joined(separator: "\n") + "\n\n" + mappingOverlapFix)
        }
    }

    /// Clears the mappings with one save, so that the backup keeps them all
    func clearMappings(streamIDs: [UUID]) {
        changeStreams(to: unmapped(streams, streamIDs: streamIDs))
    }

    // MARK: - SDP Import/Export

    func importSDPFile() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.init(filenameExtension: "sdp")!]
        panel.allowsMultipleSelection = false
        panel.message = localized("Select an SDP file to import")

        panel.begin { response in
            if response == .OK, let url = panel.url {
                self.importSDP(from: url)
            }
        }
    }

    /// Imports dropped SDP files and SDP text
    func importDroppedSDP(_ providers: [NSItemProvider]) -> Bool {
        for provider in providers {
            if provider.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) {
                _ = provider.loadObject(ofClass: URL.self) { url, error in
                    if let url {
                        self.importSDP(from: url)
                    } else {
                        self.showSDPProblem(error?.localizedDescription ?? localized("The file can't be read"))
                    }
                }
            } else {
                _ = provider.loadObject(ofClass: String.self) { text, error in
                    if let text {
                        self.importSDP(text, fallbackName: "Imported Stream")
                    } else {
                        self.showSDPProblem(error?.localizedDescription ?? localized("The text can't be read"))
                    }
                }
            }
        }
        return !providers.isEmpty
    }

    private func importSDP(from url: URL) {
        guard url.pathExtension.lowercased() == "sdp" else {
            showSDPProblem(localized("%@ is not an SDP file", url.lastPathComponent))
            return
        }
        do {
            importSDP(try String(contentsOf: url, encoding: .utf8),
                      fallbackName: url.deletingPathExtension().lastPathComponent)
        } catch {
            showSDPProblem(error.localizedDescription)
        }
    }

    /// Every SDP import ends here. A drop calls it off the main thread.
    private func importSDP(_ text: String, fallbackName: String) {
        do {
            let stream = try parseSDP(text, fallbackName: fallbackName)
            DispatchQueue.main.async { self.addImportedStream(stream) }
        } catch {
            showSDPProblem(error.localizedDescription)
        }
    }

    private func addImportedStream(_ stream: StreamInfo) {
        var (problem, saysAdded) = addWithAlert(stream, direction: .receive)
        if case .sampleRateMismatch(let streamRate, let deviceRate) = problem,
           Self.supportedSampleRates.contains(Double(streamRate)) {
            guard confirmSampleRateChange(streamRate: streamRate, deviceRate: deviceRate) else { return }
            (problem, saysAdded) = addWithAlert(stream, direction: .receive, changesDeviceRate: true)
        }

        switch problem {
        case nil:
            if !saysAdded { showAlert(title: localized("Stream Imported"), message: stream.name) }
        case .refused(let text):
            showSDPProblem(text)
        case .sampleRateMismatch(let streamRate, let deviceRate):
            showSDPProblem(sampleRateProblem(streamRate: streamRate, deviceRate: deviceRate))
        case .notSaved:
            break
        }
    }

    /// An alert rather than a view: File > Import SDP also works while the
    /// main window is closed or Quick Start covers it
    private func confirmSampleRateChange(streamRate: UInt32, deviceRate: Double) -> Bool {
        let alert = NSAlert()
        alert.messageText = localized("Sample Rate Mismatch")
        alert.informativeText = sampleRateProblem(streamRate: streamRate, deviceRate: deviceRate)
        alert.addButton(withTitle: localized("Change Device to %@ kHz", kilohertzText(streamRate)))
        alert.addButton(withTitle: localized("Cancel"))
        return alert.runModal() == .alertFirstButtonReturn
    }

    private func showSDPProblem(_ message: String) {
        showAlert(title: localized("SDP Not Imported"), message: message)
    }

    func exportSDP(for stream: StreamInfo) {
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.init(filenameExtension: "sdp")!]
        panel.nameFieldStringValue = "\(stream.name).sdp"
        panel.message = localized("Export SDP file")

        panel.begin { response in
            if response == .OK, let url = panel.url {
                self.writeSDP(for: stream, to: url)
            }
        }
    }

    private func writeSDP(for stream: StreamInfo, to url: URL) {
        do {
            let address = senderAddress(of: stream, macAddresses: localNetworkAddresses().map { $0.address })
            try sdpText(for: stream, address: address).write(to: url, atomically: true, encoding: .utf8)
        } catch {
            showAlert(title: localized("SDP Not Exported"), message: error.localizedDescription)
        }
    }

    // MARK: - Configuration Persistence

    private func loadConfiguration() {
        do {
            guard let saved = try configStore.load() else { return }
            let config = validateConfiguration(saved)
            if !config.problems.isEmpty {
                showAlert(title: localized("Configuration Entries Skipped"),
                          message: config.problems.joined(separator: "\n"))
            }

            streams = config.streams.map { StreamInfo($0, mappings: config.mappings) }

            // Write the cleaned list back so the skipped-entries warning
            // shows once, not on every launch.
            if !config.problems.isEmpty {
                saveConfiguration()
            }
            warnAboutOverlappingMappings()
        } catch {
            showConfigurationAlert(for: error)
        }
    }

    /// Changes the list once that is saved. Otherwise the list stays as it is,
    /// and an alert says why.
    @discardableResult
    private func changeStreams(to changed: [StreamInfo]) -> Bool {
        do {
            try configStore.replace(&streams, with: changed)
            return true
        } catch {
            showConfigurationAlert(for: error)
            return false
        }
    }

    private func saveConfiguration() {
        do {
            try configStore.save(DriverConfiguration(streams))
        } catch {
            showConfigurationAlert(for: error)
        }
    }

    /// Says why the streams were not loaded or saved. For a file that can't be
    /// read, the user may start a new one; until then every save is refused.
    private func showConfigurationAlert(for error: Error) {
        NSLog("AES67 Manager configuration: %@", "\(error)")
        // Several dropped files can fail at once: ask once
        guard !isConfigurationAlertPending else { return }
        isConfigurationAlertPending = true

        DispatchQueue.main.async {
            let alert = NSAlert()
            alert.alertStyle = .warning
            var canStartOver = false

            switch error {
            case ConfigurationProblem.unreadable:
                canStartOver = true
                alert.messageText = localized("Saved Streams Can't Be Read")
                alert.informativeText = localized(
                    "Changes won't be saved. You can repair this file and reopen the app:\n%@\n\n" +
                    "Start Over renames the file and saves the streams now in the app to a new one.",
                    self.configStore.url.path)
                alert.addButton(withTitle: localized("Keep File"))
                alert.addButton(withTitle: localized("Start Over"))
            case ConfigurationProblem.newerVersion:
                alert.messageText = localized("Saved Streams Are From a Newer Version")
                alert.informativeText = localized(
                    "Changes won't be saved. Install the latest AES67 Manager to use these streams.")
            default:
                alert.messageText = localized("Streams Not Saved")
                alert.informativeText = error.localizedDescription
            }

            let response = alert.runModal()
            self.isConfigurationAlertPending = false
            if canStartOver && response == .alertSecondButtonReturn {
                self.startNewConfiguration()
            }
        }
    }

    private func startNewConfiguration() {
        do {
            try configStore.setAside()
            saveConfiguration()
        } catch {
            showConfigurationAlert(for: error)
        }
    }

    // MARK: - Helpers

    /// Starts the refresh timer, or stops it when auto-refresh is off in Settings
    func startAutoRefresh() {
        refreshTimer?.invalidate()
        guard AppSettings().isAutoRefreshOn else { return }
        refreshTimer = Timer.scheduledTimer(withTimeInterval: currentRefreshInterval, repeats: true) { [weak self] _ in
            self?.refreshStatus()
        }
    }

    /// Updates the auto-refresh interval (called when user changes setting)
    func updateRefreshInterval(_ interval: Double) {
        guard interval >= 0.5, interval != currentRefreshInterval else { return }
        currentRefreshInterval = interval
        startAutoRefresh()
    }

    func showAlert(title: String, message: String) {
        DispatchQueue.main.async {
            let alert = NSAlert()
            alert.messageText = title
            alert.informativeText = message
            alert.alertStyle = .informational
            alert.runModal()
        }
    }

    // MARK: - Sample Rate Management

    private func nominalSampleRate(of deviceID: AudioDeviceID) -> Double? {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var sampleRate: Float64 = 0
        var dataSize = UInt32(MemoryLayout<Float64>.size)
        let status = AudioObjectGetPropertyData(deviceID, &propertyAddress, 0, nil, &dataSize, &sampleRate)
        return status == noErr && sampleRate > 0 ? sampleRate : nil
    }

    /// Sets the device sample rate, and shows an alert when that fails: the
    /// driver isn't loaded, or refuses because its streams run at another rate
    @discardableResult
    func changeDeviceSampleRate(to rate: Double) -> Bool {
        guard setDeviceSampleRate(rate) else {
            showAlert(title: rateChangeProblem(UInt32(rate)), message: "")
            return false
        }
        return true
    }

    /// Sets the device sample rate
    /// - Parameter rate: The target sample rate in Hz
    /// - Returns: true if successful, false otherwise
    private func setDeviceSampleRate(_ rate: Double) -> Bool {
        guard Self.supportedSampleRates.contains(rate) else {
            print("Unsupported sample rate: \(rate)")
            return false
        }

        guard let deviceID = findAES67DeviceID() else {
            print("AES67 device not found")
            return false
        }

        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        // Check if property is settable
        var isSettable: DarwinBoolean = false
        let settableStatus = AudioObjectIsPropertySettable(deviceID, &propertyAddress, &isSettable)

        if settableStatus != noErr || !isSettable.boolValue {
            print("Sample rate property is not settable")
            return false
        }

        var sampleRate = Float64(rate)
        let dataSize = UInt32(MemoryLayout<Float64>.size)

        let status = AudioObjectSetPropertyData(
            deviceID,
            &propertyAddress,
            0,
            nil,
            dataSize,
            &sampleRate
        )

        if status == noErr {
            currentDeviceSampleRate = rate
            print("Device sample rate changed to \(Int(rate)) Hz")
            return true
        } else {
            print("Failed to set device sample rate: \(status)")
            return false
        }
    }

    /// The driver's own property for its version: see Shared/Version.h.in
    private func reportedVersion(of deviceID: AudioDeviceID) -> String? {
        var address = AudioObjectPropertyAddress(
            mSelector: 0x61657376,  // 'aesv'
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(deviceID, &address, 0, nil, &size, &value) == noErr,
              let version = value?.takeRetainedValue() as String?, !version.isEmpty else { return nil }
        return version
    }

    /// Finds the driver's device by its UID, with or without a name after it
    private func findAES67DeviceID() -> AudioDeviceID? {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        var dataSize: UInt32 = 0
        var status = AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &dataSize
        )

        guard status == noErr else { return nil }

        let deviceCount = Int(dataSize) / MemoryLayout<AudioDeviceID>.size
        var devices = [AudioDeviceID](repeating: 0, count: deviceCount)

        status = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &dataSize,
            &devices
        )

        guard status == noErr else { return nil }

        // By UID, as streams.json can rename the device: see Shared/DeviceIdentity.h
        // Compared as UTF-8: hasPrefix fails if the name starts with a combining mark
        let driverUID = "com.aes67.driver.device"
        for device in devices {
            var uidAddress = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceUID,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            var value: Unmanaged<CFString>?
            var valueSize = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
            status = AudioObjectGetPropertyData(device, &uidAddress, 0, nil, &valueSize, &value)
            guard status == noErr, let uid = value?.takeRetainedValue() as String? else { continue }

            if uid == driverUID || uid.utf8.starts(with: (driverUID + ".").utf8) {
                return device
            }
        }

        return nil
    }

    /// Returns a formatted string for the sample rate
    static func formatSampleRate(_ rate: Double) -> String {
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

    deinit {
        refreshTimer?.invalidate()
    }
}
