//
// DriverManager.swift
// AES67 Manager - Build #12
// Main interface for managing the AES67 driver
//

import Foundation
import SwiftUI
import CoreAudio

// MARK: - Pending Stream for Sample Rate Mismatch

struct PendingStreamInfo {
    let name: String
    let multicastIP: String
    let port: UInt16
    let numChannels: UInt16
    let sampleRate: UInt32
    let encoding: String
    let direction: StreamDirection
    let packetTimeMs: Double
    let ttl: UInt8
    let ptpDomain: Int
}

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
    var firewallBlockingPTP: Bool = false
    var firewallBlockingRTP: Bool = false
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
    @Published var showAddStreamSheet: Bool = false
    @Published var totalChannelsUsed: Int = 0

    // Sample rate management
    @Published var currentDeviceSampleRate: Double = 48000.0
    @Published var showSampleRateMismatchAlert: Bool = false
    @Published var pendingStream: PendingStreamInfo?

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
        checkDriverStatus()
        loadConfiguration()
        warnAboutOverlappingMappings()
        loadDeviceSampleRate()
        startAutoRefresh()
    }

    // MARK: - Driver Status

    func checkDriverStatus() {
        // Check if AES67Driver.driver exists in HAL plugins
        let driverPath = "/Library/Audio/Plug-Ins/HAL/AES67Driver.driver"
        isDriverLoaded = FileManager.default.fileExists(atPath: driverPath)
    }

    func checkDriverInstallation() {
        checkDriverStatus()

        if isDriverLoaded {
            showAlert(title: "Driver Installed",
                     message: "AES67 driver is properly installed at /Library/Audio/Plug-Ins/HAL/")
        } else {
            showAlert(title: "Driver Not Found",
                     message: "Please install the AES67 driver package first.")
        }
    }

    func restartCoreAudio() {
        let task = Process()
        // launchd starts it again. With SIP on, launchctl kickstart can't restart it.
        task.launchPath = "/usr/bin/killall"
        task.arguments = ["coreaudiod"]

        do {
            try task.run()
            task.waitUntilExit()

            if task.terminationStatus == 0 {
                DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) {
                    self.checkDriverStatus()
                }
            } else {
                // Fall back to AppleScript with privilege escalation
                restartCoreAudioWithPrivileges()
            }
        } catch {
            restartCoreAudioWithPrivileges()
        }
    }

    private func restartCoreAudioWithPrivileges() {
        let script = NSAppleScript(source: """
            do shell script "/usr/bin/killall coreaudiod" with administrator privileges
            """)
        var error: NSDictionary?
        script?.executeAndReturnError(&error)

        if let error = error {
            DispatchQueue.main.async {
                self.showAlert(title: "Restart Failed",
                             message: "Could not restart Core Audio: \(error[NSAppleScript.errorMessage] ?? "Unknown error")")
            }
        } else {
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) {
                self.checkDriverStatus()
            }
        }
    }

    // MARK: - Stream Management

    /// Result of attempting to add a stream
    enum AddStreamResult {
        case success
        case sampleRateMismatch(streamRate: UInt32, deviceRate: Double)
        case noFreeChannels(String)
        case invalidChannelCount(String)
        case packetTooLarge(String)
    }

    /// Adds a stream, checking for sample rate compatibility
    /// Returns the result indicating success or the reason for failure
    @discardableResult
    func addStream(name: String, multicastIP: String, port: UInt16,
                   numChannels: UInt16, sampleRate: UInt32, encoding: String,
                   direction: StreamDirection, packetTimeMs: Double = 1.0,
                   ttl: UInt8 = 32, ptpDomain: Int = 0, description: String? = nil,
                   bypassSampleRateCheck: Bool = false) -> AddStreamResult {

        if let problem = streamChannelCountProblem(numChannels) {
            return .invalidChannelCount(problem)
        }

        // The driver refuses a stream whose packets don't fit in one network packet (#100)
        if let problem = packetSizeProblem(channels: numChannels, sampleRate: sampleRate, encoding: encoding,
                                           packetTimeMs: packetTimeMs, direction: direction) {
            return .packetTooLarge(problem)
        }

        // Check sample rate compatibility unless bypassed
        if !bypassSampleRateCheck && sampleRate != UInt32(currentDeviceSampleRate) {
            // Store pending stream for later addition
            pendingStream = PendingStreamInfo(
                name: name,
                multicastIP: multicastIP,
                port: port,
                numChannels: numChannels,
                sampleRate: sampleRate,
                encoding: encoding,
                direction: direction,
                packetTimeMs: packetTimeMs,
                ttl: ttl,
                ptpDomain: ptpDomain
            )
            showSampleRateMismatchAlert = true
            return .sampleRateMismatch(streamRate: sampleRate, deviceRate: currentDeviceSampleRate)
        }

        // Auto-assign the first free block of device channels (#165)
        guard let deviceChannelStart = firstFreeChannelBlock(count: numChannels, mappings: mappings) else {
            return .noFreeChannels(noFreeBlockProblem(count: numChannels, mappings: mappings) ?? "")
        }

        let stream = StreamInfo(
            id: UUID(),
            name: name,
            description: description,
            multicastIP: multicastIP,
            port: port,
            ttl: ttl,
            encoding: encoding,
            sampleRate: sampleRate,
            numChannels: numChannels,
            ptpDomain: ptpDomain
        )

        let mapping = ChannelMappingInfo(
            streamID: stream.id,
            streamName: name,
            streamChannelCount: numChannels,
            deviceChannelStart: deviceChannelStart,
            deviceChannelCount: numChannels
        )

        var newStream = stream
        newStream.mapping = mapping

        streams.append(newStream)
        updateTotalChannels()
        saveConfiguration()

        return .success
    }

    /// Adds the pending stream after sample rate change confirmation
    func addPendingStream() {
        guard let pending = pendingStream else { return }

        _ = addStream(
            name: pending.name,
            multicastIP: pending.multicastIP,
            port: pending.port,
            numChannels: pending.numChannels,
            sampleRate: pending.sampleRate,
            encoding: pending.encoding,
            direction: pending.direction,
            packetTimeMs: pending.packetTimeMs,
            ttl: pending.ttl,
            ptpDomain: pending.ptpDomain,
            bypassSampleRateCheck: true
        )

        pendingStream = nil
    }

    /// Cancels the pending stream addition
    func cancelPendingStream() {
        pendingStream = nil
        showSampleRateMismatchAlert = false
    }

    func removeStream(_ stream: StreamInfo) {
        streams.removeAll { $0.id == stream.id }
        updateTotalChannels()
        saveConfiguration()
    }

    func refreshStatus() {
        checkDriverStatus()
        // In a real implementation, this would query the driver for current status
        // For now, we just refresh the driver status
    }

    // MARK: - Channel Mapping

    private var mappings: [ChannelMappingInfo] { streams.compactMap(\.mapping) }

    /// Why a new stream of `count` channels cannot be mapped, or nil when it can
    func freeChannelProblem(count: UInt16) -> String? {
        noFreeBlockProblem(count: count, mappings: mappings)
    }

    /// Maps each stream to the first block that no other stream uses, and
    /// says which streams found no block. Those keep the mapping they had.
    func autoAssignMappings(streamIDs: [UUID]) {
        var problems: [String] = []
        for stream in streams where streamIDs.contains(stream.id) {
            let others = streams.filter { $0.id != stream.id }.compactMap(\.mapping)
            if let start = firstFreeChannelBlock(count: stream.numChannels, mappings: others) {
                assignMapping(streamID: stream.id, deviceChannelStart: start,
                              deviceChannelCount: stream.numChannels)
            } else if let problem = noFreeBlockProblem(count: stream.numChannels, mappings: others) {
                problems.append("\"\(stream.name)\": \(problem)")
            }
        }
        if !problems.isEmpty {
            showAlert(title: "Mapping Not Applied", message: problems.joined(separator: "\n"))
        }
    }

    /// Saved overlaps are left as they are, because moving a mapping would
    /// change which channels an app has to use
    private func warnAboutOverlappingMappings() {
        let problems = mappingOverlapProblems(mappings)
        if !problems.isEmpty {
            showAlert(title: "Overlapping Channel Mappings", message: problems.joined(separator: "\n"))
        }
    }

    func assignMapping(streamID: UUID, deviceChannelStart: UInt16, deviceChannelCount: UInt16) {
        guard let index = streams.firstIndex(where: { $0.id == streamID }) else { return }

        let mapping = ChannelMappingInfo(
            streamID: streamID,
            streamName: streams[index].name,
            streamChannelCount: streams[index].numChannels,
            deviceChannelStart: deviceChannelStart,
            deviceChannelCount: deviceChannelCount
        )

        if let problem = mappingProblem(mapping) {
            showAlert(title: "Mapping Not Applied", message: problem)
            return
        }

        streams[index].mapping = mapping
        updateTotalChannels()
        saveConfiguration()
    }

    func clearMapping(streamID: UUID) {
        guard let index = streams.firstIndex(where: { $0.id == streamID }) else { return }
        streams[index].mapping = nil
        updateTotalChannels()
        saveConfiguration()
    }

    // MARK: - SDP Import/Export

    func importSDPFile() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.init(filenameExtension: "sdp")!]
        panel.allowsMultipleSelection = false
        panel.message = "Select an SDP file to import"

        panel.begin { response in
            if response == .OK, let url = panel.url {
                self.parseSDP(from: url)
            }
        }
    }

    /// Imports an SDP file directly from a URL (used for drag-and-drop)
    func importSDPFromURL(_ url: URL) {
        parseSDP(from: url)
    }

    func exportSDP(for stream: StreamInfo) {
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.init(filenameExtension: "sdp")!]
        panel.nameFieldStringValue = "\(stream.name).sdp"
        panel.message = "Export SDP file"

        panel.begin { response in
            if response == .OK, let url = panel.url {
                self.generateSDP(for: stream, to: url)
            }
        }
    }

    /// Parses an SDP file and adds the stream.
    /// Uses rtpmap-based parsing for accurate codec/channel extraction.
    private func parseSDP(from url: URL) {
        do {
            let content = try String(contentsOf: url, encoding: .utf8)
            let lines = content.components(separatedBy: .newlines)
            var name = url.deletingPathExtension().lastPathComponent
            var multicastIP = ""
            var port: UInt16 = 5004
            var numChannels: UInt16 = 2
            var sampleRate: UInt32 = 48000
            var encoding = "L24"
            var ttl: UInt8 = 32
            var ptpDomain: Int = 0
            var packetTimeLine: String?

            for line in lines {
                let trimmed = line.trimmingCharacters(in: .whitespaces)
                guard !trimmed.isEmpty else { continue }

                if trimmed.hasPrefix("s=") {
                    let sessionName = String(trimmed.dropFirst(2)).trimmingCharacters(in: .whitespaces)
                    if !sessionName.isEmpty && sessionName != "-" {
                        name = sessionName
                    }
                } else if trimmed.hasPrefix("c=") {
                    let parts = trimmed.components(separatedBy: .whitespaces).filter { !$0.isEmpty }
                    if parts.count >= 3 {
                        let addrParts = parts[2].components(separatedBy: "/")
                        multicastIP = addrParts[0]
                        if addrParts.count >= 2, let parsedTTL = UInt8(addrParts[1]) {
                            ttl = parsedTTL
                        }
                    }
                } else if trimmed.hasPrefix("m=audio ") {
                    let parts = trimmed.dropFirst(8).components(separatedBy: .whitespaces).filter { !$0.isEmpty }
                    if let portStr = parts.first?.components(separatedBy: "/").first,
                       let parsedPort = UInt16(portStr), parsedPort > 0 {
                        port = parsedPort
                    }
                } else if trimmed.contains("rtpmap") {
                    if let format = parseRtpmapFormat(trimmed) {
                        encoding = format.encoding
                        if let r = format.sampleRate { sampleRate = r }
                        if let c = format.channels { numChannels = c }
                    }
                } else if trimmed.hasPrefix("a=ptime:") {
                    packetTimeLine = trimmed  // read once the rtpmap has given the rate
                } else if trimmed.contains("clock-domain:") || trimmed.contains("ptp-domain") {
                    if let match = trimmed.range(of: #"\d+"#, options: .regularExpression) {
                        if let d = Int(trimmed[match]) { ptpDomain = d }
                    }
                }
            }

            let packetTimeMs = packetTimeLine.flatMap { parsePacketTime($0, sampleRate: sampleRate) } ?? 1.0

            guard !multicastIP.isEmpty else {
                print("Failed to import SDP: no multicast address found")
                return
            }

            let result = addStream(name: name, multicastIP: multicastIP, port: port,
                                   numChannels: numChannels, sampleRate: sampleRate, encoding: encoding,
                                   direction: .receive, packetTimeMs: packetTimeMs,
                                   ttl: ttl, ptpDomain: ptpDomain)
            switch result {
            case .invalidChannelCount(let problem), .packetTooLarge(let problem), .noFreeChannels(let problem):
                showAlert(title: "SDP Not Imported", message: problem)
            case .success, .sampleRateMismatch:
                break
            }

        } catch {
            print("Failed to import SDP: \(error)")
        }
    }

    private func generateSDP(for stream: StreamInfo, to url: URL) {
        var sdp = "v=0\n"
        sdp += "o=- \(Int(Date().timeIntervalSince1970)) 1 IN IP4 127.0.0.1\n"
        sdp += "s=\(stream.name)\n"
        sdp += "c=IN IP4 \(stream.multicastIP)/\(stream.ttl)\n"
        sdp += "t=0 0\n"
        sdp += "m=audio \(stream.port) RTP/AVP \(stream.payloadType)\n"
        sdp += "a=rtpmap:\(stream.payloadType) \(stream.encoding)/\(stream.sampleRate)/\(stream.numChannels)\n"
        sdp += "a=ptime:1\n"

        do {
            try sdp.write(to: url, atomically: true, encoding: .utf8)
        } catch {
            print("Failed to export SDP: \(error)")
        }
    }

    // MARK: - Configuration Persistence

    private func loadConfiguration() {
        do {
            guard let saved = try configStore.load() else { return }
            let config = validateConfiguration(saved)
            if !config.problems.isEmpty {
                showAlert(title: "Configuration Entries Skipped",
                          message: config.problems.joined(separator: "\n"))
            }

            streams = config.streams.map { StreamInfo($0, mappings: config.mappings) }
            updateTotalChannels()

            // Write the cleaned list back so the skipped-entries warning
            // shows once, not on every launch.
            if !config.problems.isEmpty {
                saveConfiguration()
            }
        } catch {
            showConfigurationAlert(for: error)
        }
    }

    private func saveConfiguration() {
        let config = DriverConfiguration(streams: streams.map { StreamConfig($0) },
                                         mappings: streams.compactMap { $0.mapping })
        do {
            try configStore.save(config)
        } catch {
            showConfigurationAlert(for: error)
        }
    }

    /// Says why the streams were not loaded or saved. For a file that can't be
    /// read, the user may start a new one; until then every save is refused.
    private func showConfigurationAlert(for error: Error) {
        NSLog("AES67 Manager configuration: %@", "\(error)")
        // Clearing all mappings saves once per stream: ask once
        guard !isConfigurationAlertPending else { return }
        isConfigurationAlertPending = true

        DispatchQueue.main.async {
            let alert = NSAlert()
            alert.alertStyle = .warning
            var canStartOver = false

            switch error {
            case ConfigurationProblem.unreadable:
                canStartOver = true
                alert.messageText = "Saved Streams Can't Be Read"
                alert.informativeText = "Changes won't be saved. You can repair this file and reopen the app:\n" +
                    "\(self.configStore.url.path)\n\n" +
                    "Start Over renames the file and saves the streams now in the app to a new one."
                alert.addButton(withTitle: "Keep File")
                alert.addButton(withTitle: "Start Over")
            case ConfigurationProblem.newerVersion:
                alert.messageText = "Saved Streams Are From a Newer Version"
                alert.informativeText = "Changes won't be saved. Install the latest AES67 Manager to use these streams."
            default:
                alert.messageText = "Streams Not Saved"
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

    private func updateTotalChannels() {
        totalChannelsUsed = usedChannelCount(mappings)
    }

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

    private func showAlert(title: String, message: String) {
        DispatchQueue.main.async {
            let alert = NSAlert()
            alert.messageText = title
            alert.informativeText = message
            alert.alertStyle = .informational
            alert.runModal()
        }
    }

    // MARK: - Sample Rate Management

    /// Loads the current device sample rate from CoreAudio
    private func loadDeviceSampleRate() {
        guard let deviceID = findAES67DeviceID() else {
            // Fall back to default if device not found
            currentDeviceSampleRate = 48000.0
            return
        }

        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        var sampleRate: Float64 = 48000.0
        var dataSize = UInt32(MemoryLayout<Float64>.size)

        let status = AudioObjectGetPropertyData(
            deviceID,
            &propertyAddress,
            0,
            nil,
            &dataSize,
            &sampleRate
        )

        if status == noErr {
            currentDeviceSampleRate = sampleRate
        } else {
            print("Failed to get device sample rate: \(status)")
            currentDeviceSampleRate = 48000.0
        }
    }

    /// Sets the device sample rate
    /// - Parameter rate: The target sample rate in Hz
    /// - Returns: true if successful, false otherwise
    @discardableResult
    func setDeviceSampleRate(_ rate: Double) -> Bool {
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

    /// Changes device sample rate and adds the pending stream
    func changeSampleRateAndAddPendingStream() {
        guard let pending = pendingStream else { return }

        if setDeviceSampleRate(Double(pending.sampleRate)) {
            addPendingStream()
        }

        showSampleRateMismatchAlert = false
    }

    /// Finds the AES67 virtual audio device ID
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

        // Find AES67 device by name
        for device in devices {
            var namePropertyAddress = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceName,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )

            var nameSize: UInt32 = 0
            status = AudioObjectGetPropertyDataSize(device, &namePropertyAddress, 0, nil, &nameSize)
            guard status == noErr else { continue }

            var name = [CChar](repeating: 0, count: Int(nameSize))
            status = AudioObjectGetPropertyData(device, &namePropertyAddress, 0, nil, &nameSize, &name)
            guard status == noErr else { continue }

            let deviceName = String(cString: name)
            if deviceName.contains("AES67") {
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
                return "\(Int(khz)) kHz"
            } else {
                return String(format: "%.1f kHz", khz)
            }
        }
        return "\(Int(rate)) Hz"
    }

    deinit {
        refreshTimer?.invalidate()
    }
}
